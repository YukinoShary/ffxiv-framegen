#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>
#include <utility>

namespace ffxiv_framegen
{
	// Latest successful DLSS-SR input published by the dlss5-bridge fork.
	// The textures are read-only inputs from the bridge; the bridge keeps
	// ownership of the DLSS-SR/NGX path.
	struct NrBridgeFrame
	{
		std::uint64_t frame_id = 0;
		std::uint64_t resource_generation = 0;
		std::uint32_t source = 0;
		std::uint32_t width = 0;
		std::uint32_t height = 0;
		std::uint32_t render_width = 0;
		std::uint32_t render_height = 0;
		std::uint32_t output_width = 0;
		std::uint32_t output_height = 0;
		std::uint32_t depth_width = 0;
		std::uint32_t depth_height = 0;
		std::uint32_t depth_format = 0;
		std::uint32_t motion_width = 0;
		std::uint32_t motion_height = 0;
		std::uint32_t motion_format = 0;
		float jitter_x = 0.0f;
		float jitter_y = 0.0f;
		float motion_scale_x = 1.0f;
		float motion_scale_y = 1.0f;
		std::uint32_t reset = 0;
		std::uint32_t depth_is_placeholder = 0;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> depth;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> motion;
		HANDLE depth_handle = nullptr;
		HANDLE motion_handle = nullptr;

		NrBridgeFrame() = default;
		NrBridgeFrame(const NrBridgeFrame &) = delete;
		NrBridgeFrame &operator=(const NrBridgeFrame &) = delete;
		NrBridgeFrame(NrBridgeFrame &&other) noexcept
			: frame_id(other.frame_id),
			  resource_generation(other.resource_generation),
			  source(other.source),
			  width(other.width),
			  height(other.height),
			  render_width(other.render_width),
			  render_height(other.render_height),
			  output_width(other.output_width),
			  output_height(other.output_height),
			  depth_width(other.depth_width),
			  depth_height(other.depth_height),
			  depth_format(other.depth_format),
			  motion_width(other.motion_width),
			  motion_height(other.motion_height),
			  motion_format(other.motion_format),
			  jitter_x(other.jitter_x),
			  jitter_y(other.jitter_y),
			  motion_scale_x(other.motion_scale_x),
			  motion_scale_y(other.motion_scale_y),
			  reset(other.reset),
			  depth_is_placeholder(other.depth_is_placeholder),
			  depth(std::move(other.depth)),
			  motion(std::move(other.motion)),
			  depth_handle(other.depth_handle),
			  motion_handle(other.motion_handle)
		{
			other.depth_handle = nullptr;
			other.motion_handle = nullptr;
		}
		NrBridgeFrame &operator=(NrBridgeFrame &&other) noexcept
		{
			if (this != &other)
			{
				close_handles();
				frame_id = other.frame_id;
				resource_generation = other.resource_generation;
				source = other.source;
				width = other.width;
				height = other.height;
				render_width = other.render_width;
				render_height = other.render_height;
				output_width = other.output_width;
				output_height = other.output_height;
				depth_width = other.depth_width;
				depth_height = other.depth_height;
				depth_format = other.depth_format;
				motion_width = other.motion_width;
				motion_height = other.motion_height;
				motion_format = other.motion_format;
				jitter_x = other.jitter_x;
				jitter_y = other.jitter_y;
				motion_scale_x = other.motion_scale_x;
				motion_scale_y = other.motion_scale_y;
				reset = other.reset;
				depth_is_placeholder = other.depth_is_placeholder;
				depth = std::move(other.depth);
				motion = std::move(other.motion);
				depth_handle = other.depth_handle;
				motion_handle = other.motion_handle;
				other.depth_handle = nullptr;
				other.motion_handle = nullptr;
			}
			return *this;
		}
		~NrBridgeFrame()
		{
			close_handles();
		}

		void close_handles()
		{
			if (depth_handle != nullptr)
			{
				CloseHandle(depth_handle);
				depth_handle = nullptr;
			}
			if (motion_handle != nullptr)
			{
				CloseHandle(motion_handle);
				motion_handle = nullptr;
			}
		}
	};

	bool nr_bridge_contract_available();
	bool query_nr_bridge_frame(NrBridgeFrame &frame, std::string &error);
}
