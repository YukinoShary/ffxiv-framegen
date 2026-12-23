#pragma once

#include <string>

namespace ffxiv_framegen
{
	// Applies the [general] master switch to the running in-process route and
	// writes it back to the active INI. Returns true when the file was saved.
	bool set_frame_generation_enabled(bool enabled, std::string &message);
}
