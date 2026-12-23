#include "ffxiv_framegen/presentation_owner.hpp"
#include "ffxiv_framegen/d3d12_device.hpp"
#include "ffxiv_framegen/camera_provider.hpp"
#include "ffxiv_framegen/dlssg_host.hpp"
#include "ffxiv_framegen/nr_bridge.hpp"

#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <DirectXMath.h>
#include <wrl/client.h>
#include <MinHook.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "ffxiv_framegen/log.hpp"

namespace ffxiv_framegen
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		using FnCreateSwapChain = HRESULT(STDMETHODCALLTYPE *)(
			IDXGIFactory *, IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **);
		using FnCreateSwapChainForHwnd = HRESULT(STDMETHODCALLTYPE *)(
			IDXGIFactory2 *, IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **);
		using FnExitProcess = VOID(WINAPI *)(UINT);
		using FnRtlExitUserProcess = VOID(NTAPI *)(LONG);

		FnCreateSwapChain g_original_create = nullptr;
		FnCreateSwapChainForHwnd g_original_create_hwnd = nullptr;
		FnExitProcess g_original_exit_process = nullptr;
		FnRtlExitUserProcess g_original_rtl_exit_user_process = nullptr;
		bool g_hooks_installed = false;
		std::atomic<std::uint64_t> g_presents{0};
		std::atomic<bool> g_wrapped_created{false};
		std::mutex g_error_mutex;
		std::string g_error;
		std::wstring g_runtime_dir;
		bool g_frame_generation_enabled = false;
		bool g_terminate_on_exit = false;
		bool g_synthetic_dlssg_inputs = false;
		// 0.2.5 tried this after the RenoDX bridge was ready. Streamline's
		// dlss_g plugin then reported "NGX indicates DLSS-G is not available"
		// and slSetFeatureLoaded(DLSS-G) returned 34: NGX had already been
		// initialized by RenoDX, so a late private Streamline cannot start its
		// DLSS-G NGX context. Keep the code for reference/future alternatives,
		// but do not run it until a working coexistence path is found.
		constexpr bool kDeferredStreamlineEnabled = false;

		thread_local bool t_in_hook = false;

		const char *hresult_text(HRESULT hr)
		{
			static thread_local char buffer[32]{};
			std::snprintf(buffer, sizeof(buffer), "0x%08X", static_cast<unsigned>(hr));
			return buffer;
		}

		void set_error(const std::string &message)
		{
			std::lock_guard lock(g_error_mutex);
			g_error = message;
		}

		std::string get_error()
		{
			std::lock_guard lock(g_error_mutex);
			return g_error;
		}

		VOID WINAPI hook_exit_process(UINT exit_code)
		{
			if (g_terminate_on_exit)
			{
				log_info("ExitProcess hook reached; bypassing Streamline loader teardown.");
				TerminateProcess(GetCurrentProcess(), exit_code);
			}
			if (g_original_exit_process != nullptr)
				g_original_exit_process(exit_code);
		}

		VOID NTAPI hook_rtl_exit_user_process(LONG exit_code)
		{
			if (g_terminate_on_exit)
			{
				log_info("RtlExitUserProcess hook reached; bypassing Streamline loader teardown.");
				TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exit_code));
			}
			if (g_original_rtl_exit_user_process != nullptr)
				g_original_rtl_exit_user_process(exit_code);
		}

		const wchar_t *carrier_class()
		{
			return L"FFXIVFrameGenCarrierWindow";
		}

		HWND create_carrier_window(HWND real_window, UINT width, UINT height)
		{
			WNDCLASSW wc{};
			wc.lpfnWndProc = DefWindowProcW;
			wc.hInstance = GetModuleHandleW(nullptr);
			wc.lpszClassName = carrier_class();
			if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
				return nullptr;
			if (width == 0 || height == 0)
			{
				RECT client{};
				if (real_window && GetClientRect(real_window, &client))
				{
					width = static_cast<UINT>(client.right - client.left);
					height = static_cast<UINT>(client.bottom - client.top);
				}
			}
			if (width == 0 || height == 0)
				return nullptr;
			// ReShade routes input messages by looking the message window up in
			// its registered input-window list, then walking the child-window
			// chain. The carrier owns the swapchain ReShade is attached to, so
			// its HWND is the one ReShade registers. A free-floating hidden
			// popup therefore never sees the game window's keyboard or mouse
			// messages: the overlay cannot be opened and its controls are dead.
			// Make the hidden carrier a child of the real game window instead;
			// ReShade's EnumChildWindows lookup then routes game input to it.
			const bool has_parent = real_window != nullptr && IsWindow(real_window);
			if (has_parent)
			{
				return CreateWindowExW(
					WS_EX_NOACTIVATE, carrier_class(), L"", WS_CHILD, 0, 0,
					static_cast<int>(width), static_cast<int>(height), real_window, nullptr,
					GetModuleHandleW(nullptr), nullptr);
			}
			return CreateWindowExW(
				WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, carrier_class(), L"", WS_POPUP, -32000, -32000,
				static_cast<int>(width), static_cast<int>(height), nullptr, nullptr,
				GetModuleHandleW(nullptr), nullptr);
		}

		bool is_d3d11_device(IUnknown *device)
		{
			if (device == nullptr)
				return false;
			ComPtr<ID3D11Device> d3d11;
			return SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&d3d11)));
		}

		bool rtss_incompatible()
		{
			return GetModuleHandleW(L"RTSSHooks64.dll") != nullptr ||
			       GetModuleHandleW(L"RTSSHooks.dll") != nullptr;
		}

		bool is_supported_format(DXGI_FORMAT format)
		{
			return format == DXGI_FORMAT_R8G8B8A8_UNORM ||
			       format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
			       format == DXGI_FORMAT_B8G8R8A8_UNORM ||
			       format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
			       format == DXGI_FORMAT_R10G10B10A2_UNORM ||
			       format == DXGI_FORMAT_R16G16B16A16_FLOAT;
		}

		DXGI_SWAP_CHAIN_DESC1 to_desc1(const DXGI_SWAP_CHAIN_DESC &desc)
		{
			DXGI_SWAP_CHAIN_DESC1 result{};
			result.Width = desc.BufferDesc.Width;
			result.Height = desc.BufferDesc.Height;
			result.Format = desc.BufferDesc.Format;
			result.SampleDesc = desc.SampleDesc;
			result.BufferUsage = desc.BufferUsage;
			result.BufferCount = desc.BufferCount;
			result.Scaling = DXGI_SCALING_STRETCH;
			result.SwapEffect = desc.SwapEffect;
			result.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
			result.Flags = desc.Flags;
			return result;
		}

		DXGI_SWAP_CHAIN_FULLSCREEN_DESC to_fullscreen_desc(const DXGI_SWAP_CHAIN_DESC &desc)
		{
			DXGI_SWAP_CHAIN_FULLSCREEN_DESC result{};
			result.RefreshRate = desc.BufferDesc.RefreshRate;
			result.Scaling = desc.BufferDesc.Scaling;
			result.ScanlineOrdering = desc.BufferDesc.ScanlineOrdering;
			result.Windowed = desc.Windowed;
			return result;
		}

		class OwnerSwapchain;
		OwnerSwapchain *g_active_owner = nullptr;

		class OwnerSwapchain final : public IDXGISwapChain4
		{
		public:
			OwnerSwapchain(
				IDXGIFactory2 *factory, IUnknown *device, HWND real_window,
				const DXGI_SWAP_CHAIN_DESC1 &requested, const DXGI_SWAP_CHAIN_DESC *legacy_desc,
				const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGIOutput *restrict_to,
				HRESULT &result)
			{
				result = initialize(
					factory, device, real_window, requested, legacy_desc, fullscreen, restrict_to);
			}

			~OwnerSwapchain()
			{
				if (g_active_owner == this)
					g_active_owner = nullptr;
				release_resources();
			if (carrier_window_ != nullptr)
			{
				if (!IsWindow(carrier_window_))
				{
					// A child carrier goes away with its real game window.
					carrier_window_ = nullptr;
				}
				else if (GetWindowThreadProcessId(carrier_window_, nullptr) == GetCurrentThreadId())
					DestroyWindow(carrier_window_);
				else
					PostMessageW(carrier_window_, WM_CLOSE, 0, 0);
					carrier_window_ = nullptr;
				}
			}

			// The D3D11 carrier is what the game/ReShade renders into.
			// The D3D12 display chain is what the user actually sees.
			ComPtr<IDXGISwapChain4> carrier_;
			ComPtr<IDXGISwapChain4> display_;
			ComPtr<ID3D11Device> device11_;
			ComPtr<ID3D11DeviceContext> context11_;
			ComPtr<ID3D11DeviceContext4> context4_;
			ComPtr<ID3D11Device5> device5_;
			ComPtr<ID3D12Device> device12_;
			DlssgHost dlssg_;
			ComPtr<ID3D12CommandQueue> queue12_;
			ComPtr<IDXGIFactory2> factory_;
			ComPtr<ID3D12CommandAllocator> allocator12_;
			ComPtr<ID3D12GraphicsCommandList> list12_;
			ComPtr<ID3D11Texture2D> shared11_;
			ComPtr<ID3D12Resource> shared12_;
			ComPtr<ID3D12Fence> input_fence12_;
			ComPtr<ID3D11Fence> input_fence11_;
			ComPtr<ID3D12Fence> done_fence12_;
			ComPtr<ID3D12Resource> dlssg_depth12_;
			ComPtr<ID3D12Resource> dlssg_motion12_;
			ComPtr<ID3D12Resource> synthetic_depth_;
			ComPtr<ID3D12Resource> synthetic_motion_;
			std::uint32_t synthetic_width_ = 0;
			std::uint32_t synthetic_height_ = 0;
			HANDLE done_event_ = nullptr;
			UINT64 input_value_ = 0;
			UINT64 done_value_ = 0;
			UINT64 done_submitted_ = 0;
			HWND real_window_ = nullptr;
			HWND carrier_window_ = nullptr;
			DXGI_SWAP_CHAIN_DESC1 desc1_{};
			DXGI_SWAP_CHAIN_DESC desc_{};
			DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen_{};
			std::recursive_mutex mutex_;
			std::atomic<ULONG> refs_{1};
			bool dlssg_wait_logged_ = false;
			std::string dlssg_last_wait_reason_;
			bool dlssg_error_logged_ = false;
			bool dlssg_state_logged_ = false;
			bool dlssg_first_frame_logged_ = false;
			bool dlssg_state_error_logged_ = false;
			bool deferred_streamline_failed_ = false;
			bool shutdown_completed_ = false;
			UINT last_render_width_ = 0;
			UINT last_render_height_ = 0;
			UINT last_output_width_ = 0;
			UINT last_output_height_ = 0;
			DXGI_FORMAT last_color_format_ = DXGI_FORMAT_UNKNOWN;
			DXGI_COLOR_SPACE_TYPE color_space_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
			bool color_space_set_ = false;
			bool reshade_capture_pending_ = false;
			bool reshade_capture_done_ = false;
			bool reshade_capture_logged_ = false;
			bool reshade_capture_missing_logged_ = false;

			HRESULT initialize_shared();
			HRESULT initialize_synthetic_inputs();
			void release_resources();
			void shutdown_for_process_exit();
			DlssgHostStatus dlssg_status() const
			{
				return dlssg_.status();
			}

		private:
			HRESULT initialize(
				IDXGIFactory2 *factory, IUnknown *device, HWND real_window,
				const DXGI_SWAP_CHAIN_DESC1 &requested, const DXGI_SWAP_CHAIN_DESC *legacy_desc,
				const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGIOutput *restrict_to);

			HRESULT wait_done();
			bool try_start_deferred_streamline();
			void prepare_dlssg(ID3D12GraphicsCommandList *command_list, ID3D12Resource *target);
			HRESULT copy_frame(UINT flags, UINT sync_interval, const DXGI_PRESENT_PARAMETERS *present_parameters,
			                   bool present1);

		public:
			bool capture_reshade_present(void *texture);

			HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void **out) override
			{
				if (out == nullptr)
					return E_POINTER;
				*out = nullptr;
				if (id == __uuidof(IUnknown) || id == __uuidof(IDXGIObject) ||
				    id == __uuidof(IDXGIDeviceSubObject) || id == __uuidof(IDXGISwapChain) ||
				    id == __uuidof(IDXGISwapChain1) || id == __uuidof(IDXGISwapChain2) ||
				    id == __uuidof(IDXGISwapChain3) || id == __uuidof(IDXGISwapChain4))
				{
					*out = static_cast<IDXGISwapChain4 *>(this);
					AddRef();
					return S_OK;
				}
				return E_NOINTERFACE;
			}

			ULONG STDMETHODCALLTYPE AddRef() override
			{
				return ++refs_;
			}

			ULONG STDMETHODCALLTYPE Release() override
			{
				const ULONG remaining = --refs_;
				if (remaining == 0)
					delete this;
				return remaining;
			}

			HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID name, UINT size, const void *data) override
			{
				return carrier_->SetPrivateData(name, size, data);
			}

			HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(
				REFGUID name, const IUnknown *unknown) override
			{
				return carrier_->SetPrivateDataInterface(name, unknown);
			}

			HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID name, UINT *size, void *data) override
			{
				return carrier_->GetPrivateData(name, size, data);
			}

			HRESULT STDMETHODCALLTYPE GetParent(REFIID id, void **parent) override
			{
				return carrier_->GetParent(id, parent);
			}

			HRESULT STDMETHODCALLTYPE GetDevice(REFIID id, void **device) override
			{
				return carrier_->GetDevice(id, device);
			}

			HRESULT STDMETHODCALLTYPE Present(UINT sync_interval, UINT flags) override
			{
				return copy_frame(flags, sync_interval, nullptr, false);
			}

			HRESULT STDMETHODCALLTYPE GetBuffer(UINT index, REFIID id, void **out) override
			{
				if (out == nullptr)
					return E_POINTER;
				*out = nullptr;
				HRESULT hr = carrier_->GetBuffer(index, id, out);
				if (FAILED(hr) && index != 0)
					hr = carrier_->GetBuffer(0, id, out);
				return hr;
			}

			HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL fullscreen, IDXGIOutput *target) override
			{
				return display_->SetFullscreenState(fullscreen, target);
			}

			HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL *fullscreen, IDXGIOutput **target) override
			{
				return display_->GetFullscreenState(fullscreen, target);
			}

			HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC *out) override
			{
				if (out == nullptr)
					return E_POINTER;
				*out = desc_;
				out->OutputWindow = real_window_;
				return S_OK;
			}

			HRESULT STDMETHODCALLTYPE GetDesc1(DXGI_SWAP_CHAIN_DESC1 *out) override
			{
				if (out == nullptr)
					return E_POINTER;
				*out = desc1_;
				return S_OK;
			}

			HRESULT STDMETHODCALLTYPE GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *out) override
			{
				if (out == nullptr)
					return E_POINTER;
				*out = fullscreen_;
				return S_OK;
			}

			HRESULT STDMETHODCALLTYPE GetHwnd(HWND *window) override
			{
				if (window == nullptr)
					return E_POINTER;
				*window = real_window_;
				return S_OK;
			}

			HRESULT STDMETHODCALLTYPE GetCoreWindow(REFIID, void **out) override
			{
				if (out != nullptr)
					*out = nullptr;
				return E_NOTIMPL;
			}

			HRESULT STDMETHODCALLTYPE Present1(
				UINT sync_interval, UINT flags, const DXGI_PRESENT_PARAMETERS *parameters) override
			{
				return copy_frame(flags, sync_interval, parameters, true);
			}

			BOOL STDMETHODCALLTYPE IsTemporaryMonoSupported() override
			{
				return carrier_->IsTemporaryMonoSupported();
			}

			HRESULT STDMETHODCALLTYPE GetRestrictToOutput(IDXGIOutput **out) override
			{
				return carrier_->GetRestrictToOutput(out);
			}

			HRESULT STDMETHODCALLTYPE SetBackgroundColor(const DXGI_RGBA *color) override
			{
				return carrier_->SetBackgroundColor(color);
			}

			HRESULT STDMETHODCALLTYPE GetBackgroundColor(DXGI_RGBA *color) override
			{
				return carrier_->GetBackgroundColor(color);
			}

			HRESULT STDMETHODCALLTYPE SetRotation(DXGI_MODE_ROTATION rotation) override
			{
				return carrier_->SetRotation(rotation);
			}

			HRESULT STDMETHODCALLTYPE GetRotation(DXGI_MODE_ROTATION *rotation) override
			{
				return carrier_->GetRotation(rotation);
			}

			HRESULT STDMETHODCALLTYPE SetSourceSize(UINT width, UINT height) override
			{
				return carrier_->SetSourceSize(width, height);
			}

			HRESULT STDMETHODCALLTYPE GetSourceSize(UINT *width, UINT *height) override
			{
				return carrier_->GetSourceSize(width, height);
			}

			HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT latency) override
			{
				return carrier_->SetMaximumFrameLatency(latency);
			}

			HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT *latency) override
			{
				return carrier_->GetMaximumFrameLatency(latency);
			}

			HANDLE STDMETHODCALLTYPE GetFrameLatencyWaitableObject() override
			{
				return carrier_->GetFrameLatencyWaitableObject();
			}

			HRESULT STDMETHODCALLTYPE SetMatrixTransform(const DXGI_MATRIX_3X2_F *matrix) override
			{
				return carrier_->SetMatrixTransform(matrix);
			}

			HRESULT STDMETHODCALLTYPE GetMatrixTransform(DXGI_MATRIX_3X2_F *matrix) override
			{
				return carrier_->GetMatrixTransform(matrix);
			}

			UINT STDMETHODCALLTYPE GetCurrentBackBufferIndex() override
			{
				return carrier_->GetCurrentBackBufferIndex();
			}

			HRESULT STDMETHODCALLTYPE CheckColorSpaceSupport(
				DXGI_COLOR_SPACE_TYPE space, UINT *support) override
			{
				return display_->CheckColorSpaceSupport(space, support);
			}

			HRESULT STDMETHODCALLTYPE SetColorSpace1(DXGI_COLOR_SPACE_TYPE space) override
			{
				const HRESULT hr = display_->SetColorSpace1(space);
				if (SUCCEEDED(hr))
				{
					carrier_->SetColorSpace1(space);
					color_space_ = space;
					color_space_set_ = true;
				}
				return hr;
			}

			HRESULT STDMETHODCALLTYPE ResizeBuffers(
				UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format, UINT flags) override;

			HRESULT STDMETHODCALLTYPE ResizeBuffers1(
				UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format, UINT flags,
				const UINT *, IUnknown *const *) override
			{
				return ResizeBuffers(buffer_count, width, height, format, flags);
			}

			HRESULT STDMETHODCALLTYPE SetHDRMetaData(
				DXGI_HDR_METADATA_TYPE type, UINT size, void *data) override
			{
				return display_->SetHDRMetaData(type, size, data);
			}

			HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput **out) override
			{
				return display_->GetContainingOutput(out);
			}

			HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS *stats) override
			{
				return display_->GetFrameStatistics(stats);
			}

			HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT *count) override
			{
				return display_->GetLastPresentCount(count);
			}

			HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC *target) override
			{
				return display_->ResizeTarget(target);
			}
		};

		HRESULT OwnerSwapchain::initialize(
			IDXGIFactory2 *factory, IUnknown *device, HWND real_window,
			const DXGI_SWAP_CHAIN_DESC1 &requested, const DXGI_SWAP_CHAIN_DESC *legacy_desc,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGIOutput *restrict_to)
		{
			real_window_ = real_window;
			if (factory == nullptr || device == nullptr || real_window == nullptr)
				return E_INVALIDARG;
			if (rtss_incompatible())
			{
				set_error(
					"RivaTuner Statistics Server is injected; presentation owner disabled "
					"(disable RTSS or exclude ffxiv_dx11.exe and restart)");
				return DXGI_ERROR_UNSUPPORTED;
			}
			if (!is_supported_format(requested.Format))
			{
				set_error("presentation owner does not support this swapchain format yet");
				return DXGI_ERROR_UNSUPPORTED;
			}
			if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device11_))))
				return E_INVALIDARG;
			device11_->GetImmediateContext(&context11_);
			if (!context11_ || FAILED(context11_.As(&context4_)) ||
			    FAILED(device11_.As(&device5_)))
				return E_NOINTERFACE;

			const DXGI_SWAP_CHAIN_DESC1 logical1 = requested;
			DXGI_SWAP_CHAIN_DESC logical{};
			const bool has_legacy = legacy_desc != nullptr;
			factory_ = factory;
			if (has_legacy)
				logical = *legacy_desc;

			DXGI_SWAP_CHAIN_DESC1 carrier_desc = requested;
			carrier_desc.BufferCount = (carrier_desc.BufferCount < 2) ? 2 : carrier_desc.BufferCount;
			carrier_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			carrier_desc.Flags = 0;
			carrier_window_ = create_carrier_window(real_window, carrier_desc.Width, carrier_desc.Height);
			if (carrier_window_ == nullptr)
				return E_FAIL;

			ComPtr<IDXGISwapChain1> carrier1;
			// Go through the current factory vtable rather than the trampoline
			// below our hook. Add-ons loaded after us (notably Lightwarden) can
			// therefore see the carrier swapchain the same way they would see
			// the game's own swapchain. Our hook is already inside t_in_hook
			// here, so the re-entry falls straight through to the original.
			// Calling the trampoline skipped later add-ons, leaving Lightwarden
			// without its frame/present path (its 600-frame guard stayed
			// "trying" and its present-stage lighting was missing).
			HRESULT hr = factory->CreateSwapChainForHwnd(
				device, carrier_window_, &carrier_desc, nullptr, nullptr, &carrier1);
			if (FAILED(hr) || FAILED(carrier1.As(&carrier_)))
				return FAILED(hr) ? hr : E_FAIL;

			ComPtr<IDXGIDevice> dxgi_device;
			ComPtr<IDXGIAdapter> adapter;
			hr = device11_.As(&dxgi_device);
			if (SUCCEEDED(hr))
				hr = dxgi_device->GetAdapter(&adapter);
			if (FAILED(hr) || !adapter)
				return FAILED(hr) ? hr : E_FAIL;
			std::string private_device_error;
			hr = create_private_d3d12_device(adapter.Get(), device12_, private_device_error);
			if (FAILED(hr))
			{
				log_error("D3D12 private device creation failed: " + private_device_error);
				return hr;
			}
			bool use_streamline = false;
			// In FFXIV the private Streamline runtime is loaded only after the
			// RenoDX NR bridge has produced a valid frame. Loading it before
			// RenoDX breaks RenoDX's D3D12 CreateFeature (UnableToInitializeFeature)
			// and the bridge stops with "resource build". The synthetic test
			// host has no RenoDX bridge, so it keeps the eager initialization.
			if (g_frame_generation_enabled && g_synthetic_dlssg_inputs && !g_runtime_dir.empty())
			{
				std::string stream_error;
				if (dlssg_.initialize(g_runtime_dir, device12_.Get(), factory, stream_error))
				{
					use_streamline = true;
					g_terminate_on_exit = true;
					log_info("Private Streamline DLSS-G initialized.");
				}
				else
				{
					set_error("Streamline DLSS-G initialization failed: " + stream_error);
					log_error("Streamline DLSS-G initialization failed: " + stream_error);
					if (dlssg_.status().initialized)
						g_terminate_on_exit = true;
				}
			}
			D3D12_COMMAND_QUEUE_DESC queue_desc{};
			queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			ID3D12Device *queue_device =
				use_streamline && dlssg_.proxy_device() != nullptr ? dlssg_.proxy_device() : device12_.Get();
			hr = queue_device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue12_));
			if (FAILED(hr))
				return hr;
			hr = device12_->CreateCommandAllocator(
				D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator12_));
			if (FAILED(hr))
				return hr;
			hr = device12_->CreateCommandList(
				0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator12_.Get(), nullptr, IID_PPV_ARGS(&list12_));
			if (FAILED(hr))
				return hr;
			hr = list12_->Close();
			if (FAILED(hr))
				return hr;

			DXGI_SWAP_CHAIN_DESC1 display_desc = requested;
			display_desc.BufferCount =
				(use_streamline || g_frame_generation_enabled)
				    ? 3
				    : ((display_desc.BufferCount < 2) ? 2 : display_desc.BufferCount);
			display_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			display_desc.Flags = 0;
			ComPtr<IDXGISwapChain1> display1;
			if (use_streamline && dlssg_.proxy_factory() != nullptr)
			{
				hr = dlssg_.create_swapchain(
					queue12_.Get(), real_window, display_desc, fullscreen, restrict_to, &display_);
				if (FAILED(hr) || !display_)
					return FAILED(hr) ? hr : E_FAIL;
			}
			else
			{
				hr = g_original_create_hwnd(
					factory, queue12_.Get(), real_window, &display_desc, fullscreen, restrict_to, &display1);
				if (FAILED(hr) || FAILED(display1.As(&display_)))
					return FAILED(hr) ? hr : E_FAIL;
			}

			DXGI_SWAP_CHAIN_DESC1 actual{};
			if (SUCCEEDED(carrier_->GetDesc1(&actual)))
				carrier_desc = actual;
			desc1_ = logical1;
			desc1_.Width = carrier_desc.Width;
			desc1_.Height = carrier_desc.Height;
			desc1_.Format = carrier_desc.Format;
			desc1_.BufferCount = (carrier_desc.BufferCount == 0) ? requested.BufferCount : carrier_desc.BufferCount;
			fullscreen_ = fullscreen != nullptr ? *fullscreen : DXGI_SWAP_CHAIN_FULLSCREEN_DESC{};
			fullscreen_.Windowed = TRUE;
			if (has_legacy)
			{
				desc_ = logical;
				desc_.OutputWindow = real_window_;
				desc_.Windowed = TRUE;
			}
			else
			{
				desc_.BufferDesc.Width = desc1_.Width;
				desc_.BufferDesc.Height = desc1_.Height;
				desc_.BufferDesc.Format = desc1_.Format;
				desc_.SampleDesc = desc1_.SampleDesc;
				desc_.BufferUsage = desc1_.BufferUsage;
				desc_.BufferCount = desc1_.BufferCount;
				desc_.OutputWindow = real_window_;
				desc_.Windowed = TRUE;
				desc_.SwapEffect = desc1_.SwapEffect;
				desc_.Flags = 0;
			}
			hr = initialize_shared();
			if (FAILED(hr))
				return hr;
			if (g_synthetic_dlssg_inputs)
			{
				hr = initialize_synthetic_inputs();
				if (FAILED(hr))
					return hr;
			}
			g_active_owner = this;
			g_wrapped_created = true;
			log_info("Presentation owner wrapped a D3D11 swapchain.");
			return S_OK;
		}

		HRESULT OwnerSwapchain::initialize_shared()
		{
			const UINT width = desc1_.Width;
			const UINT height = desc1_.Height;
			if (width == 0 || height == 0)
				return E_INVALIDARG;

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = width;
			desc.Height = height;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = desc1_.Format;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS |
			                 D3D11_BIND_RENDER_TARGET;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
			HRESULT hr = device11_->CreateTexture2D(&desc, nullptr, &shared11_);
			if (FAILED(hr))
				return hr;

			ComPtr<IDXGIResource1> resource;
			hr = shared11_.As(&resource);
			if (FAILED(hr))
				return hr;
			HANDLE handle = nullptr;
			hr = resource->CreateSharedHandle(
				nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
			if (FAILED(hr))
				return hr;
			hr = device12_->OpenSharedHandle(handle, IID_PPV_ARGS(&shared12_));
			CloseHandle(handle);
			if (FAILED(hr))
				return hr;

			if (!input_fence12_)
			{
				hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&input_fence12_));
				if (FAILED(hr))
					return hr;
				hr = device12_->CreateSharedHandle(
					input_fence12_.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
				if (FAILED(hr))
					return hr;
				hr = device5_->OpenSharedFence(handle, IID_PPV_ARGS(&input_fence11_));
				CloseHandle(handle);
				if (FAILED(hr))
					return hr;
			}
			if (!done_fence12_)
			{
				hr = device12_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&done_fence12_));
				if (FAILED(hr))
					return hr;
				done_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
				if (done_event_ == nullptr)
					return E_FAIL;
			}
			return S_OK;
		}

		void OwnerSwapchain::release_resources()
		{
			if (done_event_ != nullptr)
			{
				CloseHandle(done_event_);
				done_event_ = nullptr;
			}
			done_fence12_.Reset();
			input_fence11_.Reset();
			input_fence12_.Reset();
			shared12_.Reset();
			shared11_.Reset();
			synthetic_depth_.Reset();
			synthetic_motion_.Reset();
			list12_.Reset();
			allocator12_.Reset();
			queue12_.Reset();
			device12_.Reset();
			device5_.Reset();
			context4_.Reset();
			context11_.Reset();
			device11_.Reset();
			display_.Reset();
			carrier_.Reset();
		}

		HRESULT OwnerSwapchain::initialize_synthetic_inputs()
		{
			synthetic_depth_.Reset();
			synthetic_motion_.Reset();
			if (!g_synthetic_dlssg_inputs)
				return S_OK;
			const UINT width = desc1_.Width > 1 ? desc1_.Width / 2 : 1;
			const UINT height = desc1_.Height > 1 ? desc1_.Height / 2 : 1;
			synthetic_width_ = width;
			synthetic_height_ = height;
			const auto create = [&](DXGI_FORMAT format, ComPtr<ID3D12Resource> &out) -> HRESULT {
				D3D11_TEXTURE2D_DESC desc{};
				desc.Width = width;
				desc.Height = height;
				desc.MipLevels = 1;
				desc.ArraySize = 1;
				desc.Format = format;
				desc.SampleDesc.Count = 1;
				desc.Usage = D3D11_USAGE_DEFAULT;
				desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS |
				                 D3D11_BIND_RENDER_TARGET;
				desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
				ComPtr<ID3D11Texture2D> texture11;
				HRESULT hr = device11_->CreateTexture2D(&desc, nullptr, &texture11);
				if (FAILED(hr))
					return hr;
				ComPtr<IDXGIResource1> resource;
				hr = texture11.As(&resource);
				if (FAILED(hr))
					return hr;
				HANDLE handle = nullptr;
				hr = resource->CreateSharedHandle(
					nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
				if (FAILED(hr))
					return hr;
				hr = device12_->OpenSharedHandle(handle, IID_PPV_ARGS(&out));
				CloseHandle(handle);
				return hr;
			};
			HRESULT hr = create(DXGI_FORMAT_R32_FLOAT, synthetic_depth_);
			if (FAILED(hr))
				return hr;
			return create(DXGI_FORMAT_R16G16_FLOAT, synthetic_motion_);
		}

		HRESULT OwnerSwapchain::wait_done()
		{
			if (done_value_ == 0 || done_fence12_ == nullptr)
				return S_OK;
			if (done_fence12_->GetCompletedValue() < done_value_)
			{
				if (done_event_ == nullptr)
					return E_FAIL;
				if (FAILED(done_fence12_->SetEventOnCompletion(done_value_, done_event_)))
					return E_FAIL;
				if (WaitForSingleObject(done_event_, INFINITE) != WAIT_OBJECT_0)
					return E_FAIL;
			}
			return S_OK;
		}

		void OwnerSwapchain::shutdown_for_process_exit()
		{
			std::lock_guard lock(mutex_);
			if (shutdown_completed_)
				return;
			shutdown_completed_ = true;
			release_resources();
			dlssg_.shutdown();
		}

		bool OwnerSwapchain::try_start_deferred_streamline()
		{
			if (!kDeferredStreamlineEnabled || !g_frame_generation_enabled || g_synthetic_dlssg_inputs ||
			    g_runtime_dir.empty() || dlssg_.functions_ready() ||
			    deferred_streamline_failed_)
				return false;

			// Loading Streamline before RenoDX DLSS NR has created its D3D12
			// feature makes the bridge's first D3D12 CreateFeature fail with
			// 0xBAD0000B and leaves the bridge permanently stopped. Observe
			// the bridge first; only once it has a real frame with depth/motion
			// and the camera is readable do we bring in the private runtime.
			NrBridgeFrame bridge_frame;
			std::string bridge_error;
			CameraSample camera;
			std::string camera_error;
			if (!query_nr_bridge_frame(bridge_frame, bridge_error) ||
			    !read_ffxiv_camera(camera, camera_error) ||
			    bridge_frame.depth_handle == nullptr ||
			    bridge_frame.motion_handle == nullptr ||
			    bridge_frame.depth_is_placeholder != 0)
				return false;

			std::string stream_error;
			if (!dlssg_.initialize(g_runtime_dir, device12_.Get(), factory_.Get(), stream_error))
			{
				deferred_streamline_failed_ = true;
				set_error("Deferred Streamline DLSS-G initialization failed: " + stream_error);
				log_error("Deferred Streamline DLSS-G initialization failed after RenoDX was ready: " +
				          stream_error);
				if (dlssg_.status().initialized)
					g_terminate_on_exit = true;
				return false;
			}
			g_terminate_on_exit = true;
			log_info("Private Streamline DLSS-G initialized after RenoDX NR bridge was ready.");

			D3D12_COMMAND_QUEUE_DESC queue_desc{};
			queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			ComPtr<ID3D12CommandQueue> proxy_queue;
			HRESULT hr = dlssg_.proxy_device()->CreateCommandQueue(
				&queue_desc, IID_PPV_ARGS(&proxy_queue));
			if (FAILED(hr) || !proxy_queue)
			{
				deferred_streamline_failed_ = true;
				log_error("Deferred Streamline proxy command queue creation failed: " +
				          std::string(hresult_text(hr)));
				return false;
			}

			DXGI_SWAP_CHAIN_DESC1 display_desc{};
			hr = display_->GetDesc1(&display_desc);
			ComPtr<IDXGISwapChain4> proxy_display;
			if (SUCCEEDED(hr))
				hr = dlssg_.create_swapchain(
					proxy_queue.Get(), real_window_, display_desc, &fullscreen_, nullptr,
					&proxy_display);
			if (FAILED(hr) || !proxy_display)
			{
				// Some drivers refuse a second swapchain on the same HWND while
				// the native one exists. Retry after releasing the old chain
				// completely; DXGI keeps it bound to the window until the last
				// reference is gone (a retained reference yields E_ACCESSDENIED).
				ComPtr<IDXGISwapChain4> old_display = display_;
				display_.Reset();
				old_display.Reset();
				hr = dlssg_.create_swapchain(
					proxy_queue.Get(), real_window_, display_desc, &fullscreen_, nullptr,
					&proxy_display);
				if (FAILED(hr) || !proxy_display)
				{
					deferred_streamline_failed_ = true;
					log_error("Deferred Streamline proxy display swapchain creation failed: " +
					          std::string(hresult_text(hr)));
					return false;
				}
			}
			// The old queue is idle because copy_frame waited for wait_done()
			// before calling this. The command allocator/list and fences are
			// native-device objects; the proxy queue wraps the same device.
			display_ = proxy_display;
			queue12_ = proxy_queue;
			if (color_space_set_)
				display_->SetColorSpace1(color_space_);
			log_info("Presentation switched to the Streamline proxy queue and display swapchain.");
			return true;
		}

		void OwnerSwapchain::prepare_dlssg(
			ID3D12GraphicsCommandList *command_list, ID3D12Resource *target)
		{
			if (!dlssg_.functions_ready())
				return;

			if (g_synthetic_dlssg_inputs)
			{
				if (!synthetic_depth_ || !synthetic_motion_ || target == nullptr)
					return;
				DlssgFrameInputs inputs{};
				inputs.depth = synthetic_depth_.Get();
				inputs.motion = synthetic_motion_.Get();
				inputs.hudless = shared12_.Get();
				inputs.backbuffer = target;
				inputs.render_width = synthetic_width_;
				inputs.render_height = synthetic_height_;
				inputs.output_width = desc1_.Width;
				inputs.output_height = desc1_.Height;
				inputs.color_format = desc1_.Format;
				inputs.depth_format = DXGI_FORMAT_R32_FLOAT;
				inputs.motion_format = DXGI_FORMAT_R16G16_FLOAT;
				const float aspect = static_cast<float>(inputs.output_width) /
				                     static_cast<float>(inputs.output_height);
				const float cot = 1.0f / std::tan(0.5f);
				inputs.view[0] = 1.0f;
				inputs.view[5] = 1.0f;
				inputs.view[10] = 1.0f;
				inputs.view[15] = 1.0f;
				inputs.projection[0] = cot / aspect;
				inputs.projection[5] = cot;
				inputs.projection[11] = -1.0f;
				inputs.projection[14] = 0.1f;
				inputs.fov = 1.0f;
				inputs.aspect = aspect;
				inputs.near_plane = 0.1f;
				inputs.far_plane = 0.0f;
				inputs.infinite = true;
				inputs.depth_inverted = true;
				inputs.mvec_scale_x = 1.0f / static_cast<float>(inputs.render_width);
				inputs.mvec_scale_y = 1.0f / static_cast<float>(inputs.render_height);
				inputs.reset =
					inputs.render_width != last_render_width_ ||
					inputs.render_height != last_render_height_ ||
					inputs.output_width != last_output_width_ ||
					inputs.output_height != last_output_height_ ||
					inputs.color_format != last_color_format_;
				last_render_width_ = inputs.render_width;
				last_render_height_ = inputs.render_height;
				last_output_width_ = inputs.output_width;
				last_output_height_ = inputs.output_height;
				last_color_format_ = inputs.color_format;
				inputs.enabled = true;
				inputs.frames_to_generate = 1;
				std::string error;
				if (!dlssg_.prepare(command_list, inputs, error))
				{
					if (!dlssg_error_logged_)
					{
						log_error("DLSS-G synthetic prepare failed: " + error);
						dlssg_error_logged_ = true;
					}
					return;
				}
				if (!dlssg_first_frame_logged_)
				{
					log_info("DLSS-G synthetic test inputs were accepted.");
					dlssg_first_frame_logged_ = true;
				}
				return;
			}

			NrBridgeFrame bridge_frame;
			std::string bridge_error;
			const bool have_bridge = query_nr_bridge_frame(bridge_frame, bridge_error);
			CameraSample camera;
			std::string camera_error;
			const bool have_camera = read_ffxiv_camera(camera, camera_error);
			DlssgFrameInputs inputs{};
			inputs.enabled = false;
			if (!have_bridge || !have_camera || target == nullptr ||
			    bridge_frame.depth_handle == nullptr || bridge_frame.motion_handle == nullptr ||
			    bridge_frame.depth_is_placeholder != 0)
			{
				{
					const std::string reason = !have_bridge
						? "RenoDX bridge frame unavailable: " + bridge_error
						: (!have_camera
						       ? "camera unavailable: " + camera_error
						       : (bridge_frame.depth_is_placeholder != 0
						              ? "bridge depth is a placeholder"
						              : "bridge frame has no shared handles"));
					if (!dlssg_wait_logged_ || reason != dlssg_last_wait_reason_)
						log_info("DLSS-G waiting for inputs: " + reason);
					dlssg_wait_logged_ = true;
					dlssg_last_wait_reason_ = reason;
				}
				std::string error;
				dlssg_.prepare(command_list, inputs, error);
				return;
			}

			dlssg_depth12_.Reset();
			dlssg_motion12_.Reset();
			HRESULT hr = device12_->OpenSharedHandle(
				bridge_frame.depth_handle, IID_PPV_ARGS(&dlssg_depth12_));
			if (SUCCEEDED(hr))
				hr = device12_->OpenSharedHandle(
					bridge_frame.motion_handle, IID_PPV_ARGS(&dlssg_motion12_));
			if (FAILED(hr) || !dlssg_depth12_ || !dlssg_motion12_)
			{
				if (!dlssg_error_logged_)
				{
					log_error("DLSS-G could not open bridge depth/motion handles");
					dlssg_error_logged_ = true;
				}
				std::string error;
				dlssg_.prepare(command_list, inputs, error);
				return;
			}

			inputs.depth = dlssg_depth12_.Get();
			inputs.motion = dlssg_motion12_.Get();
			inputs.hudless = shared12_.Get();
			inputs.backbuffer = target;
			inputs.render_width = bridge_frame.depth_width;
			inputs.render_height = bridge_frame.depth_height;
			inputs.output_width = desc1_.Width;
			inputs.output_height = desc1_.Height;
			inputs.color_format = desc1_.Format;
			inputs.depth_format = static_cast<DXGI_FORMAT>(bridge_frame.depth_format);
			inputs.motion_format = static_cast<DXGI_FORMAT>(bridge_frame.motion_format);
			std::memcpy(inputs.view, camera.view.data(), sizeof(inputs.view));
			std::memcpy(inputs.projection, camera.projection.data(), sizeof(inputs.projection));
			inputs.near_plane = camera.near_plane;
			inputs.far_plane = camera.far_plane;
			inputs.fov = camera.fov;
			inputs.aspect = camera.aspect;
			inputs.infinite = camera.infinite;
			inputs.depth_inverted = camera.inverted;
			inputs.jitter_x = bridge_frame.jitter_x;
			inputs.jitter_y = bridge_frame.jitter_y;
			inputs.mvec_scale_x = 1.0f / static_cast<float>(inputs.render_width);
			inputs.mvec_scale_y = 1.0f / static_cast<float>(inputs.render_height);
			inputs.reset =
				bridge_frame.reset != 0 ||
				inputs.render_width != last_render_width_ ||
				inputs.render_height != last_render_height_ ||
				inputs.output_width != last_output_width_ ||
				inputs.output_height != last_output_height_ ||
				inputs.color_format != last_color_format_;
			last_render_width_ = inputs.render_width;
			last_render_height_ = inputs.render_height;
			last_output_width_ = inputs.output_width;
			last_output_height_ = inputs.output_height;
			last_color_format_ = inputs.color_format;
			inputs.enabled = true;
			inputs.frames_to_generate = 1;
			dlssg_last_wait_reason_.clear();

			std::string error;
			if (!dlssg_.prepare(command_list, inputs, error))
			{
				if (!dlssg_error_logged_)
				{
					log_error("DLSS-G prepare failed: " + error);
					dlssg_error_logged_ = true;
				}
				return;
			}
			if (!dlssg_first_frame_logged_)
			{
				log_info("DLSS-G accepted its first 2x frame input.");
				dlssg_first_frame_logged_ = true;
			}
		}

		bool OwnerSwapchain::capture_reshade_present(void *texture)
		{
			if (!reshade_capture_pending_ || texture == nullptr)
				return false;
			std::lock_guard lock(mutex_);
			if (!shared11_ || context11_ == nullptr)
				return false;
			context11_->CopyResource(
				shared11_.Get(), static_cast<ID3D11Texture2D *>(texture));
			reshade_capture_done_ = true;
			if (!reshade_capture_logged_)
			{
				reshade_capture_logged_ = true;
				log_info("ReShade present frame captured for overlay/effects.");
			}
			return true;
		}

		HRESULT OwnerSwapchain::copy_frame(
			UINT flags, UINT sync_interval, const DXGI_PRESENT_PARAMETERS *parameters, bool present1)
		{
			static std::atomic<bool> entered{false};
			if (!entered.exchange(true))
				log_info("Presentation owner Present entered (flags=" + std::to_string(flags) +
				         ", sync=" + std::to_string(sync_interval) + ").");
			if (flags & DXGI_PRESENT_TEST)
				return S_OK;
			auto fail = [](const char *stage, HRESULT code) -> HRESULT {
				static std::atomic<bool> logged{false};
				if (!logged.exchange(true))
					log_error(std::string("Presentation owner failed at ") + stage + ": " +
					          hresult_text(code));
				return code;
			};
			std::lock_guard lock(mutex_);
			if (!carrier_ || !display_ || !shared11_ || !shared12_)
				return fail("missing resources", DXGI_ERROR_DEVICE_REMOVED);
			HRESULT hr = wait_done();
			if (FAILED(hr))
				return fail("wait_done", hr);
			try_start_deferred_streamline();

			UINT carrier_index = 0;
			ComPtr<ID3D11Texture2D> source;
			carrier_index = carrier_->GetCurrentBackBufferIndex();
			hr = carrier_->GetBuffer(carrier_index, IID_PPV_ARGS(&source));
			if (FAILED(hr) && carrier_index != 0)
			{
				carrier_index = 0;
			hr = carrier_->GetBuffer(0, IID_PPV_ARGS(&source));
			}
			if (FAILED(hr) || !source)
				return fail("carrier GetBuffer", FAILED(hr) ? hr : E_FAIL);

			context11_->CopyResource(shared11_.Get(), source.Get());
			// Let ReShade run its present path (effects, overlay and input) on
			// the carrier. Its reshade_present callback copies the final
			// D3D11 image, including the overlay, into shared11_. The copy
			// above is the fallback for a frame where that callback is absent.
			reshade_capture_pending_ = true;
			reshade_capture_done_ = false;
			const HRESULT carrier_present_hr = carrier_->Present(0, flags);
			reshade_capture_pending_ = false;
			if (!reshade_capture_done_ && !reshade_capture_missing_logged_)
			{
				reshade_capture_missing_logged_ = true;
				log_warn(
					"ReShade present callback did not fire for the carrier; "
					"ReShade overlay/effects may be missing from frame generation.");
			}
			if (FAILED(carrier_present_hr))
				log_error(std::string("Carrier Present failed: ") +
				          hresult_text(carrier_present_hr));
			++input_value_;
			hr = context4_->Signal(input_fence11_.Get(), input_value_);
			if (FAILED(hr))
				return fail("D3D11 fence signal", hr);

			hr = allocator12_->Reset();
			if (FAILED(hr))
				return fail("allocator reset", hr);
			hr = list12_->Reset(allocator12_.Get(), nullptr);
			if (FAILED(hr))
				return fail("command list reset", hr);
			queue12_->Wait(input_fence12_.Get(), input_value_);

			ComPtr<ID3D12Resource> target;
			UINT display_index = 0;
			if (display_ != nullptr)
			{
				display_index = display_->GetCurrentBackBufferIndex();
				hr = display_->GetBuffer(display_index, IID_PPV_ARGS(&target));
				if (FAILED(hr))
					return fail("display GetBuffer", hr);
			}
			if (!target)
				return fail("display target missing", E_FAIL);

			D3D12_RESOURCE_BARRIER barriers[4]{};
			barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barriers[0].Transition.pResource = shared12_.Get();
			barriers[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
			barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
			barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barriers[1].Transition.pResource = target.Get();
			barriers[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
			barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
			list12_->ResourceBarrier(2, barriers);
			list12_->CopyResource(target.Get(), shared12_.Get());

			barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
			barriers[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
			barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
			barriers[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
			list12_->ResourceBarrier(2, barriers);
			prepare_dlssg(list12_.Get(), target.Get());
			hr = list12_->Close();
			if (FAILED(hr))
				return fail("command list close", hr);
			ID3D12CommandList *lists[] = {list12_.Get()};
			queue12_->ExecuteCommandLists(1, lists);
			++done_submitted_;
			hr = queue12_->Signal(done_fence12_.Get(), done_submitted_);
			if (FAILED(hr))
				return fail("done fence signal", hr);
			done_value_ = done_submitted_;

			dlssg_.before_present_marker();
			if (present1)
				hr = display_->Present1(sync_interval, flags, parameters);
			else
				hr = display_->Present(sync_interval, flags);
			if (SUCCEEDED(hr))
			{
				const std::uint64_t count = ++g_presents;
				if (count == 1)
					log_info("Presentation owner presented the first D3D12 frame.");
			}
			else
			{
				static std::atomic<bool> failed{false};
				if (!failed.exchange(true))
					log_error(std::string("Presentation owner D3D12 Present failed: ") +
					          hresult_text(hr));
			}
			if (SUCCEEDED(hr) && dlssg_.functions_ready())
			{
				std::string dlssg_error;
				if (!dlssg_.after_present(queue12_.Get(), dlssg_error))
				{
					if (!dlssg_state_error_logged_)
					{
						log_error("DLSS-G after-present check failed: " + dlssg_error);
						dlssg_state_error_logged_ = true;
					}
				}
				else if (!dlssg_state_logged_)
				{
					const auto status = dlssg_.status();
					log_info("DLSS-G state: status=" + std::to_string(status.last_status) +
					         ", factors_max=" + std::to_string(status.max_frames_to_generate) +
					         ", frames_presented=" +
					         std::to_string(status.last_frames_presented));
					dlssg_state_logged_ = true;
				}
			}
			if (SUCCEEDED(hr))
			{
				// Order a local completion signal behind any DLSS-G input
				// retirement wait queued by after_present. The next frame waits
				// for this signal before overwriting the shared HUDless image.
				++done_submitted_;
				if (SUCCEEDED(queue12_->Signal(done_fence12_.Get(), done_submitted_)))
					done_value_ = done_submitted_;
			}
			return hr;
		}

		HRESULT OwnerSwapchain::ResizeBuffers(
			UINT buffer_count, UINT width, UINT height, DXGI_FORMAT format, UINT flags)
		{
			std::lock_guard lock(mutex_);
			if (!carrier_ || !display_)
				return DXGI_ERROR_DEVICE_REMOVED;
			HRESULT hr = wait_done();
			if (FAILED(hr))
				return hr;
			if (dlssg_.functions_ready())
			{
				DlssgFrameInputs suspended{};
				std::string suspend_error;
				dlssg_.prepare(nullptr, suspended, suspend_error);
			}
			shared12_.Reset();
			shared11_.Reset();
			hr = carrier_->ResizeBuffers(buffer_count, width, height, format, flags);
			if (FAILED(hr))
				return hr;
			const UINT display_count =
				(g_frame_generation_enabled || dlssg_.functions_ready())
				    ? std::max<UINT>(3, buffer_count)
				    : buffer_count;
			hr = display_->ResizeBuffers(display_count, width, height, format, flags);
			if (FAILED(hr))
				return hr;
			if (color_space_set_)
			{
				display_->SetColorSpace1(color_space_);
				carrier_->SetColorSpace1(color_space_);
			}
			DXGI_SWAP_CHAIN_DESC1 actual{};
			if (SUCCEEDED(carrier_->GetDesc1(&actual)))
			{
				desc1_.Width = actual.Width;
				desc1_.Height = actual.Height;
				desc1_.Format = actual.Format;
				desc1_.BufferCount = actual.BufferCount;
				desc_.BufferDesc.Width = actual.Width;
				desc_.BufferDesc.Height = actual.Height;
				desc_.BufferDesc.Format = actual.Format;
				desc_.BufferCount = actual.BufferCount;
				// ReShade scales its ImGui mouse position by
				// imgui_io.DisplaySize / GetClientRect(input_window). The
				// input window is this hidden carrier child. Keep its client
				// size equal to the swapchain after a game resize, otherwise
				// the overlay cursor drifts away from the game cursor (and the
				// overlay hit-testing uses the wrong coordinates).
				if (carrier_window_ != nullptr && IsWindow(carrier_window_) &&
				    (GetWindowLongPtrW(carrier_window_, GWL_STYLE) & WS_CHILD) != 0)
				{
					SetWindowPos(
						carrier_window_, nullptr, 0, 0,
						static_cast<int>(actual.Width), static_cast<int>(actual.Height),
						SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
				}
			}
			hr = initialize_shared();
			if (FAILED(hr))
				return hr;
			if (g_synthetic_dlssg_inputs)
			{
				hr = initialize_synthetic_inputs();
				if (FAILED(hr))
					return hr;
			}
			return S_OK;
		}

		ComPtr<OwnerSwapchain> wrap_swapchain(
			IDXGIFactory2 *factory, IUnknown *device, HWND real_window,
			const DXGI_SWAP_CHAIN_DESC1 &desc1, const DXGI_SWAP_CHAIN_DESC *legacy_desc,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGIOutput *restrict_to,
			HRESULT &result)
		{
			if (!is_supported_format(desc1.Format))
			{
				set_error("presentation owner does not support this swapchain format yet");
				result = DXGI_ERROR_UNSUPPORTED;
				return nullptr;
			}
			ComPtr<OwnerSwapchain> wrapper = new OwnerSwapchain(
				factory, device, real_window, desc1, legacy_desc, fullscreen, restrict_to, result);
			if (FAILED(result))
				return nullptr;
			return wrapper;
		}

		HRESULT STDMETHODCALLTYPE hook_create(
			IDXGIFactory *factory, IUnknown *device, DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **out)
		{
			static std::atomic<bool> logged{false};
			if (!logged.exchange(true))
				log_info("Presentation owner saw IDXGIFactory::CreateSwapChain.");
			if (t_in_hook || factory == nullptr || desc == nullptr || out == nullptr ||
			    !is_d3d11_device(device))
				return g_original_create(factory, device, desc, out);
			t_in_hook = true;
			ComPtr<IDXGIFactory2> factory2;
			factory->QueryInterface(IID_PPV_ARGS(&factory2));
			DXGI_SWAP_CHAIN_DESC1 desc1 = to_desc1(*desc);
			DXGI_SWAP_CHAIN_FULLSCREEN_DESC fullscreen = to_fullscreen_desc(*desc);
			HRESULT hr = E_FAIL;
			ComPtr<OwnerSwapchain> wrapper;
			if (factory2)
				wrapper = wrap_swapchain(
					factory2.Get(), device, desc->OutputWindow, desc1, desc, &fullscreen, nullptr, hr);
			t_in_hook = false;
			if (wrapper)
			{
				wrapper->AddRef();
				*out = wrapper.Get();
				return S_OK;
			}
			return g_original_create(factory, device, desc, out);
		}

		HRESULT STDMETHODCALLTYPE hook_create_for_hwnd(
			IDXGIFactory2 *factory, IUnknown *device, HWND window, const DXGI_SWAP_CHAIN_DESC1 *desc,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGIOutput *restrict_to,
			IDXGISwapChain1 **out)
		{
			static std::atomic<bool> logged{false};
			if (!logged.exchange(true))
				log_info("Presentation owner saw IDXGIFactory2::CreateSwapChainForHwnd.");
			if (t_in_hook || factory == nullptr || window == nullptr || desc == nullptr ||
			    out == nullptr || !is_d3d11_device(device))
				return g_original_create_hwnd(
					factory, device, window, desc, fullscreen, restrict_to, out);
			t_in_hook = true;
			HRESULT hr = E_FAIL;
			ComPtr<OwnerSwapchain> wrapper =
				wrap_swapchain(factory, device, window, *desc, nullptr, fullscreen, restrict_to, hr);
			t_in_hook = false;
			if (wrapper)
			{
				wrapper->AddRef();
				*out = static_cast<IDXGISwapChain1 *>(wrapper.Get());
				return S_OK;
			}
			return g_original_create_hwnd(
				factory, device, window, desc, fullscreen, restrict_to, out);
		}
	}

	bool install_presentation_hooks(std::string &error)
	{
		if (g_hooks_installed)
			return true;
		if (rtss_incompatible())
		{
			error =
				"RivaTuner Statistics Server is injected; disable RTSS or exclude ffxiv_dx11.exe "
				"and restart before using the presentation owner";
			return false;
		}
		ComPtr<IDXGIFactory2> factory;
		HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
		if (FAILED(hr))
		{
			error = "CreateDXGIFactory1 failed";
			return false;
		}
		void **vtable = *reinterpret_cast<void ***>(factory.Get());
		if (MH_Initialize() != MH_OK)
		{
			error = "MinHook initialization failed";
			return false;
		}
		if (MH_CreateHook(
				vtable[10], reinterpret_cast<void *>(&hook_create),
				reinterpret_cast<void **>(&g_original_create)) != MH_OK ||
		    MH_CreateHook(
				vtable[15], reinterpret_cast<void *>(&hook_create_for_hwnd),
				reinterpret_cast<void **>(&g_original_create_hwnd)) != MH_OK)
		{
			error = "DXGI factory hook creation failed";
			return false;
		}
		if (MH_EnableHook(vtable[10]) != MH_OK || MH_EnableHook(vtable[15]) != MH_OK)
		{
			error = "DXGI factory hook enable failed";
			return false;
		}
		const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
		if (kernel != nullptr)
		{
			auto exit_process = reinterpret_cast<void *>(GetProcAddress(kernel, "ExitProcess"));
			if (exit_process != nullptr)
			{
				const MH_STATUS create = MH_CreateHook(
					exit_process, reinterpret_cast<void *>(&hook_exit_process),
					reinterpret_cast<void **>(&g_original_exit_process));
				if (create == MH_OK)
					MH_EnableHook(exit_process);
			}
		}
		const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		if (ntdll != nullptr)
		{
			auto rtl_exit = reinterpret_cast<void *>(
				GetProcAddress(ntdll, "RtlExitUserProcess"));
			if (rtl_exit != nullptr)
			{
				const MH_STATUS create = MH_CreateHook(
					rtl_exit, reinterpret_cast<void *>(&hook_rtl_exit_user_process),
					reinterpret_cast<void **>(&g_original_rtl_exit_user_process));
				if (create == MH_OK)
					MH_EnableHook(rtl_exit);
			}
		}
		HMODULE pinned = nullptr;
		GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
			reinterpret_cast<LPCWSTR>(&install_presentation_hooks), &pinned);
		g_hooks_installed = true;
		log_info("Presentation owner hooks installed (experimental SDR/HDR path).");
		return true;
	}

	void remove_presentation_hooks()
	{
		if (!g_hooks_installed)
			return;
		ComPtr<IDXGIFactory2> factory;
		if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		{
			void **vtable = *reinterpret_cast<void ***>(factory.Get());
			MH_DisableHook(vtable[10]);
			MH_DisableHook(vtable[15]);
		}
		g_hooks_installed = false;
	}

	void shutdown_presentation_owner()
	{
		if (g_active_owner != nullptr)
			g_active_owner->shutdown_for_process_exit();
	}

	bool presentation_owner_capture_reshade_present(void *texture)
	{
		return g_active_owner != nullptr &&
		       g_active_owner->capture_reshade_present(texture);
	}

	PresentationOwnerStatus presentation_owner_status()
	{
		PresentationOwnerStatus status;
		status.hooks_installed = g_hooks_installed;
		status.wrapped_swapchain_created = g_wrapped_created.load();
		status.presents = g_presents.load();
		status.error = get_error();
		if (g_active_owner != nullptr)
		{
			const auto host = g_active_owner->dlssg_status();
			status.dlssg_initialized = host.initialized;
			status.dlssg_ready = host.dlssg_functions_ready;
			status.dlssg_have_state = host.have_state;
			status.dlssg_status = host.last_status;
			status.dlssg_frames_presented = host.last_frames_presented;
			status.dlssg_max_generated_frames = host.max_frames_to_generate;
		}
		return status;
	}

	void configure_presentation_owner(
		const std::wstring &runtime_dir, bool frame_generation_enabled,
		bool synthetic_dlssg_inputs)
	{
		g_runtime_dir = runtime_dir;
		g_frame_generation_enabled = frame_generation_enabled;
		g_synthetic_dlssg_inputs = synthetic_dlssg_inputs;
	}
}
