// Isolated Streamline/DLSS-G startup probe.
//
// This executable never touches FFXIV, ReShade, DLSSNR or a swapchain. It only
// verifies that a directory containing the pinned Streamline 2.14.16 runtime
// can initialize DLSS-G on the local NVIDIA adapter.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_reflex.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
	void log_callback(sl::LogType type, const char *message)
	{
		std::cout << "SL[" << static_cast<int>(type) << "]: "
		          << (message != nullptr ? message : "") << '\n';
	}

	template <typename T>
	T *resolve(HMODULE module, const char *name)
	{
		return reinterpret_cast<T *>(GetProcAddress(module, name));
	}
}

int wmain(int argc, wchar_t **argv)
{
	SetConsoleOutputCP(CP_UTF8);
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	std::setvbuf(stderr, nullptr, _IONBF, 0);
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
	if (argc < 2)
	{
		std::wcerr << L"Usage: streamline_probe <runtime-directory>\n";
		return 2;
	}

	const std::filesystem::path runtime = std::filesystem::absolute(argv[1]);
	static constexpr const wchar_t *kRequired[] = {
		L"sl.interposer.dll", L"sl.common.dll", L"sl.reflex.dll", L"sl.pcl.dll",
		L"sl.dlss_g.dll", L"nvngx_dlssg.dll"};
	for (const auto *name : kRequired)
	{
		const auto path = runtime / name;
		if (!std::filesystem::is_regular_file(path))
		{
			std::wcerr << L"Missing required runtime file: " << path.wstring() << L'\n';
			return 3;
		}
	}

	ComPtr<IDXGIFactory6> factory;
	HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
	if (FAILED(hr))
	{
		std::printf("CreateDXGIFactory1 failed: 0x%08X\n", static_cast<unsigned>(hr));
		return 4;
	}
	ComPtr<IDXGIAdapter1> adapter;
	DXGI_ADAPTER_DESC1 description{};
	for (UINT index = 0;; ++index)
	{
		ComPtr<IDXGIAdapter1> candidate;
		if (factory->EnumAdapterByGpuPreference(
				index, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate)) ==
		    DXGI_ERROR_NOT_FOUND)
			break;
		if (candidate &&
		    SUCCEEDED(candidate->GetDesc1(&description)) &&
		    !(description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) &&
		    description.VendorId == 0x10DE)
		{
			adapter = candidate;
			break;
		}
	}
	if (!adapter)
	{
		std::printf("No NVIDIA hardware adapter found.\n");
		return 5;
	}
	std::wcout << L"Adapter: " << description.Description << L'\n';

	const auto interposer = runtime / L"sl.interposer.dll";
	HMODULE library = LoadLibraryExW(
		interposer.c_str(), nullptr,
		LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
	if (!library)
	{
		std::printf("LoadLibraryExW(sl.interposer.dll) failed: %lu\n", GetLastError());
		return 6;
	}

	auto init = resolve<PFun_slInit>(library, "slInit");
	auto shutdown = resolve<PFun_slShutdown>(library, "slShutdown");
	auto bind = resolve<PFun_slSetD3DDevice>(library, "slSetD3DDevice");
	auto supported = resolve<PFun_slIsFeatureSupported>(library, "slIsFeatureSupported");
	auto get_function = resolve<PFun_slGetFeatureFunction>(library, "slGetFeatureFunction");
	if (!init || !shutdown || !bind || !supported || !get_function)
	{
		std::printf("Required Streamline exports are missing.\n");
		FreeLibrary(library);
		return 7;
	}

	const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
	const std::wstring runtime_path = runtime.wstring();
	const wchar_t *plugin_paths[] = {runtime_path.c_str()};
	sl::Preferences preferences{};
	preferences.pathsToPlugins = plugin_paths;
	preferences.numPathsToPlugins = 1;
	preferences.pathToLogsAndData = runtime_path.c_str();
	preferences.logMessageCallback = &log_callback;
	preferences.featuresToLoad = features;
	preferences.numFeaturesToLoad = static_cast<std::uint32_t>(std::size(features));
	preferences.flags =
		sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eDisableCLStateTracking;
	preferences.engine = sl::EngineType::eCustom;
	preferences.engineVersion = "FFXIVFrameGen-0.1.0";
	preferences.projectId = "8d9e7b4a-3c2f-4d5a-9b1a-6f7e8d9c0a1b";
	preferences.renderAPI = sl::RenderAPI::eD3D12;

	const sl::Result initialized = init(preferences, sl::kSDKVersion);
	std::printf("slInit: %d\n", static_cast<int>(initialized));
	if (initialized != sl::Result::eOk)
	{
		FreeLibrary(library);
		return 8;
	}

	ComPtr<ID3D12Device> device;
	hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
	std::printf("D3D12CreateDevice: 0x%08X\n", static_cast<unsigned>(hr));
	if (FAILED(hr))
	{
		shutdown();
		FreeLibrary(library);
		return 9;
	}
	const sl::Result bound = bind(device.Get());
	std::printf("slSetD3DDevice: %d\n", static_cast<int>(bound));

	sl::AdapterInfo adapter_info{};
	adapter_info.deviceLUID = reinterpret_cast<std::uint8_t *>(&description.AdapterLuid);
	adapter_info.deviceLUIDSizeInBytes = sizeof(description.AdapterLuid);
	for (const sl::Feature feature : features)
	{
		const sl::Result result = supported(feature, adapter_info);
		std::printf("Feature %d supported: %d\n", static_cast<int>(feature), static_cast<int>(result));
	}

	void *function = nullptr;
	const sl::Result dlssg_api = get_function(sl::kFeatureDLSS_G, "slDLSSGGetState", function);
	std::printf("slGetFeatureFunction(slDLSSGGetState): %d, function=%s\n",
	            static_cast<int>(dlssg_api), function != nullptr ? "present" : "null");

	std::ofstream report(runtime / L"ffxiv-framegen-probe.txt", std::ios::trunc);
	char adapter_name[256]{};
	WideCharToMultiByte(
		CP_UTF8, 0, description.Description, -1, adapter_name,
		static_cast<int>(std::size(adapter_name)), nullptr, nullptr);
	report << "adapter=" << adapter_name;
	report << "\nslInit=" << static_cast<int>(initialized)
	       << "\nslSetD3DDevice=" << static_cast<int>(bound)
	       << "\ndeviceBind=" << (bound == sl::Result::eOk ? "ok" : "failed")
	       << "\npresentationTested=no"
	       << "\n";

	report.close();
	std::printf("Probe complete; exiting without Streamline shutdown (isolated probe only).\n");
	std::fflush(stdout);
	// There is no presentation owner in this probe. Streamline teardown can wait
	// for presentation-thread state in that configuration, so do not run a
	// misleading "clean" shutdown here. The ReShade add-on never uses this path.
	ExitProcess(bound == sl::Result::eOk ? 0 : 10);
}
