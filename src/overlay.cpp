#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <cstdio>
#include <string>

#include "ffxiv_framegen/overlay.hpp"
#include "ffxiv_framegen/nr_bridge.hpp"
#include "ffxiv_framegen/runtime_config.hpp"
#include "ffxiv_framegen/status.hpp"
#include "ffxiv_framegen/version.hpp"

namespace ffxiv_framegen
{
	namespace
	{
		std::string g_settings_message;
		bool g_settings_message_ok = true;

		const char *yes_no(bool value)
		{
			return value ? "yes" : "no";
		}

		void row(const char *label, const std::string &value)
		{
			ImGui::TextUnformatted(label);
			ImGui::SameLine(230.0f);
			ImGui::TextWrapped("%s", value.c_str());
		}

		const char *module_state(bool loaded)
		{
			return loaded ? "loaded" : "not loaded";
		}
	}

	void draw_overlay(reshade::api::effect_runtime *)
	{
		const StatusSnapshot status = status_snapshot();
		ImGui::SetNextWindowSize(ImVec2(640.0f, 680.0f), ImGuiCond_FirstUseEver);
		if (!ImGui::Begin(kName, nullptr, ImGuiWindowFlags_NoCollapse))
		{
			ImGui::End();
			return;
		}

		ImGui::TextUnformatted(kName);
		ImGui::SameLine();
		ImGui::TextDisabled("v%s", kVersion);
		ImGui::Separator();

		ImGui::TextWrapped(
			"DLSS-G 2x inside the game process, shown on top of the game. "
			"Depth/motion come from the dlss5-bridge fork, the camera from the game. "
			"RTSS/RivaTuner must be disabled or excluded.");
		ImGui::Spacing();

		ImGui::Separator();
		ImGui::TextUnformatted("General");
		ImGui::Spacing();
		bool enabled = status.config.frame_generation_enabled;
		const bool can_toggle = status.inprocess.configured;
		if (!can_toggle)
			ImGui::BeginDisabled();
		if (ImGui::Checkbox("Frame generation enabled", &enabled))
		{
			g_settings_message_ok = set_frame_generation_enabled(enabled, g_settings_message);
		}
		if (!can_toggle)
			ImGui::EndDisabled();
		ImGui::SameLine();
		ImGui::TextDisabled("(general.frame_generation_enabled)");
		row("Multiplier", "2x (fixed in this build)");
		ImGui::TextDisabled("Changes apply immediately and are saved to FFXIVFrameGen.ini.");
		if (!g_settings_message.empty())
		{
			ImGui::PushTextWrapPos(0.0f);
			ImGui::TextColored(g_settings_message_ok ? ImVec4(0.55f, 0.9f, 0.6f, 1.0f)
			                                         : ImVec4(1.0f, 0.55f, 0.2f, 1.0f),
			                   "%s", g_settings_message.c_str());
			ImGui::PopTextWrapPos();
		}
		ImGui::Spacing();

		if (status.blocked)
		{
			ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.2f, 1.0f), "Blocked");
			ImGui::SameLine(230.0f);
			ImGui::TextWrapped("%s", status.block_reason.c_str());
		}
		else
		{
			const InprocessFgStatus &fg = status.inprocess;
			row("Frame generation", fg.state);
			if (!fg.error.empty())
				row("Last error", fg.error);
			if (fg.running)
			{
				char fps[96]{};
				std::snprintf(fps, sizeof(fps), "%.1f -> %.1f", fg.base_fps, fg.display_fps);
				row("Game -> displayed fps", fps);
				row("Display surface", fg.overlay_visible ? "visible" : "hidden");
				row("Generated / real / dropped", std::to_string(fg.generated) + " / " +
				                                      std::to_string(fg.real) + " / " +
				                                      std::to_string(fg.dropped));
			}
		}

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::TextUnformatted("Runtime");
		ImGui::Spacing();

		row("FFXIV process", status.environment.is_ffxiv ? "yes" : "no");
		row("Executable version", status.environment.executable_version);
		row("ReShade dxgi.dll", status.environment.reshade_version);
		row("Add-on path", status.environment.addon_dir.string());
		row("Config", status.environment.config_path.string());
		row("Private runtime", status.environment.runtime_dir.string());
		row("Runtime complete", status.environment.private_runtime.complete ? "yes" : "no");
		row("Present count", std::to_string(status.presents));
		{
			char fps[64]{};
			std::snprintf(fps, sizeof(fps), "%.1f", status.fps);
			row("Real frames / s", fps);
		}
		row("Shared capture", status.shared_capture_ready ? "ready" : "not ready");
		row("Shared copies", std::to_string(status.shared_capture_copies));
		if (!status.shared_capture_error.empty())
			row("Capture error", status.shared_capture_error);
		row("Presentation hooks", status.presentation_hooks_installed ? "installed" : "off");
		row("Wrapped swapchain", status.presentation_wrapped ? "yes" : "no");
		row("D3D12 presents", std::to_string(status.presentation_presents));
		row("DLSS-G initialized", status.dlssg_initialized ? "yes" : "no");
		row("DLSS-G ready", status.dlssg_ready ? "yes" : "no");
		if (status.dlssg_have_state)
		{
			row("DLSS-G status", std::to_string(status.dlssg_status));
			row("DLSS-G frames/present", std::to_string(status.dlssg_frames_presented));
			row("DLSS-G max generated", std::to_string(status.dlssg_max_generated_frames));
		}
		if (!status.presentation_error.empty())
			row("Presentation error", status.presentation_error);

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::TextUnformatted("Current swapchain");
		ImGui::Spacing();
		if (status.swapchain.valid)
		{
			row("Size", std::to_string(status.swapchain.width) + " x " +
			            std::to_string(status.swapchain.height));
			row("Format", "DXGI format " + std::to_string(status.swapchain.format));
			row("Back buffers", std::to_string(status.swapchain.buffer_count));
			row("HDR format", yes_no(status.swapchain.hdr_supported));
			row("HDR10 / scRGB", std::string(status.swapchain.hdr10 ? "HDR10/PQ" : "not PQ") +
			                       " / " + (status.swapchain.scrgb ? "scRGB" : "not scRGB"));
			row("Adapter", status.swapchain.adapter_name.empty()
			                   ? "unknown"
			                   : status.swapchain.adapter_name);
			row("Dedicated VRAM",
			    std::to_string(status.swapchain.dedicated_video_memory / (1024ull * 1024ull)) +
			        " MiB");
		}
		else
		{
			ImGui::TextDisabled("No DX11 swapchain observed yet.");
		}

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::TextUnformatted("Coexistence modules");
		ImGui::Spacing();
		row("RenoDX DLSS5 NR", module_state(status.environment.modules.renodx_dlss5));
		row("DLSS5 bridge", module_state(status.environment.modules.dlss5_bridge));
		row("Lightwarden", module_state(status.environment.modules.lightwarden));
		row("SodiumNR", module_state(status.environment.modules.sodium_nr));
		row("SodiumDlssg", module_state(status.environment.modules.sodium_dlssg));
		row("SodiumStreamlineHost",
		    module_state(status.environment.modules.sodium_streamline_host));
		row("sl.interposer loaded",
		    yes_no(status.environment.modules.streamline_interposer));
		row("nvngx_dlssg loaded", yes_no(status.environment.modules.nvngx_dlssg));
		row("Lightwarden HDR marker",
		    status.environment.lightwarden_hdr_marker.exists
		        ? (status.environment.lightwarden_hdr_marker.enabled ? "enabled" : "disabled")
		        : "absent");
		row("Lightwarden DLSS marker",
		    status.environment.lightwarden_dlss_marker.exists
		        ? (status.environment.lightwarden_dlss_marker.enabled ? "enabled" : "disabled")
		        : "absent");

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::TextUnformatted("Private runtime files");
		ImGui::Spacing();
		for (const auto &file : status.environment.private_runtime.files)
		{
			ImGui::BulletText("%s", file.name.c_str());
			ImGui::SameLine(230.0f);
			if (file.exists)
				ImGui::Text("%s  (%llu bytes)", file.version.c_str(),
				            static_cast<unsigned long long>(file.size));
			else
				ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.35f, 1.0f), "missing");
		}

		ImGui::Spacing();
		ImGui::Separator();
		ImGui::TextUnformatted("RenoDX read-only frame contract");
		ImGui::Spacing();
		const bool bridge_export = nr_bridge_contract_available();
		row("Bridge export", bridge_export ? "available" : "not available");
		if (bridge_export)
		{
			NrBridgeFrame frame;
			std::string bridge_error;
			if (query_nr_bridge_frame(frame, bridge_error))
			{
				row("Frame ID", std::to_string(frame.frame_id));
				row("Source", frame.source == 1 ? "mirror" : "synthetic");
				row("Render extent", std::to_string(frame.render_width) + " x " +
				                        std::to_string(frame.render_height));
				row("Depth / motion", std::to_string(frame.depth_width) + " x " +
				                           std::to_string(frame.depth_height) + " / " +
				                           std::to_string(frame.motion_width) + " x " +
				                           std::to_string(frame.motion_height));
				char jitter[96]{};
				std::snprintf(jitter, sizeof(jitter), "%.4f, %.4f", frame.jitter_x, frame.jitter_y);
				row("Jitter", jitter);
				row("Depth placeholder", frame.depth_is_placeholder ? "yes" : "no");
			}
			else
			{
				row("Frame status", bridge_error);
			}
		}

		ImGui::End();
	}
}
