// Standalone helper-process DLSS-G probe.
// Uses only D3D12 (no ReShade, no game hooks) with a hidden Streamline proxy
// swapchain.  Two modes:
//   worker_probe.exe <runtime_dir> <log_path> <frames>
//       synthetic in-process inputs (original self-test)
//   worker_probe.exe --ipc <mapping_name> <runtime_dir> <log_path>
//       opens D3D11 shared textures duplicated by ipc_client_probe, serves
//       app frames requested through shared memory, and publishes native
//       Presents into the 4-slot output ring.
//       Header::reserved0 == 0 (default): every native Present (real +
//       generated) is read back, hashed, classified and published.
//       Header::reserved0 == 1 (fast): only generated frames are read back
//       and published (slot.is_generated = 1), selected by native Present
//       ordinal parity after a 6-Present warm-up.  Warm-up and real Presents
//       are forwarded without any readback/copy/hash work.

#include "ffxiv_framegen/dlssg_host.hpp"
#include "ffxiv_framegen/log.hpp"
#include "ffxiv_framegen/worker_ipc.hpp"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <sddl.h>
#include <wrl/client.h>
#include <MinHook.h>

#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace ffxiv_framegen;

namespace
{
	std::atomic<unsigned> g_native_presents{0};
	std::mutex g_capture_mutex;

	ID3D12CommandQueue *g_cap_queue = nullptr;
	ID3D12CommandAllocator *g_cap_alloc = nullptr;
	ID3D12GraphicsCommandList *g_cap_list = nullptr;
	ID3D12Fence *g_cap_fence = nullptr;
	HANDLE g_cap_event = nullptr;
	UINT64 g_cap_value = 0;
	ID3D12Resource *g_cap_readback = nullptr;
	UINT g_cap_width = 0;
	UINT g_cap_height = 0;
	UINT g_cap_row_pitch = 0;

	// Non-null only in --ipc mode.  The mapping lives for the worker's lifetime.
	worker_ipc::Header *g_ipc = nullptr;
	// Streamline 2.14.16 calls native Present from its own thread, so a
	// captured frame can arrive after the client has already submitted the
	// next input.  Keep the hashes of recent real inputs: a captured image is
	// "real" iff it matches one of them, and "generated" otherwise.
	constexpr std::uint32_t kRecentInputHashCount = 16u;
	std::array<std::atomic<std::uint64_t>, kRecentInputHashCount> g_recent_input_hashes{};
	std::atomic<std::uint32_t> g_input_hash_serial{0};
	std::atomic<unsigned> g_ipc_published{0};
	std::atomic<unsigned> g_ipc_generated{0};
	std::atomic<bool> g_ipc_stop{false};

	// Fast mode (Header::reserved0 == 1).  Streamline's steady native Present
	// order is generated first, real second: after the first 6 native
	// Presents, odd ordinals (#7, #9, ...) are generated frames and even
	// ordinals (#8, #10, ...) are the real ones.  The first 6 are warm-up and
	// are skipped (native #5 can be an unstable first generated blend); the
	// steady generated frames from #7 on all carry the intermediate color.
	constexpr unsigned kFastWarmupNativePresents = 6u;
	std::atomic<bool> g_fast_mode{false};
	std::atomic<unsigned> g_fast_warmup_skipped{0};
	std::atomic<unsigned> g_fast_real_skipped{0};
	std::atomic<unsigned> g_fast_center_compared{0};
	std::atomic<unsigned> g_fast_center_matches{0};
	// Recent real-input center pixels (packed RGBA) used by the fast-mode
	// parity sanity check: a generated-ordinal capture should not have the same
	// center pixel as a recent real input.  (Only a warning; real content can
	// legitimately have a static center, so captures are never dropped.)
	constexpr std::uint32_t kRecentInputCenterCount = 16u;
	std::array<std::atomic<std::uint32_t>, kRecentInputCenterCount> g_recent_input_centers{};
	std::atomic<std::uint32_t> g_input_center_serial{0};

	HWND g_worker_hwnd = nullptr;
	HWND g_previous_foreground = nullptr;
	std::atomic<bool> g_focus_acquired{false};
	using FnGetForegroundWindow = HWND(WINAPI *)();
	FnGetForegroundWindow g_orig_get_foreground_window = nullptr;
	std::atomic<bool> g_fake_foreground{false};
	bool g_foreground_hook_installed = false;

	using FnPresent = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
	using FnPresent1 = HRESULT(STDMETHODCALLTYPE *)(
		IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
	FnPresent g_orig_present = nullptr;
	FnPresent1 g_orig_present1 = nullptr;

	LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM w, LPARAM l)
	{
		return DefWindowProcW(hwnd, msg, w, l);
	}

