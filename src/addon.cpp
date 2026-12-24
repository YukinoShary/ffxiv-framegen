#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>

#include "ffxiv_framegen/config.hpp"
#include "ffxiv_framegen/camera_provider.hpp"
#include "ffxiv_framegen/dlssg_host.hpp"
#include "ffxiv_framegen/environment.hpp"
#include "ffxiv_framegen/external_fg.hpp"
#include "ffxiv_framegen/inprocess_fg.hpp"
#include "ffxiv_framegen/interop.hpp"
#include "ffxiv_framegen/log.hpp"
#include "ffxiv_framegen/model_staging.hpp"
#include "ffxiv_framegen/overlay.hpp"
#include "ffxiv_framegen/presentation_owner.hpp"
#include "ffxiv_framegen/runtime_config.hpp"
#include "ffxiv_framegen/status.hpp"
#include "ffxiv_framegen/version.hpp"

namespace ffxiv_framegen
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using Clock = std::chrono::steady_clock;

		std::mutex g_state_mutex;
		Config g_config;
		Environment g_environment;
		SwapchainState g_swapchain;
		std::uint64_t g_presents = 0;
		double g_fps = 0.0;
		Clock::time_point g_fps_started = Clock::now();
		std::uint64_t g_fps_frames = 0;
		Clock::time_point g_next_environment_refresh = Clock::now();
		bool g_blocked = false;
		std::string g_block_reason;
		bool g_registered = false;
		std::atomic<bool> g_mirror_enabled{false};
		SharedCapture g_shared_capture;

		void mirror_log(LogLevel level, const char *message)
		{
			if (!g_mirror_enabled.load(std::memory_order_relaxed) || message == nullptr)
				return;
			switch (level)
			{
			case LogLevel::error:
				reshade::log::message(reshade::log::level::error, message);
				break;
			case LogLevel::warning:
				reshade::log::message(reshade::log::level::warning, message);
				break;
			case LogLevel::debug:
				reshade::log::message(reshade::log::level::debug, message);
				break;
			default:
				reshade::log::message(reshade::log::level::info, message);
				break;
			}
		}

		bool is_hdr_format(DXGI_FORMAT format)
		{
			return format == DXGI_FORMAT_R10G10B10A2_UNORM ||
			       format == DXGI_FORMAT_R16G16B16A16_FLOAT;
		}

		std::string format_name(DXGI_FORMAT format)
		{
			switch (format)
			{
			case DXGI_FORMAT_R8G8B8A8_UNORM:
				return "R8G8B8A8_UNORM";
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
				return "R8G8B8A8_UNORM_SRGB";
			case DXGI_FORMAT_B8G8R8A8_UNORM:
				return "B8G8R8A8_UNORM";
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				return "B8G8R8A8_UNORM_SRGB";
			case DXGI_FORMAT_R10G10B10A2_UNORM:
				return "R10G10B10A2_UNORM";
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
				return "R16G16B16A16_FLOAT";
			default:
				return "format " + std::to_string(static_cast<unsigned>(format));
			}
		}

		std::string color_space_name(DXGI_COLOR_SPACE_TYPE color_space)
		{
			switch (color_space)
			{
			case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709:
				return "sRGB";
			case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709:
				return "scRGB";
			case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
				return "HDR10/PQ";
			case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020:
				return "BT.2020";
			default:
				return "color-space " + std::to_string(static_cast<unsigned>(color_space));
			}
		}

		// The default route; the others are explicit developer switches.
		bool uses_inprocess_route(const Config &config)
		{
			return !config.inprocess_ngx_probe && !config.own_presentation &&
			       !config.external_worker;
		}

		bool dlssg_model_present()
		{
			std::error_code ec;
			if (std::filesystem::is_regular_file(g_environment.game_dir / L"nvngx_dlssg.dll", ec))
				return true;
			// Local portability fix for a read-only game directory: the private
			// runtime copy is preloaded below, so it is usable on either session.
			return std::filesystem::is_regular_file(
				g_environment.runtime_dir / L"nvngx_dlssg.dll", ec);
		}

		// The bridge opens NGX with the game executable's directory. Preload the
		// model from the private runtime so its feature lookup finds this module
		// even when nvngx_dlssg.dll cannot be placed beside ffxiv_dx11.exe.
		void preload_inprocess_dlssg_model(const std::filesystem::path &runtime_dir)
		{
			if (GetModuleHandleW(L"nvngx_dlssg.dll") != nullptr)
				return;
			const auto path = runtime_dir / L"nvngx_dlssg.dll";
			std::error_code ec;
			if (!std::filesystem::is_regular_file(path, ec))
				return;
			const HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (module != nullptr)
				log_info("In-process FG: preloaded nvngx_dlssg.dll from " + path.parent_path().string());
			else
				log_warn("In-process FG: failed to preload " + path.string() + " (error " +
				         std::to_string(GetLastError()) + ")");
		}

		// Keeps runtime\nvngx_dlss.dll in step with the game's own file. The
		// standalone bridge runs from that folder; without the model there its
		// D3D12 session was seen to report no capabilities and to answer
		// UnableToInitializeFeature. NVIDIA's file is never redistributed.
		void stage_native_dlss_model(const std::filesystem::path &runtime_dir)
		{
			const auto staged = runtime_dir / L"nvngx_dlss.dll";
			const auto describe = [](const std::filesystem::path &path) {
				std::error_code ec;
				ModelFile file;
				file.version = file_version_string(path);
				file.size = std::filesystem::file_size(path, ec);
				if (ec)
					file.size = 0;
				return file;
			};
			std::error_code ec;
			for (const auto &directory : {g_environment.game_dir, g_environment.addon_dir})
			{
				const auto source = directory / L"nvngx_dlss.dll";
				if (!std::filesystem::is_regular_file(source, ec))
					continue;
				const bool exists = std::filesystem::is_regular_file(staged, ec);
				const ModelFile from = describe(source);
				if (exists && !staged_model_outdated(from, describe(staged)))
					return;
				// Copied under another name first, so an interrupted copy can
				// never be mistaken for the model.
				auto temporary = staged;
				temporary += L".tmp";
				std::filesystem::copy_file(
					source, temporary, std::filesystem::copy_options::overwrite_existing, ec);
				if (!ec && !MoveFileExW(temporary.c_str(), staged.c_str(),
				                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
					ec.assign(static_cast<int>(GetLastError()), std::system_category());
				if (!ec)
				{
					log_info("Standalone bridge: staged nvngx_dlss.dll " + from.version + " from " +
					         source.string());
					return;
				}
				log_warn("Standalone bridge: could not copy " + source.string() + " to " +
				         staged.string() + ": " + ec.message() +
				         (exists ? "; keeping the existing copy" : ""));
				std::error_code ignored;
				std::filesystem::remove(temporary, ignored);
				if (exists)
					return;
			}
			if (!std::filesystem::is_regular_file(staged, ec))
				log_warn("Standalone bridge: nvngx_dlss.dll was not found or could not be copied to "
				         "runtime\\; the native DLSS mirror cannot initialize.");
		}

		bool uses_bridge(const Config &config)
		{
			return g_environment.is_ffxiv && uses_inprocess_route(config) &&
			       !config.overlay_only && !config.synthetic_dlssg_inputs;
		}

		// ReShade normally loads a top-level dlss5-bridge.addon64 before us; if
		// it did not, load the bundled fork. Call only from AddonInit: ReShade's
		// add-on and event lists have no lock, and there they are not yet in use.
		// A thread or a later callback would race with the game's other threads.
		void load_bundled_bridge_if_needed(const Config &config)
		{
			if (!uses_bridge(config))
				return;

			if (const HMODULE loaded = GetModuleHandleW(L"dlss5-bridge.addon64"); loaded != nullptr)
			{
				if (GetProcAddress(loaded, "FfxivFgBridge_GetFrameV1") == nullptr)
					log_warn("dlss5-bridge.addon64 is loaded but has no FFXIV frame export; "
					         "replace it with the bundled fork for the standalone path.");
				return;
			}
			// The bridge reroutes the game's DLSS, so it is not loaded for nothing.
			if (!config.frame_generation_enabled)
			{
				log_info("Frame generation is off; the bundled bridge is not loaded.");
				return;
			}

			const auto bundled = g_environment.runtime_dir / L"dlss5-bridge.addon64";
			std::error_code ec;
			if (!std::filesystem::is_regular_file(bundled, ec))
			{
				log_warn("No dlss5-bridge.addon64 is loaded and no bundled copy exists at " +
				         bundled.string() +
				         ". Place the bridge fork at runtime\\dlss5-bridge.addon64 or load it as a "
				         "top-level ReShade add-on.");
				return;
			}

			log_info("No dlss5-bridge.addon64 is loaded; loading the bundled standalone fork from " +
			         bundled.string());
			stage_native_dlss_model(g_environment.runtime_dir);
			const HMODULE bridge =
				LoadLibraryExW(bundled.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (bridge == nullptr)
				log_error("Standalone bridge: failed to load bundled dlss5-bridge.addon64 (error " +
				          std::to_string(GetLastError()) + ")");
			else if (GetProcAddress(bridge, "FfxivFgBridge_GetFrameV1") == nullptr)
				log_warn("Standalone bridge: the loaded add-on does not export FfxivFgBridge_GetFrameV1.");
			else
				log_info("Standalone bridge: dlss5-bridge fork loaded by FFXIVFrameGen; "
				         "the native DLSS mirror can supply depth/motion without RenoDX.");
		}

		DXGI_COLOR_SPACE_TYPE dxgi_color_space(reshade::api::color_space space)
		{
			switch (space)
			{
			case reshade::api::color_space::hdr10_pq:
				return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
			case reshade::api::color_space::scrgb:
				return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
			default:
				return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
			}
		}

		void find_block_reason_locked()
		{
			g_blocked = false;
			g_block_reason.clear();
			if (g_config.require_renodx_nr && !g_environment.modules.renodx_dlss5)
			{
				g_blocked = true;
				g_block_reason = "RenoDX DLSS5 NR is required but is not loaded.";
				return;
			}
			if (g_config.require_lightwarden && !g_environment.modules.lightwarden)
			{
				g_blocked = true;
				g_block_reason = "Lightwarden is required but is not loaded.";
				return;
			}
			if (uses_inprocess_route(g_config))
			{
				// Only NVIDIA's DLSS-G model is needed, no Streamline files.
				if (g_config.frame_generation_enabled && !g_config.overlay_only &&
				    !dlssg_model_present())
				{
					g_blocked = true;
					g_block_reason = "Copy nvngx_dlssg.dll next to the game executable or into the add-on's "
					                 "runtime folder, then restart the game.";
				}
				return;
			}
			if (!g_environment.private_runtime.complete)
			{
				g_blocked = true;
				g_block_reason = "Private Streamline/DLSS-G runtime is incomplete.";
				return;
			}
		}

		void update_block_reason_locked()
		{
			find_block_reason_locked();
			inprocess_fg_set_blocked(g_blocked);
		}

		void on_device(reshade::api::device *device)
		{
			if (device == nullptr || device->get_api() != reshade::api::device_api::d3d11)
				return;

			auto *d3d11 = reinterpret_cast<ID3D11Device *>(device->get_native());
			if (d3d11 == nullptr)
				return;
			external_fg_set_device(d3d11);

			ComPtr<IDXGIDevice> dxgi_device;
			ComPtr<IDXGIAdapter> adapter;
			DXGI_ADAPTER_DESC description{};
			if (SUCCEEDED(d3d11->QueryInterface(IID_PPV_ARGS(&dxgi_device))) &&
			    SUCCEEDED(dxgi_device->GetAdapter(&adapter)) &&
			    SUCCEEDED(adapter->GetDesc(&description)))
			{
				char adapter_name[256]{};
				WideCharToMultiByte(
					CP_UTF8, 0, description.Description, -1, adapter_name,
					static_cast<int>(std::size(adapter_name)), nullptr, nullptr);
				std::lock_guard lock(g_state_mutex);
				g_swapchain.adapter_name = adapter_name;
				g_swapchain.dedicated_video_memory = description.DedicatedVideoMemory;
			}
		}

		void on_init_swapchain(reshade::api::swapchain *swapchain, bool resize)
		{
			if (swapchain == nullptr ||
			    swapchain->get_device()->get_api() != reshade::api::device_api::d3d11)
				return;

			auto *native = reinterpret_cast<IDXGISwapChain *>(swapchain->get_native());
			if (native == nullptr)
				return;
			external_fg_observe_swapchain(native);
			inprocess_fg_observe_swapchain(native, swapchain->get_hwnd());
			inprocess_fg_set_color_space(
				swapchain->get_hwnd(), dxgi_color_space(swapchain->get_color_space()));

			DXGI_SWAP_CHAIN_DESC desc{};
			if (FAILED(native->GetDesc(&desc)))
				return;

			SwapchainState state;
			state.valid = true;
			state.native_swapchain = native;
			state.hwnd = swapchain->get_hwnd();
			state.width = desc.BufferDesc.Width;
			state.height = desc.BufferDesc.Height;
			state.format = static_cast<std::uint32_t>(desc.BufferDesc.Format);
			state.buffer_count = desc.BufferCount;
			state.hdr10 = state.format == static_cast<std::uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM);
			state.scrgb = state.format == static_cast<std::uint32_t>(DXGI_FORMAT_R16G16B16A16_FLOAT);
			state.hdr_supported = is_hdr_format(desc.BufferDesc.Format);
			const auto reshade_color_space = swapchain->get_color_space();
			state.hdr10 = reshade_color_space == reshade::api::color_space::hdr10_pq;
			state.scrgb = reshade_color_space == reshade::api::color_space::scrgb;

			ComPtr<IDXGISwapChain3> swapchain3;
			if (SUCCEEDED(native->QueryInterface(IID_PPV_ARGS(&swapchain3))))
			{
				UINT support = 0;
				if (SUCCEEDED(swapchain3->CheckColorSpaceSupport(
						DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support)))
					state.hdr_supported = state.hdr_supported || (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0;
			}

			std::lock_guard lock(g_state_mutex);
			state.adapter_name = g_swapchain.adapter_name;
			state.dedicated_video_memory = g_swapchain.dedicated_video_memory;
			g_swapchain = state;
			g_blocked = false;
			update_block_reason_locked();
			log_info(
				"DX11 swapchain " + (resize ? std::string("resized") : std::string("created")) +
				": " + std::to_string(state.width) + "x" + std::to_string(state.height) +
				", " + format_name(desc.BufferDesc.Format) +
				", buffers=" + std::to_string(state.buffer_count) +
				", HDR=" + (state.hdr10 ? "PQ" : state.scrgb ? "scRGB" : "SDR"));

			if (g_config.probe_shared_textures)
			{
				auto *d3d11 = reinterpret_cast<ID3D11Device *>(swapchain->get_device()->get_native());
				std::string error;
				if (g_shared_capture.initialize(
						d3d11, state.width, state.height, desc.BufferDesc.Format, error))
				{
					log_info("Shared D3D11 -> D3D12 capture probe ready.");
				}
				else
				{
					log_error("Shared D3D11 -> D3D12 capture probe failed: " + error);
				}
			}
		}

		void on_destroy_swapchain(reshade::api::swapchain *swapchain, bool resize)
		{
			if (swapchain == nullptr ||
			    swapchain->get_device()->get_api() != reshade::api::device_api::d3d11)
				return;
			external_fg_forget_swapchain(reinterpret_cast<void *>(swapchain->get_native()));
			inprocess_fg_forget_swapchain(reinterpret_cast<void *>(swapchain->get_native()));
			std::lock_guard lock(g_state_mutex);
			if (g_swapchain.valid &&
			    g_swapchain.native_swapchain == reinterpret_cast<void *>(swapchain->get_native()))
			{
				g_swapchain.valid = false;
				log_info(resize ? "DX11 swapchain destroyed for resize."
				                : "DX11 swapchain destroyed.");
			}
			g_shared_capture.shutdown();
		}

		void on_present(
			reshade::api::command_queue *, reshade::api::swapchain *swapchain, const reshade::api::rect *,
			const reshade::api::rect *, std::uint32_t, const reshade::api::rect *)
		{
			if (swapchain != nullptr &&
			    swapchain->get_device()->get_api() == reshade::api::device_api::d3d11)
			{
				// Lightwarden can switch HDR on after the swapchain was created.
				inprocess_fg_set_color_space(
					swapchain->get_hwnd(), dxgi_color_space(swapchain->get_color_space()));
				const auto current = swapchain->get_current_back_buffer();
				if (current.handle != 0)
				g_shared_capture.capture(
					reinterpret_cast<ID3D11Texture2D *>(current.handle));
			}

			const auto now = Clock::now();
			bool refresh = false;
			{
				std::lock_guard lock(g_state_mutex);
				++g_presents;
				++g_fps_frames;
				const double seconds = std::chrono::duration<double>(now - g_fps_started).count();
				if (seconds >= 1.0)
				{
					g_fps = static_cast<double>(g_fps_frames) / seconds;
					g_fps_frames = 0;
					g_fps_started = now;
					refresh = true;
				}
			}

			if (!refresh)
				return;

			// Module/marker/runtime state can change after our add-on loads
			// (ReShade loads add-ons in directory order). Refresh off the
			// per-frame path, at most once per second.
			std::lock_guard lock(g_state_mutex);
			refresh_environment(g_environment, g_config);
			g_environment.modules.reshade = true;
			update_block_reason_locked();
		}

		void on_reshade_present(reshade::api::effect_runtime *runtime)
		{
			if (runtime == nullptr)
				return;
			static std::atomic<int> last_effects_state{-1};
			const int effects_state = runtime->get_effects_state() ? 1 : 0;
			if (last_effects_state.exchange(effects_state) != effects_state)
			{
				if (effects_state)
					log_info("ReShade effects state: enabled.");
				else
					log_warn("ReShade effects state: DISABLED (the ReShade Effects toggle / F9 is off).");
			}
			const auto current = runtime->get_current_back_buffer();
			if (current.handle != 0)
				presentation_owner_capture_reshade_present(
					reinterpret_cast<void *>(static_cast<std::uintptr_t>(current.handle)));
		}
	}

	StatusSnapshot status_snapshot()
	{
		std::lock_guard lock(g_state_mutex);
		StatusSnapshot snapshot;
		snapshot.config = g_config;
		snapshot.environment = g_environment;
		snapshot.swapchain = g_swapchain;
		snapshot.presents = g_presents;
		snapshot.fps = g_fps;
		snapshot.frame_generation_implemented = true;
		snapshot.blocked = g_blocked;
		snapshot.block_reason = g_block_reason;
		const auto capture = g_shared_capture.status();
		snapshot.shared_capture_ready = capture.ready;
		snapshot.shared_capture_copies = capture.copies;
		snapshot.shared_capture_error = capture.error;
		const auto presentation = presentation_owner_status();
		snapshot.presentation_hooks_installed = presentation.hooks_installed;
		snapshot.presentation_wrapped = presentation.wrapped_swapchain_created;
		snapshot.presentation_presents = presentation.presents;
		snapshot.dlssg_initialized = presentation.dlssg_initialized;
		snapshot.dlssg_ready = presentation.dlssg_ready;
		snapshot.dlssg_have_state = presentation.dlssg_have_state;
		snapshot.dlssg_status = presentation.dlssg_status;
		snapshot.dlssg_frames_presented = presentation.dlssg_frames_presented;
		snapshot.dlssg_max_generated_frames = presentation.dlssg_max_generated_frames;
		snapshot.presentation_error = presentation.error;
		snapshot.inprocess = inprocess_fg_status();
		return snapshot;
	}

	bool set_frame_generation_enabled(bool enabled, std::string &message)
	{
		message.clear();
		std::lock_guard lock(g_state_mutex);
		if (g_config.frame_generation_enabled == enabled)
			return true;
		g_config.frame_generation_enabled = enabled;
		update_block_reason_locked();
		inprocess_fg_set_enabled(enabled);
		log_info(std::string("ReShade UI: general.frame_generation_enabled=") +
		         (enabled ? "1" : "0"));
		std::string error;
		if (write_default_config(g_environment.config_path, g_config, error))
		{
			message = "Saved to FFXIVFrameGen.ini.";
			if (enabled && uses_bridge(g_config) &&
			    GetModuleHandleW(L"dlss5-bridge.addon64") == nullptr)
				message += " Restart the game to load the bridge and start frame generation.";
			return true;
		}
		message = "Applied for this session; could not save FFXIVFrameGen.ini: " + error;
		log_warn("ReShade UI: " + message);
		return false;
	}
}

using namespace ffxiv_framegen;

extern "C" __declspec(dllexport) const char *NAME = kName;
extern "C" __declspec(dllexport) const char *DESCRIPTION = kDescription;

namespace
{
	struct InProcessNgxProbe
	{
		ID3D12Device *device = nullptr;
		IDXGIFactory2 *factory = nullptr;
		DlssgHost *host = nullptr;
	};
	InProcessNgxProbe g_inprocess_probe;

	// Minimal in-process feasibility probe: load the private Streamline runtime
	// and initialize DLSS-G *before* RenoDX/Lightwarden get a chance to set up
	// NGX. No swapchain is created and nothing is presented. If this succeeds
	// and RenoDX NR still gets bridge frames, a real in-process helper may be
	// possible; if NR breaks, the second-NGX conflict is confirmed.
	void run_inprocess_ngx_probe(const std::filesystem::path &runtime_dir)
	{
		if (g_inprocess_probe.host != nullptr)
			return;
		log_info("In-process NGX probe: creating D3D12 device/factory before RenoDX...");
		ComPtr<IDXGIFactory2> factory;
		HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
		if (FAILED(hr) || !factory)
		{
			log_error("In-process NGX probe: CreateDXGIFactory2 failed 0x" +
			          std::to_string(static_cast<unsigned>(hr)));
			return;
		}
		ComPtr<ID3D12Device> device;
		hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
		if (FAILED(hr) || !device)
		{
			log_error("In-process NGX probe: D3D12CreateDevice failed 0x" +
			          std::to_string(static_cast<unsigned>(hr)));
			return;
		}
		auto *host = new DlssgHost();
		std::string error;
		const bool ok = host->initialize(runtime_dir, device.Get(), factory.Get(), error);
		const DlssgHostStatus status = host->status();
		if (ok)
		{
			log_info("In-process NGX probe: private Streamline DLSS-G initialized early. "
			         "initialized=" + std::to_string(status.initialized ? 1 : 0) +
			         " proxy=" + std::to_string(status.proxy_ready ? 1 : 0) +
			         " functions=" + std::to_string(status.dlssg_functions_ready ? 1 : 0) +
			         " reflex=" + std::to_string(status.reflex_ready ? 1 : 0));
			// Intentionally keep the device, factory and host alive for the
			// process lifetime: unloading Streamline from a ReShade addon can
			// hang in slShutdown/loader teardown.
			g_inprocess_probe.device = device.Detach();
			g_inprocess_probe.factory = factory.Detach();
			g_inprocess_probe.host = host;
		}
		else
		{
			log_error("In-process NGX probe: early private Streamline DLSS-G init failed: " +
			          (error.empty() ? status.error : error));
			// Keep the host allocated too; its destructor may touch Streamline.
		}
	}
}

extern "C" __declspec(dllexport) BOOL AddonInit(HMODULE module, HMODULE reshade_module)
{
	if (!reshade::register_addon(module, reshade_module))
		return FALSE;
	g_registered = true;

	const auto addon_dir = module_path(module).parent_path();
	const auto config_path = choose_config_path(addon_dir);
	const auto log_path = choose_log_path(addon_dir);
	open_log(log_path);
	set_log_mirror(&mirror_log);

	Config config;
	if (!config_exists(config_path))
	{
		std::string error;
		if (!write_default_config(config_path, config, error))
			log_error(error);
	}
	std::string config_error;
	if (!load_config(config_path, config, config_error) && !config_error.empty())
		log_warn("Config loaded with warnings: " + config_error);

	{
		std::lock_guard lock(g_state_mutex);
		g_config = config;
		g_mirror_enabled.store(config.mirror_log_to_reshade, std::memory_order_relaxed);
		g_environment = build_environment(module, config);
		g_environment.config_path = config_path;
		g_environment.log_path = log_path;
		g_environment.modules.reshade = true;
		g_next_environment_refresh = Clock::now() + std::chrono::seconds(1);
		update_block_reason_locked();
	}

	log_info(std::string("Add-on initializing: ") + kName + " v" + kVersion);
	log_info("Add-on path: " + g_environment.executable.string());
	if (!g_environment.is_ffxiv && !config.allow_non_ffxiv_process)
	{
		log_error("Unsupported executable; no hooks installed.");
		reshade::unregister_addon(module);
		g_registered = false;
		set_log_mirror(nullptr);
		close_log();
		return FALSE;
	}
	if (!g_environment.is_ffxiv)
		log_warn("Running under a non-FFXIV executable because allow_non_ffxiv_process=1.");

	if (config.write_log_file == false)
	{
		// Keep the session already opened above; this flag controls only
		// whether a log file is expected for normal use. The file is still
		// useful for this early start-up path.
		log_info("write_log_file=0 ignored; the session log is still written.");
	}

	log_info("Config path: " + config_path.string());
	log_info("Log path: " + log_path.string());
	if (!g_environment.output_dir_note.empty())
		log_warn(g_environment.output_dir_note);
	for (const auto &line : environment_summary(g_environment))
		log_info(line);

	if (config.inprocess_ngx_probe)
	{
		run_inprocess_ngx_probe(g_environment.runtime_dir);
		log_info("In-process NGX probe mode: frame generation and presentation hooks are disabled; "
		         "RenoDX NR/bridge is expected to fail while the private Streamline is loaded.");
	}
	else if (config.own_presentation)
	{
		configure_presentation_owner(
			g_environment.runtime_dir.wstring(), config.frame_generation_enabled,
			config.synthetic_dlssg_inputs);
		if (g_blocked)
			log_warn("Presentation owner disabled: " + g_block_reason);
		else
		{
			std::string presentation_error;
			if (!install_presentation_hooks(presentation_error))
				log_error("Presentation owner hook install failed: " + presentation_error);
			else
			{
				log_info("Presentation owner is enabled (experimental SDR/HDR path).");
				if (config.frame_generation_enabled && g_environment.is_ffxiv)
				{
					std::string camera_error;
					if (install_native_camera_hook(camera_error))
						log_info("Native FFXIV camera hook installed.");
					else
						log_warn(
							"Native FFXIV camera hook unavailable: " + camera_error +
							"; falling back to Lightwarden camera data.");
				}
			}
		}
	}
	else if (uses_inprocess_route(config))
	{
		load_bundled_bridge_if_needed(config);
		if (!config.overlay_only)
			preload_inprocess_dlssg_model(g_environment.runtime_dir);
		configure_inprocess_fg(
			config, g_environment.runtime_dir, g_environment.game_dir, log_path.parent_path());
		if (g_blocked)
			log_error("In-process FG is blocked: " + g_block_reason);
		if (config.overlay_only)
			log_warn("Display test mode (overlay_only=1): no frames are generated.");
		else if (config.synthetic_dlssg_inputs)
			log_warn("Synthetic depth/motion/camera test mode.");
		else if (g_environment.is_ffxiv)
		{
			std::string camera_error;
			if (install_native_camera_hook(camera_error))
				log_info("Native FFXIV camera hook installed.");
			else
				log_warn("Native FFXIV camera hook unavailable: " + camera_error +
				         "; falling back to Lightwarden camera data.");
		}
		if (!config.frame_generation_enabled)
			log_info("In-process FG is ready; frame generation is disabled until enabled in the "
			         "ReShade overlay.");
	}
	else if (config.frame_generation_enabled)
	{
		configure_external_fg(
			g_environment.runtime_dir.wstring(), true, config.synthetic_dlssg_inputs);
		if (config.synthetic_dlssg_inputs)
			log_warn("External FG synthetic test mode: appending a green test frame after the real Present.");
		else if (g_environment.is_ffxiv)
		{
			std::string camera_error;
			if (install_native_camera_hook(camera_error))
				log_info("Native FFXIV camera hook installed for external FG.");
			else
				log_warn("Native FFXIV camera hook unavailable: " + camera_error);
		}
	}

	reshade::register_event<reshade::addon_event::init_device>(&on_device);
	reshade::register_event<reshade::addon_event::init_swapchain>(&on_init_swapchain);
	reshade::register_event<reshade::addon_event::destroy_swapchain>(&on_destroy_swapchain);
	reshade::register_event<reshade::addon_event::present>(&on_present);
	reshade::register_event<reshade::addon_event::reshade_present>(&on_reshade_present);
	reshade::register_overlay(kName, &draw_overlay);

	log_info("Add-on initialized.");
	return TRUE;
}

extern "C" __declspec(dllexport) void AddonUninit(HMODULE module, HMODULE)
{
	log_info("Add-on unloading.");
	shutdown_external_fg();
	shutdown_inprocess_fg();
	const auto capture = g_shared_capture.status();
	if (capture.ready || capture.copies != 0)
		log_info("Shared capture copies: " + std::to_string(capture.copies));
	reshade::unregister_overlay(kName, &draw_overlay);
	reshade::unregister_event<reshade::addon_event::init_device>(&on_device);
	reshade::unregister_event<reshade::addon_event::init_swapchain>(&on_init_swapchain);
	reshade::unregister_event<reshade::addon_event::destroy_swapchain>(&on_destroy_swapchain);
	reshade::unregister_event<reshade::addon_event::present>(&on_present);
	reshade::unregister_event<reshade::addon_event::reshade_present>(&on_reshade_present);
	remove_presentation_hooks();
	if (g_registered)
		reshade::unregister_addon(module);
	g_registered = false;
	set_log_mirror(nullptr);
	close_log();
	g_shared_capture.shutdown();
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH)
		DisableThreadLibraryCalls(module);
	return TRUE;
}
