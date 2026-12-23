#pragma once

#include <windows.h>
#include <d3d11.h>

#include <string>

namespace ffxiv_framegen
{
	// Lightweight path: do not own or replace the game's swapchain. ReShade,
	// RenoDX and Lightwarden keep their original pipeline. The add-on only
	// observes the native swapchain behind ReShade's proxy and appends extra
	// frames after the game's real Present.
	void configure_external_fg(const std::wstring &runtime_dir, bool frame_generation_enabled,
	                           bool synthetic_test);
	void external_fg_set_device(ID3D11Device *device);
	void external_fg_observe_swapchain(IDXGISwapChain *native);
	void external_fg_forget_swapchain(void *native);
	void shutdown_external_fg();
}
