// Lightweight no-swapchain-ownership mode for the out-of-process DLSS-G route.
//
// ReShade's DXGISwapChain proxy calls the native IDXGISwapChain underneath it
// after it has rendered all effects and Lightwarden has finished its stages.
// Hooking that native Present gives us the final game image without replacing
// the swapchain, without touching ReShade's runtime and without loading
// Streamline or touching NGX in the game process.
//
// The helper process FFXIVFrameGenWorker.exe runs private Streamline DLSS-G
// with its own D3D12 device. The add-on shares the final color/depth/motion
// through D3D11 NT shared textures, hands frames over through a named mapping
// (worker_ipc.hpp), and appends the generated frames after the real Present.

#include "ffxiv_framegen/external_fg.hpp"
#include "ffxiv_framegen/camera_provider.hpp"
#include "ffxiv_framegen/log.hpp"
#include "ffxiv_framegen/nr_bridge.hpp"
#include "ffxiv_framegen/worker_ipc.hpp"

#include <dxgi1_4.h>
#include <d3d11.h>
#include <wrl/client.h>
#include <MinHook.h>
#include <sddl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace ffxiv_framegen
{
	namespace
	{
		using FnPresent = HRESULT(STDMETHODCALLTYPE *)(IDXGISwapChain *, UINT, UINT);
		using FnPresent1 = HRESULT(STDMETHODCALLTYPE *)(
			IDXGISwapChain1 *, UINT, UINT, const DXGI_PRESENT_PARAMETERS *);
		namespace ipc = worker_ipc;

		std::mutex g_mutex;
		bool g_enabled = false;
		bool g_synthetic = false;
		std::wstring g_runtime_dir;
		std::atomic<IDXGISwapChain *> g_native{nullptr};
		std::atomic<bool> g_hooks_ready{false};
		FnPresent g_orig_present = nullptr;
		FnPresent1 g_orig_present1 = nullptr;
		ComPtr<ID3D11Device> g_device;
		ComPtr<ID3D11DeviceContext> g_context;
		std::atomic<unsigned> g_native_presents{0};
		std::atomic<unsigned> g_hook_hits{0};
		std::atomic<bool> g_logged_observe{false};
		std::atomic<bool> g_logged_insert{false};

		// ---- out-of-process worker session ---------------------------------
		HANDLE g_mapping_handle = nullptr;
		HANDLE g_worker_process = nullptr;
		DWORD g_worker_pid = 0;
		ipc::Header *g_ipc = nullptr;
		std::uint8_t *g_ipc_view = nullptr;
		UINT g_width = 0;
		UINT g_height = 0;
		ComPtr<ID3D11Texture2D> g_shared_color;
		ComPtr<ID3D11Texture2D> g_shared_depth;
		ComPtr<ID3D11Texture2D> g_shared_motion;
		ComPtr<ID3D11Texture2D> g_saved_real;
		ComPtr<ID3D11Query> g_submit_query;
		ComPtr<ID3D11RenderTargetView> g_syn_color_rtv;
		ComPtr<ID3D11RenderTargetView> g_syn_depth_rtv;
		ComPtr<ID3D11RenderTargetView> g_syn_motion_rtv;
		unsigned g_syn_frame = 0;
		LONG64 g_submitted_seq = 0;
		LONG64 g_next_output = 1;
		bool g_have_input = false;
		UINT g_last_render_w = 0;
		UINT g_last_render_h = 0;
		std::vector<std::uint8_t> g_pending_pixels;
		bool g_pending_generated = false;
		bool g_logged_generated_append = false;
		bool g_logged_input_wait = false;
		bool g_logged_bridge_missing = false;
		unsigned g_submit_failure_streak = 0;
		std::atomic<bool> g_ipc_session_active{false};

		std::wstring quote_arg(const std::wstring &arg)
		{
			std::wstring out = L"\"";
			std::size_t backslashes = 0;
			for (wchar_t ch : arg)
			{
				if (ch == L'\\')
				{
					++backslashes;
					continue;
				}
				if (ch == L'"')
				{
					out.append(backslashes * 2 + 1, L'\\');
					out.push_back(L'"');
					backslashes = 0;
					continue;
				}
				out.append(backslashes, L'\\');
				backslashes = 0;
				out.push_back(ch);
			}
			out.append(backslashes * 2, L'\\');
			out.push_back(L'"');
			return out;
		}

		LONG read_ipc_state(const ipc::Header *header)
		{
			return InterlockedCompareExchange(
				const_cast<volatile LONG *>(&header->state), 0, 0);
		}

		bool wait_for_ipc_state(
			ipc::Header *header, HANDLE process, LONG wanted, int timeout_ms, std::string &error)
		{
			const auto deadline =
				std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
			for (;;)
			{
				const LONG state = read_ipc_state(header);
				if (state == wanted)
					return true;
				if (state == ipc::kStateError)
				{
					error = "worker state=error: " + std::string(header->error);
					return false;
				}
				if (state == ipc::kStateStop)
				{
					error = "worker left state=stop while waiting for " + std::to_string(wanted);
					return false;
				}
				if (process != nullptr && WaitForSingleObject(process, 0) == WAIT_OBJECT_0)
				{
					DWORD code = 0;
					GetExitCodeProcess(process, &code);
					error = "worker exited with code " + std::to_string(code);
					return false;
				}
				if (std::chrono::steady_clock::now() >= deadline)
				{
					error = "timed out waiting for worker state " + std::to_string(wanted);
					return false;
				}
				Sleep(1);
			}
		}

		HRESULT make_shared_texture(
			DXGI_FORMAT format, UINT width, UINT height, ComPtr<ID3D11Texture2D> &texture,
			HANDLE &shared_handle)
		{
			shared_handle = nullptr;
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = width;
			desc.Height = height;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = format;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			desc.CPUAccessFlags = 0;
			desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
			HRESULT hr = g_device->CreateTexture2D(&desc, nullptr, &texture);
			if (FAILED(hr))
				return hr;
			ComPtr<IDXGIResource1> resource;
			hr = texture.As(&resource);
			if (FAILED(hr))
				return hr;
			return resource->CreateSharedHandle(
				nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
				&shared_handle);
		}

		void close_worker_session(bool terminate)
		{
			g_ipc_session_active.store(false);
			HANDLE local_handles[3]{};
			(void)local_handles;
			if (g_ipc != nullptr)
			{
				if (read_ipc_state(g_ipc) != ipc::kStateStop &&
				    read_ipc_state(g_ipc) != ipc::kStateError)
					InterlockedExchange(&g_ipc->state, static_cast<LONG>(ipc::kStateStop));
				if (g_worker_process != nullptr &&
				    WaitForSingleObject(g_worker_process, 800) != WAIT_OBJECT_0)
				{
					if (terminate)
					{
						TerminateProcess(g_worker_process, 0);
						WaitForSingleObject(g_worker_process, 500);
					}
				}
			}
			if (g_worker_process != nullptr)
			{
				CloseHandle(g_worker_process);
				g_worker_process = nullptr;
			}
			g_worker_pid = 0;
			g_ipc = nullptr;
			if (g_ipc_view != nullptr)
			{
				UnmapViewOfFile(g_ipc_view);
				g_ipc_view = nullptr;
			}
			if (g_mapping_handle != nullptr)
			{
				CloseHandle(g_mapping_handle);
				g_mapping_handle = nullptr;
			}
			g_shared_color.Reset();
			g_shared_depth.Reset();
			g_shared_motion.Reset();
			g_saved_real.Reset();
			g_submit_query.Reset();
			g_syn_color_rtv.Reset();
			g_syn_depth_rtv.Reset();
			g_syn_motion_rtv.Reset();
			g_syn_frame = 0;
			g_submitted_seq = 0;
			g_next_output = 1;
			g_have_input = false;
			g_last_render_w = 0;
			g_last_render_h = 0;
			g_pending_pixels.clear();
			g_pending_generated = false;
			g_logged_input_wait = false;
			g_logged_bridge_missing = false;
			g_submit_failure_streak = 0;
			g_logged_generated_append = false;
		}

		bool start_worker_session(IDXGISwapChain *native)
		{
			if (g_ipc != nullptr || !g_enabled || !g_device || !g_context)
				return false;
			// RTSS/MSI Afterburner's D3D11/DXGI hook is known to stop the
			// native Present hook from seeing frames after the first call. This
			// was observed in-game: with RTSS loaded only one Present reached
			// the hook and the worker stayed idle; after fully exiting RTSS and
			// MSI Afterburner the same build worked normally. Do not leave the
			// user wondering why nothing happens.
			if (GetModuleHandleW(L"RTSSHooks64.dll") != nullptr ||
			    GetModuleHandleW(L"RTSSHooks.dll") != nullptr ||
			    GetModuleHandleW(L"RTSSHooksLoader64.dll") != nullptr)
			{
				log_error("External FG: RTSS/MSI Afterburner hooks are injected into ffxiv_dx11.exe. "
				          "They bypass the native Present hook after the first frame; fully exit RTSS and "
				          "MSI Afterburner (including the overlay) and restart the game.");
				return false;
			}
			DXGI_SWAP_CHAIN_DESC native_desc{};
			if (FAILED(native->GetDesc(&native_desc)) || native_desc.BufferDesc.Width < 16 ||
			    native_desc.BufferDesc.Height < 16)
				return false;
			const UINT width = native_desc.BufferDesc.Width;
			const UINT height = native_desc.BufferDesc.Height;
			// The worker's IPC pixel ring is tightly packed R8G8B8A8. Other
			// formats (HDR10/FP16) need a conversion and are not supported yet.
			if (native_desc.BufferDesc.Format != DXGI_FORMAT_R8G8B8A8_UNORM)
			{
				static std::atomic<bool> logged{false};
				if (!logged.exchange(true))
					log_warn("External FG: worker is disabled for this swapchain format (only R8G8B8A8_UNORM is wired).");
				return false;
			}
			if (g_runtime_dir.empty())
				return false;
			const std::filesystem::path runtime(g_runtime_dir);
			const std::filesystem::path game_dir = runtime.parent_path();
			// Keep the worker in its own subfolder: placing it directly beside
			// ffxiv_dx11.exe would make Windows load the game's ReShade dxgi.dll
			// into the worker process, dragging ReShade/add-ons and this very
			// add-on into the separate NGX domain we are trying to isolate.
			const std::filesystem::path worker_dir = game_dir / L"FFXIVFrameGenWorker";
			const std::filesystem::path worker_exe = worker_dir / L"FFXIVFrameGenWorker.exe";
			if (!std::filesystem::is_regular_file(worker_exe))
			{
				// Self-heal the common install mistake: the worker was copied
				// directly beside ffxiv_dx11.exe, where Windows would load the
				// game's ReShade dxgi.dll into it. The game process can write its
				// own folder (the add-on log is written there), so copy the exe
				// into the isolated subfolder before launching it.
				const std::filesystem::path root_worker = game_dir / L"FFXIVFrameGenWorker.exe";
				if (std::filesystem::is_regular_file(root_worker))
				{
					std::error_code ec;
					std::filesystem::create_directories(worker_dir, ec);
					if (CopyFileW(root_worker.c_str(), worker_exe.c_str(), TRUE))
						log_info("External FG: copied misplaced game-root worker into FFXIVFrameGenWorker\\.");
					else
						log_warn("External FG: could not copy root worker into FFXIVFrameGenWorker\\ (error " +
						         std::to_string(GetLastError()) + ")");
				}
			}
			if (!std::filesystem::is_regular_file(worker_exe))
			{
				static std::atomic<bool> logged{false};
				if (!logged.exchange(true))
					log_warn("External FG: worker executable not found: " +
					         worker_exe.string());
				return false;
			}

			HANDLE shared_color_handle = nullptr;
			HANDLE shared_depth_handle = nullptr;
			HANDLE shared_motion_handle = nullptr;
			HRESULT hr = make_shared_texture(
				DXGI_FORMAT_R8G8B8A8_UNORM, width, height, g_shared_color, shared_color_handle);
			if (SUCCEEDED(hr))
				hr = make_shared_texture(
					DXGI_FORMAT_R32_FLOAT, width, height, g_shared_depth, shared_depth_handle);
			if (SUCCEEDED(hr))
				hr = make_shared_texture(
					DXGI_FORMAT_R16G16_FLOAT, width, height, g_shared_motion, shared_motion_handle);
			if (FAILED(hr))
			{
				log_error("External FG: shared input texture creation failed 0x" +
				          std::to_string(static_cast<unsigned>(hr)));
				if (shared_color_handle) CloseHandle(shared_color_handle);
				if (shared_depth_handle) CloseHandle(shared_depth_handle);
				if (shared_motion_handle) CloseHandle(shared_motion_handle);
				close_worker_session(true);
				return false;
			}
			{
				D3D11_TEXTURE2D_DESC saved_desc{};
				saved_desc.Width = width;
				saved_desc.Height = height;
				saved_desc.MipLevels = 1;
				saved_desc.ArraySize = 1;
				saved_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				saved_desc.SampleDesc.Count = 1;
				saved_desc.Usage = D3D11_USAGE_DEFAULT;
				hr = g_device->CreateTexture2D(&saved_desc, nullptr, &g_saved_real);
				if (FAILED(hr))
				{
					log_error("External FG: saved-real texture creation failed");
					CloseHandle(shared_color_handle);
					CloseHandle(shared_depth_handle);
					CloseHandle(shared_motion_handle);
					close_worker_session(true);
					return false;
				}
			}
			D3D11_QUERY_DESC query_desc{};
			query_desc.Query = D3D11_QUERY_EVENT;
			hr = g_device->CreateQuery(&query_desc, &g_submit_query);
			if (FAILED(hr))
			{
				log_error("External FG: D3D11 event query creation failed");
				CloseHandle(shared_color_handle);
				CloseHandle(shared_depth_handle);
				CloseHandle(shared_motion_handle);
				close_worker_session(true);
				return false;
			}

			static std::atomic<unsigned long> mapping_counter{0};
			const std::wstring mapping_name =
				L"Local\\FFXIVFrameGenWorkerIPC-" + std::to_wstring(GetCurrentProcessId()) +
				L"-" + std::to_wstring(++mapping_counter);
			const std::size_t mapping_size = ipc::ffxiv_fg_ipc_mapping_size(width, height);
			// The worker may be started with a different effective token in
			// practice even though it is our child (Access denied was observed
			// on OpenFileMapping in-game). Give the local named mapping an
			// explicit DACL so sharing does not depend on the inherited default
			// DACL. It is still a Local\ object confined to this logon session.
			SECURITY_ATTRIBUTES mapping_security{};
			mapping_security.nLength = sizeof(mapping_security);
			PSECURITY_DESCRIPTOR mapping_sd = nullptr;
			if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
			        L"D:P(A;;GA;;;WD)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &mapping_sd, nullptr))
			{
				mapping_security.lpSecurityDescriptor = mapping_sd;
			}
			g_mapping_handle = CreateFileMappingW(
				INVALID_HANDLE_VALUE, &mapping_security, PAGE_READWRITE,
				static_cast<DWORD>(static_cast<std::uint64_t>(mapping_size) >> 32),
				static_cast<DWORD>(static_cast<std::uint64_t>(mapping_size) & 0xffffffffu),
				mapping_name.c_str());
			if (mapping_sd != nullptr)
				LocalFree(mapping_sd);
			if (g_mapping_handle == nullptr)
			{
				log_error("External FG: CreateFileMappingW failed: " +
				          std::to_string(GetLastError()));
				CloseHandle(shared_color_handle);
				CloseHandle(shared_depth_handle);
				CloseHandle(shared_motion_handle);
				close_worker_session(true);
				return false;
			}
			log_info("External FG: IPC mapping " +
			         std::filesystem::path(mapping_name).string() + " created" +
			         (mapping_security.lpSecurityDescriptor != nullptr ? " with explicit DACL" : " with default DACL"));
			g_ipc_view = static_cast<std::uint8_t *>(MapViewOfFile(
				g_mapping_handle, FILE_MAP_ALL_ACCESS, 0, 0, mapping_size));
			if (g_ipc_view == nullptr)
			{
				log_error("External FG: MapViewOfFile failed");
				CloseHandle(shared_color_handle);
				CloseHandle(shared_depth_handle);
				CloseHandle(shared_motion_handle);
				close_worker_session(true);
				return false;
			}
			std::memset(g_ipc_view, 0, mapping_size);
			g_ipc = reinterpret_cast<ipc::Header *>(g_ipc_view);
			g_ipc->magic = ipc::kMagic;
			g_ipc->version = ipc::kVersion;
			g_ipc->header_size = static_cast<std::uint32_t>(sizeof(ipc::Header));
			g_ipc->client_pid = GetCurrentProcessId();
			g_ipc->width = width;
			g_ipc->height = height;
			// Opt-in worker fast mode (see worker_ipc.hpp): publish only generated
			// frames, using the observed steady native-Present order, so the worker
			// does not read back/hash/copy real frames. An old worker ignores this.
			g_ipc->reserved0 = 1;
			InterlockedExchange(&g_ipc->state, static_cast<LONG>(ipc::kStateInit));

			const std::wstring log_path = (game_dir / L"FFXIVFrameGenWorker.log").wstring();
			const std::wstring command_line =
				quote_arg(worker_exe.wstring()) + L" --ipc " + quote_arg(mapping_name) + L" " +
				quote_arg(g_runtime_dir) + L" " + quote_arg(log_path);
			std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
			mutable_command.push_back(L'\0');
			STARTUPINFOW startup{};
			startup.cb = sizeof(startup);
			PROCESS_INFORMATION process_info{};
			if (!CreateProcessW(
					worker_exe.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
					CREATE_NO_WINDOW, nullptr, worker_dir.c_str(), &startup, &process_info))
			{
				const DWORD le = GetLastError();
				log_error("External FG: CreateProcessW(worker) failed: " + std::to_string(le));
				CloseHandle(shared_color_handle);
				CloseHandle(shared_depth_handle);
				CloseHandle(shared_motion_handle);
				close_worker_session(true);
				return false;
			}
			g_worker_process = process_info.hProcess;
			g_worker_pid = process_info.dwProcessId;
			CloseHandle(process_info.hThread);

			std::string error;
			if (!wait_for_ipc_state(g_ipc, g_worker_process, ipc::kStateWorkerReady, 20000, error))
			{
				log_error("External FG: worker startup failed: " + error);
				CloseHandle(shared_color_handle);
				CloseHandle(shared_depth_handle);
				CloseHandle(shared_motion_handle);
				close_worker_session(true);
				return false;
			}
			HANDLE dup_target = OpenProcess(
				PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
				g_ipc->worker_pid);
			if (dup_target == nullptr)
			{
				log_error("External FG: OpenProcess(worker, PROCESS_DUP_HANDLE) failed: " +
				          std::to_string(GetLastError()));
				CloseHandle(shared_color_handle);
				CloseHandle(shared_depth_handle);
				CloseHandle(shared_motion_handle);
				close_worker_session(true);
				return false;
			}
			HANDLE remote_color = nullptr;
			HANDLE remote_depth = nullptr;
			HANDLE remote_motion = nullptr;
			const bool duplicated =
				DuplicateHandle(GetCurrentProcess(), shared_color_handle, dup_target,
				                &remote_color, 0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE &&
				DuplicateHandle(GetCurrentProcess(), shared_depth_handle, dup_target,
				                &remote_depth, 0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE &&
				DuplicateHandle(GetCurrentProcess(), shared_motion_handle, dup_target,
				                &remote_motion, 0, FALSE, DUPLICATE_SAME_ACCESS) != FALSE;
			CloseHandle(dup_target);
			CloseHandle(shared_color_handle);
			CloseHandle(shared_depth_handle);
			CloseHandle(shared_motion_handle);
			if (!duplicated)
			{
				log_error("External FG: DuplicateHandle(input textures) failed: " +
				          std::to_string(GetLastError()));
				close_worker_session(true);
				return false;
			}
			g_ipc->color_handle = remote_color;
			g_ipc->depth_handle = remote_depth;
			g_ipc->motion_handle = remote_motion;
			MemoryBarrier();
			InterlockedExchange(&g_ipc->state, static_cast<LONG>(ipc::kStateHandlesSet));
			if (!wait_for_ipc_state(g_ipc, g_worker_process, ipc::kStateRunning, 20000, error))
			{
				log_error("External FG: worker did not open shared inputs: " + error);
				close_worker_session(true);
				return false;
			}
			g_width = width;
			g_height = height;
			g_ipc_session_active.store(true);
			log_info("External FG worker running: " + std::to_string(width) + "x" +
			         std::to_string(height) + ", pid=" + std::to_string(g_worker_pid));
			return true;
		}

		bool wait_for_submit_copies()
		{
			if (!g_submit_query || !g_context)
				return false;
			g_context->End(g_submit_query.Get());
			g_context->Flush();
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
			for (;;)
			{
				const HRESULT result = g_context->GetData(g_submit_query.Get(), nullptr, 0, 0);
				if (result == S_OK)
					return true;
				if (result != S_FALSE)
					return false;
				if (std::chrono::steady_clock::now() >= deadline)
					return false;
				Sleep(0);
			}
		}

		bool submit_input_frame(IDXGISwapChain *self, LONG64 &out_seq)
		{
			out_seq = 0;
			if (!g_ipc_session_active.load() || g_ipc == nullptr)
				return false;
			ComPtr<IDXGISwapChain3> sc3;
			if (FAILED(self->QueryInterface(IID_PPV_ARGS(&sc3))))
				return false;
			const UINT index = sc3->GetCurrentBackBufferIndex();
			ComPtr<ID3D11Texture2D> backbuffer;
			if (FAILED(self->GetBuffer(index, IID_PPV_ARGS(&backbuffer))))
				return false;
			// Keep the real frame while the worker runs. If a generated frame is
			// ready in time it is shown first (between the previous and current
			// real frames) and this saved copy is presented afterward.
			if (g_saved_real)
				g_context->CopyResource(g_saved_real.Get(), backbuffer.Get());
			if (g_synthetic)
			{
				// Full addon->worker->addon integration test, using the same
				// alternating synthetic colors as the standalone IPC probe.
				if (!g_syn_color_rtv)
				{
					if (FAILED(g_device->CreateRenderTargetView(g_shared_color.Get(), nullptr, &g_syn_color_rtv)) ||
					    FAILED(g_device->CreateRenderTargetView(g_shared_depth.Get(), nullptr, &g_syn_depth_rtv)) ||
					    FAILED(g_device->CreateRenderTargetView(g_shared_motion.Get(), nullptr, &g_syn_motion_rtv)))
						return false;
				}
				const float cc[4] = {(g_syn_frame & 1u) ? 0.4f : 0.15f, 0.12f, 0.28f, 1.0f};
				const float dc[4] = {0.5f, 0.0f, 0.0f, 0.0f};
				const float mc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
				g_context->ClearRenderTargetView(g_syn_color_rtv.Get(), cc);
				g_context->ClearRenderTargetView(g_syn_depth_rtv.Get(), dc);
				g_context->ClearRenderTargetView(g_syn_motion_rtv.Get(), mc);
				if (!wait_for_submit_copies())
					return false;
				ipc::InputMetadata &m = g_ipc->input;
				std::memset(&m, 0, sizeof(m));
				for (int i = 0; i < 4; ++i)
				{
					m.view[i * 5] = 1.0f;
					m.projection[i * 5] = 1.0f;
				}
				m.projection[10] = 1.0f;
				m.projection[11] = -1.0f;
				m.projection[14] = 0.1f;
				m.near_plane = 0.1f;
				m.far_plane = 0.0f;
				m.fov = 1.0f;
				m.aspect = static_cast<float>(g_width) / static_cast<float>(g_height);
				m.mvec_scale_x = 1.0f / static_cast<float>(g_width);
				m.mvec_scale_y = 1.0f / static_cast<float>(g_height);
				m.render_width = g_width;
				m.render_height = g_height;
				m.output_width = g_width;
				m.output_height = g_height;
				m.color_format = static_cast<std::uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
				m.depth_format = static_cast<std::uint32_t>(DXGI_FORMAT_R32_FLOAT);
				m.motion_format = static_cast<std::uint32_t>(DXGI_FORMAT_R16G16_FLOAT);
				m.reset = g_syn_frame < 2 ? 1u : 0u;
				++g_submitted_seq;
				out_seq = g_submitted_seq;
				++g_syn_frame;
				MemoryBarrier();
				ipc::ffxiv_fg_ipc_store_seq(&g_ipc->input_seq, g_submitted_seq);
				return true;
			}
			g_context->CopyResource(g_shared_color.Get(), backbuffer.Get());

			NrBridgeFrame frame;
			std::string bridge_error;
			if (!query_nr_bridge_frame(frame, bridge_error) || !frame.depth || !frame.motion ||
			    frame.depth_is_placeholder != 0)
			{
				++g_submit_failure_streak;
				if (g_submit_failure_streak == 1 || (g_submit_failure_streak % 120) == 0)
				{
					log_warn("External FG submit skipped (" + std::to_string(g_submit_failure_streak) +
					         ", bridge): " +
					         (bridge_error.empty() ? "depth/motion handles unavailable" : bridge_error));
				}
				return false;
			}
			CameraSample camera;
			std::string camera_error;
			if (!read_ffxiv_camera(camera, camera_error))
			{
				++g_submit_failure_streak;
				if (g_submit_failure_streak == 1 || (g_submit_failure_streak % 120) == 0)
				{
					log_warn("External FG submit skipped (" + std::to_string(g_submit_failure_streak) +
					         ", camera): " + camera_error);
				}
				return false;
			}
			D3D11_TEXTURE2D_DESC dd{};
			D3D11_TEXTURE2D_DESC md{};
			frame.depth->GetDesc(&dd);
			frame.motion->GetDesc(&md);
			if (dd.Width != g_width || dd.Height != g_height || dd.Format != DXGI_FORMAT_R32_FLOAT ||
			    md.Width != g_width || md.Height != g_height || md.Format != DXGI_FORMAT_R16G16_FLOAT)
			{
				++g_submit_failure_streak;
				if (g_submit_failure_streak == 1 || (g_submit_failure_streak % 120) == 0)
				{
					log_warn("External FG submit skipped (" + std::to_string(g_submit_failure_streak) +
					         ", bridge dims): depth " + std::to_string(dd.Width) + "x" +
					         std::to_string(dd.Height) + " fmt=" + std::to_string(static_cast<unsigned>(dd.Format)) +
					         ", motion " + std::to_string(md.Width) + "x" + std::to_string(md.Height) +
					         " fmt=" + std::to_string(static_cast<unsigned>(md.Format)) + "; expected " +
					         std::to_string(g_width) + "x" + std::to_string(g_height) +
					         " R32_FLOAT/R16G16_FLOAT");
				}
				return false;
			}
			g_context->CopyResource(g_shared_depth.Get(), frame.depth.Get());
			g_context->CopyResource(g_shared_motion.Get(), frame.motion.Get());
			if (!wait_for_submit_copies())
			{
				++g_submit_failure_streak;
				if (g_submit_failure_streak == 1 || (g_submit_failure_streak % 120) == 0)
					log_warn("External FG submit skipped (" + std::to_string(g_submit_failure_streak) +
					         ", copy wait): D3D11 shared-input copy did not complete");
				return false;
			}
			if (g_submit_failure_streak != 0)
			{
				log_info("External FG submit recovered after " +
				         std::to_string(g_submit_failure_streak) + " skipped frames; input " +
				         std::to_string(g_submitted_seq + 1) + " going to worker (" +
				         std::to_string(frame.frame_id) + ").");
				g_submit_failure_streak = 0;
			}
			ipc::InputMetadata &m = g_ipc->input;
			std::memcpy(m.view, camera.view.data(), sizeof(m.view));
			std::memcpy(m.projection, camera.projection.data(), sizeof(m.projection));
			m.near_plane = camera.near_plane;
			m.far_plane = camera.far_plane;
			m.fov = camera.fov;
			m.aspect = camera.aspect;
			m.jitter_x = frame.jitter_x;
			m.jitter_y = frame.jitter_y;
			m.mvec_scale_x = 1.0f / static_cast<float>(frame.depth_width);
			m.mvec_scale_y = 1.0f / static_cast<float>(frame.depth_height);
			m.render_width = frame.depth_width;
			m.render_height = frame.depth_height;
			m.output_width = g_width;
			m.output_height = g_height;
			m.color_format = static_cast<std::uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
			m.depth_format = static_cast<std::uint32_t>(DXGI_FORMAT_R32_FLOAT);
			m.motion_format = static_cast<std::uint32_t>(DXGI_FORMAT_R16G16_FLOAT);
			m.reset = (frame.reset != 0 || !g_have_input || g_last_render_w != m.render_width ||
			           g_last_render_h != m.render_height) ? 1u : 0u;
			g_last_render_w = m.render_width;
			g_last_render_h = m.render_height;
			g_have_input = true;
			g_logged_bridge_missing = false;
			++g_submitted_seq;
			out_seq = g_submitted_seq;
			MemoryBarrier();
			ipc::ffxiv_fg_ipc_store_seq(&g_ipc->input_seq, g_submitted_seq);
			return true;
		}

		bool harvest_worker_outputs(bool capture_generated)
		{
			if (g_ipc == nullptr)
				return false;
			bool got_generated = false;
			const LONG64 produced = ipc::ffxiv_fg_ipc_load_seq(&g_ipc->produced_seq);
			while (g_next_output <= produced)
			{
				const LONG64 seq = g_next_output;
				const std::size_t slot_index =
					static_cast<std::size_t>((seq - 1) % ipc::kOutputSlotCount);
				ipc::OutputSlotMeta &slot = g_ipc->slots[slot_index];
				if (ipc::ffxiv_fg_ipc_load_seq(&slot.seq) != seq)
					break;
				if (capture_generated && slot.is_generated != 0 && seq > 8 && slot.width == g_width &&
				    slot.height == g_height)
				{
					const std::uint8_t *pixels = ipc::ffxiv_fg_ipc_slot_pixels(g_ipc, seq);
					const std::size_t bytes = static_cast<std::size_t>(g_width) * g_height * 4u;
					g_pending_pixels.assign(pixels, pixels + bytes);
					g_pending_generated = true;
					got_generated = true;
				}
				ipc::ffxiv_fg_ipc_store_seq(&g_ipc->consumed_seq, seq);
				g_next_output = seq + 1;
			}
			return got_generated;
		}

		HRESULT present_real_frame(
			IDXGISwapChain *self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params,
			bool use_present1)
		{
			if (use_present1)
				return g_orig_present1 != nullptr
				           ? g_orig_present1(static_cast<IDXGISwapChain1 *>(self), sync, flags, params)
				           : E_FAIL;
			return g_orig_present != nullptr ? g_orig_present(self, sync, flags) : E_FAIL;
		}

		HRESULT present_generated_then_real(
			IDXGISwapChain *self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params,
			bool use_present1)
		{
			if (!g_pending_generated || g_pending_pixels.empty() || g_orig_present == nullptr ||
			    !g_saved_real)
				return present_real_frame(self, sync, flags, params, use_present1);
			ComPtr<IDXGISwapChain3> sc3;
			if (FAILED(self->QueryInterface(IID_PPV_ARGS(&sc3))))
				return present_real_frame(self, sync, flags, params, use_present1);
			const UINT index = sc3->GetCurrentBackBufferIndex();
			ComPtr<ID3D11Texture2D> backbuffer;
			if (FAILED(self->GetBuffer(index, IID_PPV_ARGS(&backbuffer))))
				return present_real_frame(self, sync, flags, params, use_present1);
			// The current back buffer still holds the real frame that ReShade/
			// Lightwarden just finished. Show the generated frame first (it is
			// the interpolation between the previous and current real frames),
			// then restore the saved real frame and show it. Both presents go
			// through the original DXGI function below ReShade.
			g_context->UpdateSubresource(
				backbuffer.Get(), 0, nullptr, g_pending_pixels.data(), g_width * 4u, 0);
			g_context->Flush();
			const HRESULT generated_hr = g_orig_present(self, 0, 0);
			g_pending_generated = false;
			if (FAILED(generated_hr))
			{
				static std::atomic<bool> logged{false};
				if (!logged.exchange(true))
					log_warn("External FG: generated Present failed hr=" +
					         std::to_string(static_cast<unsigned>(generated_hr)));
				// Restore the real frame and fall through to the normal present.
				const UINT restore_index = sc3->GetCurrentBackBufferIndex();
				ComPtr<ID3D11Texture2D> restore;
				if (SUCCEEDED(self->GetBuffer(restore_index, IID_PPV_ARGS(&restore))))
				{
					g_context->CopyResource(restore.Get(), g_saved_real.Get());
					g_context->Flush();
				}
				return present_real_frame(self, sync, flags, params, use_present1);
			}
			const UINT real_index = sc3->GetCurrentBackBufferIndex();
			ComPtr<ID3D11Texture2D> real_backbuffer;
			if (FAILED(self->GetBuffer(real_index, IID_PPV_ARGS(&real_backbuffer))))
				return present_real_frame(self, sync, flags, params, use_present1);
			g_context->CopyResource(real_backbuffer.Get(), g_saved_real.Get());
			g_context->Flush();
			const HRESULT real_hr = present_real_frame(self, sync, flags, params, use_present1);
			if (!g_logged_generated_append)
			{
				g_logged_generated_append = true;
				const std::size_t center = (static_cast<std::size_t>(g_height / 2) * g_width +
				                            g_width / 2) * 4u;
				const std::string sample = std::to_string(g_pending_pixels[center + 0]) + "," +
				                           std::to_string(g_pending_pixels[center + 1]) + "," +
				                           std::to_string(g_pending_pixels[center + 2]);
				log_info("External FG: presented worker generated frame before real Present (gen_hr=" +
				         std::to_string(static_cast<unsigned>(generated_hr)) + ", real_hr=" +
				         std::to_string(static_cast<unsigned>(real_hr)) + ", center=" + sample + ").");
			}
			return real_hr;
		}

		void drain_worker_outputs_quiet(LONG64 submitted)
		{
			if (g_ipc == nullptr)
				return;
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
			auto quiet_since = std::chrono::steady_clock::now();
			LONG64 last_produced = ipc::ffxiv_fg_ipc_load_seq(&g_ipc->produced_seq);
			for (;;)
			{
				const auto now = std::chrono::steady_clock::now();
				const LONG64 produced = ipc::ffxiv_fg_ipc_load_seq(&g_ipc->produced_seq);
				harvest_worker_outputs(false);
				if (produced > last_produced)
				{
					last_produced = produced;
					quiet_since = now;
				}
				const bool processed = ipc::ffxiv_fg_ipc_load_seq(&g_ipc->processed_seq) >= submitted;
				if (processed && now - quiet_since > std::chrono::milliseconds(2))
					break;
				if (now >= deadline)
					break;
				Sleep(0);
			}
			harvest_worker_outputs(false);
			g_pending_generated = false;
		}

		void insert_synthetic_frame(IDXGISwapChain *self)
		{
			if (!g_synthetic || !g_device || !g_context)
				return;
			ComPtr<IDXGISwapChain3> sc3;
			if (FAILED(self->QueryInterface(IID_PPV_ARGS(&sc3))))
				return;
			const UINT index = sc3->GetCurrentBackBufferIndex();
			ComPtr<ID3D11Texture2D> backbuffer;
			if (FAILED(self->GetBuffer(index, IID_PPV_ARGS(&backbuffer))))
				return;
			ComPtr<ID3D11RenderTargetView> rtv;
			if (FAILED(g_device->CreateRenderTargetView(backbuffer.Get(), nullptr, &rtv)))
				return;
			const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
			g_context->ClearRenderTargetView(rtv.Get(), green);
			g_context->Flush();
			const HRESULT extra = g_orig_present != nullptr
			                         ? g_orig_present(self, 0, 0)
			                         : E_FAIL;
			if (!g_logged_insert.exchange(true))
			{
				log_info("External FG: appended a synthetic green frame after the real "
				         "ReShade/Lightwarden Present (hr=" +
				         std::to_string(static_cast<unsigned>(extra)) + ").");
			}
			Sleep(80);
		}

		HRESULT process_present_core(
			IDXGISwapChain *self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params,
			bool use_present1)
		{
			const bool ipc_active = g_ipc_session_active.load() && g_ipc != nullptr;
			if (!ipc_active)
			{
				const HRESULT hr = present_real_frame(self, sync, flags, params, use_present1);
				if (SUCCEEDED(hr))
					insert_synthetic_frame(self);
				return hr;
			}
			g_pending_generated = false;
			harvest_worker_outputs(false);
			LONG64 submitted = 0;
			submit_input_frame(self, submitted);
			if (submitted != 0)
			{
				// Wait for a generated frame for this input before showing the
				// real frame. A generated frame is an interpolation between the
				// previous and current real frames, so presenting it before the
				// current real frame keeps temporal order correct.
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
				for (;;)
				{
					if (harvest_worker_outputs(true))
						break;
					if (std::chrono::steady_clock::now() >= deadline)
						break;
					Sleep(0);
				}
			}
			HRESULT hr;
			if (g_pending_generated)
				hr = present_generated_then_real(self, sync, flags, params, use_present1);
			else
				hr = present_real_frame(self, sync, flags, params, use_present1);
			if (submitted != 0)
				drain_worker_outputs_quiet(submitted);
			return hr;
		}

		HRESULT STDMETHODCALLTYPE hook_native_present(
			IDXGISwapChain *self, UINT sync, UINT flags)
		{
			if (g_orig_present == nullptr)
				return E_FAIL;
			static std::atomic<bool> mismatch_logged{false};
			if (g_native.load() != self && !mismatch_logged.exchange(true))
				log_info("External FG: native Present self changed (was " +
				         std::to_string(reinterpret_cast<std::uintptr_t>(g_native.load())) + ", now " +
				         std::to_string(reinterpret_cast<std::uintptr_t>(self)) + "); processing anyway.");
			++g_native_presents;
			const unsigned hits = ++g_hook_hits;
			if (!g_logged_observe.exchange(true))
				log_info("External FG: native Present hook reached below ReShade (sync=" +
				         std::to_string(sync) + ", flags=" + std::to_string(flags) + ").");
			if ((hits % 300) == 0)
				log_info("External FG: native Present hook hits=" + std::to_string(hits) +
				         " ipc_active=" + (g_ipc_session_active.load() ? "1" : "0") +
				         " self=" + std::to_string(reinterpret_cast<std::uintptr_t>(self)));
			return process_present_core(self, sync, flags, nullptr, false);
		}

		HRESULT STDMETHODCALLTYPE hook_native_present1(
			IDXGISwapChain1 *self, UINT sync, UINT flags, const DXGI_PRESENT_PARAMETERS *params)
		{
			if (g_orig_present1 == nullptr)
				return E_FAIL;
			static std::atomic<bool> mismatch_logged{false};
			if (g_native.load() != self && !mismatch_logged.exchange(true))
				log_info("External FG: native Present1 self changed (was " +
				         std::to_string(reinterpret_cast<std::uintptr_t>(g_native.load())) + ", now " +
				         std::to_string(reinterpret_cast<std::uintptr_t>(self)) + "); processing anyway.");
			++g_native_presents;
			const unsigned hits = ++g_hook_hits;
			if (!g_logged_observe.exchange(true))
				log_info("External FG: native Present1 hook reached below ReShade.");
			if ((hits % 300) == 0)
				log_info("External FG: native Present1 hook hits=" + std::to_string(hits) +
				         " ipc_active=" + (g_ipc_session_active.load() ? "1" : "0") +
				         " self=" + std::to_string(reinterpret_cast<std::uintptr_t>(self)));
			return process_present_core(self, sync, flags, params, true);
		}
	}

	void configure_external_fg(
		const std::wstring &runtime_dir, bool frame_generation_enabled, bool synthetic_test)
	{
		std::lock_guard lock(g_mutex);
		g_runtime_dir = runtime_dir;
		g_enabled = frame_generation_enabled;
		g_synthetic = synthetic_test && frame_generation_enabled;
		log_info(std::string("External FG configured: enabled=") + (g_enabled ? "yes" : "no") +
		         ", synthetic_test=" + (g_synthetic ? "yes" : "no"));
	}

	void external_fg_set_device(ID3D11Device *device)
	{
		std::lock_guard lock(g_mutex);
		g_device = device;
		g_context.Reset();
		if (g_device)
			g_device->GetImmediateContext(&g_context);
	}

	void external_fg_observe_swapchain(IDXGISwapChain *native)
	{
		if (native == nullptr)
			return;
		{
			std::lock_guard lock(g_mutex);
			if (!g_enabled)
				return;
			IDXGISwapChain *previous = g_native.exchange(native);
			if (previous != native)
				native->AddRef();
			if (previous != nullptr && previous != native)
				previous->Release();
		}
		if (!g_hooks_ready.exchange(true))
		{
			const MH_STATUS init = MH_Initialize();
			if (init != MH_OK && init != MH_ERROR_ALREADY_INITIALIZED)
			{
				log_error("External FG: MH_Initialize failed: " + std::to_string(static_cast<int>(init)));
				g_hooks_ready = false;
				return;
			}
			void **vt = *reinterpret_cast<void ***>(native);
			const MH_STATUS c1 = MH_CreateHook(
				vt[8], reinterpret_cast<void *>(&hook_native_present),
				reinterpret_cast<void **>(&g_orig_present));
			const MH_STATUS c2 = MH_CreateHook(
				vt[22], reinterpret_cast<void *>(&hook_native_present1),
				reinterpret_cast<void **>(&g_orig_present1));
			const MH_STATUS e1 = c1 == MH_OK ? MH_EnableHook(vt[8]) : c1;
			const MH_STATUS e2 = c2 == MH_OK ? MH_EnableHook(vt[22]) : c2;
			log_info("External FG: Present hook create=" + std::to_string(static_cast<int>(c1)) + "/" +
			         std::to_string(static_cast<int>(c2)) + " enable=" +
			         std::to_string(static_cast<int>(e1)) + "/" + std::to_string(static_cast<int>(e2)));
			if (e1 != MH_OK && e2 != MH_OK)
				g_hooks_ready = false;
		}
		if (g_enabled)
			start_worker_session(native);
	}

	void external_fg_forget_swapchain(void *native)
	{
		if (native == nullptr)
			return;
		close_worker_session(true);
		std::lock_guard lock(g_mutex);
		if (g_native.load() == native)
		{
			if (IDXGISwapChain *old = g_native.exchange(nullptr))
				old->Release();
		}
	}

	void shutdown_external_fg()
	{
		close_worker_session(true);
		std::lock_guard lock(g_mutex);
		g_enabled = false;
		g_synthetic = false;
		if (IDXGISwapChain *old = g_native.exchange(nullptr))
			old->Release();
		g_device.Reset();
		g_context.Reset();
	}
}
