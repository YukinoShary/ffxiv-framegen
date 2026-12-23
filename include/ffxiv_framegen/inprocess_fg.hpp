#pragma once

#include <windows.h>
#include <d3d11.h>

#include <cstdint>
#include <filesystem>
#include <string>

#include "ffxiv_framegen/config.hpp"

namespace ffxiv_framegen
{
	// Single-process frame generation. The game's swapchain, ReShade, RenoDX and
	// Lightwarden are left alone: finished frames are copied below ReShade on the
	// GPU, interpolated by DLSS-G through NGX, and shown by a dedicated thread on
	// a DirectComposition layer (or popup window) over the game's client area.
	struct InprocessFgStatus
	{
		bool configured = false;
		bool running = false;         // DLSS-G feature and presenter exist
		bool overlay_visible = false;
		std::string state;
		std::string error;
		double base_fps = 0.0;
		double display_fps = 0.0;
		std::uint64_t generated = 0;
		std::uint64_t real = 0;
		std::uint64_t dropped = 0;
	};

	void configure_inprocess_fg(const Config &config, const std::filesystem::path &runtime_dir,
	                            const std::filesystem::path &game_dir,
	                            const std::filesystem::path &data_dir);
	void inprocess_fg_set_enabled(bool enabled);
	void inprocess_fg_set_blocked(bool blocked);
	void inprocess_fg_observe_swapchain(IDXGISwapChain *native, void *window);
	void inprocess_fg_set_color_space(void *window, DXGI_COLOR_SPACE_TYPE color_space);
	void inprocess_fg_forget_swapchain(void *native);
	void shutdown_inprocess_fg();
	InprocessFgStatus inprocess_fg_status();
}
