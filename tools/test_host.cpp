#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace
{
	LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
	{
		if (message == WM_DESTROY)
		{
			PostQuitMessage(0);
			return 0;
		}
		return DefWindowProcW(window, message, wparam, lparam);
	}
}

// Usage: ffxiv_dx11.exe [seconds]
int main(int argc, char **argv)
{
	const int seconds = argc > 1 ? std::max(1, std::atoi(argv[1])) : 5;
	WNDCLASSW window_class{};
	window_class.lpfnWndProc = &window_proc;
	window_class.hInstance = GetModuleHandleW(nullptr);
	window_class.lpszClassName = L"FFXIVFrameGenTestHost";
	if (!RegisterClassW(&window_class) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
	{
		std::printf("RegisterClass failed: %lu\n", GetLastError());
		return 1;
	}

	RECT rect{0, 0, 1280, 720};
	AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);
	HWND window = CreateWindowExW(
		0, window_class.lpszClassName, L"FFXIVFrameGen test host", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
		CW_USEDEFAULT, CW_USEDEFAULT, rect.right - rect.left, rect.bottom - rect.top, nullptr, nullptr,
		window_class.hInstance, nullptr);
	if (!window)
	{
		std::printf("CreateWindow failed: %lu\n", GetLastError());
		return 1;
	}
	ShowWindow(window, SW_SHOW);
	UpdateWindow(window);

	DXGI_SWAP_CHAIN_DESC swapchain_desc{};
	swapchain_desc.BufferCount = 2;
	swapchain_desc.BufferDesc.Width = 1280;
	swapchain_desc.BufferDesc.Height = 720;
	swapchain_desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	swapchain_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swapchain_desc.OutputWindow = window;
	swapchain_desc.SampleDesc.Count = 1;
	swapchain_desc.Windowed = TRUE;
	swapchain_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	ComPtr<IDXGISwapChain> swapchain;
	const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
	HRESULT result = D3D11CreateDeviceAndSwapChain(
		nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &swapchain_desc,
		&swapchain, &device, nullptr, &context);
	if (FAILED(result))
	{
		std::printf("D3D11CreateDeviceAndSwapChain failed: 0x%08X\n", static_cast<unsigned>(result));
		return 1;
	}

	ComPtr<ID3D11Texture2D> backbuffer;
	result = swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer));
	if (FAILED(result))
	{
		std::printf("GetBuffer failed: 0x%08X\n", static_cast<unsigned>(result));
		return 1;
	}
	ComPtr<ID3D11RenderTargetView> rtv;
	result = device->CreateRenderTargetView(backbuffer.Get(), nullptr, &rtv);
	if (FAILED(result))
	{
		std::printf("CreateRenderTargetView failed: 0x%08X\n", static_cast<unsigned>(result));
		return 1;
	}

	const auto start = std::chrono::steady_clock::now();
	std::uint64_t frames = 0;
	while (std::chrono::steady_clock::now() - start < std::chrono::seconds(seconds))
	{
		MSG message{};
		while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
		{
			TranslateMessage(&message);
			DispatchMessageW(&message);
		}
		if (!IsWindow(window))
			break;
		const float clear_color[4] = {
			0.10f + 0.10f * static_cast<float>((frames / 30u) & 1u), 0.12f, 0.20f, 1.0f};
		context->ClearRenderTargetView(rtv.Get(), clear_color);
		// The store app uses asynchronous presentation; keep the test host
		// from vsync-clamping the generated frames to the 60 Hz desktop.
		swapchain->Present(0, 0);
		++frames;
		std::this_thread::sleep_for(std::chrono::milliseconds(16));
	}
	std::printf("Presented %llu frames\n", static_cast<unsigned long long>(frames));
	// Exercise the same teardown order a normal game uses before process exit.
	// This releases the presentation wrapper (and therefore Streamline) while
	// the D3D11 device and window still exist.
	swapchain.Reset();
	rtv.Reset();
	backbuffer.Reset();
	context->ClearState();
	context.Reset();
	device.Reset();
	DestroyWindow(window);
	return 0;
}
