#include "ffxiv_framegen/inprocess_fg.hpp"

#include <d3d11_4.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

#include "minhook/include/MinHook.h"

#include "ffxiv_framegen/camera_provider.hpp"
#include "ffxiv_framegen/composition_surface.hpp"
#include "ffxiv_framegen/d3d12_device.hpp"
#include "ffxiv_framegen/frame_math.hpp"
#include "ffxiv_framegen/frame_pacer.hpp"
#include "ffxiv_framegen/log.hpp"
#include "ffxiv_framegen/ngx_dlssg.hpp"
#include "ffxiv_framegen/nr_bridge.hpp"
#include "ffxiv_framegen/overlay_window.hpp"

namespace ffxiv_framegen
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		// One slot on screen, one on the GPU, one being filled. More slots would
		// only let the game queue further ahead, i.e. add input latency.
		constexpr std::size_t kSlots = 3;
		constexpr UINT kBackBuffers = 3;
		constexpr DWORD kSlotWaitMs = 100;
		constexpr DWORD kGpuTimeoutMs = 2000;
		constexpr int kMaxFailures = 3;

		double now_seconds()
		{
			static const double period = [] {
				LARGE_INTEGER frequency{};
				QueryPerformanceFrequency(&frequency);
				return 1.0 / static_cast<double>(frequency.QuadPart);
			}();
			LARGE_INTEGER counter{};
			QueryPerformanceCounter(&counter);
			return static_cast<double>(counter.QuadPart) * period;
		}

		std::string hex(HRESULT hr)
		{
			char text[16]{};
			std::snprintf(text, sizeof(text), "0x%08X", static_cast<unsigned>(hr));
			return text;
		}

		std::string fixed(double value, int decimals = 1)
		{
			char text[32]{};
			std::snprintf(text, sizeof(text), "%.*f", decimals, value);
			return text;
		}

		class Event
		{
		public:
			explicit Event(bool manual) : handle_(CreateEventW(nullptr, manual, FALSE, nullptr)) {}
			~Event()
			{
				if (handle_ != nullptr)
					CloseHandle(handle_);
			}
			Event(const Event &) = delete;
			Event &operator=(const Event &) = delete;
			HANDLE get() const { return handle_; }

		private:
			HANDLE handle_;
		};

		DXGI_FORMAT color_format(DXGI_FORMAT format)
		{
			switch (format)
			{
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
				return DXGI_FORMAT_R8G8B8A8_UNORM;
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_TYPELESS:
				return DXGI_FORMAT_B8G8R8A8_UNORM;
			case DXGI_FORMAT_R10G10B10A2_UNORM:
			case DXGI_FORMAT_R10G10B10A2_TYPELESS:
				return DXGI_FORMAT_R10G10B10A2_UNORM;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
				return DXGI_FORMAT_R16G16B16A16_FLOAT;
			default:
				return DXGI_FORMAT_UNKNOWN;
			}
		}

		DXGI_FORMAT depth_format(DXGI_FORMAT format)
		{
			switch (format)
			{
			case DXGI_FORMAT_R32_FLOAT:
			case DXGI_FORMAT_R32_TYPELESS:
				return DXGI_FORMAT_R32_FLOAT;
			case DXGI_FORMAT_R16_UNORM:
			case DXGI_FORMAT_R16_TYPELESS:
				return DXGI_FORMAT_R16_UNORM;
			default:
				return DXGI_FORMAT_UNKNOWN;
			}
		}

		DXGI_FORMAT motion_format(DXGI_FORMAT format)
		{
			switch (format)
			{
			case DXGI_FORMAT_R16G16_FLOAT:
			case DXGI_FORMAT_R16G16_TYPELESS:
				return DXGI_FORMAT_R16G16_FLOAT;
			case DXGI_FORMAT_R32G32_FLOAT:
			case DXGI_FORMAT_R32G32_TYPELESS:
				return DXGI_FORMAT_R32G32_FLOAT;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
				return DXGI_FORMAT_R16G16B16A16_FLOAT;
			default:
				return DXGI_FORMAT_UNKNOWN;
			}
		}

		struct TextureInfo
		{
			UINT width = 0;
			UINT height = 0;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			bool operator==(const TextureInfo &) const = default;
		};

		struct Layout
		{
			TextureInfo color;
			TextureInfo depth;
			TextureInfo motion;
			bool generate = false;
			bool dynamic_resolution = false;
		};

		// Everything DLSS-G needs besides the finished frame.
		struct GuideInputs
		{
			ComPtr<ID3D11Texture2D> depth;
			ComPtr<ID3D11Texture2D> motion;
			TextureInfo depth_info;
			TextureInfo motion_info;
			CameraSample camera;
			NgxDlssg::Size render;
			float jitter[2]{};
			float motion_scale[2]{1.0f, 1.0f};
			bool reset = false;
		};

		struct Counters
		{
			std::atomic<std::uint64_t> generated{0};
			std::atomic<std::uint64_t> real{0};
			std::atomic<std::uint64_t> dropped{0};
			std::atomic<std::uint64_t> late{0}; // generated frames shown > 2 ms late
			std::atomic<double> interval{0.0};
		};

		enum class NgxMode
		{
			shared,       // join the session dlss5-bridge opened
			own,          // private device, our own session
			unavailable,
		};

		D3D12_RESOURCE_BARRIER transition(
			ID3D12Resource *resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
		{
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = resource;
			barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barrier.Transition.StateBefore = before;
			barrier.Transition.StateAfter = after;
			return barrier;
		}

		// Waits on this thread while still answering messages other threads send
		// to its windows, so DXGI on the presenter thread can never deadlock us.
		bool wait_answering_messages(HANDLE handle, DWORD timeout_ms)
		{
			const ULONGLONG deadline = GetTickCount64() + timeout_ms;
			for (;;)
			{
				const ULONGLONG now = GetTickCount64();
				const DWORD left = now >= deadline ? 0 : static_cast<DWORD>(deadline - now);
				const DWORD result =
					MsgWaitForMultipleObjectsEx(1, &handle, left, QS_SENDMESSAGE, 0);
				if (result == WAIT_OBJECT_0)
					return true;
				if (result != WAIT_OBJECT_0 + 1)
					return false;
				MSG message{};
				PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
				if (left == 0)
					return false;
			}
		}

		class Session
		{
		public:
			Session() = default;
			Session(const Session &) = delete;
			Session &operator=(const Session &) = delete;

			bool start(ID3D11Device *device, HWND game, DisplayMode display, const Layout &layout,
			           const std::wstring &runtime_dir, const std::wstring &game_dir,
			           const std::wstring &data_dir, NgxMode &mode, std::string &error);

			// Copies the finished frame (and guides, if any) and queues it for
			// display. Returns false only when the session must be closed.
			bool submit(ID3D11Texture2D *backbuffer, const GuideInputs *guides, bool hdr,
			            bool tearing, std::uint64_t frame_id, std::string &error);

			// Stops the presenter and releases everything. Returns false if the
			// GPU or the presenter did not finish; the object must then be leaked.
			bool stop();

			const Layout &layout() const { return layout_; }
			DisplaySurface &window() { return *window_; }
			bool presenter_failed() const { return failed_.load(); }
			std::uint64_t presents() const { return presents_.load(); }
			bool evaluate_failed() const
			{
				return evaluate_failures_ >= 3 || NgxDlssg::faulted();
			}
			// A stalled presenter must not leave its last image over the game.
			bool stalled() const { return consecutive_drops_ >= 3; }
			void set_color_space(DXGI_COLOR_SPACE_TYPE value) { color_space_.store(value); }

		private:
			struct Slot
			{
				ComPtr<ID3D11Texture2D> color11, depth11, motion11;
				ComPtr<ID3D12Resource> color, depth, motion, output;
				ComPtr<ID3D12CommandAllocator> allocator;
				ComPtr<ID3D12GraphicsCommandList> list;
				bool busy = false;          // guarded by mutex_
				UINT64 last_read = 0;       // present_fence_ value; guarded by mutex_
			};

			struct Job
			{
				std::size_t slot = 0;
				UINT64 ready_value = 0;
				bool show_generated = false;
				bool tearing = false;
			};

			struct BackBuffer
			{
				ComPtr<ID3D12Resource> resource;
				ComPtr<ID3D12CommandAllocator> allocator;
				UINT64 fence_value = 0;
			};

			bool open_generator(IDXGIAdapter *adapter, const std::wstring &runtime_dir,
			                    const std::wstring &game_dir, const std::wstring &data_dir, NgxMode &mode, std::string &error);
			bool create_queue(D3D12_COMMAND_QUEUE_PRIORITY priority, ComPtr<ID3D12CommandQueue> &out,
			                  const wchar_t *name, std::string &error);
			bool create_shared(ID3D11Device *device, const TextureInfo &info,
			                   ComPtr<ID3D11Texture2D> &texture11, ComPtr<ID3D12Resource> &texture12,
			                   std::string &error);
			bool create_slots(ID3D11Device *device, std::string &error);
			bool create_swapchain(IDXGIAdapter *adapter, std::string &error);
			bool wait_fence(ID3D12Fence *fence, UINT64 value, HANDLE event, DWORD timeout_ms);
			Slot *acquire(std::size_t &index);
			void run_presenter();
			bool show(ID3D12Resource *source, bool tearing);
			void sleep_until(double target);

			Layout layout_;
			std::unique_ptr<DisplaySurface> window_;
			NgxDlssg generator_;
			CameraHistory camera_;
			bool discontinuity_ = true;
			int evaluate_failures_ = 0;
			int consecutive_drops_ = 0;

			ComPtr<ID3D11DeviceContext4> context_;
			ComPtr<ID3D11Fence> copy_fence11_;
			ComPtr<ID3D12Device> device_;
			ComPtr<ID3D12Fence> copy_fence_, ready_fence_, present_fence_;
			// Separate queues: the evaluate queue stalls on the game's GPU work,
			// which must not hold back an already finished frame.
			ComPtr<ID3D12CommandQueue> evaluate_queue_, present_queue_;
			UINT64 copy_value_ = 0, ready_value_ = 0, present_value_ = 0;
			std::array<Slot, kSlots> slots_;
			std::size_t next_slot_ = 0;
			Event render_event_{false};

			ComPtr<IDXGISwapChain3> swapchain_;
			std::array<BackBuffer, kBackBuffers> backbuffers_;
			ComPtr<ID3D12GraphicsCommandList> present_list_;
			bool tearing_supported_ = false;
			Event presenter_event_{false};
			HANDLE timer_ = nullptr;

			std::mutex mutex_;
			std::condition_variable work_, freed_;
			std::deque<Job> jobs_;
			bool stopping_ = false;     // guarded by mutex_
			Event stop_event_{true};
			Event presenter_done_{true};
			bool presenter_started_ = false;
			std::atomic<bool> failed_{false};
			std::atomic<std::uint64_t> presents_{0};
			std::atomic<DXGI_COLOR_SPACE_TYPE> color_space_{DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
		};

		// ------------------------------------------------------------------
		// Module state. The render thread owns g_session; the mutex only covers
		// status readers and events arriving from other threads. Raw pointer on
		// purpose: no destructor may run during process exit.
		std::recursive_mutex g_mutex;
		Config g_config;
		std::wstring g_runtime_dir, g_game_dir, g_data_dir;
		bool g_enabled = false;
		std::atomic<bool> g_blocked{false};
		std::atomic<IDXGISwapChain *> g_native{nullptr};
		std::atomic<IDXGISwapChain *> g_other_swapchain{nullptr}; // last chain found not to be the game
		std::atomic<HWND> g_window{nullptr};
		std::atomic<DXGI_COLOR_SPACE_TYPE> g_color_space{DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709};
		Session *g_session = nullptr;
		bool g_inside_present = false;
		bool g_close_requested = false;
		NgxMode g_ngx_mode = NgxMode::shared;
		int g_failures = 0;
		ULONGLONG g_next_try = 0;
		std::string g_state = "off";
		std::string g_error;
		Counters g_counters;
		std::uint64_t g_frame_id = 0;
		std::uint64_t g_last_bridge_frame = 0;
		std::uint64_t g_last_bridge_generation = 0;
		ComPtr<ID3D11Texture2D> g_synthetic_depth, g_synthetic_motion;

		double g_stats_started = 0.0;
		std::uint64_t g_stats_frames = 0;
		std::uint64_t g_stats_generated = 0, g_stats_real = 0;
		double g_slot_wait = 0.0, g_native_present_time = 0.0;
		double g_base_fps = 0.0, g_display_fps = 0.0;
		double g_next_stats_log = 0.0;

		using PresentFn = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
		using Present1Fn = HRESULT(STDMETHODCALLTYPE *)(
			IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
		PresentFn g_original_present = nullptr;
		Present1Fn g_original_present1 = nullptr;
		void *g_present_target = nullptr;
		void *g_present1_target = nullptr;

		// Overlay state changes are rare and explain most problems: log each once.
		void set_state(const std::string &state)
		{
			if (g_state == state)
				return;
			g_state = state;
			log_info("In-process FG: " + state);
		}

		// ------------------------------------------------------------------
		bool Session::create_queue(
			D3D12_COMMAND_QUEUE_PRIORITY priority, ComPtr<ID3D12CommandQueue> &out,
			const wchar_t *name, std::string &error)
		{
			D3D12_COMMAND_QUEUE_DESC desc{};
			desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			desc.Priority = priority;
			const HRESULT hr = device_->CreateCommandQueue(&desc, IID_PPV_ARGS(&out));
			if (FAILED(hr))
			{
				error = "CreateCommandQueue failed " + hex(hr);
				return false;
			}
			out->SetName(name);
			return true;
		}

		bool Session::wait_fence(ID3D12Fence *fence, UINT64 value, HANDLE event, DWORD timeout_ms)
		{
			if (fence->GetCompletedValue() >= value)
				return true;
			if (FAILED(fence->SetEventOnCompletion(value, event)))
				return false;
			const ULONGLONG deadline = GetTickCount64() + timeout_ms;
			// A stale signal from an earlier timed-out wait may wake us early.
			while (fence->GetCompletedValue() < value)
			{
				const ULONGLONG now = GetTickCount64();
				if (now >= deadline)
					return false;
				WaitForSingleObject(event, static_cast<DWORD>(deadline - now));
			}
			return true;
		}

		bool Session::open_generator(
			IDXGIAdapter *adapter, const std::wstring &runtime_dir,
			const std::wstring &game_dir, const std::wstring &data_dir, NgxMode &mode,
			std::string &error)
		{
			const bool own = mode == NgxMode::own;
			const char *label = own ? "own NGX session" : "bridge's NGX session";
			log_info(std::string("In-process FG: creating DLSS-G on ") + label + ".");
			// One attempt per process: NR shares this NGX core, so a refusal is
			// reported rather than answered with more sessions.
			const NgxMode requested = mode;
			mode = NgxMode::unavailable;

			std::string reason;
			const HRESULT hr = own ? create_private_d3d12_device(adapter, device_, reason)
			                       : get_shared_d3d12_device(adapter, device_, reason);
			ComPtr<ID3D12CommandAllocator> allocator;
			ComPtr<ID3D12GraphicsCommandList> list;
			ComPtr<ID3D12Fence> fence;
			bool ok = SUCCEEDED(hr) &&
			          create_queue(D3D12_COMMAND_QUEUE_PRIORITY_HIGH, evaluate_queue_,
			                       L"FFXIVFrameGen evaluate", reason);
			if (ok && (FAILED(device_->CreateCommandAllocator(
						   D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
			           FAILED(device_->CreateCommandList(
						   0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
						   IID_PPV_ARGS(&list))) ||
			           FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))))
			{
				reason = "D3D12 command list creation failed";
				ok = false;
			}
			ok = ok && generator_.open(device_.Get(), own, runtime_dir, game_dir, data_dir, reason);
			if (ok)
			{
				NgxDlssg::CreateInfo info;
				info.output = {layout_.color.width, layout_.color.height};
				info.render = {layout_.depth.width, layout_.depth.height};
				info.format = layout_.color.format;
				info.dynamic_resolution = layout_.dynamic_resolution;
				ok = generator_.create(list.Get(), info, reason);
			}
			if (ok && FAILED(list->Close()))
			{
				reason = "the DLSS-G creation command list is invalid";
				ok = false;
			}
			if (ok)
			{
				ID3D12CommandList *lists[] = {list.Get()};
				evaluate_queue_->ExecuteCommandLists(1, lists);
				evaluate_queue_->Signal(fence.Get(), 1);
				if (!wait_fence(fence.Get(), 1, render_event_.get(), 5000))
				{
					// Still in flight: abandon everything it may touch.
					generator_.abandon();
					static_cast<void>(list.Detach());
					static_cast<void>(allocator.Detach());
					static_cast<void>(fence.Detach());
					static_cast<void>(ComPtr<ID3D12CommandQueue>(evaluate_queue_).Detach());
					reason = "the DLSS-G creation command list did not finish";
					ok = false;
				}
			}
			if (!ok)
			{
				error = std::string("DLSS-G is unavailable on the ") + label + ": " + reason;
				return false;
			}
			mode = requested;
			log_info(std::string("In-process FG: DLSS-G feature created on ") + label + ".");
			return true;
		}

		bool Session::create_shared(
			ID3D11Device *device, const TextureInfo &info, ComPtr<ID3D11Texture2D> &texture11,
			ComPtr<ID3D12Resource> &texture12, std::string &error)
		{
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = info.width;
			desc.Height = info.height;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = info.format;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
			HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture11);
			ComPtr<IDXGIResource1> resource;
			if (SUCCEEDED(hr))
				hr = texture11.As(&resource);
			HANDLE handle = nullptr;
			if (SUCCEEDED(hr))
				hr = resource->CreateSharedHandle(
					nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
			if (SUCCEEDED(hr))
				hr = device_->OpenSharedHandle(handle, IID_PPV_ARGS(&texture12));
			if (handle != nullptr)
				CloseHandle(handle);
			if (FAILED(hr))
				error = "sharing a D3D11 texture with D3D12 failed " + hex(hr) + " (format " +
				        std::to_string(static_cast<int>(info.format)) + ")";
			return SUCCEEDED(hr);
		}

		bool Session::create_slots(ID3D11Device *device, std::string &error)
		{
			for (Slot &slot : slots_)
			{
				if (!create_shared(device, layout_.color, slot.color11, slot.color, error))
					return false;
				HRESULT hr = device_->CreateCommandAllocator(
					D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&slot.allocator));
				if (SUCCEEDED(hr))
					hr = device_->CreateCommandList(
						0, D3D12_COMMAND_LIST_TYPE_DIRECT, slot.allocator.Get(), nullptr,
						IID_PPV_ARGS(&slot.list));
				if (SUCCEEDED(hr))
					hr = slot.list->Close();
				if (FAILED(hr))
				{
					error = "slot command list creation failed " + hex(hr);
					return false;
				}
				if (!layout_.generate)
					continue;
				if (!create_shared(device, layout_.depth, slot.depth11, slot.depth, error) ||
				    !create_shared(device, layout_.motion, slot.motion11, slot.motion, error))
					return false;
				D3D12_HEAP_PROPERTIES heap{};
				heap.Type = D3D12_HEAP_TYPE_DEFAULT;
				D3D12_RESOURCE_DESC desc{};
				desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
				desc.Width = layout_.color.width;
				desc.Height = layout_.color.height;
				desc.DepthOrArraySize = 1;
				desc.MipLevels = 1;
				desc.Format = layout_.color.format;
				desc.SampleDesc.Count = 1;
				desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
				hr = device_->CreateCommittedResource(
					&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
					IID_PPV_ARGS(&slot.output));
				if (FAILED(hr))
				{
					error = "interpolated frame texture creation failed " + hex(hr);
					return false;
				}
			}
			return true;
		}

		bool Session::create_swapchain(IDXGIAdapter *adapter, std::string &error)
		{
			ComPtr<IDXGIFactory2> factory;
			HRESULT hr = adapter->GetParent(IID_PPV_ARGS(&factory));
			if (FAILED(hr))
			{
				error = "IDXGIFactory2 is unavailable " + hex(hr);
				return false;
			}
			ComPtr<IDXGIFactory5> factory5;
			BOOL tearing = FALSE;
			tearing_supported_ =
				SUCCEEDED(factory.As(&factory5)) &&
				SUCCEEDED(factory5->CheckFeatureSupport(
					DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing))) &&
				tearing != FALSE;

			DXGI_SWAP_CHAIN_DESC1 desc{};
			desc.Width = layout_.color.width;
			desc.Height = layout_.color.height;
			desc.Format = layout_.color.format;
			desc.SampleDesc.Count = 1;
			desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			desc.BufferCount = kBackBuffers;
			desc.Scaling = DXGI_SCALING_STRETCH;
			desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
			desc.Flags = tearing_supported_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0u;
			ComPtr<IDXGISwapChain1> swapchain;
			hr = window_->create_swapchain(factory.Get(), present_queue_.Get(), desc, swapchain);
			if (FAILED(hr) && tearing_supported_)
			{
				log_warn("In-process FG: the display swapchain refused tearing support " + hex(hr) +
				         "; continuing without it (no VRR).");
				tearing_supported_ = false;
				desc.Flags = 0;
				swapchain.Reset();
				hr = window_->create_swapchain(factory.Get(), present_queue_.Get(), desc, swapchain);
			}
			if (SUCCEEDED(hr))
				hr = swapchain.As(&swapchain_);
			if (FAILED(hr))
			{
				error = "display swapchain creation failed " + hex(hr);
				return false;
			}

			for (UINT i = 0; i < kBackBuffers && SUCCEEDED(hr); ++i)
			{
				hr = swapchain_->GetBuffer(i, IID_PPV_ARGS(&backbuffers_[i].resource));
				if (SUCCEEDED(hr))
					hr = device_->CreateCommandAllocator(
						D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&backbuffers_[i].allocator));
			}
			if (SUCCEEDED(hr))
				hr = device_->CreateCommandList(
					0, D3D12_COMMAND_LIST_TYPE_DIRECT, backbuffers_[0].allocator.Get(), nullptr,
					IID_PPV_ARGS(&present_list_));
			if (SUCCEEDED(hr))
				hr = present_list_->Close();
			if (FAILED(hr))
				error = "display swapchain resources failed " + hex(hr);
			return SUCCEEDED(hr);
		}

		bool Session::start(
			ID3D11Device *device, HWND game, DisplayMode display, const Layout &layout,
			const std::wstring &runtime_dir, const std::wstring &game_dir,
			const std::wstring &data_dir, NgxMode &mode, std::string &error)
		{
			layout_ = layout;
			if (display == DisplayMode::popup)
				window_ = std::make_unique<OverlayWindow>();
			else
				window_ = std::make_unique<CompositionSurface>();
			if (!window_->create(game, error))
				return false;

			ComPtr<IDXGIDevice> dxgi_device;
			ComPtr<IDXGIAdapter> adapter;
			ComPtr<ID3D11Device5> device5;
			ComPtr<ID3D11DeviceContext> context;
			HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&dxgi_device));
			if (SUCCEEDED(hr))
				hr = dxgi_device->GetAdapter(&adapter);
			if (SUCCEEDED(hr))
				hr = device->QueryInterface(IID_PPV_ARGS(&device5));
			if (SUCCEEDED(hr))
			{
				device->GetImmediateContext(&context);
				hr = context.As(&context_);
			}
			if (FAILED(hr))
			{
				error = "the game's D3D11 device lacks fence support " + hex(hr);
				return false;
			}

			if (layout_.generate)
			{
				if (!open_generator(adapter.Get(), runtime_dir, game_dir, data_dir, mode, error))
					return false;
			}
			else if (FAILED(create_private_d3d12_device(adapter.Get(), device_, error)) ||
			         !create_queue(D3D12_COMMAND_QUEUE_PRIORITY_HIGH, evaluate_queue_,
			                       L"FFXIVFrameGen evaluate", error))
				return false;

			if (!create_queue(D3D12_COMMAND_QUEUE_PRIORITY_HIGH, present_queue_,
			                  L"FFXIVFrameGen present", error))
				return false;

			HANDLE handle = nullptr;
			hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&copy_fence_));
			if (SUCCEEDED(hr))
				hr = device_->CreateSharedHandle(copy_fence_.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
			if (SUCCEEDED(hr))
				hr = device5->OpenSharedFence(handle, IID_PPV_ARGS(&copy_fence11_));
			if (handle != nullptr)
				CloseHandle(handle);
			if (SUCCEEDED(hr))
				hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ready_fence_));
			if (SUCCEEDED(hr))
				hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&present_fence_));
			if (FAILED(hr))
			{
				error = "D3D11/D3D12 fence creation failed " + hex(hr);
				return false;
			}
			if (!create_slots(device, error) || !create_swapchain(adapter.Get(), error))
				return false;

			timer_ = CreateWaitableTimerExW(
				nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
			if (timer_ == nullptr)
				timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);

			// Completion is reported by an event rather than by joining: a join
			// could wait on the loader lock during unload.
			std::thread([this] {
				run_presenter();
				SetEvent(presenter_done_.get());
			}).detach();
			presenter_started_ = true;
			return true;
		}

		Session::Slot *Session::acquire(std::size_t &index)
		{
			index = next_slot_;
			Slot &slot = slots_[index];
			UINT64 last_read = 0;
			{
				std::unique_lock lock(mutex_);
				if (!freed_.wait_for(lock, std::chrono::milliseconds(kSlotWaitMs),
				                     [&] { return !slot.busy || stopping_; }) ||
				    stopping_)
					return nullptr;
				last_read = slot.last_read;
			}
			if (!wait_fence(present_fence_.Get(), last_read, render_event_.get(), kSlotWaitMs))
				return nullptr;
			next_slot_ = (next_slot_ + 1) % kSlots;
			return &slot;
		}

		bool Session::submit(
			ID3D11Texture2D *backbuffer, const GuideInputs *guides, bool hdr, bool tearing,
			std::uint64_t frame_id, std::string &error)
		{
			std::size_t index = 0;
			const double wait_started = now_seconds();
			Slot *slot = acquire(index);
			g_slot_wait += now_seconds() - wait_started;
			if (slot == nullptr)
			{
				g_counters.dropped.fetch_add(1);
				discontinuity_ = true;
				if (++consecutive_drops_ < 20)
					return true;
				error = "the presenter thread is stuck";
				return false;
			}
			consecutive_drops_ = 0;

			CameraConstants camera;
			const bool reset = guides != nullptr && (guides->reset || discontinuity_ || !camera_.valid());
			const bool evaluate =
				guides != nullptr && layout_.generate &&
				camera_.advance(guides->camera.view.data(), guides->camera.projection.data(), reset,
				                camera);

			context_->CopySubresourceRegion(slot->color11.Get(), 0, 0, 0, 0, backbuffer, 0, nullptr);
			if (evaluate)
			{
				context_->CopySubresourceRegion(
					slot->depth11.Get(), 0, 0, 0, 0, guides->depth.Get(), 0, nullptr);
				context_->CopySubresourceRegion(
					slot->motion11.Get(), 0, 0, 0, 0, guides->motion.Get(), 0, nullptr);
			}
			HRESULT hr = context_->Signal(copy_fence11_.Get(), ++copy_value_);
			// The D3D12 queue waits for this signal, so it must reach the GPU now.
			context_->Flush();
			if (SUCCEEDED(hr))
				hr = evaluate_queue_->Wait(copy_fence_.Get(), copy_value_);
			if (FAILED(hr))
			{
				error = "D3D11/D3D12 synchronisation failed " + hex(hr);
				return false;
			}

			bool evaluated = false;
			if (evaluate)
			{
				hr = slot->allocator->Reset();
				if (SUCCEEDED(hr))
					hr = slot->list->Reset(slot->allocator.Get(), nullptr);
				if (FAILED(hr))
				{
					error = "evaluate command list reset failed " + hex(hr);
					return false;
				}
				constexpr auto kCommon = D3D12_RESOURCE_STATE_COMMON;
				constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
				constexpr auto kWrite = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
				const D3D12_RESOURCE_BARRIER before[] = {
					transition(slot->color.Get(), kCommon, kRead),
					transition(slot->depth.Get(), kCommon, kRead),
					transition(slot->motion.Get(), kCommon, kRead),
					transition(slot->output.Get(), kCommon, kWrite),
				};
				const D3D12_RESOURCE_BARRIER after[] = {
					transition(slot->color.Get(), kRead, kCommon),
					transition(slot->depth.Get(), kRead, kCommon),
					transition(slot->motion.Get(), kRead, kCommon),
					transition(slot->output.Get(), kWrite, kCommon),
				};
				slot->list->ResourceBarrier(4, before);

				NgxDlssg::EvaluateInfo info;
				info.color = slot->color.Get();
				info.depth = slot->depth.Get();
				info.motion = slot->motion.Get();
				info.output = slot->output.Get();
				info.render = guides->render;
				info.jitter[0] = guides->jitter[0];
				info.jitter[1] = guides->jitter[1];
				info.motion_scale[0] = guides->motion_scale[0];
				info.motion_scale[1] = guides->motion_scale[1];
				info.near_plane = guides->camera.near_plane;
				info.far_plane = guides->camera.infinite ? std::numeric_limits<float>::infinity()
				                                         : guides->camera.far_plane;
				info.fov = guides->camera.fov;
				info.aspect = guides->camera.aspect;
				info.depth_inverted = guides->camera.inverted;
				info.hdr = hdr;
				info.reset = reset;
				info.frame_id = frame_id;
				std::string reason;
				evaluated = generator_.evaluate(slot->list.Get(), info, camera, reason);
				slot->list->ResourceBarrier(4, after);
				hr = slot->list->Close();
				if (evaluated && FAILED(hr))
				{
					evaluated = false;
					reason = "the evaluate command list is invalid " + hex(hr);
				}
				if (evaluated)
				{
					ID3D12CommandList *lists[] = {slot->list.Get()};
					evaluate_queue_->ExecuteCommandLists(1, lists);
					evaluate_failures_ = 0;
				}
				else
				{
					log_error("In-process FG: " + reason);
					++evaluate_failures_;
				}
			}
			hr = evaluate_queue_->Signal(ready_fence_.Get(), ++ready_value_);
			if (FAILED(hr))
			{
				error = "D3D12 device lost " + hex(device_->GetDeviceRemovedReason());
				return false;
			}

			Job job;
			job.slot = index;
			job.ready_value = ready_value_;
			// After a reset the output is only a copy of the current frame.
			job.show_generated = evaluated && !reset;
			job.tearing = tearing;
			discontinuity_ = !evaluated;
			{
				std::lock_guard lock(mutex_);
				slot->busy = true;
				jobs_.push_back(job);
			}
			work_.notify_one();
			return true;
		}

		void Session::sleep_until(double target)
		{
			// The timer gets close; the last fraction of a millisecond is spun.
			constexpr double kSpin = 0.0004;
			const double wait = target - now_seconds() - kSpin;
			if (wait > 0.0 && timer_ != nullptr)
			{
				LARGE_INTEGER due{};
				due.QuadPart = -static_cast<LONGLONG>(wait * 1e7);
				if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE))
					WaitForSingleObject(timer_, 1000);
			}
			while (now_seconds() < target)
				YieldProcessor();
		}

		bool Session::show(ID3D12Resource *source, bool tearing)
		{
			BackBuffer &target = backbuffers_[swapchain_->GetCurrentBackBufferIndex()];
			if (!wait_fence(present_fence_.Get(), target.fence_value, presenter_event_.get(),
			                kGpuTimeoutMs))
				return false;
			if (FAILED(target.allocator->Reset()) ||
			    FAILED(present_list_->Reset(target.allocator.Get(), nullptr)))
				return false;
			const D3D12_RESOURCE_BARRIER before[] = {
				transition(source, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
				transition(target.resource.Get(), D3D12_RESOURCE_STATE_PRESENT,
				           D3D12_RESOURCE_STATE_COPY_DEST),
			};
			const D3D12_RESOURCE_BARRIER after[] = {
				transition(source, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
				transition(target.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
				           D3D12_RESOURCE_STATE_PRESENT),
			};
			present_list_->ResourceBarrier(2, before);
			present_list_->CopyResource(target.resource.Get(), source);
			present_list_->ResourceBarrier(2, after);
			if (FAILED(present_list_->Close()))
				return false;
			ID3D12CommandList *lists[] = {present_list_.Get()};
			present_queue_->ExecuteCommandLists(1, lists);
			if (FAILED(present_queue_->Signal(present_fence_.Get(), ++present_value_)))
				return false;
			target.fence_value = present_value_;
			// Never waits for vblank: pacing is ours, and without the tearing
			// flag the compositor still shows only whole frames.
			const HRESULT hr = swapchain_->Present(
				0, tearing && tearing_supported_ ? DXGI_PRESENT_ALLOW_TEARING : 0u);
			if (FAILED(hr))
			{
				log_error("In-process FG: display Present failed " + hex(hr) + ", device " +
				          hex(device_->GetDeviceRemovedReason()));
				return false;
			}
			presents_.fetch_add(1);
			return true;
		}

		void Session::run_presenter()
		{
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
			SetThreadDescription(GetCurrentThread(), L"FFXIVFrameGen presenter");
			FramePacer pacer;
			DXGI_COLOR_SPACE_TYPE applied = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
			for (;;)
			{
				Job job;
				{
					std::unique_lock lock(mutex_);
					work_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
					if (stopping_)
						return;
					job = jobs_.front();
					jobs_.pop_front();
				}
				Slot &slot = slots_[job.slot];
				bool ok = true;
				if (ready_fence_->GetCompletedValue() < job.ready_value)
				{
					ok = SUCCEEDED(ready_fence_->SetEventOnCompletion(
						job.ready_value, presenter_event_.get()));
					const ULONGLONG deadline = GetTickCount64() + kGpuTimeoutMs;
					while (ok && ready_fence_->GetCompletedValue() < job.ready_value)
					{
						const HANDLE handles[] = {stop_event_.get(), presenter_event_.get()};
						const ULONGLONG now = GetTickCount64();
						if (now >= deadline)
							ok = false;
						else if (WaitForMultipleObjects(2, handles, FALSE,
						                                static_cast<DWORD>(deadline - now)) ==
						         WAIT_OBJECT_0)
							return;
					}
					if (!ok)
						log_error("In-process FG: the GPU did not finish a frame in time.");
				}

				const DXGI_COLOR_SPACE_TYPE wanted = color_space_.load();
				if (ok && wanted != applied)
				{
					applied = wanted;
					const HRESULT hr = swapchain_->SetColorSpace1(wanted);
					log_info("In-process FG: display colour space " +
					         std::to_string(static_cast<int>(wanted)) + " -> " + hex(hr));
					// Wrong colours are worse than no generated frames.
					ok = SUCCEEDED(hr);
				}

				const PacePlan plan = pacer.plan(now_seconds(), job.show_generated);
				g_counters.interval.store(pacer.interval());
				if (ok && job.show_generated)
				{
					sleep_until(plan.generated_at);
					ok = show(slot.output.Get(), job.tearing);
					if (now_seconds() > plan.generated_at + 0.002)
						g_counters.late.fetch_add(1);
					if (ok)
						g_counters.generated.fetch_add(1);
				}
				if (ok)
				{
					sleep_until(plan.real_at);
					ok = show(slot.color.Get(), job.tearing);
					if (ok)
						g_counters.real.fetch_add(1);
				}
				{
					std::lock_guard lock(mutex_);
					slot.busy = false;
					slot.last_read = present_value_;
				}
				freed_.notify_one();
				if (!ok)
				{
					failed_.store(true);
					return;
				}
			}
		}

		bool Session::stop()
		{
			if (window_)
				window_->hide();
			{
				std::lock_guard lock(mutex_);
				stopping_ = true;
			}
			SetEvent(stop_event_.get());
			work_.notify_all();
			freed_.notify_all();
			bool clean = !presenter_started_ ||
			             wait_answering_messages(presenter_done_.get(), kGpuTimeoutMs * 2);
			if (clean && ready_fence_)
				clean = wait_fence(ready_fence_.Get(), ready_value_, render_event_.get(), kGpuTimeoutMs);
			// The last Present was queued after the last fence value.
			if (clean && present_queue_ && present_fence_)
				clean = SUCCEEDED(present_queue_->Signal(present_fence_.Get(), ++present_value_));
			if (clean && present_fence_)
				clean = wait_fence(present_fence_.Get(), present_value_, render_event_.get(), kGpuTimeoutMs);
			if (!clean)
			{
				if (window_)
					window_->destroy();
				return false;
			}
			generator_.close();
			// The swapchain has to go before the surface it presents to.
			present_list_.Reset();
			backbuffers_ = {};
			swapchain_.Reset();
			if (window_)
				window_->destroy();
			if (timer_ != nullptr)
				CloseHandle(timer_);
			timer_ = nullptr;
			return true;
		}

		// ------------------------------------------------------------------
		void close_session(const char *reason)
		{
			Session *session = g_session;
			if (session == nullptr)
				return;
			g_session = nullptr; // sent messages may re-enter while we wait
			if (session->stop())
				delete session;
			else
				log_error("In-process FG: presenter shutdown timed out; its resources are leaked.");
			set_state(std::string("stopped (") + reason + ")");
		}

		bool make_synthetic_guides(ID3D11Device *device, const TextureInfo &color, GuideInputs &out)
		{
			D3D11_TEXTURE2D_DESC desc{};
			if (g_synthetic_depth)
				g_synthetic_depth->GetDesc(&desc);
			if (desc.Width != color.width || desc.Height != color.height)
			{
				desc = {};
				desc.Width = color.width;
				desc.Height = color.height;
				desc.MipLevels = 1;
				desc.ArraySize = 1;
				desc.SampleDesc.Count = 1;
				desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
				desc.Format = DXGI_FORMAT_R32_FLOAT;
				g_synthetic_depth.Reset();
				g_synthetic_motion.Reset();
				if (FAILED(device->CreateTexture2D(&desc, nullptr, &g_synthetic_depth)))
					return false;
				desc.Format = DXGI_FORMAT_R16G16_FLOAT;
				ComPtr<ID3D11RenderTargetView> depth_view, motion_view;
				ComPtr<ID3D11DeviceContext> context;
				device->GetImmediateContext(&context);
				if (FAILED(device->CreateTexture2D(&desc, nullptr, &g_synthetic_motion)) ||
				    FAILED(device->CreateRenderTargetView(g_synthetic_depth.Get(), nullptr, &depth_view)) ||
				    FAILED(device->CreateRenderTargetView(g_synthetic_motion.Get(), nullptr, &motion_view)))
				{
					g_synthetic_depth.Reset();
					return false;
				}
				const float depth[4] = {0.01f, 0.0f, 0.0f, 0.0f};
				const float motion[4] = {};
				context->ClearRenderTargetView(depth_view.Get(), depth);
				context->ClearRenderTargetView(motion_view.Get(), motion);
			}
			out.depth = g_synthetic_depth;
			out.motion = g_synthetic_motion;
			out.render = {color.width, color.height};
			CameraSample &camera = out.camera;
			camera.valid = true;
			camera.fov = 0.8f;
			camera.aspect = static_cast<float>(color.width) / static_cast<float>(color.height);
			camera.view = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
			const float scale = 1.0f / std::tan(camera.fov * 0.5f);
			camera.projection = {scale / camera.aspect, 0, 0, 0, 0, scale, 0, 0,
			                     0, 0, 0, -1, 0, 0, camera.near_plane, 0};
			return true;
		}

		// Collects depth, motion and camera for the frame being presented. False
		// means this frame cannot be interpolated; `waiting` then says why.
		bool gather_guides(ID3D11Device *device, const TextureInfo &color, GuideInputs &out,
		                   std::string &waiting)
		{
			if (g_config.synthetic_dlssg_inputs)
			{
				if (!make_synthetic_guides(device, color, out))
				{
					waiting = "synthetic inputs could not be created";
					return false;
				}
			}
			else
			{
				NrBridgeFrame frame;
				std::string error;
				if (!query_nr_bridge_frame(frame, error))
				{
					waiting = "waiting for bridge: " + error;
					return false;
				}
				if (frame.frame_id == g_last_bridge_frame &&
				    frame.resource_generation == g_last_bridge_generation)
				{
					waiting = "waiting for bridge: no new DLSS frame (menu or loading screen)";
					return false;
				}
				g_last_bridge_frame = frame.frame_id;
				g_last_bridge_generation = frame.resource_generation;
				if (frame.depth_is_placeholder != 0)
				{
					waiting = "waiting for bridge: depth is a placeholder";
					return false;
				}
				if (!read_ffxiv_camera(out.camera, error) || !out.camera.valid)
				{
					waiting = "waiting for camera: " + error;
					return false;
				}
				out.depth = frame.depth;
				out.motion = frame.motion;
				out.render = {frame.render_width, frame.render_height};
				out.jitter[0] = frame.jitter_x;
				out.jitter[1] = frame.jitter_y;
				out.motion_scale[0] = frame.motion_scale_x != 0.0f ? frame.motion_scale_x : 1.0f;
				out.motion_scale[1] = frame.motion_scale_y != 0.0f ? frame.motion_scale_y : 1.0f;
				out.reset = frame.reset != 0;
			}

			D3D11_TEXTURE2D_DESC depth{}, motion{};
			out.depth->GetDesc(&depth);
			out.motion->GetDesc(&motion);
			out.depth_info = {depth.Width, depth.Height, depth_format(depth.Format)};
			out.motion_info = {motion.Width, motion.Height, motion_format(motion.Format)};
			if (out.depth_info.format == DXGI_FORMAT_UNKNOWN ||
			    out.motion_info.format == DXGI_FORMAT_UNKNOWN || depth.Width != motion.Width ||
			    depth.Height != motion.Height)
			{
				waiting = "unsupported guides: depth " + std::to_string(depth.Width) + "x" +
				          std::to_string(depth.Height) + " format " +
				          std::to_string(static_cast<int>(depth.Format)) + ", motion " +
				          std::to_string(motion.Width) + "x" + std::to_string(motion.Height) +
				          " format " + std::to_string(static_cast<int>(motion.Format));
				return false;
			}
			if (out.render.width == 0 || out.render.width > depth.Width || out.render.height == 0 ||
			    out.render.height > depth.Height)
				out.render = {depth.Width, depth.Height};
			return true;
		}

		void update_stats(bool visible)
		{
			const double now = now_seconds();
			++g_stats_frames;
			if (g_stats_started == 0.0)
			{
				g_stats_started = now;
				g_next_stats_log = now + 10.0;
				return;
			}
			const double elapsed = now - g_stats_started;
			if (elapsed < 1.0)
				return;
			const std::uint64_t generated = g_counters.generated.load();
			const std::uint64_t real = g_counters.real.load();
			g_base_fps = static_cast<double>(g_stats_frames) / elapsed;
			g_display_fps =
				static_cast<double>((generated - g_stats_generated) + (real - g_stats_real)) / elapsed;
			if (now >= g_next_stats_log)
			{
				g_next_stats_log = now + 10.0;
				const double per_frame = 1000.0 / static_cast<double>(g_stats_frames);
				log_info("In-process FG stats: game " + fixed(g_base_fps) + " fps, display " +
				         fixed(g_display_fps) + " fps, visible=" + (visible ? "1" : "0") +
				         ", interval " + fixed(g_counters.interval.load() * 1000.0, 2) +
				         " ms, slot wait " + fixed(g_slot_wait * per_frame, 2) +
				         " ms, game Present " + fixed(g_native_present_time * per_frame, 2) +
				         " ms, generated=" + std::to_string(generated) + ", real=" +
				         std::to_string(real) + ", dropped=" +
				         std::to_string(g_counters.dropped.load()) + ", late=" +
				         std::to_string(g_counters.late.load()));
			}
			g_stats_started = now;
			g_stats_frames = 0;
			g_stats_generated = generated;
			g_stats_real = real;
			g_slot_wait = 0.0;
			g_native_present_time = 0.0;
		}

		void on_session_failure(const std::string &error)
		{
			g_error = error;
			++g_failures;
			g_next_try = GetTickCount64() + 5000;
			log_error("In-process FG: " + error);
			if (g_ngx_mode == NgxMode::unavailable)
				set_state("disabled: DLSS-G is unavailable (see log)");
			else if (g_failures >= kMaxFailures)
				set_state("disabled after repeated failures (see log)");
			else
				set_state("retrying in 5 s");
		}

		void process_game_frame(IDXGISwapChain *self, UINT sync)
		{
			if (g_blocked.load())
			{
				close_session("blocked by configuration");
				return;
			}
			if (!g_config.frame_generation_enabled)
			{
				if (g_session != nullptr)
				{
					close_session("frame generation disabled");
					set_state("disabled: general.frame_generation_enabled=0");
				}
				return;
			}
			if (g_session == nullptr &&
			    (g_failures >= kMaxFailures || GetTickCount64() < g_next_try ||
			     (g_ngx_mode == NgxMode::unavailable && !g_config.overlay_only)))
				return;

			ComPtr<ID3D11Texture2D> backbuffer;
			ComPtr<ID3D11Device> device;
			// D3D11 always exposes the buffer about to be presented as index 0.
			if (FAILED(self->GetBuffer(0, IID_PPV_ARGS(&backbuffer))))
				return;
			backbuffer->GetDevice(&device);
			D3D11_TEXTURE2D_DESC desc{};
			backbuffer->GetDesc(&desc);
			const TextureInfo color{desc.Width, desc.Height, color_format(desc.Format)};
			BOOL fullscreen = FALSE;
			if (SUCCEEDED(self->GetFullscreenState(&fullscreen, nullptr)) && fullscreen)
			{
				close_session("exclusive fullscreen");
				set_state("waiting: use borderless or windowed mode, not exclusive fullscreen");
				return;
			}
			if (!g_config.overlay_only && color.format == DXGI_FORMAT_R16G16B16A16_FLOAT)
			{
				close_session("scRGB");
				set_state("waiting: DLSS-G does not support scRGB (FP16) output; use HDR10 or SDR");
				return;
			}
			if (color.format == DXGI_FORMAT_UNKNOWN || desc.SampleDesc.Count != 1)
			{
				close_session("unsupported back buffer");
				set_state("waiting: unsupported back buffer format " +
				          std::to_string(static_cast<int>(desc.Format)));
				return;
			}

			++g_frame_id;
			GuideInputs guides;
			std::string waiting;
			const bool have_guides =
				!g_config.overlay_only && gather_guides(device.Get(), color, guides, waiting);

			if (g_session != nullptr)
			{
				const Layout &current = g_session->layout();
				if (g_session->presenter_failed())
				{
					close_session("presenter failed");
					on_session_failure("the presenter thread stopped");
					return;
				}
				if (g_session->evaluate_failed())
				{
					close_session("evaluate failed");
					g_ngx_mode = NgxMode::unavailable;
					on_session_failure("DLSS-G evaluate failed repeatedly");
					return;
				}
				const bool partial = have_guides && (guides.render.width != guides.depth_info.width ||
				                                     guides.render.height != guides.depth_info.height);
				if (!(current.color == color) || !g_session->window().alive() ||
				    (have_guides && (!(current.depth == guides.depth_info) ||
				                     !(current.motion == guides.motion_info) ||
				                     (partial && !current.dynamic_resolution))))
					close_session("resolution or format changed");
			}
			if (g_session == nullptr)
			{
				// NGX is joined only once the bridge has a working DLSS session,
				// so RenoDX NR is always the first to initialise.
				if (!have_guides && !g_config.overlay_only)
				{
					set_state(waiting);
					return;
				}
				Layout layout;
				layout.color = color;
				layout.depth = guides.depth_info;
				layout.motion = guides.motion_info;
				layout.generate = have_guides;
				layout.dynamic_resolution =
					have_guides && (guides.render.width != guides.depth_info.width ||
					                guides.render.height != guides.depth_info.height);
				auto session = std::make_unique<Session>();
				std::string error;
				if (!session->start(device.Get(), g_window.load(), g_config.display, layout, g_runtime_dir, g_game_dir,
				                    g_data_dir, g_ngx_mode, error))
				{
					if (!session->stop())
						static_cast<void>(session.release());
					on_session_failure(error);
					return;
				}
				g_session = session.release();
				g_error.clear();
				set_state("running " + std::to_string(color.width) + "x" + std::to_string(color.height) +
				          " format " + std::to_string(static_cast<int>(color.format)) +
				          (layout.generate ? ", guides " + std::to_string(layout.depth.width) + "x" +
				                                 std::to_string(layout.depth.height) + ", motion scale " +
				                                 fixed(guides.motion_scale[0]) + "," +
				                                 fixed(guides.motion_scale[1])
				                           : std::string(", display test without DLSS-G") +
				          (g_config.display == DisplayMode::popup ? ", on a popup window"
				                                                   : ", on a DirectComposition layer")));
			}

			const DXGI_COLOR_SPACE_TYPE space = g_color_space.load();
			g_session->set_color_space(space);
			std::string error;
			// Respect the game's vsync choice: tear only where the game would.
			if (!g_session->submit(backbuffer.Get(), have_guides ? &guides : nullptr,
			                       space != DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, sync == 0,
			                       g_frame_id, error))
			{
				close_session("submit failed");
				on_session_failure(error);
				return;
			}
			g_session->window().update(g_session->presents() >= 2 && !g_session->stalled());
			update_stats(g_session->window().visible());
		}

		bool is_game_swapchain(IDXGISwapChain *self)
		{
			if (self == g_native.load())
				return true;
			// Another layer may hand ReShade a different pointer; the target
			// window still identifies the game. Our own swapchain never matches.
			if (self == g_other_swapchain.load())
				return false;
			DXGI_SWAP_CHAIN_DESC desc{};
			const HWND window = g_window.load();
			if (window != nullptr && SUCCEEDED(self->GetDesc(&desc)) && desc.OutputWindow == window)
				return true;
			g_other_swapchain.store(self);
			return false;
		}

		thread_local int t_present_depth = 0;

		template <typename Original>
		HRESULT handle_present(IDXGISwapChain *self, UINT sync, UINT flags, const Original &original)
		{
			// Present may be implemented on top of Present1; act once.
			if (t_present_depth > 0 || (flags & DXGI_PRESENT_TEST) != 0 || !is_game_swapchain(self))
				return original();
			bool covered = false;
			{
				std::lock_guard lock(g_mutex);
				if (g_enabled && !g_inside_present)
				{
					g_inside_present = true;
					process_game_frame(self, sync);
					g_inside_present = false;
					if (g_close_requested)
					{
						g_close_requested = false;
						close_session("swapchain destroyed");
					}
					covered = g_session != nullptr && g_session->window().visible();
				}
			}
			++t_present_depth;
			const double started = now_seconds();
			const HRESULT hr = original();
			g_native_present_time += now_seconds() - started;
			--t_present_depth;
			// Our layer covers the game; the game must not go idle because of it.
			return covered && hr == DXGI_STATUS_OCCLUDED ? S_OK : hr;
		}

		HRESULT STDMETHODCALLTYPE hook_present(IDXGISwapChain *self, UINT sync, UINT flags)
		{
			return handle_present(self, sync, flags,
			                      [&] { return g_original_present(self, sync, flags); });
		}

		HRESULT STDMETHODCALLTYPE hook_present1(
			IDXGISwapChain1 *self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *parameters)
		{
			return handle_present(self, sync, flags, [&] {
				return g_original_present1(self, sync, flags, parameters);
			});
		}

		bool install_hooks(IDXGISwapChain *native)
		{
			if (g_present_target != nullptr)
				return true;
			const MH_STATUS init = MH_Initialize();
			if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED)
			{
				log_error("In-process FG: MH_Initialize failed " + std::to_string(static_cast<int>(init)));
				return false;
			}
			// A hook or NGX callback must never point into unloaded code.
			HMODULE self = nullptr;
			GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
				reinterpret_cast<LPCWSTR>(&install_hooks), &self);

			void **table = *reinterpret_cast<void ***>(native);
			const auto hook = [](void *target, void *detour, void **original) {
				const MH_STATUS created = MH_CreateHook(target, detour, original);
				return created == MH_OK || created == MH_ERROR_ALREADY_CREATED
				           ? MH_EnableHook(target)
				           : created;
			};
			const MH_STATUS present = hook(table[8], reinterpret_cast<void *>(&hook_present),
			                               reinterpret_cast<void **>(&g_original_present));
			if (present != MH_OK && present != MH_ERROR_ENABLED)
			{
				log_error("In-process FG: Present hook failed " + std::to_string(static_cast<int>(present)));
				return false;
			}
			g_present_target = table[8];
			ComPtr<IDXGISwapChain1> swapchain1;
			if (SUCCEEDED(native->QueryInterface(IID_PPV_ARGS(&swapchain1))))
			{
				const MH_STATUS present1 = hook(table[22], reinterpret_cast<void *>(&hook_present1),
				                                reinterpret_cast<void **>(&g_original_present1));
				if (present1 == MH_OK || present1 == MH_ERROR_ENABLED)
					g_present1_target = table[22];
				else
					log_warn("In-process FG: Present1 hook failed " +
					         std::to_string(static_cast<int>(present1)));
			}
			log_info("In-process FG: native Present hooked below ReShade.");
			return true;
		}

		bool rtss_loaded()
		{
			return GetModuleHandleW(L"RTSSHooks64.dll") != nullptr;
		}

		// Other D3D11 windows can appear in the process (ImGui viewports). Only the
		// game's own window may ever replace a window we already follow.
		bool may_follow(HWND window)
		{
			const HWND current = g_window.load();
			if (current == nullptr || current == window || !IsWindow(current))
				return true;
			wchar_t name[32]{};
			return GetClassNameW(window, name, 32) > 0 && wcscmp(name, L"FFXIVGAME") == 0;
		}

		void disable(const std::string &state, const std::string &error)
		{
			close_session("disabled");
			g_enabled = false;
			g_error = error;
			set_state("disabled: " + state);
		}

		void log_scheduling()
		{
			DWORD value = 0, size = sizeof(value);
			const LSTATUS status = RegGetValueW(
				HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers",
				L"HwSchMode", RRF_RT_REG_DWORD, nullptr, &value, &size);
			if (status == ERROR_SUCCESS && value != 2)
				log_warn("In-process FG: Hardware-accelerated GPU scheduling is OFF; DLSS-G needs it "
				         "(Windows Settings > Display > Graphics).");
			else
				log_info(std::string("In-process FG: Hardware-accelerated GPU scheduling: ") +
				         (status == ERROR_SUCCESS ? "on" : "unknown"));
		}
	}

	void configure_inprocess_fg(
		const Config &config, const std::filesystem::path &runtime_dir,
		const std::filesystem::path &game_dir, const std::filesystem::path &data_dir)
	{
		std::lock_guard lock(g_mutex);
		g_config = config;
		g_runtime_dir = runtime_dir.wstring();
		g_game_dir = game_dir.wstring();
		g_data_dir = data_dir.wstring();
		// Synthetic runs have no bridge, hence no session to join.
		g_ngx_mode = config.ngx_session == NgxSession::own || config.synthetic_dlssg_inputs
		                 ? NgxMode::own
		                 : NgxMode::shared;
		g_failures = 0;
		g_next_try = 0;
		g_enabled = true;
		set_state(config.frame_generation_enabled
		              ? "waiting for the game swapchain"
		              : "disabled: general.frame_generation_enabled=0");
		log_scheduling();
	}

	void inprocess_fg_set_enabled(bool enabled)
	{
		std::lock_guard lock(g_mutex);
		if (g_config.frame_generation_enabled == enabled)
			return;
		g_config.frame_generation_enabled = enabled;
		if (!g_enabled)
			return;

		g_failures = 0;
		g_next_try = 0;
		g_stats_started = 0.0;
		g_next_stats_log = 0.0;
		g_stats_frames = 0;
		g_stats_generated = g_counters.generated.load();
		g_stats_real = g_counters.real.load();
		g_slot_wait = 0.0;
		g_native_present_time = 0.0;
		// Final for this process, so keep the reason on screen.
		const bool unavailable =
			g_ngx_mode == NgxMode::unavailable && g_session == nullptr && !g_config.overlay_only;
		if (!unavailable)
			g_error.clear();

		if (!enabled)
		{
			close_session("frame generation disabled");
			g_base_fps = 0.0;
			g_display_fps = 0.0;
			set_state("disabled: general.frame_generation_enabled=0");
		}
		else if (unavailable)
		{
			set_state("disabled: DLSS-G is unavailable (see log); restart the game to try again");
		}
		else
		{
			set_state("enabled: waiting for the next game frame");
		}
	}

	void inprocess_fg_set_blocked(bool blocked)
	{
		g_blocked.store(blocked);
	}

	void inprocess_fg_set_color_space(void *window, DXGI_COLOR_SPACE_TYPE color_space)
	{
		if (static_cast<HWND>(window) != g_window.load())
			return;
		g_color_space.store(color_space);
	}

	void inprocess_fg_observe_swapchain(IDXGISwapChain *native, void *window)
	{
		std::lock_guard lock(g_mutex);
		if (!g_enabled || native == nullptr || !may_follow(static_cast<HWND>(window)))
			return;
		if (rtss_loaded())
		{
			disable("close RTSS / MSI Afterburner and restart the game",
			        "RTSS / MSI Afterburner is injected into the game");
			return;
		}
		if (!install_hooks(native))
		{
			disable("the Present hook could not be installed", "Present hook failed (see log)");
			return;
		}
		if (g_session != nullptr && g_window.load() != window)
			close_session("the game window changed");
		g_window.store(static_cast<HWND>(window));
		g_other_swapchain.store(nullptr);
		g_native.store(native); // identity only; never dereferenced
		// A new swapchain is a new chance for everything but NGX itself.
		g_failures = 0;
		g_next_try = 0;
	}

	void inprocess_fg_forget_swapchain(void *native)
	{
		std::lock_guard lock(g_mutex);
		if (native == nullptr || g_native.load() != native)
			return;
		g_native.store(nullptr);
		if (g_inside_present)
			g_close_requested = true;
		else
			close_session("swapchain destroyed");
	}

	void shutdown_inprocess_fg()
	{
		// At process exit the presenter is already gone and may have died holding
		// a lock; Windows reclaims everything.
		using InShutdown = BOOLEAN(NTAPI *)();
		const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
		const auto in_shutdown =
			ntdll != nullptr ? reinterpret_cast<InShutdown>(reinterpret_cast<void *>(
								   GetProcAddress(ntdll, "RtlDllShutdownInProgress")))
			                 : nullptr;
		if (in_shutdown != nullptr && in_shutdown())
			return;
		std::lock_guard lock(g_mutex);
		g_enabled = false;
		close_session("add-on unloading");
		g_synthetic_depth.Reset();
		g_synthetic_motion.Reset();
		if (g_present_target != nullptr)
			MH_DisableHook(g_present_target);
		if (g_present1_target != nullptr)
			MH_DisableHook(g_present1_target);
		g_present_target = nullptr;
		g_present1_target = nullptr;
		g_native.store(nullptr);
	}

	InprocessFgStatus inprocess_fg_status()
	{
		std::lock_guard lock(g_mutex);
		InprocessFgStatus status;
		status.configured = g_enabled;
		status.running = g_session != nullptr;
		status.overlay_visible = g_session != nullptr && g_session->window().visible();
		status.state = g_state;
		status.error = g_error;
		status.base_fps = g_session != nullptr ? g_base_fps : 0.0;
		status.display_fps = g_session != nullptr ? g_display_fps : 0.0;
		status.generated = g_counters.generated.load();
		status.real = g_counters.real.load();
		status.dropped = g_counters.dropped.load();
		return status;
	}
}
