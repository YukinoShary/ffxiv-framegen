// Console client probe for the out-of-process DLSS-G worker IPC contract.
//
//   ipc_client_probe.exe <runtime_dir> <log_path> [frames] [worker_exe] [mapping_name] [--fast]
//                        [--width N] [--height N]
//
// Creates the named file mapping and three D3D11 shared textures (color,
// depth, motion), launches worker_probe.exe --ipc <mapping_name> ... and walks
// the full state handshake (0 -> 1 -> 2 -> 3 -> 5).  For each input frame it
// clears the shared inputs, publishes metadata + input_seq, waits for
// processed_seq and drains every produced output slot.
//
// Default mode sets Header::reserved0 = 0 and expects the original full ring:
// both real and generated native outputs.  With --fast the probe sets
// Header::reserved0 = 1, the worker skips warm-up/real Presents and publishes
// generated frames only; this probe then requires every slot to be tagged
// is_generated=1 with the synthetic steady intermediate center (65,31,71).

#include "ffxiv_framegen/worker_ipc.hpp"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace
{
	namespace ipc = ffxiv_framegen::worker_ipc;

	constexpr std::uint32_t kDefaultWidth = 1280;
	constexpr std::uint32_t kDefaultHeight = 720;
	// Runtime dimensions: --width/--height override the 1280x720 default so the
	// same probe can measure throughput at a game-like resolution (e.g. 1920x1080).
	std::uint32_t g_width = kDefaultWidth;
	std::uint32_t g_height = kDefaultHeight;
	constexpr std::uint32_t kExpectedColorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

	std::string narrow(const std::wstring &text)
	{
		if (text.empty())
			return {};
		const int needed = WideCharToMultiByte(
			CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
		if (needed <= 0)
			return {};
		std::string out(static_cast<std::size_t>(needed), '\0');
		WideCharToMultiByte(
			CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed, nullptr, nullptr);
		return out;
	}

	std::wstring quote_arg(const std::wstring &arg)
	{
		if (arg.empty())
			return L"\"\"";
		if (arg.find_first_of(L" \t\n\v\"") == std::wstring::npos)
			return arg;
		std::wstring out;
		out.push_back(L'"');
		std::size_t backslashes = 0;
		for (const wchar_t ch : arg)
		{
			if (ch == L'\\')
			{
				++backslashes;
			}
			else if (ch == L'"')
			{
				out.append(backslashes * 2 + 1, L'\\');
				out.push_back(L'"');
				backslashes = 0;
			}
			else
			{
				out.append(backslashes, L'\\');
				backslashes = 0;
				out.push_back(ch);
			}
		}
		out.append(backslashes * 2, L'\\');
		out.push_back(L'"');
		return out;
	}

	std::filesystem::path executable_dir()
	{
		wchar_t buffer[32768]{};
		const DWORD length = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
		if (length == 0 || length >= std::size(buffer))
			return std::filesystem::current_path();
		return std::filesystem::path(buffer).parent_path();
	}

	LONG read_state(const ipc::Header *header)
	{
		return InterlockedCompareExchange(const_cast<volatile LONG *>(&header->state), 0, 0);
	}

	bool wait_for_state(
		ipc::Header *header, HANDLE process, LONG wanted, int timeout_ms, std::string &error)
	{
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
		for (;;)
		{
			const LONG state = read_state(header);
			if (state == wanted)
				return true;
			if (state == ipc::kStateError)
			{
				error = "worker reported state=error: " + std::string(header->error);
				return false;
			}
			if (state == ipc::kStateStop)
			{
				error = "worker left state=stop while waiting for state " + std::to_string(wanted);
				return false;
			}
			if (process != nullptr && WaitForSingleObject(process, 0) == WAIT_OBJECT_0)
			{
				DWORD code = 0;
				GetExitCodeProcess(process, &code);
				error = "worker exited with code " + std::to_string(code) + " while waiting for state " +
				        std::to_string(wanted);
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

	struct D3d11Resources
	{
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11DeviceContext> context;
		ComPtr<ID3D11Texture2D> color;
		ComPtr<ID3D11Texture2D> depth;
		ComPtr<ID3D11Texture2D> motion;
		ComPtr<ID3D11RenderTargetView> color_rtv;
		ComPtr<ID3D11RenderTargetView> depth_rtv;
		ComPtr<ID3D11RenderTargetView> motion_rtv;
		ComPtr<ID3D11Query> clear_query;
	};

	HRESULT make_shared_texture(
		ID3D11Device *device, DXGI_FORMAT format, ComPtr<ID3D11Texture2D> &texture,
		ComPtr<ID3D11RenderTargetView> &rtv)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = g_width;
		desc.Height = g_height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = format;
		desc.SampleDesc.Count = 1;
		desc.SampleDesc.Quality = 0;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		desc.CPUAccessFlags = 0;
		desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
		if (FAILED(hr))
			return hr;
		return device->CreateRenderTargetView(texture.Get(), nullptr, &rtv);
	}

	HRESULT create_shared_handle(ID3D11Texture2D *texture, HANDLE &out)
	{
		out = nullptr;
		ComPtr<IDXGIResource1> resource;
		HRESULT hr = texture->QueryInterface(IID_PPV_ARGS(&resource));
		if (FAILED(hr))
			return hr;
		// D3D11 NT-handle sharing expects the DXGI shared read/write access.
		hr = resource->CreateSharedHandle(
			nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &out);
		if (FAILED(hr))
			out = nullptr;
		return hr;
	}

	bool create_d3d11(D3d11Resources &d3d, std::string &error)
	{
		D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
		HRESULT hr = D3D11CreateDevice(
			nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION,
			&d3d.device, &feature_level, &d3d.context);
		if (FAILED(hr) || !d3d.device || !d3d.context)
		{
			char msg[160];
			std::snprintf(msg, sizeof(msg), "D3D11CreateDevice(hardware) failed 0x%08X",
			              static_cast<unsigned>(hr));
			error = msg;
			return false;
		}
		hr = make_shared_texture(
			d3d.device.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, d3d.color, d3d.color_rtv);
		if (FAILED(hr))
		{
			error = "CreateTexture2D(color R8G8B8A8_UNORM shared) failed 0x" +
			        std::to_string(static_cast<unsigned>(hr));
			return false;
		}
		hr = make_shared_texture(d3d.device.Get(), DXGI_FORMAT_R32_FLOAT, d3d.depth, d3d.depth_rtv);
		if (FAILED(hr))
		{
			error = "CreateTexture2D(depth R32_FLOAT shared) failed 0x" +
			        std::to_string(static_cast<unsigned>(hr));
			return false;
		}
		hr = make_shared_texture(
			d3d.device.Get(), DXGI_FORMAT_R16G16_FLOAT, d3d.motion, d3d.motion_rtv);
		if (FAILED(hr))
		{
			error = "CreateTexture2D(motion R16G16_FLOAT shared) failed 0x" +
			        std::to_string(static_cast<unsigned>(hr));
			return false;
		}
		D3D11_QUERY_DESC query_desc{};
		query_desc.Query = D3D11_QUERY_EVENT;
		hr = d3d.device->CreateQuery(&query_desc, &d3d.clear_query);
		if (FAILED(hr))
		{
			error = "CreateQuery(EVENT) failed 0x" + std::to_string(static_cast<unsigned>(hr));
			return false;
		}
		return true;
	}
}

int wmain(int argc, wchar_t **argv)
{
	auto print_usage = []() {
		std::printf(
			"usage: ipc_client_probe.exe <runtime_dir> <log_path> [frames] [worker_exe] [mapping_name] "
			"[--fast] [--width N] [--height N]\n"
			"  frames default 40; worker_exe default: worker_probe.exe next to this exe\n"
			"  --fast      set Header::reserved0=1: worker publishes generated frames only;\n"
			"              every published slot must be is_generated=1 with center 65,31,71\n"
			"  --width N   shared texture width  (default 1280, range 16..8192)\n"
			"  --height N  shared texture height (default 720, range 16..8192)\n");
	};
	if (argc < 2)
	{
		print_usage();
		return 64;
	}

	std::filesystem::path runtime_dir;
	std::filesystem::path log_path;
	std::filesystem::path worker_exe;
	std::wstring mapping_name;
	int frames = 40;
	bool fast_mode = false;
	std::uint32_t width = kDefaultWidth;
	std::uint32_t height = kDefaultHeight;
	std::vector<std::wstring> positional;
	for (int i = 1; i < argc; ++i)
	{
		const std::wstring arg = argv[i];
		if (arg == L"--help" || arg == L"-h")
		{
			print_usage();
			return 0;
		}
		if (arg == L"--fast")
		{
			fast_mode = true;
			continue;
		}
		if (arg == L"--width" || arg == L"--height")
		{
			if (i + 1 >= argc)
			{
				std::printf("IPC FAIL: %s requires a value\n", narrow(arg).c_str());
				return 64;
			}
			const int value = _wtoi(argv[++i]);
			if (value < 16 || value > 8192)
			{
				std::printf("IPC FAIL: %s value must be 16..8192 (got %d)\n",
				            narrow(arg).c_str(), value);
				return 64;
			}
			if (arg == L"--width")
				width = static_cast<std::uint32_t>(value);
			else
				height = static_cast<std::uint32_t>(value);
			continue;
		}
		positional.push_back(arg);
	}
	if (positional.size() < 2)
	{
		print_usage();
		return 64;
	}
	g_width = width;
	g_height = height;
	try
	{
		runtime_dir = std::filesystem::absolute(positional[0]);
		log_path = std::filesystem::absolute(positional[1]);
		frames = positional.size() > 2 ? _wtoi(positional[2].c_str()) : 40;
		if (frames <= 0)
			frames = 40;
		worker_exe = positional.size() > 3 ? std::filesystem::absolute(positional[3])
		                                  : executable_dir() / L"worker_probe.exe";
		if (positional.size() > 4)
		{
			mapping_name = positional[4];
		}
		else
		{
			mapping_name = L"Local\\FFXIVFrameGenWorkerIPC_" +
			               std::to_wstring(GetCurrentProcessId()) + L"_" +
			               std::to_wstring(GetTickCount64());
		}
	}
	catch (const std::exception &ex)
	{
		std::printf("IPC FAIL: bad path argument: %s\n", ex.what());
		return 64;
	}

	if (!std::filesystem::is_regular_file(worker_exe))
	{
		std::printf("IPC FAIL: worker executable not found: %s\n",
		            narrow(worker_exe.wstring()).c_str());
		return 64;
	}
	if (!std::filesystem::is_directory(runtime_dir))
	{
		std::printf("IPC FAIL: runtime directory not found: %s\n",
		            narrow(runtime_dir.wstring()).c_str());
		return 64;
	}

	const std::size_t mapping_size = ipc::ffxiv_fg_ipc_mapping_size(g_width, g_height);
	HANDLE mapping_handle = nullptr;
	void *mapping_view = nullptr;
	ipc::Header *header = nullptr;

	HANDLE shared_color = nullptr;
	HANDLE shared_depth = nullptr;
	HANDLE shared_motion = nullptr;
	HANDLE worker_dup_target = nullptr;
	PROCESS_INFORMATION process_info{};
	bool worker_started = false;
	bool reached_running = false;
	bool handed_off = false;

	D3d11Resources d3d;

	auto close_handles = [&]() {
		if (shared_color != nullptr)
		{
			CloseHandle(shared_color);
			shared_color = nullptr;
		}
		if (shared_depth != nullptr)
		{
			CloseHandle(shared_depth);
			shared_depth = nullptr;
		}
		if (shared_motion != nullptr)
		{
			CloseHandle(shared_motion);
			shared_motion = nullptr;
		}
		if (worker_dup_target != nullptr)
		{
			CloseHandle(worker_dup_target);
			worker_dup_target = nullptr;
		}
		if (process_info.hThread != nullptr)
		{
			CloseHandle(process_info.hThread);
			process_info.hThread = nullptr;
		}
		if (process_info.hProcess != nullptr)
		{
			CloseHandle(process_info.hProcess);
			process_info.hProcess = nullptr;
		}
		if (mapping_view != nullptr)
		{
			UnmapViewOfFile(mapping_view);
			mapping_view = nullptr;
			header = nullptr;
		}
		if (mapping_handle != nullptr)
		{
			CloseHandle(mapping_handle);
			mapping_handle = nullptr;
		}
	};

	auto fail_now = [&](const std::string &message, int code) -> int {
		std::printf("IPC FAIL: %s\n", message.c_str());
		if (header != nullptr)
		{
			if (read_state(header) != ipc::kStateError)
			{
				std::snprintf(header->error, sizeof(header->error), "%s", message.c_str());
				InterlockedExchange(&header->state, static_cast<LONG>(ipc::kStateError));
			}
		}
		if (worker_started && process_info.hProcess != nullptr)
		{
			if (WaitForSingleObject(process_info.hProcess, 1500) != WAIT_OBJECT_0)
			{
				TerminateProcess(process_info.hProcess, 2);
				WaitForSingleObject(process_info.hProcess, 1000);
			}
		}
		close_handles();
		return code;
	};

	std::printf("IPC client: mapping=%s size=%zu frames=%d mode=%s dims=%ux%u\n",
	            narrow(mapping_name).c_str(), mapping_size, frames,
	            fast_mode ? "fast (reserved0=1, generated-only)" : "full (reserved0=0)",
	            g_width, g_height);
	std::printf("IPC client: runtime=%s\n", narrow(runtime_dir.wstring()).c_str());
	std::printf("IPC client: worker=%s\n", narrow(worker_exe.wstring()).c_str());

	// ---- 1. Create the named mapping and initialize the header. ----
	mapping_handle = CreateFileMappingW(
		INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
		static_cast<DWORD>(static_cast<std::uint64_t>(mapping_size) >> 32),
		static_cast<DWORD>(static_cast<std::uint64_t>(mapping_size) & 0xffffffffu),
		mapping_name.c_str());
	if (mapping_handle == nullptr)
		return fail_now("CreateFileMappingW failed: " + std::to_string(GetLastError()), 1);
	if (GetLastError() == ERROR_ALREADY_EXISTS)
	{
		return fail_now(
			"mapping name already exists; choose another mapping_name or wait for the old probe", 1);
	}
	mapping_view = MapViewOfFile(mapping_handle, FILE_MAP_ALL_ACCESS, 0, 0, mapping_size);
	if (mapping_view == nullptr)
		return fail_now("MapViewOfFile failed: " + std::to_string(GetLastError()), 1);
	std::memset(mapping_view, 0, mapping_size);
	header = static_cast<ipc::Header *>(mapping_view);
	header->magic = ipc::kMagic;
	header->version = ipc::kVersion;
	header->header_size = static_cast<std::uint32_t>(sizeof(ipc::Header));
	header->client_pid = GetCurrentProcessId();
	header->width = g_width;
	header->height = g_height;
	// Opt-in worker fast mode.  Default stays 0 so a worker keeps publishing the
	// full real+generated ring validated by the original client probe.
	header->reserved0 = fast_mode ? 1u : 0u;
	InterlockedExchange(&header->state, static_cast<LONG>(ipc::kStateInit));

	// ---- 2. Launch the worker. ----
	{
		const std::wstring command_line =
			quote_arg(worker_exe.wstring()) + L" --ipc " + quote_arg(mapping_name) + L" " +
			quote_arg(runtime_dir.wstring()) + L" " + quote_arg(log_path.wstring());
		std::vector<wchar_t> mutable_command(command_line.begin(), command_line.end());
		mutable_command.push_back(L'\0');
		STARTUPINFOW startup{};
		startup.cb = sizeof(startup);
		if (!CreateProcessW(
				worker_exe.c_str(), mutable_command.data(), nullptr, nullptr, TRUE, 0, nullptr,
				nullptr, &startup, &process_info))
			return fail_now("CreateProcessW(worker) failed: " + std::to_string(GetLastError()), 2);
		worker_started = true;
		std::printf("IPC client: launched worker pid=%lu\n", process_info.dwProcessId);
	}

	// ---- 3. Wait until the worker runtime is ready (state 1). ----
	std::string error;
	if (!wait_for_state(header, process_info.hProcess, ipc::kStateWorkerReady, 20000, error))
		return fail_now(error, 3);
	if (header->worker_pid != process_info.dwProcessId)
		return fail_now(
			"worker_pid mismatch: header=" + std::to_string(header->worker_pid) +
			" process=" + std::to_string(process_info.dwProcessId),
			3);
	worker_dup_target = OpenProcess(
		PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
		header->worker_pid);
	if (worker_dup_target == nullptr)
		return fail_now(
			"OpenProcess(PROCESS_DUP_HANDLE) failed: " + std::to_string(GetLastError()), 4);
	HANDLE const process_wait_handle =
		worker_dup_target != nullptr ? worker_dup_target : process_info.hProcess;

	// ---- 4. Create D3D11 shared inputs and duplicate their NT handles. ----
	if (!create_d3d11(d3d, error))
		return fail_now(error, 5);
	HRESULT hr = create_shared_handle(d3d.color.Get(), shared_color);
	if (FAILED(hr))
		return fail_now("CreateSharedHandle(color) failed 0x" + std::to_string(static_cast<unsigned>(hr)), 6);
	hr = create_shared_handle(d3d.depth.Get(), shared_depth);
	if (FAILED(hr))
		return fail_now("CreateSharedHandle(depth) failed 0x" + std::to_string(static_cast<unsigned>(hr)), 6);
	hr = create_shared_handle(d3d.motion.Get(), shared_motion);
	if (FAILED(hr))
		return fail_now("CreateSharedHandle(motion) failed 0x" + std::to_string(static_cast<unsigned>(hr)), 6);

	HANDLE remote_color = nullptr;
	HANDLE remote_depth = nullptr;
	HANDLE remote_motion = nullptr;
	auto duplicate_into_worker = [&](HANDLE source, HANDLE &remote, const char *name) -> bool {
		if (!DuplicateHandle(
				GetCurrentProcess(), source, worker_dup_target, &remote, 0, FALSE,
				DUPLICATE_SAME_ACCESS))
		{
			error = std::string("DuplicateHandle(") + name + ") failed: " +
			        std::to_string(GetLastError());
			return false;
		}
		return true;
	};
	if (!duplicate_into_worker(shared_color, remote_color, "color") ||
	    !duplicate_into_worker(shared_depth, remote_depth, "depth") ||
	    !duplicate_into_worker(shared_motion, remote_motion, "motion"))
		return fail_now(error, 7);

	// These three values are handle numbers in the worker's handle table; the
	// client must not CloseHandle them.  The worker owns them until it exits.
	header->color_handle = remote_color;
	header->depth_handle = remote_depth;
	header->motion_handle = remote_motion;
	MemoryBarrier();
	InterlockedExchange(&header->state, static_cast<LONG>(ipc::kStateHandlesSet));
	std::printf("IPC client: handles duplicated (color=%llu depth=%llu motion=%llu); state=2\n",
	            static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(remote_color)),
	            static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(remote_depth)),
	            static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(remote_motion)));

	// ---- 5. Wait for the worker to open the shared textures (state 3). ----
	if (!wait_for_state(header, process_wait_handle, ipc::kStateRunning, 20000, error))
		return fail_now(error, 8);
	reached_running = true;
	handed_off = true;
	std::printf("IPC client: worker state=3 (running); starting %d frames\n", frames);

	// ---- 6. Frame loop: clear shared inputs, publish input_seq, consume outputs. ----
	const auto loop_start = std::chrono::steady_clock::now();
	LONG64 consumed = 0;
	unsigned long long produced_count = 0;
	unsigned long long generated_count = 0;
	unsigned long long real_count = 0;
	unsigned long long generated_intermediate_count = 0;
	unsigned long long steady_generated_count = 0;
	unsigned long long steady_generated_intermediate_count = 0;
	bool steady_generated_all_intermediate = true;
	bool real_centers_look_real = true;
	// Streamline's first few native Presents are start-up/warm-up frames (the
	// first generated frame can be a blend that is not the steady-state
	// midpoint).  Treat the first 8 slots as warm-up for the strict synthetic
	// center-color assertion; all slots are still published and counted.
	// Fast mode skips the first 6 native Presents in the worker, so every slot
	// that reaches this ring is expected to be a steady generated frame with
	// center 65,31,71 (no warm-up exemption).
	const LONG64 kWarmupSlots = fast_mode ? 0 : 8;
	unsigned long long fast_non_generated_count = 0;
	unsigned long long fast_non_intermediate_count = 0;
	unsigned long long fast_non_intermediate_first_seq = 0;
	bool have_generated_sample = false;
	unsigned sample_generated_r = 0, sample_generated_g = 0, sample_generated_b = 0;
	bool have_real_sample = false;
	unsigned sample_real_r = 0, sample_real_g = 0, sample_real_b = 0;

	auto consume_available = [&]() -> bool {
		const LONG64 produced = ipc::ffxiv_fg_ipc_load_seq(&header->produced_seq);
		while (consumed < produced)
		{
			const LONG64 seq = consumed + 1;
			const std::size_t slot_index =
				static_cast<std::size_t>((seq - 1) % ipc::kOutputSlotCount);
			ipc::OutputSlotMeta &slot = header->slots[slot_index];
			const LONG64 slot_seq = ipc::ffxiv_fg_ipc_load_seq(&slot.seq);
			if (slot_seq != seq)
			{
				error = "output ring sequence mismatch at seq=" + std::to_string(seq) +
				        " slot.seq=" + std::to_string(slot_seq);
				return false;
			}
			if (slot.width != g_width || slot.height != g_height ||
			    slot.format != kExpectedColorFormat)
			{
				error = "output slot metadata mismatch at seq=" + std::to_string(seq);
				return false;
			}
			const std::uint8_t *pixels = ipc::ffxiv_fg_ipc_slot_pixels(header, seq);
			const std::size_t center =
				(static_cast<std::size_t>(g_height / 2) * g_width + (g_width / 2)) * 4u;
			const unsigned r = pixels[center + 0];
			const unsigned g = pixels[center + 1];
			const unsigned b = pixels[center + 2];
			const unsigned is_generated = slot.is_generated ? 1u : 0u;
			const bool intermediate = r == 65u && g == 31u && b == 71u;
			++produced_count;
			if (fast_mode)
			{
				if (!is_generated)
					++fast_non_generated_count;
				if (!intermediate)
				{
					if (fast_non_intermediate_count == 0)
						fast_non_intermediate_first_seq = static_cast<unsigned long long>(seq);
					++fast_non_intermediate_count;
				}
			}
			if (is_generated)
			{
				++generated_count;
				if (intermediate)
					++generated_intermediate_count;
				if (seq > kWarmupSlots)
				{
					++steady_generated_count;
					if (intermediate)
						++steady_generated_intermediate_count;
					else
						steady_generated_all_intermediate = false;
				}
				if (!have_generated_sample && seq > kWarmupSlots)
				{
					have_generated_sample = true;
					sample_generated_r = r;
					sample_generated_g = g;
					sample_generated_b = b;
				}
			}
			else
			{
				++real_count;
				const bool real_palette =
					(r == 38u || r == 102u) && g == 31u && b == 71u;
				if (!real_palette)
					real_centers_look_real = false;
				if (!have_real_sample)
				{
					have_real_sample = true;
					sample_real_r = r;
					sample_real_g = g;
					sample_real_b = b;
				}
			}
			std::printf(
				"slot seq=%lld is_generated=%u center=%u,%u,%u\n",
				static_cast<long long>(seq), is_generated, r, g, b);
			consumed = seq;
			ipc::ffxiv_fg_ipc_store_seq(&header->consumed_seq, seq);
		}
		return true;
	};

	for (int frame = 0; frame < frames; ++frame)
	{
		const bool high = (frame & 1) != 0;
		const float clear_color[4] = {
			(high ? 102.0f : 38.0f) / 255.0f, 31.0f / 255.0f, 71.0f / 255.0f, 1.0f};
		const float clear_depth[4] = {0.5f, 0.0f, 0.0f, 0.0f};
		const float clear_motion[4] = {0.0f, 0.0f, 0.0f, 0.0f};
		d3d.context->ClearRenderTargetView(d3d.color_rtv.Get(), clear_color);
		d3d.context->ClearRenderTargetView(d3d.depth_rtv.Get(), clear_depth);
		d3d.context->ClearRenderTargetView(d3d.motion_rtv.Get(), clear_motion);
		d3d.context->End(d3d.clear_query.Get());
		d3d.context->Flush();
		const auto query_start = std::chrono::steady_clock::now();
		HRESULT query_result = S_FALSE;
		while ((query_result = d3d.context->GetData(d3d.clear_query.Get(), nullptr, 0, 0)) == S_FALSE)
		{
			if (std::chrono::steady_clock::now() - query_start > std::chrono::seconds(2))
			{
				error = "D3D11 clear completion query timed out at frame " + std::to_string(frame);
				return fail_now(error, 9);
			}
			Sleep(0);
		}
		if (FAILED(query_result))
		{
			error = "D3D11 clear completion query failed at frame " + std::to_string(frame);
			return fail_now(error, 9);
		}

		// Synthetic identity-ish camera, same as the original worker probe.
		ipc::InputMetadata &meta = header->input;
		std::memset(&meta, 0, sizeof(meta));
		for (int i = 0; i < 4; ++i)
		{
			meta.view[i * 5] = 1.0f;
			meta.projection[i * 5] = 1.0f;
		}
		meta.projection[10] = 1.0f;
		meta.projection[11] = -1.0f;
		meta.projection[14] = 0.1f;
		meta.near_plane = 0.1f;
		meta.far_plane = 0.0f;
		meta.fov = 1.0f;
		meta.aspect = 16.0f / 9.0f;
		meta.jitter_x = 0.0f;
		meta.jitter_y = 0.0f;
		meta.mvec_scale_x = 1.0f / static_cast<float>(g_width);
		meta.mvec_scale_y = 1.0f / static_cast<float>(g_height);
		meta.render_width = g_width;
		meta.render_height = g_height;
		meta.output_width = g_width;
		meta.output_height = g_height;
		meta.color_format = static_cast<std::uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM);
		meta.depth_format = static_cast<std::uint32_t>(DXGI_FORMAT_R32_FLOAT);
		meta.motion_format = static_cast<std::uint32_t>(DXGI_FORMAT_R16G16_FLOAT);
		meta.reset = frame < 2 ? 1u : 0u;
		MemoryBarrier();
		const LONG64 target = frame + 1;
		ipc::ffxiv_fg_ipc_store_seq(&header->input_seq, target);

		bool frame_done = false;
		const auto deadline =
			std::chrono::steady_clock::now() + std::chrono::seconds(frame == 0 ? 15 : 10);
		for (;;)
		{
			if (!consume_available())
				return fail_now(error, 10);
			const LONG state = read_state(header);
			if (state == ipc::kStateError)
			{
				error = "worker state=error at frame " + std::to_string(frame) + ": " +
				        header->error;
				return fail_now(error, 11);
			}
			if (state == ipc::kStateStop)
			{
				error = "worker stopped unexpectedly at frame " + std::to_string(frame);
				return fail_now(error, 11);
			}
			if (WaitForSingleObject(process_info.hProcess, 0) == WAIT_OBJECT_0)
			{
				DWORD code = 0;
				GetExitCodeProcess(process_info.hProcess, &code);
				error = "worker exited with code " + std::to_string(code) + " at frame " +
				        std::to_string(frame);
				return fail_now(error, 12);
			}
			const LONG64 processed = ipc::ffxiv_fg_ipc_load_seq(&header->processed_seq);
			if (processed >= target)
			{
				if (!consume_available())
					return fail_now(error, 10);
				frame_done = true;
				break;
			}
			if (std::chrono::steady_clock::now() >= deadline)
			{
				error = "timed out waiting for processed_seq >= " + std::to_string(target) +
				        " at frame " + std::to_string(frame) + " (processed=" +
				        std::to_string(processed) + ")";
				return fail_now(error, 13);
			}
			Sleep(1);
		}
		if (!frame_done)
			return fail_now("internal frame loop error", 14);
	}
	const auto loop_end = std::chrono::steady_clock::now();

	// Streamline presents on its own thread, so a few native Presents can land
	// just after processed_seq reached the last input.  Drain until the
	// produced count has been quiet for a short grace period before stopping.
	{
		const auto drain_start = std::chrono::steady_clock::now();
		auto last_change = drain_start;
		unsigned long long last_seen = produced_count;
		for (;;)
		{
			if (!consume_available())
				return fail_now(error, 15);
			const auto now = std::chrono::steady_clock::now();
			if (produced_count != last_seen)
			{
				last_seen = produced_count;
				last_change = now;
			}
			const LONG state = read_state(header);
			if (state == ipc::kStateError)
			{
				error = "worker state=error during final drain: " + std::string(header->error);
				return fail_now(error, 16);
			}
			if (WaitForSingleObject(process_info.hProcess, 0) == WAIT_OBJECT_0)
			{
				DWORD code = 0;
				GetExitCodeProcess(process_info.hProcess, &code);
				error = "worker exited prematurely with code " + std::to_string(code) +
				        " during final drain";
				return fail_now(error, 16);
			}
			if (now - drain_start > std::chrono::milliseconds(1500))
				break;
			if (now - last_change > std::chrono::milliseconds(150))
				break;
			Sleep(2);
		}
	}
	const auto drain_end = std::chrono::steady_clock::now();

	// ---- 7. Validate the summary and stop the worker. ----
	const bool processed_all =
		ipc::ffxiv_fg_ipc_load_seq(&header->processed_seq) >= static_cast<LONG64>(frames);
	const bool has_generated = generated_count > 0 && have_generated_sample;
	const bool has_real = real_count > 0;
	const bool classification_ok =
		steady_generated_count > 0 &&
		steady_generated_all_intermediate &&
		steady_generated_intermediate_count == steady_generated_count && real_centers_look_real;
	// Fast mode: the worker skipped the first 6 native Presents, so the ring must
	// contain generated slots only, all with the steady intermediate center, and
	// roughly one generated frame per app frame (steady parity gives ~frames-4;
	// allow start/end slack).
	const bool fast_slots_ok = fast_non_generated_count == 0 &&
	                           fast_non_intermediate_count == 0 &&
	                           generated_count == produced_count;
	const long long produced_signed = static_cast<long long>(produced_count);
	const bool fast_count_ok =
		produced_signed >= static_cast<long long>(frames) - 6 &&
		produced_signed <= static_cast<long long>(frames) + 2;
	const bool pass =
		fast_mode
			? (reached_running && handed_off && processed_all && has_generated &&
			   classification_ok && fast_slots_ok && fast_count_ok && real_count == 0)
			: (reached_running && handed_off && processed_all && has_generated && has_real &&
			   produced_count == generated_count + real_count && classification_ok);

	std::printf(
		"IPC summary: mode=%s handshake=%s produced=%llu generated=%llu real=%llu "
		"generated_intermediate=%llu steady_generated=%llu warmup_slots=%lld real_centers_ok=%d "
		"classification_ok=%d fast_non_generated=%llu fast_non_intermediate=%llu "
		"fast_first_bad_seq=%llu fast_count_ok=%d "
		"sample_generated_center=",
		fast_mode ? "fast" : "full", (reached_running && handed_off) ? "OK" : "FAILED",
		produced_count, generated_count, real_count, generated_intermediate_count,
		steady_generated_count, static_cast<long long>(kWarmupSlots),
		real_centers_look_real ? 1 : 0, classification_ok ? 1 : 0, fast_non_generated_count,
		fast_non_intermediate_count, fast_non_intermediate_first_seq, fast_count_ok ? 1 : 0);
	if (have_generated_sample)
		std::printf("%u,%u,%u", sample_generated_r, sample_generated_g, sample_generated_b);
	else
		std::printf("none");
	std::printf(" sample_real_center=");
	if (have_real_sample)
		std::printf("%u,%u,%u", sample_real_r, sample_real_g, sample_real_b);
	else
		std::printf("none");
	std::printf(" processed=%lld/%d\n",
	            static_cast<long long>(ipc::ffxiv_fg_ipc_load_seq(&header->processed_seq)), frames);
	const double loop_ms =
		std::chrono::duration<double, std::milli>(loop_end - loop_start).count();
	const double total_ms =
		std::chrono::duration<double, std::milli>(drain_end - loop_start).count();
	const double input_fps =
		loop_ms > 0.0 ? static_cast<double>(frames) * 1000.0 / loop_ms : 0.0;
	const double generated_per_input =
		frames > 0 ? static_cast<double>(generated_count) / static_cast<double>(frames) : 0.0;
	std::printf(
		"IPC timing: mode=%s frames=%d dims=%ux%u loop_ms=%.1f input_fps=%.2f total_ms=%.1f "
		"generated=%llu generated_per_input=%.3f (loop=first input publish -> processed_seq==frames; "
		"total includes final drain)\n",
		fast_mode ? "fast" : "full", frames, g_width, g_height, loop_ms, input_fps, total_ms,
		generated_count, generated_per_input);
	std::fflush(stdout);

	InterlockedExchange(&header->state, static_cast<LONG>(ipc::kStateStop));
	if (process_info.hProcess != nullptr)
	{
		DWORD wait_result = WaitForSingleObject(process_info.hProcess, 5000);
		if (wait_result != WAIT_OBJECT_0)
		{
			TerminateProcess(process_info.hProcess, 0);
			WaitForSingleObject(process_info.hProcess, 2000);
		}
	}
	close_handles();

	if (pass)
	{
		std::printf(
			"RESULT: PASS - %s IPC handshake, %d app frames processed, %s\n",
			fast_mode ? "fast (generated-only)" : "full", frames,
			fast_mode ? "every published slot is_generated=1 with center 65,31,71"
			          : "generated frames captured");
		return 0;
	}
	if (fast_mode)
	{
		std::printf(
			"RESULT: FAIL - mode=fast handshake=%d processed_all=%d produced=%llu generated=%llu "
			"real=%llu classification_ok=%d fast_slots_ok=%d fast_count_ok=%d "
			"fast_non_generated=%llu fast_non_intermediate=%llu fast_first_bad_seq=%llu "
			"(expected generated-only slots, every center 65,31,71, ~1 per input)\n",
			(reached_running && handed_off) ? 1 : 0, processed_all ? 1 : 0, produced_count,
			generated_count, real_count, classification_ok ? 1 : 0, fast_slots_ok ? 1 : 0,
			fast_count_ok ? 1 : 0, fast_non_generated_count, fast_non_intermediate_count,
			fast_non_intermediate_first_seq);
	}
	else
	{
		std::printf(
			"RESULT: FAIL - mode=full handshake=%d processed_all=%d produced=%llu generated=%llu "
			"real=%llu classification_ok=%d (expected both real and generated captures tagged correctly)\n",
			(reached_running && handed_off) ? 1 : 0, processed_all ? 1 : 0, produced_count,
			generated_count, real_count, classification_ok ? 1 : 0);
	}
	return 1;
}
