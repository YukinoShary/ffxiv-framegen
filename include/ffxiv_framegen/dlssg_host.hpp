#pragma once

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <filesystem>
#include <cstdint>
#include <string>
#include <atomic>

namespace ffxiv_framegen
{
	struct DlssgHostStatus
	{
		bool initialized = false;
		bool proxy_ready = false;
		bool dlssg_functions_ready = false;
		bool reflex_ready = false;
		bool have_state = false;
		std::uint32_t last_status = 0;
		std::uint32_t last_frames_presented = 0;
		std::uint32_t max_frames_to_generate = 0;
		std::string error;
	};

	struct DlssgFrameInputs
	{
		ID3D12Resource *depth = nullptr;
		ID3D12Resource *motion = nullptr;
		ID3D12Resource *hudless = nullptr;
		ID3D12Resource *backbuffer = nullptr;
		std::uint32_t render_width = 0;
		std::uint32_t render_height = 0;
		std::uint32_t output_width = 0;
		std::uint32_t output_height = 0;
		DXGI_FORMAT color_format = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT depth_format = DXGI_FORMAT_R32_FLOAT;
		DXGI_FORMAT motion_format = DXGI_FORMAT_R16G16_FLOAT;
		float view[16]{};
		float projection[16]{};
		float near_plane = 0.1f;
		float far_plane = 0.0f;
		float fov = 0.0f;
		float aspect = 1.0f;
		float jitter_x = 0.0f;
		float jitter_y = 0.0f;
		float mvec_scale_x = 1.0f;
		float mvec_scale_y = 1.0f;
		bool reset = false;
		bool infinite = true;
		bool depth_inverted = true;
		bool enabled = false;
		std::uint32_t frames_to_generate = 1;
	};

	void shutdown_dlssg_host();

	class DlssgHost
	{
	public:
		~DlssgHost();
		bool initialize(
			const std::filesystem::path &runtime_dir, ID3D12Device *device,
			IDXGIFactory2 *factory, std::string &error);
		void shutdown();
		ID3D12Device *proxy_device() const;
		IDXGIFactory2 *proxy_factory() const;
		bool functions_ready() const;
		DlssgHostStatus status() const;
		bool prepare(
			ID3D12GraphicsCommandList *command_list, const DlssgFrameInputs &inputs,
			std::string &error);
		void before_present_marker();
		bool after_present(ID3D12CommandQueue *queue, std::string &error);
		HRESULT create_swapchain(
			ID3D12CommandQueue *queue, HWND window, const DXGI_SWAP_CHAIN_DESC1 &desc,
			const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGIOutput *restrict_to,
			IDXGISwapChain4 **out);

	private:
		HMODULE module_ = nullptr;
		PFun_slInit *sl_init_ = nullptr;
		PFun_slShutdown *sl_shutdown_ = nullptr;
		PFun_slSetD3DDevice *sl_set_d3d_device_ = nullptr;
		PFun_slUpgradeInterface *sl_upgrade_interface_ = nullptr;
		PFun_slGetFeatureFunction *sl_get_feature_function_ = nullptr;
		PFun_slSetFeatureLoaded *sl_set_feature_loaded_ = nullptr;
		PFun_slReflexSetOptions *sl_reflex_set_options_ = nullptr;
		PFun_slDLSSGSetOptions *sl_dlssg_set_options_ = nullptr;
		PFun_slDLSSGGetState *sl_dlssg_get_state_ = nullptr;
		PFun_slSetConstants *sl_set_constants_ = nullptr;
		PFun_slSetTagForFrame *sl_set_tag_for_frame_ = nullptr;
		PFun_slGetNewFrameToken *sl_get_new_frame_token_ = nullptr;
		PFun_slFreeResources *sl_free_resources_ = nullptr;
		PFun_slPCLSetMarker *sl_pcl_set_marker_ = nullptr;
		PFun_slReflexSleep *sl_reflex_sleep_ = nullptr;
		Microsoft::WRL::ComPtr<ID3D12Device> proxy_device_;
		Microsoft::WRL::ComPtr<IDXGIFactory2> proxy_factory_;
		sl::ViewportHandle viewport_{0};
		sl::DLSSGOptions last_options_{};
		bool initialized_ = false;
		bool proxy_ready_ = false;
		bool functions_ready_ = false;
		bool reflex_ready_ = false;
		std::atomic<bool> shutdown_started_{false};
		bool have_options_ = false;
		bool have_previous_ = false;
		std::uint32_t frame_counter_ = 1;
		sl::FrameToken *next_token_ = nullptr;
		sl::FrameToken *current_token_ = nullptr;
		float previous_vp_[16]{};
		bool have_state_ = false;
		std::uint32_t last_status_ = 0;
		std::uint32_t last_frames_presented_ = 0;
		std::uint32_t max_frames_to_generate_ = 0;
		std::string error_;
		bool issue_next_token();
	};
}
