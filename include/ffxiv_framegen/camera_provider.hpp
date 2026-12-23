#pragma once

#include <array>
#include <string>

namespace ffxiv_framegen
{
	struct CameraSample
	{
		bool valid = false;
		std::array<float, 16> view{};
		std::array<float, 16> projection{};
		float fov = 0.0f;
		float aspect = 0.0f;
		float near_plane = 0.1f;
		float far_plane = 0.0f;
		bool infinite = true;
		bool inverted = true;
	};

	// Preferred source: the game's native Render.Camera pointer captured from
	// the engine's queued DLSS jitter getter (the same read-only observation
	// point used by reference FFXIV frame-generation work).
	bool install_native_camera_hook(std::string &error);
	bool read_ffxiv_camera(CameraSample &out, std::string &error);

	// Fallback source: Lightwarden's depth/Atmos/DoF shared-memory camera data.
	bool read_lightwarden_camera(CameraSample &out, std::string &error);
}
