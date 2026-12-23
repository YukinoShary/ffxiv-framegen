#pragma once

#include <cstdint>
#include <string>

namespace ffxiv_framegen
{
	struct PresentationOwnerStatus
	{
		bool hooks_installed = false;
		bool wrapped_swapchain_created = false;
		std::uint64_t presents = 0;
		bool dlssg_initialized = false;
		bool dlssg_ready = false;
		bool dlssg_have_state = false;
		std::uint32_t dlssg_status = 0;
		std::uint32_t dlssg_frames_presented = 0;
		std::uint32_t dlssg_max_generated_frames = 0;
		std::string error;
	};

	bool install_presentation_hooks(std::string &error);
	void remove_presentation_hooks();
	bool presentation_owner_capture_reshade_present(void *texture);
	PresentationOwnerStatus presentation_owner_status();
	void shutdown_presentation_owner();
	void configure_presentation_owner(
		const std::wstring &runtime_dir, bool frame_generation_enabled,
		bool synthetic_dlssg_inputs);
}
