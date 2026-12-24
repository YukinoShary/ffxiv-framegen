#include "ffxiv_framegen/nr_bridge.hpp"

#include <windows.h>

#include "ffxiv_fg_bridge_contract.h"

namespace ffxiv_framegen
{
	namespace
	{
		HMODULE bridge_module()
		{
			return GetModuleHandleW(L"dlss5-bridge.addon64");
		}

		PFN_FfxivFgBridge_GetFrameV1 get_export()
		{
			HMODULE module = bridge_module();
			if (module == nullptr)
				return nullptr;
			return reinterpret_cast<PFN_FfxivFgBridge_GetFrameV1>(
				GetProcAddress(module, "FfxivFgBridge_GetFrameV1"));
		}
	}

	bool nr_bridge_contract_available()
	{
		return get_export() != nullptr;
	}

	bool query_nr_bridge_frame(NrBridgeFrame &frame, std::string &error)
	{
		frame = {};
		error.clear();
		const auto get_frame = get_export();
		if (get_frame == nullptr)
		{
			error = bridge_module() == nullptr
			            ? "dlss5-bridge.addon64 is not loaded; restart the game with frame generation enabled"
			            : "dlss5-bridge does not export FfxivFgBridge_GetFrameV1 (use the FFXIVFrameGen bridge fork)";
			return false;
		}

		FfxivFgBridgeFrameV1 raw{};
		raw.struct_size = sizeof(raw);
		const bool ok = get_frame(&raw);
		if (!ok || raw.valid == 0)
		{
			if (raw.depth != nullptr)
				raw.depth->Release();
			if (raw.motion != nullptr)
				raw.motion->Release();
			if (raw.depth_handle != nullptr)
				CloseHandle(raw.depth_handle);
			if (raw.motion_handle != nullptr)
				CloseHandle(raw.motion_handle);
			error = "the bridge has no current frame with valid depth/motion inputs";
			return false;
		}
		if (raw.version < 1 || raw.version > FFXIV_FG_BRIDGE_CONTRACT_VERSION)
		{
			if (raw.depth != nullptr)
				raw.depth->Release();
			if (raw.motion != nullptr)
				raw.motion->Release();
			if (raw.depth_handle != nullptr)
				CloseHandle(raw.depth_handle);
			if (raw.motion_handle != nullptr)
				CloseHandle(raw.motion_handle);
			error = "unsupported bridge contract version " + std::to_string(raw.version);
			return false;
		}

		frame.frame_id = raw.frame_id;
		frame.resource_generation = raw.resource_generation;
		frame.source = raw.source;
		frame.width = raw.color_width;
		frame.height = raw.color_height;
		frame.render_width = raw.render_width;
		frame.render_height = raw.render_height;
		frame.output_width = raw.output_width;
		frame.output_height = raw.output_height;
		frame.depth_width = raw.depth_width;
		frame.depth_height = raw.depth_height;
		frame.depth_format = raw.depth_format;
		frame.motion_width = raw.motion_width;
		frame.motion_height = raw.motion_height;
		frame.motion_format = raw.motion_format;
		frame.jitter_x = raw.jitter_x;
		frame.jitter_y = raw.jitter_y;
		frame.motion_scale_x = raw.motion_scale_x;
		frame.motion_scale_y = raw.motion_scale_y;
		frame.reset = raw.reset;
		frame.depth_is_placeholder = raw.depth_is_placeholder;
		frame.depth.Attach(raw.depth);
		frame.motion.Attach(raw.motion);
		frame.depth_handle = raw.depth_handle;
		frame.motion_handle = raw.motion_handle;
		return true;
	}
}
