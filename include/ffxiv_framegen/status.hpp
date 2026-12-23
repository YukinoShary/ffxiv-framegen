#pragma once

#include <cstdint>
#include <string>

#include "ffxiv_framegen/config.hpp"
#include "ffxiv_framegen/environment.hpp"
#include "ffxiv_framegen/inprocess_fg.hpp"

namespace ffxiv_framegen
{
	struct SwapchainState
	{
		bool valid = false;
		void *native_swapchain = nullptr;
		void *hwnd = nullptr;
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		std::uint32_t format = 0;
		std::uint32_t buffer_count = 0;
		bool hdr10 = false;
		bool scrgb = false;
		bool hdr_supported = false;
		std::string adapter_name;
		std::uint64_t dedicated_video_memory = 0;
	};

	struct StatusSnapshot
	{
		Config config;
		Environment environment;
		SwapchainState swapchain;
		std::uint64_t presents = 0;
		double fps = 0.0;
		bool frame_generation_implemented = false;
		bool blocked = false;
		std::string block_reason;
		bool shared_capture_ready = false;
		std::uint64_t shared_capture_copies = 0;
		std::string shared_capture_error;
		bool presentation_hooks_installed = false;
		bool presentation_wrapped = false;
		std::uint64_t presentation_presents = 0;
		bool dlssg_initialized = false;
		bool dlssg_ready = false;
		bool dlssg_have_state = false;
		std::uint32_t dlssg_status = 0;
		std::uint32_t dlssg_frames_presented = 0;
		std::uint32_t dlssg_max_generated_frames = 0;
		std::string presentation_error;
		InprocessFgStatus inprocess;
	};

	StatusSnapshot status_snapshot();
}