	HWND create_hidden_window()
	{
		WNDCLASSW wc{};
		wc.lpfnWndProc = window_proc;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"FFXIVFrameGenWorkerHidden";
		RegisterClassW(&wc);
		HWND hwnd = CreateWindowExW(
			WS_EX_LAYERED | WS_EX_TOOLWINDOW, wc.lpszClassName, L"", WS_POPUP, 0, 0, 2, 2,
			nullptr, nullptr, wc.hInstance, nullptr);
		if (hwnd != nullptr)
			SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA);
		return hwnd;
	}

	HWND WINAPI hook_get_foreground_window()
	{
		if (g_fake_foreground.load())
			return g_worker_hwnd;
		return g_orig_get_foreground_window != nullptr
			? g_orig_get_foreground_window()
			: GetForegroundWindow();
	}

	// DLSS-G 2.14.16 refuses to interpolate when its swapchain window is not
	// the foreground window.  In the helper process we must not steal focus
	// from FFXIV.  Show the transparent probe window but only make the
	// Streamline-internal GetForegroundWindow call believe it is foreground.
	bool request_worker_foreground(HWND hwnd)
	{
		if (hwnd == nullptr)
			return false;
		g_worker_hwnd = hwnd;
		if (!IsWindowVisible(hwnd))
			ShowWindow(hwnd, SW_SHOWNA);
		SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 2, 2, SWP_NOACTIVATE | SWP_SHOWWINDOW);
		if (!g_foreground_hook_installed)
		{
			const MH_STATUS c = MH_CreateHook(
				reinterpret_cast<void *>(&GetForegroundWindow),
				reinterpret_cast<void *>(&hook_get_foreground_window),
				reinterpret_cast<void **>(&g_orig_get_foreground_window));
			const MH_STATUS e = c == MH_OK ? MH_EnableHook(reinterpret_cast<void *>(&GetForegroundWindow)) : c;
			g_foreground_hook_installed = c == MH_OK && e == MH_OK;
		}
		if (g_foreground_hook_installed)
		{
			g_fake_foreground.store(true);
			return true;
		}
		// Fallback for a probe run only; this steals real foreground and is not
		// acceptable for in-game use.
		g_previous_foreground = GetForegroundWindow();
		SetForegroundWindow(hwnd);
		const bool ok = GetForegroundWindow() == hwnd;
		g_focus_acquired.store(ok);
		return ok;
	}

	void restore_worker_foreground()
	{
		if (g_worker_hwnd != nullptr && IsWindowVisible(g_worker_hwnd))
			ShowWindow(g_worker_hwnd, SW_HIDE);
		g_fake_foreground.store(false);
		if (!g_focus_acquired.exchange(false))
			return;
		const HWND previous = g_previous_foreground;
		if (previous != nullptr && IsWindow(previous) && GetForegroundWindow() != previous)
		{
			HWND foreground = GetForegroundWindow();
			const DWORD foreground_thread =
				foreground != nullptr ? GetWindowThreadProcessId(foreground, nullptr) : 0;
			const DWORD current_thread = GetCurrentThreadId();
			const bool attached = foreground_thread != 0 && foreground_thread != current_thread &&
			                      AttachThreadInput(current_thread, foreground_thread, TRUE) != FALSE;
			BringWindowToTop(previous);
			SetForegroundWindow(previous);
			if (attached)
				AttachThreadInput(current_thread, foreground_thread, FALSE);
			if (GetForegroundWindow() != previous)
				SwitchToThisWindow(previous, TRUE);
		}
	}

	void log_line(const std::string &s)
	{
		std::printf("%s\n", s.c_str());
		std::fflush(stdout);
		log_info(s);
	}

	void set_ipc_error(worker_ipc::Header *header, const char *message)
	{
		if (header == nullptr)
			return;
		std::snprintf(header->error, sizeof(header->error), "%s", message);
		InterlockedExchange(&header->state, static_cast<LONG>(worker_ipc::kStateError));
	}

	LONG read_ipc_state(const worker_ipc::Header *header)
	{
		return InterlockedCompareExchange(
			const_cast<volatile LONG *>(&header->state), 0, 0);
	}

	std::uint64_t fnv1a_rows(const std::uint8_t *base, UINT row_pitch, UINT width, UINT height)
	{
		const std::size_t row_bytes = static_cast<std::size_t>(width) * 4u;
		std::uint64_t hash = 14695981039346656037ull;
		for (UINT y = 0; y < height; ++y)
		{
			const std::uint8_t *row = base + static_cast<std::size_t>(y) * row_pitch;
			for (std::size_t i = 0; i < row_bytes; ++i)
			{
				hash ^= row[i];
				hash *= 1099511628211ull;
			}
		}
		return hash;
	}

	HRESULT wait_for_fence(ID3D12Fence *fence, HANDLE event, UINT64 value)
	{
		if (fence == nullptr || fence->GetCompletedValue() >= value)
			return S_OK;
		if (FAILED(fence->SetEventOnCompletion(value, event)))
			return E_FAIL;
		if (WaitForSingleObject(event, 5000) != WAIT_OBJECT_0)
			return E_FAIL;
		return S_OK;
	}

	void publish_ipc_capture(const std::uint8_t *mapped, UINT row_pitch, unsigned native_ordinal)
	{
		worker_ipc::Header *header = g_ipc;
		if (header == nullptr)
			return;
		const UINT width = g_cap_width;
		const UINT height = g_cap_height;
		const bool fast = g_fast_mode.load(std::memory_order_relaxed);
		std::uint64_t hash = 0;
		bool generated = true;
		if (!fast)
		{
			// Default mode: full-frame hash against the recent real inputs.
			hash = fnv1a_rows(mapped, row_pitch, width, height);
			bool matches_recent_input = false;
			if (g_input_hash_serial.load(std::memory_order_acquire) != 0)
			{
				for (const auto &entry : g_recent_input_hashes)
				{
					if (entry.load(std::memory_order_acquire) == hash)
					{
						matches_recent_input = true;
						break;
					}
				}
			}
			generated = !matches_recent_input;
		}
		// Fast mode: the caller captures only generated ordinals; no input hash
		// readback exists and the frame is tagged generated by construction.

		// Backpressure: never overwrite a slot that the client has not consumed.
		// The client drains produced slots while waiting for processed_seq.
		const auto start = std::chrono::steady_clock::now();
		bool can_publish = true;
		for (;;)
		{
			const LONG64 produced = worker_ipc::ffxiv_fg_ipc_load_seq(&header->produced_seq);
			const LONG64 consumed = worker_ipc::ffxiv_fg_ipc_load_seq(&header->consumed_seq);
			if (produced - consumed < static_cast<LONG64>(worker_ipc::kOutputSlotCount))
				break;
			const LONG state = read_ipc_state(header);
			if (state == worker_ipc::kStateStop || state == worker_ipc::kStateError ||
			    g_ipc_stop.load())
			{
				can_publish = false;
				break;
			}
			if (std::chrono::steady_clock::now() - start > std::chrono::seconds(10))
			{
				set_ipc_error(header, "worker capture timed out waiting for a free output slot");
				can_publish = false;
				break;
			}
			Sleep(1);
		}
		if (!can_publish)
			return;

		const LONG64 next_seq = worker_ipc::ffxiv_fg_ipc_load_seq(&header->produced_seq) + 1;
		const std::size_t slot_index =
			static_cast<std::size_t>((next_seq - 1) % worker_ipc::kOutputSlotCount);
		std::uint8_t *dst = worker_ipc::ffxiv_fg_ipc_pixels(header) +
		                    slot_index * worker_ipc::ffxiv_fg_ipc_slot_bytes(width, height);
		const std::size_t row_bytes = static_cast<std::size_t>(width) * 4u;
		for (UINT y = 0; y < height; ++y)
		{
			std::memcpy(
				dst + static_cast<std::size_t>(y) * row_bytes,
				mapped + static_cast<std::size_t>(y) * row_pitch, row_bytes);
		}

		worker_ipc::OutputSlotMeta &slot = header->slots[slot_index];
		slot.width = width;
		slot.height = height;
		slot.format = static_cast<std::uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
		slot.is_generated = generated ? 1u : 0u;
		slot.reserved = 0;
		MemoryBarrier();
		InterlockedExchange64(&slot.seq, next_seq);
		MemoryBarrier();
		// produced_seq is the publication barrier: only advance it after the
		// pixel copy and slot metadata are complete.
		worker_ipc::ffxiv_fg_ipc_store_seq(&header->produced_seq, next_seq);

		const unsigned published = ++g_ipc_published;
		if (generated)
			++g_ipc_generated;
		const std::size_t center =
			(static_cast<std::size_t>(height / 2) * width + (width / 2)) * 4u;
		if (fast)
		{
			const std::uint32_t center_rgba =
				static_cast<std::uint32_t>(dst[center + 0]) |
				(static_cast<std::uint32_t>(dst[center + 1]) << 8) |
				(static_cast<std::uint32_t>(dst[center + 2]) << 16) |
				(static_cast<std::uint32_t>(dst[center + 3]) << 24);
			bool matches_input_center = false;
			if (g_input_center_serial.load(std::memory_order_acquire) != 0)
			{
				++g_fast_center_compared;
				for (const auto &entry : g_recent_input_centers)
				{
					if (entry.load(std::memory_order_acquire) == center_rgba)
					{
						matches_input_center = true;
						break;
					}
				}
			}
			if (matches_input_center)
			{
				const unsigned matches = ++g_fast_center_matches;
				if (matches == 1u || (matches % 10u) == 0u)
				{
					char msg[320];
					std::snprintf(
						msg, sizeof(msg),
						"ipc fast parity warning: generated-ordinal native#%u seq=%lld center=%u,%u,%u matches a recent real input center (%u/%u compared); native Present order may have shifted",
						native_ordinal, static_cast<long long>(next_seq), dst[center + 0],
						dst[center + 1], dst[center + 2], matches, g_fast_center_compared.load());
					log_line(msg);
				}
			}
			if (published <= 4 || (published % 20u) == 0u)
			{
				char msg[256];
				std::snprintf(
					msg, sizeof(msg),
					"ipc capture mode=fast seq=%lld idx=%zu kind=generated native=%u center=%u,%u,%u center_matches_input=%d compared=%u",
					static_cast<long long>(next_seq), slot_index, native_ordinal, dst[center + 0],
					dst[center + 1], dst[center + 2], matches_input_center ? 1 : 0,
					g_fast_center_compared.load());
				log_line(msg);
			}
			return;
		}
		const char *kind = generated ? "generated" : "real";
		if (published <= 4 || (published % 20u) == 0u)
		{
			char msg[224];
			std::snprintf(
				msg, sizeof(msg),
				"ipc capture seq=%lld idx=%zu kind=%s center=%u,%u,%u hash=%016llx recent_inputs=%u",
				static_cast<long long>(next_seq), slot_index, kind, dst[center + 0],
				dst[center + 1], dst[center + 2], static_cast<unsigned long long>(hash),
				g_input_hash_serial.load(std::memory_order_acquire));
			log_line(msg);
		}
	}

	void capture_native_backbuffer(IDXGISwapChain *self, unsigned native_ordinal)
	{
		if (g_cap_queue == nullptr || self == nullptr)
			return;
		// Fast mode only reads back generated ordinals (the hooks already skip
		// warm-up and real Presents; this guard is defense in depth).
		if (g_fast_mode.load(std::memory_order_relaxed) &&
		    !(native_ordinal > kFastWarmupNativePresents && (native_ordinal & 1u) != 0u))
			return;
		// Serialize capture state in case Streamline invokes native Present from
		// more than one internal thread.
		std::lock_guard lock(g_capture_mutex);
		if (g_cap_fence->GetCompletedValue() < g_cap_value)
		{
			g_cap_fence->SetEventOnCompletion(g_cap_value, g_cap_event);
			WaitForSingleObject(g_cap_event, 2000);
		}
		ComPtr<IDXGISwapChain3> sc3;
		if (FAILED(self->QueryInterface(IID_PPV_ARGS(&sc3))))
			return;
		const UINT index = sc3->GetCurrentBackBufferIndex();
		ComPtr<ID3D12Resource> backbuffer;
		if (FAILED(sc3->GetBuffer(index, IID_PPV_ARGS(&backbuffer))))
			return;
		if (FAILED(g_cap_alloc->Reset()) || FAILED(g_cap_list->Reset(g_cap_alloc, nullptr)))
			return;
		D3D12_RESOURCE_BARRIER bar{};
		bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		bar.Transition.pResource = backbuffer.Get();
		bar.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		bar.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
		bar.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		g_cap_list->ResourceBarrier(1, &bar);
		D3D12_TEXTURE_COPY_LOCATION src{};
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.pResource = backbuffer.Get();
		D3D12_TEXTURE_COPY_LOCATION dst{};
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.pResource = g_cap_readback;
		dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		dst.PlacedFootprint.Footprint.Width = g_cap_width;
		dst.PlacedFootprint.Footprint.Height = g_cap_height;
		dst.PlacedFootprint.Footprint.Depth = 1;
		dst.PlacedFootprint.Footprint.RowPitch = g_cap_row_pitch;
		g_cap_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
		bar.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
		bar.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
		g_cap_list->ResourceBarrier(1, &bar);
		if (FAILED(g_cap_list->Close()))
			return;
		ID3D12CommandList *lists[] = {g_cap_list};
		g_cap_queue->ExecuteCommandLists(1, lists);
		++g_cap_value;
		g_cap_queue->Signal(g_cap_fence, g_cap_value);
		if (g_cap_fence->GetCompletedValue() < g_cap_value)
		{
			g_cap_fence->SetEventOnCompletion(g_cap_value, g_cap_event);
			WaitForSingleObject(g_cap_event, 2000);
		}
		void *mapped = nullptr;
		if (SUCCEEDED(g_cap_readback->Map(0, nullptr, &mapped)))
		{
			const unsigned char *bytes = static_cast<const unsigned char *>(mapped);
			if (g_ipc != nullptr)
			{
				publish_ipc_capture(bytes, g_cap_row_pitch, native_ordinal);
			}
			else
			{
				const unsigned char *center = bytes +
					static_cast<std::size_t>(g_cap_row_pitch) * (g_cap_height / 2) +
					(g_cap_width / 2) * 4;
				char msg[160];
				std::snprintf(
					msg, sizeof(msg), "native Present #%u idx %u center=%u,%u,%u",
					g_native_presents.load(), index, center[0], center[1], center[2]);
				log_line(msg);
			}
			g_cap_readback->Unmap(0, nullptr);
		}
	}

	bool is_fast_generated_ordinal(unsigned native_ordinal)
	{
		// Steady order: native #7 = generated, #8 = real, #9 = generated, ...
		return native_ordinal > kFastWarmupNativePresents && (native_ordinal & 1u) != 0u;
	}

	void handle_native_present(IDXGISwapChain *self, unsigned native_ordinal)
	{
		if (!g_fast_mode.load(std::memory_order_relaxed))
		{
			capture_native_backbuffer(self, native_ordinal);
			return;
		}
		if (is_fast_generated_ordinal(native_ordinal))
		{
			capture_native_backbuffer(self, native_ordinal);
			return;
		}
		// Fast mode: warm-up and real Presents are forwarded untouched, with no
		// readback copy, queue submission, hash or shared-memory copy at all.
		if (native_ordinal <= kFastWarmupNativePresents)
			++g_fast_warmup_skipped;
		else
			++g_fast_real_skipped;
	}

	HRESULT STDMETHODCALLTYPE hook_native_present(IDXGISwapChain *self, UINT sync, UINT flags)
	{
		const unsigned native_ordinal = ++g_native_presents;
		handle_native_present(self, native_ordinal);
		return g_orig_present(self, sync, flags);
	}

	HRESULT STDMETHODCALLTYPE hook_native_present1(
		IDXGISwapChain1 *self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params)
	{
		const unsigned native_ordinal = ++g_native_presents;
		handle_native_present(self, native_ordinal);
		return g_orig_present1(self, sync, flags, params);
	}

	std::string worker_identity_log()
	{
		DWORD session = 0;
		ProcessIdToSessionId(GetCurrentProcessId(), &session);
		std::wstring out = L"session=" + std::to_wstring(session) + L" pid=" +
		                   std::to_wstring(GetCurrentProcessId());
		HANDLE token = nullptr;
		if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
		{
			auto sid_string = [](PSID sid) -> std::wstring {
				LPWSTR text = nullptr;
				std::wstring result = L"?";
				if (ConvertSidToStringSidW(sid, &text))
				{
					result = text;
					LocalFree(text);
				}
				return result;
			};
			DWORD length = 0;
			GetTokenInformation(token, TokenUser, nullptr, 0, &length);
			std::vector<BYTE> buffer(length);
			if (length > 0 && GetTokenInformation(token, TokenUser, buffer.data(), length, &length))
			{
				auto *user = reinterpret_cast<TOKEN_USER *>(buffer.data());
				out += L" user=" + sid_string(user->User.Sid);
			}
			length = 0;
			GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &length);
			std::vector<BYTE> integrity(length);
			if (length > 0 &&
			    GetTokenInformation(token, TokenIntegrityLevel, integrity.data(), length, &length))
			{
				auto *label = reinterpret_cast<TOKEN_MANDATORY_LABEL *>(integrity.data());
				out += L" il=" + sid_string(label->Label.Sid);
			}
			CloseHandle(token);
		}
		return std::filesystem::path(out).string();
	}
}

