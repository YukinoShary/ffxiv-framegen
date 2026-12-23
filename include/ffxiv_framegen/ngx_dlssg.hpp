#pragma once

#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <string>

#include "ffxiv_framegen/frame_math.hpp"

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

namespace ffxiv_framegen
{
	// DLSS Frame Generation driven directly through the NGX core that the driver
	// already loaded for the game (_nvngx.dll). No Streamline: evaluate writes
	// the interpolated frame into a texture and the caller presents it.
	//
	// NGX is not thread-safe, and RenoDX/dlss5-bridge use it on the game's render
	// thread. Call every method on that same thread.
	class NgxDlssg
	{
	public:
		struct Size
		{
			std::uint32_t width = 0;
			std::uint32_t height = 0;
		};

		struct CreateInfo
		{
			Size output;
			Size render;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
			bool dynamic_resolution = false;
		};

		struct EvaluateInfo
		{
			ID3D12Resource *color = nullptr;  // NON_PIXEL_SHADER_RESOURCE
			ID3D12Resource *depth = nullptr;  // NON_PIXEL_SHADER_RESOURCE
			ID3D12Resource *motion = nullptr; // NON_PIXEL_SHADER_RESOURCE
			ID3D12Resource *output = nullptr; // UNORDERED_ACCESS
			Size render;
			float jitter[2]{};
			float motion_scale[2]{1.0f, 1.0f}; // texture value -> pixels
			float near_plane = 0.1f;
			float far_plane = 0.0f;
			float fov = 0.0f;
			float aspect = 0.0f;
			bool depth_inverted = true;
			bool hdr = false;
			bool reset = false;
			std::uint64_t frame_id = 0;
		};

		// own_session=false joins the NGX D3D12 session dlss5-bridge already
		// opened (device must be the one that session uses). own_session=true
		// opens a session for `device`, adding runtime_dir to the search path.
		bool open(ID3D12Device *device, bool own_session, const std::wstring &runtime_dir,
		          const std::wstring &game_dir, const std::wstring &data_dir, std::string &error);

		// Records feature creation; the list must be executed and finished
		// before the first evaluate.
		bool create(ID3D12GraphicsCommandList *list, const CreateInfo &info, std::string &error);
		bool evaluate(ID3D12GraphicsCommandList *list, const EvaluateInfo &info,
		              const CameraConstants &camera, std::string &error);

		// The GPU must have finished every list that used the feature.
		void close();
		// Forgets the feature without releasing it: the GPU may still use it.
		void abandon();
		// NGX raised an exception earlier; it is never called again.
		static bool faulted();

	private:
		NVSDK_NGX_Parameter *parameters_ = nullptr;
		NVSDK_NGX_Handle *feature_ = nullptr;
		CameraConstants camera_{}; // NGX keeps pointers into this during evaluate
		float identity_[4][4]{};
	};
}