int wmain(int argc, wchar_t **argv)
{
	const bool ipc_mode = argc > 1 && std::wcscmp(argv[1], L"--ipc") == 0;
	std::filesystem::path runtime_dir;
	std::filesystem::path log_path;
	std::wstring mapping_name;
	int frames_to_run = 120;

	if (ipc_mode)
	{
		if (argc < 4)
		{
			std::printf("usage: worker_probe.exe --ipc <mapping_name> <runtime_dir> <log_path>\n");
			return 64;
		}
		mapping_name = argv[2];
		runtime_dir = argv[3];
		if (argc > 4)
			log_path = argv[4];
	}
	else
	{
		if (argc > 1)
			runtime_dir = argv[1];
		else
			runtime_dir = std::filesystem::current_path() / L"runtime";
		if (argc > 2)
			log_path = argv[2];
		frames_to_run = argc > 3 ? _wtoi(argv[3]) : 120;
	}
	if (!log_path.empty())
		open_log(log_path);

	worker_ipc::Header *ipc_header = nullptr;
	HANDLE ipc_mapping = nullptr;
	void *ipc_view = nullptr;
	UINT width = 1280, height = 720;
	std::string ipc_error;

	if (ipc_mode)
	{
		{
			const std::wstring wide_mapping = mapping_name;
			std::string narrow_mapping;
			int needed = WideCharToMultiByte(CP_UTF8, 0, wide_mapping.c_str(),
			                                 static_cast<int>(wide_mapping.size()), nullptr, 0,
			                                 nullptr, nullptr);
			if (needed > 0)
			{
				narrow_mapping.resize(static_cast<std::size_t>(needed));
				WideCharToMultiByte(CP_UTF8, 0, wide_mapping.c_str(),
				                    static_cast<int>(wide_mapping.size()), narrow_mapping.data(),
				                    needed, nullptr, nullptr);
			}
			log_line("worker context: " + worker_identity_log() + " mapping=" + narrow_mapping);
		}
		ipc_mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, mapping_name.c_str());
		if (ipc_mapping == nullptr)
		{
			const DWORD first_error = GetLastError();
			ipc_mapping = OpenFileMappingW(
				FILE_MAP_READ | FILE_MAP_WRITE, FALSE, mapping_name.c_str());
			if (ipc_mapping != nullptr)
				log_line("worker IPC: FILE_MAP_ALL_ACCESS failed (" + std::to_string(first_error) +
				         "), opened with FILE_MAP_READ|FILE_MAP_WRITE");
			else
				log_line("worker IPC: OpenFileMapping failed; all_access_error=" +
				         std::to_string(first_error) +
				         " readwrite_error=" + std::to_string(GetLastError()));
		}
		if (ipc_mapping == nullptr)
		{
			std::printf("OpenFileMapping(%ls) failed: %lu\n", mapping_name.c_str(), GetLastError());
			return 60;
		}
		ipc_view = MapViewOfFile(ipc_mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
		if (ipc_view == nullptr)
		{
			std::printf("MapViewOfFile failed: %lu\n", GetLastError());
			return 61;
		}
		ipc_header = static_cast<worker_ipc::Header *>(ipc_view);
		if (ipc_header->magic != worker_ipc::kMagic ||
		    ipc_header->version != worker_ipc::kVersion ||
		    ipc_header->header_size != sizeof(worker_ipc::Header))
		{
			std::printf("worker IPC header magic/version/size mismatch\n");
			return 62;
		}
		if (ipc_header->width < 16 || ipc_header->height < 16 ||
		    ipc_header->width > 8192 || ipc_header->height > 8192)
		{
			std::printf("worker IPC invalid dimensions %ux%u\n", ipc_header->width, ipc_header->height);
			return 63;
		}
		width = ipc_header->width;
		height = ipc_header->height;
		// Header::reserved0 is the client's opt-in fast-mode flag.  Only the
		// exact value 1 enables it; 0 (and any unknown value) keeps the
		// original full real+generated capture path.
		const bool fast_mode = ipc_header->reserved0 == 1u;
		g_fast_mode.store(fast_mode, std::memory_order_release);
		log_line(std::string("IPC worker mode: ") +
		         (fast_mode
			          ? "fast (reserved0=1, generated-only ring, warmup=" +
			                std::to_string(kFastWarmupNativePresents) + " native presents)"
			          : "full (reserved0=" + std::to_string(ipc_header->reserved0) +
			                ", every native Present)"));
		ipc_header->worker_pid = GetCurrentProcessId();
		ipc_header->error[0] = '\0';
		g_ipc = ipc_header;
	}

	auto fail = [&](const std::string &message, int code) -> int {
		log_line(message);
		if (ipc_header != nullptr)
		{
			set_ipc_error(ipc_header, message.c_str());
			g_ipc_stop.store(true);
			restore_worker_foreground();
		}
		return code;
	};

	HWND hwnd = create_hidden_window();
	if (hwnd == nullptr)
		return fail("hidden window failed", 2);
	g_worker_hwnd = hwnd;

	ComPtr<ID3D12Device> device;
	HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
	if (FAILED(hr))
	{
		char msg[96];
		std::snprintf(msg, sizeof(msg), "D3D12CreateDevice failed 0x%08X", static_cast<unsigned>(hr));
		return fail(msg, 3);
	}
	ComPtr<IDXGIFactory2> factory;
	hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
	if (FAILED(hr))
	{
		char msg[96];
		std::snprintf(msg, sizeof(msg), "CreateDXGIFactory2 failed 0x%08X", static_cast<unsigned>(hr));
		return fail(msg, 4);
	}

	// Dedicated COPY queue + readback for capturing the native backbuffer.
	{
		ComPtr<ID3D12CommandQueue> cq;
		D3D12_COMMAND_QUEUE_DESC cq_desc{};
		cq_desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
		hr = device->CreateCommandQueue(&cq_desc, IID_PPV_ARGS(&cq));
		if (FAILED(hr))
			return fail("capture copy queue failed", 42);
		ComPtr<ID3D12CommandAllocator> ca;
		ComPtr<ID3D12GraphicsCommandList> cl;
		ComPtr<ID3D12Fence> cf;
		if (FAILED(device->CreateCommandAllocator(
				D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&ca))) ||
		    FAILED(device->CreateCommandList(
				0, D3D12_COMMAND_LIST_TYPE_COPY, ca.Get(), nullptr, IID_PPV_ARGS(&cl))) ||
		    FAILED(cl->Close()) ||
		    FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cf))))
			return fail("capture copy objects failed", 43);
		const UINT row_pitch =
			(width * 4u + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) &
			~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
		ComPtr<ID3D12Resource> rb;
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC rd{};
		rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		rd.Width = static_cast<UINT64>(row_pitch) * height;
		rd.Height = 1;
		rd.DepthOrArraySize = 1;
		rd.MipLevels = 1;
		rd.SampleDesc.Count = 1;
		rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		hr = device->CreateCommittedResource(
			&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
			nullptr, IID_PPV_ARGS(&rb));
		if (FAILED(hr))
			return fail("capture readback resource failed", 44);
		g_cap_queue = cq.Detach();
		g_cap_alloc = ca.Detach();
		g_cap_list = cl.Detach();
		g_cap_fence = cf.Detach();
		g_cap_readback = rb.Detach();
		g_cap_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		g_cap_width = width;
		g_cap_height = height;
		g_cap_row_pitch = row_pitch;
	}

	// Install the native Present hook before slInit so it sits below
	// Streamline's proxy swapchain.
	if (MH_Initialize() != MH_OK)
		return fail("MinHook initialize failed", 40);
	{
		D3D12_COMMAND_QUEUE_DESC dummy_queue_desc{};
		dummy_queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		ComPtr<ID3D12CommandQueue> dummy_queue;
		hr = device->CreateCommandQueue(&dummy_queue_desc, IID_PPV_ARGS(&dummy_queue));
		ComPtr<IDXGISwapChain1> dummy_chain;
		if (SUCCEEDED(hr))
		{
			DXGI_SWAP_CHAIN_DESC1 dummy_desc{};
			dummy_desc.Width = 16;
			dummy_desc.Height = 16;
			dummy_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			dummy_desc.SampleDesc.Count = 1;
			dummy_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			dummy_desc.BufferCount = 2;
			dummy_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
			hr = factory->CreateSwapChainForHwnd(
				dummy_queue.Get(), hwnd, &dummy_desc, nullptr, nullptr, &dummy_chain);
		}
		if (FAILED(hr) || !dummy_chain)
			return fail("dummy swapchain for Present hook failed", 41);
		void **vt = *reinterpret_cast<void ***>(dummy_chain.Get());
		const MH_STATUS c1 = MH_CreateHook(
			vt[8], reinterpret_cast<void *>(&hook_native_present),
			reinterpret_cast<void **>(&g_orig_present));
		const MH_STATUS c2 = MH_CreateHook(
			vt[22], reinterpret_cast<void *>(&hook_native_present1),
			reinterpret_cast<void **>(&g_orig_present1));
		const MH_STATUS e1 = c1 == MH_OK ? MH_EnableHook(vt[8]) : c1;
		const MH_STATUS e2 = c2 == MH_OK ? MH_EnableHook(vt[22]) : c2;
		log_line("Present hook: create=" + std::to_string(static_cast<int>(c1)) + "/" +
		         std::to_string(static_cast<int>(c2)) + " enable=" +
		         std::to_string(static_cast<int>(e1)) + "/" +
		         std::to_string(static_cast<int>(e2)));
		dummy_chain.Reset();
		dummy_queue.Reset();
	}

	DlssgHost host;
	std::string error;
	if (!host.initialize(runtime_dir, device.Get(), factory.Get(), error))
		return fail("DlssgHost initialize failed: " + error, 5);
	log_line("Worker D3D12 device + private Streamline initialized.");

	ComPtr<ID3D12Device> proxy_device = host.proxy_device();
	if (!proxy_device)
		return fail("no proxy device", 6);
	D3D12_COMMAND_QUEUE_DESC queue_desc{};
	queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	ComPtr<ID3D12CommandQueue> queue;
	hr = proxy_device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue));
	if (FAILED(hr))
		return fail("proxy CreateCommandQueue failed", 7);

	DXGI_SWAP_CHAIN_DESC1 swap_desc{};
	swap_desc.Width = width;
	swap_desc.Height = height;
	swap_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	swap_desc.SampleDesc.Count = 1;
	swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swap_desc.BufferCount = 3;
	swap_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	ComPtr<IDXGISwapChain4> display;
	hr = host.create_swapchain(queue.Get(), hwnd, swap_desc, nullptr, nullptr, &display);
	if (FAILED(hr) || !display)
	{
		char msg[128];
		std::snprintf(msg, sizeof(msg), "create_swapchain failed 0x%08X", static_cast<unsigned>(hr));
		return fail(msg, 8);
	}

	ComPtr<ID3D12CommandAllocator> allocator;
	hr = device->CreateCommandAllocator(
		D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator));
	if (FAILED(hr))
		return fail("main command allocator failed", 9);
	ComPtr<ID3D12GraphicsCommandList> list;
	hr = device->CreateCommandList(
		0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
	if (FAILED(hr))
		return fail("main command list failed", 10);
	hr = list->Close();
	if (FAILED(hr))
		return fail("main command list close failed", 11);

	ComPtr<ID3D12Fence> fence;
	hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
	if (FAILED(hr))
		return fail("main fence failed", 12);
	HANDLE fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	UINT64 fence_value = 0;

	ComPtr<ID3D12Resource> hudless;
	ComPtr<ID3D12Resource> depth;
	ComPtr<ID3D12Resource> motion;
	ComPtr<ID3D12Resource> input_readback;
	UINT input_readback_row_pitch = 0;

	if (!ipc_mode)
	{
		auto make_texture = [&](DXGI_FORMAT format, D3D12_RESOURCE_FLAGS bind_flags,
		                        D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE *clear,
		                        ComPtr<ID3D12Resource> &out) -> HRESULT {
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			desc.Width = width;
			desc.Height = height;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.Format = format;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			desc.Flags = bind_flags;
			return device->CreateCommittedResource(
				&heap, D3D12_HEAP_FLAG_NONE, &desc, state, clear, IID_PPV_ARGS(&out));
		};
		hr = make_texture(
			DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
			D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, hudless);
		if (FAILED(hr))
			return fail("synthetic hudless texture failed", 13);
		hr = make_texture(
			DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE,
			D3D12_RESOURCE_STATE_COMMON, nullptr, depth);
		if (FAILED(hr))
			return fail("synthetic depth texture failed", 14);
		hr = make_texture(
			DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE,
			D3D12_RESOURCE_STATE_COMMON, nullptr, motion);
		if (FAILED(hr))
			return fail("synthetic motion texture failed", 15);
	}

	// RTV heap for the hidden display (+ synthetic hudless in non-IPC mode).
	D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
	heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
	heap_desc.NumDescriptors = ipc_mode ? 3u : 4u;
	ComPtr<ID3D12DescriptorHeap> rtv_heap;
	hr = device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&rtv_heap));
	if (FAILED(hr))
		return fail("RTV descriptor heap failed", 16);
	const UINT rtv_size = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
	D3D12_CPU_DESCRIPTOR_HANDLE rtv_start = rtv_heap->GetCPUDescriptorHandleForHeapStart();
	ComPtr<ID3D12Resource> backbuffers[3];
	for (UINT i = 0; i < 3; ++i)
	{
		hr = display->GetBuffer(i, IID_PPV_ARGS(&backbuffers[i]));
		if (FAILED(hr))
			return fail("display GetBuffer failed", 17);
		D3D12_CPU_DESCRIPTOR_HANDLE h = rtv_start;
		h.ptr += rtv_size * i;
		device->CreateRenderTargetView(backbuffers[i].Get(), nullptr, h);
	}
	D3D12_CPU_DESCRIPTOR_HANDLE hudless_rtv = rtv_start;
	if (!ipc_mode)
	{
		hudless_rtv.ptr += rtv_size * 3;
		device->CreateRenderTargetView(hudless.Get(), nullptr, hudless_rtv);
	}

	if (ipc_mode)
	{
		// Tell the client the private runtime/swapchain is ready, then wait for
		// it to duplicate the three input texture handles into this process.
		InterlockedExchange(&ipc_header->state, static_cast<LONG>(worker_ipc::kStateWorkerReady));
		log_line("IPC worker ready (pid=" + std::to_string(GetCurrentProcessId()) +
		         ", " + std::to_string(width) + "x" + std::to_string(height) +
		         "); waiting for duplicated input handles...");
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
		LONG state = worker_ipc::kStateInit;
		for (;;)
		{
			state = read_ipc_state(ipc_header);
			if (state == worker_ipc::kStateHandlesSet || state == worker_ipc::kStateError ||
			    state == worker_ipc::kStateStop)
				break;
			if (std::chrono::steady_clock::now() >= deadline)
				return fail("IPC worker timed out waiting for state 2 (handles)", 70);
			Sleep(1);
		}
		if (state != worker_ipc::kStateHandlesSet)
		{
			if (state == worker_ipc::kStateError)
			{
				log_line(std::string("IPC client reported error before handles: ") + ipc_header->error);
				return 71;
			}
			log_line("IPC worker saw stop before input handles were set");
			restore_worker_foreground();
			TerminateProcess(GetCurrentProcess(), 0);
		}
		MemoryBarrier();
		const HANDLE color_handle = ipc_header->color_handle;
		const HANDLE depth_handle = ipc_header->depth_handle;
		const HANDLE motion_handle = ipc_header->motion_handle;
		if (color_handle == nullptr || depth_handle == nullptr || motion_handle == nullptr)
			return fail("IPC input handles are null", 72);

		hr = device->OpenSharedHandle(color_handle, IID_PPV_ARGS(&hudless));
		if (FAILED(hr) || !hudless)
		{
			char msg[128];
			std::snprintf(msg, sizeof(msg), "OpenSharedHandle(color) failed 0x%08X",
			              static_cast<unsigned>(hr));
			return fail(msg, 73);
		}
		hr = device->OpenSharedHandle(depth_handle, IID_PPV_ARGS(&depth));
		if (FAILED(hr) || !depth)
		{
			char msg[128];
			std::snprintf(msg, sizeof(msg), "OpenSharedHandle(depth) failed 0x%08X",
			              static_cast<unsigned>(hr));
			return fail(msg, 74);
		}
		hr = device->OpenSharedHandle(motion_handle, IID_PPV_ARGS(&motion));
		if (FAILED(hr) || !motion)
		{
			char msg[128];
			std::snprintf(msg, sizeof(msg), "OpenSharedHandle(motion) failed 0x%08X",
			              static_cast<unsigned>(hr));
			return fail(msg, 75);
		}
		auto validate_opened = [&](ID3D12Resource *resource, DXGI_FORMAT expected,
		                           const char *name) -> bool {
			const D3D12_RESOURCE_DESC desc = resource->GetDesc();
			if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
			    desc.Width != width || desc.Height != height || desc.Format != expected)
			{
				char msg[224];
				std::snprintf(
					msg, sizeof(msg),
					"opened %s has dims=%llux%u format=%u, expected %ux%u format=%u",
					name, static_cast<unsigned long long>(desc.Width), desc.Height,
					static_cast<unsigned>(desc.Format), width, height, static_cast<unsigned>(expected));
				ipc_error = msg;
				return false;
			}
			return true;
		};
		if (!validate_opened(hudless.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, "color") ||
		    !validate_opened(depth.Get(), DXGI_FORMAT_R32_FLOAT, "depth") ||
		    !validate_opened(motion.Get(), DXGI_FORMAT_R16G16_FLOAT, "motion"))
			return fail(ipc_error, 76);

		input_readback_row_pitch =
			(width * 4u + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u) &
			~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1u);
		D3D12_HEAP_PROPERTIES rb_heap{};
		rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
		D3D12_RESOURCE_DESC rb_desc{};
		rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		// Default mode mirrors the whole input frame for hashing.  Fast mode
		// only needs one row (the center row) for the parity sanity check, so
		// the per-frame input readback drops from width*height*4 to ~row bytes.
		rb_desc.Width = static_cast<UINT64>(input_readback_row_pitch) *
		                (g_fast_mode.load(std::memory_order_relaxed) ? 1u : height);
		rb_desc.Height = 1;
		rb_desc.DepthOrArraySize = 1;
		rb_desc.MipLevels = 1;
		rb_desc.SampleDesc.Count = 1;
		rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		hr = device->CreateCommittedResource(
			&rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST,
			nullptr, IID_PPV_ARGS(&input_readback));
		if (FAILED(hr))
			return fail("input color readback resource failed", 77);
		InterlockedExchange(&ipc_header->state, static_cast<LONG>(worker_ipc::kStateRunning));
		log_line(std::string("IPC inputs opened (color/depth/motion); state=running; input_readback=") +
		         (g_fast_mode.load(std::memory_order_relaxed)
			          ? "center-row (" + std::to_string(input_readback_row_pitch) + " bytes)"
			          : "full-frame (" +
			                std::to_string(static_cast<std::uint64_t>(input_readback_row_pitch) * height) +
			                " bytes)") +
		         ".");
	}

	const bool focused = request_worker_foreground(hwnd);
	log_line(std::string("worker window focus: ") + (focused ? "acquired" : "NOT acquired (DLSS-G may refuse to generate)"));

	int frame = 0;
	LONG64 ipc_last_processed = 0;
	LONG64 ipc_target = 0;
	const auto start = std::chrono::steady_clock::now();

	for (;;)
	{
		if (ipc_mode)
		{
			const LONG state = read_ipc_state(ipc_header);
			if (state == worker_ipc::kStateStop)
				break;
			if (state == worker_ipc::kStateError)
			{
				log_line(std::string("IPC state=error: ") + ipc_header->error);
				break;
			}
			ipc_target = worker_ipc::ffxiv_fg_ipc_load_seq(&ipc_header->input_seq);
			if (ipc_target <= ipc_last_processed)
			{
				Sleep(1);
				continue;
			}
			frame = static_cast<int>(ipc_target - 1);
		}
		else
		{
			if (frame >= frames_to_run)
				break;
			if (frame > 0)
			{
				if (FAILED(wait_for_fence(fence.Get(), fence_event, fence_value)))
				{
					log_line("worker fence wait failed");
					break;
				}
			}
		}

		hr = allocator->Reset();
		if (FAILED(hr))
			return fail("main allocator reset failed", 80);
		hr = list->Reset(allocator.Get(), nullptr);
		if (FAILED(hr))
			return fail("main list reset failed", 81);

		const UINT index = display->GetCurrentBackBufferIndex();
		ID3D12Resource *backbuffer = backbuffers[index].Get();

		if (ipc_mode)
		{
			// The shared D3D11 color is the hudless input; mirror it into the
			// worker backbuffer (which DLSS-G tags as the real color).
			D3D12_RESOURCE_BARRIER to_copy{};
			to_copy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			to_copy.Transition.pResource = backbuffer;
			to_copy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
			to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
			list->ResourceBarrier(1, &to_copy);

			D3D12_TEXTURE_COPY_LOCATION src{};
			src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			src.pResource = hudless.Get();
			src.SubresourceIndex = 0;
			D3D12_TEXTURE_COPY_LOCATION dst_backbuffer{};
			dst_backbuffer.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dst_backbuffer.pResource = backbuffer;
			dst_backbuffer.SubresourceIndex = 0;
			list->CopyTextureRegion(&dst_backbuffer, 0, 0, 0, &src, nullptr);

			D3D12_TEXTURE_COPY_LOCATION dst_readback{};
			dst_readback.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			dst_readback.pResource = input_readback.Get();
			dst_readback.PlacedFootprint.Offset = 0;
			dst_readback.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			dst_readback.PlacedFootprint.Footprint.Depth = 1;
			dst_readback.PlacedFootprint.Footprint.RowPitch = input_readback_row_pitch;
			if (g_fast_mode.load(std::memory_order_relaxed))
			{
				// Fast mode: copy only the center row (for the parity sanity
				// check); the full-frame input copy/hash is gone.
				dst_readback.PlacedFootprint.Footprint.Width = width;
				dst_readback.PlacedFootprint.Footprint.Height = 1;
				D3D12_BOX center_row{};
				center_row.left = 0;
				center_row.top = height / 2;
				center_row.front = 0;
				center_row.right = width;
				center_row.bottom = height / 2 + 1;
				center_row.back = 1;
				list->CopyTextureRegion(&dst_readback, 0, 0, 0, &src, &center_row);
			}
			else
			{
				dst_readback.PlacedFootprint.Footprint.Width = width;
				dst_readback.PlacedFootprint.Footprint.Height = height;
				list->CopyTextureRegion(&dst_readback, 0, 0, 0, &src, nullptr);
			}

			to_copy.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
			to_copy.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
			list->ResourceBarrier(1, &to_copy);
		}
		else
		{
			D3D12_RESOURCE_BARRIER to_rt{};
			to_rt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			to_rt.Transition.pResource = backbuffer;
			to_rt.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			to_rt.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
			to_rt.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
			list->ResourceBarrier(1, &to_rt);
			const float color[4] = {
				0.15f + 0.25f * static_cast<float>(frame & 1), 0.12f, 0.28f, 1.0f};
			D3D12_CPU_DESCRIPTOR_HANDLE back_rtv = rtv_start;
			back_rtv.ptr += rtv_size * index;
			list->ClearRenderTargetView(back_rtv, color, 0, nullptr);
			list->ClearRenderTargetView(hudless_rtv, color, 0, nullptr);

			D3D12_RESOURCE_BARRIER to_present[2]{};
			to_present[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			to_present[0].Transition.pResource = backbuffer;
			to_present[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			to_present[0].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
			to_present[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
			list->ResourceBarrier(1, &to_present[0]);
			D3D12_RESOURCE_BARRIER hudless_to_common{};
			hudless_to_common.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			hudless_to_common.Transition.pResource = hudless.Get();
			hudless_to_common.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			hudless_to_common.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
			hudless_to_common.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
			list->ResourceBarrier(1, &hudless_to_common);
		}

		DlssgFrameInputs inputs{};
		inputs.depth = depth.Get();
		inputs.motion = motion.Get();
		inputs.hudless = hudless.Get();
		inputs.backbuffer = backbuffer;
		if (ipc_mode)
		{
			const worker_ipc::InputMetadata meta = ipc_header->input;
			std::memcpy(inputs.view, meta.view, sizeof(inputs.view));
			std::memcpy(inputs.projection, meta.projection, sizeof(inputs.projection));
			inputs.render_width = meta.render_width;
			inputs.render_height = meta.render_height;
			inputs.output_width = meta.output_width;
			inputs.output_height = meta.output_height;
			inputs.color_format = static_cast<DXGI_FORMAT>(meta.color_format);
			inputs.depth_format = static_cast<DXGI_FORMAT>(meta.depth_format);
			inputs.motion_format = static_cast<DXGI_FORMAT>(meta.motion_format);
			inputs.near_plane = meta.near_plane;
			inputs.far_plane = meta.far_plane;
			inputs.fov = meta.fov;
			inputs.aspect = meta.aspect;
			inputs.jitter_x = meta.jitter_x;
			inputs.jitter_y = meta.jitter_y;
			inputs.mvec_scale_x = meta.mvec_scale_x;
			inputs.mvec_scale_y = meta.mvec_scale_y;
			inputs.reset = meta.reset != 0;
			inputs.infinite = true;
			inputs.depth_inverted = true;
			inputs.enabled = true;
			inputs.frames_to_generate = 1;
			if (inputs.render_width == 0 || inputs.render_height == 0 ||
			    inputs.output_width == 0 || inputs.output_height == 0 ||
			    inputs.color_format == DXGI_FORMAT_UNKNOWN ||
			    inputs.depth_format == DXGI_FORMAT_UNKNOWN ||
			    inputs.motion_format == DXGI_FORMAT_UNKNOWN)
				return fail("IPC input metadata is incomplete", 82);
		}
		else
		{
			inputs.render_width = width;
			inputs.render_height = height;
			inputs.output_width = width;
			inputs.output_height = height;
			inputs.color_format = swap_desc.Format;
			inputs.depth_format = DXGI_FORMAT_R32_FLOAT;
			inputs.motion_format = DXGI_FORMAT_R16G16_FLOAT;
			for (int i = 0; i < 4; ++i)
			{
				inputs.view[i * 5] = 1.0f;
				inputs.projection[i * 5] = 1.0f;
			}
			inputs.projection[10] = 1.0f;
			inputs.projection[11] = -1.0f;
			inputs.projection[14] = 0.1f;
			inputs.near_plane = 0.1f;
			inputs.far_plane = 0.0f;
			inputs.fov = 1.0f;
			inputs.aspect = 16.0f / 9.0f;
			inputs.infinite = true;
			inputs.depth_inverted = true;
			inputs.jitter_x = 0.0f;
			inputs.jitter_y = 0.0f;
			inputs.mvec_scale_x = 1.0f / static_cast<float>(width);
			inputs.mvec_scale_y = 1.0f / static_cast<float>(height);
			inputs.reset = frame < 2;
			inputs.enabled = true;
			inputs.frames_to_generate = 1;
		}

		std::string prep_error;
		if (!host.prepare(list.Get(), inputs, prep_error))
		{
			if (ipc_mode)
				return fail("DLSS-G prepare failed: " + prep_error, 83);
			log_line("prepare failed: " + prep_error);
			break;
		}
		hr = list->Close();
		if (FAILED(hr))
			return fail("main list close failed", 84);
		ID3D12CommandList *lists[] = {list.Get()};
		queue->ExecuteCommandLists(1, lists);

		if (ipc_mode && !g_fast_mode.load(std::memory_order_relaxed))
		{
			// Default mode: complete the backbuffer copy + input readback copy,
			// then hash the real input color that this app frame is about to
			// submit.  Fast mode skips this whole input readback/hash stall.
			++fence_value;
			queue->Signal(fence.Get(), fence_value);
			if (FAILED(wait_for_fence(fence.Get(), fence_event, fence_value)))
				return fail("worker pre-present fence wait failed", 85);
			void *mapped = nullptr;
			if (FAILED(input_readback->Map(0, nullptr, &mapped)))
				return fail("input readback Map failed", 86);
			const std::uint64_t input_hash = fnv1a_rows(
				static_cast<const std::uint8_t *>(mapped), input_readback_row_pitch, width, height);
			const std::uint32_t hash_index =
				g_input_hash_serial.fetch_add(1, std::memory_order_acq_rel) % kRecentInputHashCount;
			g_recent_input_hashes[hash_index].store(input_hash, std::memory_order_release);
			input_readback->Unmap(0, nullptr);
		}

		host.before_present_marker();
		hr = display->Present(0, 0);
		if (FAILED(hr))
		{
			char msg[128];
			std::snprintf(msg, sizeof(msg), "display Present failed 0x%08X", static_cast<unsigned>(hr));
			if (ipc_mode)
				return fail(msg, 87);
			log_line(msg);
			break;
		}
		std::string after_error;
		if (!host.after_present(queue.Get(), after_error))
		{
			if (ipc_mode)
				return fail("after_present failed: " + after_error, 88);
			log_line("after_present failed: " + after_error);
			break;
		}
		++fence_value;
		queue->Signal(fence.Get(), fence_value);

		if (ipc_mode)
		{
			if (FAILED(wait_for_fence(fence.Get(), fence_event, fence_value)))
				return fail("worker post-present fence wait failed", 89);
			if (g_fast_mode.load(std::memory_order_relaxed))
			{
				// Fast mode: sample the real input's center pixel from the
				// single-row readback into the recent-input ring.  This reuses
				// the post-present fence wait, so it adds no extra GPU stall.
				void *mapped = nullptr;
				if (SUCCEEDED(input_readback->Map(0, nullptr, &mapped)))
				{
					const std::uint8_t *row = static_cast<const std::uint8_t *>(mapped);
					const std::size_t offset = static_cast<std::size_t>(width / 2) * 4u;
					const std::uint32_t packed =
						static_cast<std::uint32_t>(row[offset + 0]) |
						(static_cast<std::uint32_t>(row[offset + 1]) << 8) |
						(static_cast<std::uint32_t>(row[offset + 2]) << 16) |
						(static_cast<std::uint32_t>(row[offset + 3]) << 24);
					const std::uint32_t center_slot =
						g_input_center_serial.fetch_add(1, std::memory_order_acq_rel) %
						kRecentInputCenterCount;
					g_recent_input_centers[center_slot].store(packed, std::memory_order_release);
					if (frame < 3)
					{
						log_line("ipc fast input center sample frame=" + std::to_string(frame) +
						         " center=" + std::to_string(row[offset + 0]) + "," +
						         std::to_string(row[offset + 1]) + "," +
						         std::to_string(row[offset + 2]) + "," +
						         std::to_string(row[offset + 3]));
					}
					input_readback->Unmap(0, nullptr);
				}
				else
				{
					static std::atomic<bool> sample_map_failed{false};
					if (!sample_map_failed.exchange(true))
						log_line("ipc fast warning: input center-row readback Map failed; parity cross-check disabled");
				}
			}
			ipc_last_processed = ipc_target;
			worker_ipc::ffxiv_fg_ipc_store_seq(&ipc_header->processed_seq, ipc_target);
			if ((frame % 10) == 0 || frame == 0)
			{
				log_line("ipc app frame " + std::to_string(frame) + " processed_seq=" +
				         std::to_string(ipc_target) + " native_presents=" +
				         std::to_string(g_native_presents.load()));
			}
		}
		else
		{
			if ((frame % 30) == 0 || frame == frames_to_run - 1)
			{
				const DlssgHostStatus st = host.status();
				log_line("frame " + std::to_string(frame) + " status=" +
				         std::to_string(st.last_status) + " presented=" +
				         std::to_string(st.last_frames_presented) + " max=" +
				         std::to_string(st.max_frames_to_generate));
			}
			const auto target = start + std::chrono::microseconds(16667 * (frame + 1));
			std::this_thread::sleep_until(target);
		}
		++frame;
	}

	if (!ipc_mode)
		wait_for_fence(fence.Get(), fence_event, fence_value);
	restore_worker_foreground();

	if (ipc_mode)
	{
		const DlssgHostStatus st = host.status();
		const unsigned published = g_ipc_published.load();
		const unsigned generated = g_ipc_generated.load();
		const bool fast = g_fast_mode.load(std::memory_order_relaxed);
		char msg[384];
		if (fast)
		{
			std::snprintf(
				msg, sizeof(msg),
				"worker IPC done: mode=fast produced=%u generated=%u real=0 native_presents=%u skipped_warmup=%u skipped_real=%u fast_center_matches=%u/%u status=%u presented=%u requested=%lld",
				published, generated, g_native_presents.load(), g_fast_warmup_skipped.load(),
				g_fast_real_skipped.load(), g_fast_center_matches.load(),
				g_fast_center_compared.load(), st.last_status, st.last_frames_presented,
				static_cast<long long>(ipc_last_processed));
		}
		else
		{
			std::snprintf(
				msg, sizeof(msg),
				"worker IPC done: produced=%u generated=%u real=%u native_presents=%u status=%u presented=%u requested=%lld",
				published, generated, published - generated, g_native_presents.load(), st.last_status,
				st.last_frames_presented, static_cast<long long>(ipc_last_processed));
		}
		log_line(msg);
		if (fast)
		{
			const unsigned compared = g_fast_center_compared.load();
			const unsigned matches = g_fast_center_matches.load();
			if (matches > 0 && compared > 0)
				log_line("ipc fast parity warning: " + std::to_string(matches) + "/" +
				         std::to_string(compared) +
				         " generated-ordinal captures matched a recent real input center; native Present order may have shifted");
			if (published == 0)
				log_line("ipc fast warning: no generated frames were published");
		}
	}
	else
	{
		const DlssgHostStatus st = host.status();
		log_line("worker done: status=" + std::to_string(st.last_status) +
		         " presented=" + std::to_string(st.last_frames_presented) +
		         " native_presents=" + std::to_string(g_native_presents.load()));
	}
	// The worker is a short-lived probe; avoid a potentially hanging shutdown.
	TerminateProcess(GetCurrentProcess(), 0);
}
