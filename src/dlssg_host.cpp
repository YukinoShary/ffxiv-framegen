#include "ffxiv_framegen/dlssg_host.hpp"

#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>

#include <DirectXMath.h>

#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

#include "ffxiv_framegen/log.hpp"

namespace ffxiv_framegen
{
	namespace
	{
		template <typename T>
		T symbol(HMODULE module, const char *name)
		{
			return reinterpret_cast<T>(GetProcAddress(module, name));
		}

		DlssgHost *g_active_host = nullptr;

	}

	void shutdown_dlssg_host()
	{
		if (g_active_host != nullptr)
			g_active_host->shutdown();
	}

	bool DlssgHost::initialize(
		const std::filesystem::path &runtime_dir, ID3D12Device *device,
		IDXGIFactory2 *factory, std::string &error)
	{
		error.clear();
		if (initialized_)
			return proxy_ready_;
		if (device == nullptr || factory == nullptr)
		{
			error = "DLSS-G host needs a D3D12 device and DXGI factory";
			return false;
		}
		const auto interposer = runtime_dir / L"sl.interposer.dll";
		if (!std::filesystem::is_regular_file(interposer))
		{
			error = "private Streamline sl.interposer.dll is missing";
			return false;
		}
		module_ = LoadLibraryExW(interposer.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (module_ == nullptr)
		{
			error = "LoadLibrary(sl.interposer.dll) failed: " +
			        std::to_string(static_cast<unsigned>(GetLastError()));
			return false;
		}
		sl_init_ = symbol<PFun_slInit *>(module_, "slInit");
		sl_shutdown_ = symbol<PFun_slShutdown *>(module_, "slShutdown");
		sl_set_d3d_device_ = symbol<PFun_slSetD3DDevice *>(module_, "slSetD3DDevice");
		sl_upgrade_interface_ =
			symbol<PFun_slUpgradeInterface *>(module_, "slUpgradeInterface");
		sl_get_feature_function_ =
			symbol<PFun_slGetFeatureFunction *>(module_, "slGetFeatureFunction");
		sl_set_feature_loaded_ =
			symbol<PFun_slSetFeatureLoaded *>(module_, "slSetFeatureLoaded");
		sl_set_constants_ = symbol<PFun_slSetConstants *>(module_, "slSetConstants");
		sl_set_tag_for_frame_ = symbol<PFun_slSetTagForFrame *>(module_, "slSetTagForFrame");
		sl_get_new_frame_token_ =
			symbol<PFun_slGetNewFrameToken *>(module_, "slGetNewFrameToken");
		sl_free_resources_ = symbol<PFun_slFreeResources *>(module_, "slFreeResources");
		if (sl_init_ == nullptr || sl_set_d3d_device_ == nullptr ||
		    sl_upgrade_interface_ == nullptr || sl_get_feature_function_ == nullptr ||
		    sl_set_feature_loaded_ == nullptr || sl_set_constants_ == nullptr ||
		    sl_set_tag_for_frame_ == nullptr || sl_get_new_frame_token_ == nullptr)
		{
			error = "sl.interposer.dll is missing required Streamline exports";
			return false;
		}

		const std::wstring plugin_path = runtime_dir.wstring();
		const wchar_t *plugins[]{plugin_path.c_str()};
		const sl::Feature features[]{sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
		sl::Preferences preferences{};
		preferences.pathsToPlugins = plugins;
		preferences.numPathsToPlugins = 1;
		preferences.pathToLogsAndData = plugin_path.c_str();
		preferences.featuresToLoad = features;
		preferences.numFeaturesToLoad = 3;
		preferences.flags = sl::PreferenceFlags::eUseManualHooking |
		                    sl::PreferenceFlags::eUseDXGIFactoryProxy |
		                    sl::PreferenceFlags::eUseFrameBasedResourceTagging |
		                    sl::PreferenceFlags::eDisableCLStateTracking;
		preferences.engine = sl::EngineType::eCustom;
		preferences.engineVersion = "FFXIVFrameGen-0.2.0";
		preferences.projectId = "9c3f0e17-6d2a-4f6e-9d1d-9b9f3e6a0a71";
		preferences.renderAPI = sl::RenderAPI::eD3D12;
		const auto init_result = sl_init_(preferences, sl::kSDKVersion);
		if (init_result != sl::Result::eOk)
		{
			error = "slInit failed: " + std::to_string(static_cast<int>(init_result));
			return false;
		}
		const auto bind_result = sl_set_d3d_device_(device);
		if (bind_result != sl::Result::eOk)
		{
			error = "slSetD3DDevice failed: " + std::to_string(static_cast<int>(bind_result));
			return false;
		}

		proxy_device_ = device;
		auto result = sl_upgrade_interface_(
			reinterpret_cast<void **>(proxy_device_.GetAddressOf()));
		if (result != sl::Result::eOk || !proxy_device_)
		{
			error = "slUpgradeInterface(device) failed: " +
			        std::to_string(static_cast<int>(result));
			proxy_device_.Reset();
			return false;
		}
		if (FAILED(factory->QueryInterface(IID_PPV_ARGS(&proxy_factory_))))
		{
			error = "Streamline factory interface is unavailable";
			return false;
		}
		result = sl_upgrade_interface_(
			reinterpret_cast<void **>(proxy_factory_.GetAddressOf()));
		if (result != sl::Result::eOk || !proxy_factory_)
		{
			error = "slUpgradeInterface(factory) failed: " +
			        std::to_string(static_cast<int>(result));
			proxy_factory_.Reset();
			return false;
		}
		initialized_ = true;
		proxy_ready_ = true;
		if (g_active_host == nullptr)
			g_active_host = this;

		const auto loaded = sl_set_feature_loaded_(sl::kFeatureDLSS_G, true);
		if (loaded != sl::Result::eOk)
		{
			error = "slSetFeatureLoaded(DLSS-G) failed: " +
			        std::to_string(static_cast<int>(loaded));
			return false;
		}
		void *function = nullptr;
		if (sl_get_feature_function_(
				sl::kFeatureDLSS_G, "slDLSSGSetOptions", function) != sl::Result::eOk ||
		    function == nullptr)
		{
			error = "slDLSSGSetOptions is unavailable";
			return false;
		}
		sl_dlssg_set_options_ = reinterpret_cast<PFun_slDLSSGSetOptions *>(function);
		function = nullptr;
		if (sl_get_feature_function_(
				sl::kFeatureDLSS_G, "slDLSSGGetState", function) != sl::Result::eOk ||
		    function == nullptr)
		{
			error = "slDLSSGGetState is unavailable";
			return false;
		}
		sl_dlssg_get_state_ = reinterpret_cast<PFun_slDLSSGGetState *>(function);
		functions_ready_ = true;
		issue_next_token();

		function = nullptr;
		if (sl_get_feature_function_(
				sl::kFeatureReflex, "slReflexSetOptions", function) == sl::Result::eOk &&
		    function != nullptr)
		{
			sl_reflex_set_options_ = reinterpret_cast<PFun_slReflexSetOptions *>(function);
			sl::ReflexOptions reflex{};
			reflex.mode = sl::ReflexMode::eLowLatency;
			reflex.frameLimitUs = 0;
			reflex.useMarkersToOptimize = false;
			const auto reflex_result = sl_reflex_set_options_(reflex);
			if (reflex_result == sl::Result::eOk)
				reflex_ready_ = true;
			else
				error_ = "Reflex initialization failed: " +
				         std::to_string(static_cast<int>(reflex_result));
		}
		function = nullptr;
		if (sl_get_feature_function_(
				sl::kFeatureReflex, "slReflexSleep", function) == sl::Result::eOk &&
		    function != nullptr)
			sl_reflex_sleep_ = reinterpret_cast<PFun_slReflexSleep *>(function);
		function = nullptr;
		if (sl_get_feature_function_(
				sl::kFeaturePCL, "slPCLSetMarker", function) == sl::Result::eOk &&
		    function != nullptr)
			sl_pcl_set_marker_ = reinterpret_cast<PFun_slPCLSetMarker *>(function);
		return true;
	}

	DlssgHost::~DlssgHost()
	{
		shutdown();
	}

	void DlssgHost::shutdown()
	{
		if (shutdown_started_.exchange(true))
			return;
		if (functions_ready_ && sl_dlssg_set_options_ != nullptr)
		{
			sl::DLSSGOptions off{};
			off.mode = sl::DLSSGMode::eOff;
			if (have_options_)
				off.flags |= sl::DLSSGFlags::eRetainResourcesWhenOff;
			sl_dlssg_set_options_(viewport_, off);
		}
		proxy_factory_.Reset();
		proxy_device_.Reset();
		if (reflex_ready_ && sl_reflex_set_options_ != nullptr)
		{
			sl::ReflexOptions reflex{};
			reflex.mode = sl::ReflexMode::eOff;
			sl_reflex_set_options_(reflex);
			reflex_ready_ = false;
		}
		if (functions_ready_ && sl_free_resources_ != nullptr)
		{
			sl_free_resources_(sl::kFeatureDLSS_G, viewport_);
		}
		if (functions_ready_ && sl_set_feature_loaded_ != nullptr)
		{
			const auto unload = sl_set_feature_loaded_(sl::kFeatureDLSS_G, false);
			if (unload != sl::Result::eOk)
				log_info("DLSS-G unload failed: " + std::to_string(static_cast<int>(unload)));
		}
		// Do not call slShutdown here: with a Streamline-owned swapchain the
		// 2.14.16 interposer can block indefinitely. Process exit is handled by
		// the ExitProcess hook in presentation_owner.cpp, which terminates the
		// process before Streamline's DLL loader teardown touches NGX.
		initialized_ = false;
		if (g_active_host == this)
			g_active_host = nullptr;
		proxy_ready_ = false;
		functions_ready_ = false;
		have_options_ = false;
		have_previous_ = false;
	}

	bool DlssgHost::prepare(
		ID3D12GraphicsCommandList *command_list, const DlssgFrameInputs &inputs,
		std::string &error)
	{
		error.clear();
		if (!functions_ready_ || sl_dlssg_set_options_ == nullptr ||
		    sl_set_constants_ == nullptr || sl_set_tag_for_frame_ == nullptr ||
		    sl_get_new_frame_token_ == nullptr)
		{
			error = "DLSS-G is not initialized";
			return false;
		}
		if (next_token_ == nullptr)
			issue_next_token();
		if (next_token_ == nullptr)
		{
			error = "slGetNewFrameToken failed";
			return false;
		}
		current_token_ = next_token_;
		next_token_ = nullptr;
		sl::FrameToken *token = current_token_;
		if (inputs.enabled && sl_reflex_sleep_ != nullptr)
			sl_reflex_sleep_(*token);
		if (sl_pcl_set_marker_ != nullptr)
		{
			sl_pcl_set_marker_(sl::PCLMarker::eSimulationStart, *token);
			sl_pcl_set_marker_(sl::PCLMarker::eSimulationEnd, *token);
			sl_pcl_set_marker_(sl::PCLMarker::eRenderSubmitStart, *token);
		}
		if (!inputs.enabled)
		{
			if (have_options_)
			{
				sl::DLSSGOptions off = last_options_;
				off.mode = sl::DLSSGMode::eOff;
				off.flags |= sl::DLSSGFlags::eRetainResourcesWhenOff;
				const auto result = sl_dlssg_set_options_(viewport_, off);
				if (result != sl::Result::eOk)
				{
					error = "DLSS-G could not be suspended: " +
					        std::to_string(static_cast<int>(result));
					return false;
				}
				last_options_ = off;
			}
			have_previous_ = false;
			return true;
		}
		if (command_list == nullptr || inputs.depth == nullptr || inputs.motion == nullptr ||
		    inputs.hudless == nullptr || inputs.backbuffer == nullptr ||
		    inputs.render_width == 0 || inputs.render_height == 0 ||
		    inputs.output_width == 0 || inputs.output_height == 0)
		{
			error = "DLSS-G inputs are incomplete";
			return false;
		}
		sl::DLSSGOptions options{};
		options.mode = sl::DLSSGMode::eOn;
		options.numFramesToGenerate = inputs.frames_to_generate;
		options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
		options.queueParallelismMode = sl::DLSSGQueueParallelismMode::eBlockPresentingClientQueue;
		options.numBackBuffers = 3;
		options.mvecDepthWidth = inputs.render_width;
		options.mvecDepthHeight = inputs.render_height;
		options.colorWidth = inputs.output_width;
		options.colorHeight = inputs.output_height;
		options.colorBufferFormat = static_cast<std::uint32_t>(inputs.color_format);
		options.depthBufferFormat = static_cast<std::uint32_t>(inputs.depth_format);
		options.mvecBufferFormat = static_cast<std::uint32_t>(inputs.motion_format);
		options.hudLessBufferFormat = static_cast<std::uint32_t>(inputs.color_format);
		const bool options_changed =
			!have_options_ || last_options_.mode != options.mode ||
			last_options_.numFramesToGenerate != options.numFramesToGenerate ||
			last_options_.mvecDepthWidth != options.mvecDepthWidth ||
			last_options_.mvecDepthHeight != options.mvecDepthHeight ||
			last_options_.colorWidth != options.colorWidth ||
			last_options_.colorHeight != options.colorHeight ||
			last_options_.colorBufferFormat != options.colorBufferFormat ||
			last_options_.depthBufferFormat != options.depthBufferFormat ||
			last_options_.mvecBufferFormat != options.mvecBufferFormat ||
			last_options_.hudLessBufferFormat != options.hudLessBufferFormat;
		if (options_changed)
		{
			const auto result = sl_dlssg_set_options_(viewport_, options);
			if (result != sl::Result::eOk)
			{
				error = "slDLSSGSetOptions failed: " +
				        std::to_string(static_cast<int>(result));
				return false;
			}
			last_options_ = options;
			have_options_ = true;
		}

		DirectX::XMFLOAT4X4 view{};
		DirectX::XMFLOAT4X4 projection{};
		std::memcpy(&view, inputs.view, sizeof(view));
		std::memcpy(&projection, inputs.projection, sizeof(projection));
		const DirectX::XMMATRIX view_matrix = DirectX::XMLoadFloat4x4(&view);
		const DirectX::XMMATRIX projection_matrix = DirectX::XMLoadFloat4x4(&projection);
		const DirectX::XMMATRIX view_projection =
			DirectX::XMMatrixMultiply(view_matrix, projection_matrix);
		DirectX::XMFLOAT4X4 current_vp{};
		DirectX::XMStoreFloat4x4(&current_vp, view_projection);
		DirectX::XMFLOAT4X4 to_previous{};
		const bool reset = inputs.reset || !have_previous_;
		if (reset)
		{
			DirectX::XMStoreFloat4x4(&to_previous, DirectX::XMMatrixIdentity());
		}
		else
		{
			DirectX::XMFLOAT4X4 previous{};
			std::memcpy(&previous, previous_vp_, sizeof(previous));
			DirectX::XMStoreFloat4x4(
				&to_previous,
				DirectX::XMMatrixMultiply(
					DirectX::XMMatrixInverse(nullptr, view_projection),
					DirectX::XMLoadFloat4x4(&previous)));
		}
		DirectX::XMFLOAT4X4 inverse_projection{};
		DirectX::XMStoreFloat4x4(
			&inverse_projection, DirectX::XMMatrixInverse(nullptr, projection_matrix));
		DirectX::XMFLOAT4X4 inverse_view{};
		DirectX::XMStoreFloat4x4(
			&inverse_view, DirectX::XMMatrixInverse(nullptr, view_matrix));
		DirectX::XMFLOAT4X4 inverse_previous{};
		DirectX::XMStoreFloat4x4(
			&inverse_previous,
			DirectX::XMMatrixInverse(nullptr, DirectX::XMLoadFloat4x4(&to_previous)));

		sl::Constants constants{};
		std::memcpy(&constants.cameraViewToClip, inputs.projection, 64);
		std::memcpy(&constants.clipToCameraView, &inverse_projection, 64);
		std::memcpy(&constants.clipToPrevClip, &to_previous, 64);
		std::memcpy(&constants.prevClipToClip, &inverse_previous, 64);
		constants.jitterOffset = {inputs.jitter_x, inputs.jitter_y};
		constants.mvecScale = {inputs.mvec_scale_x, inputs.mvec_scale_y};
		constants.cameraPinholeOffset = {0.0f, 0.0f};
		constants.cameraPos = {inverse_view._41, inverse_view._42, inverse_view._43};
		constants.cameraRight = {inverse_view._11, inverse_view._12, inverse_view._13};
		constants.cameraUp = {inverse_view._21, inverse_view._22, inverse_view._23};
		constants.cameraFwd = {inverse_view._31, inverse_view._32, inverse_view._33};
		constants.cameraNear = inputs.near_plane;
		constants.cameraFar = inputs.infinite
		                          ? std::numeric_limits<float>::infinity()
		                          : inputs.far_plane;
		constants.cameraFOV = inputs.fov;
		constants.cameraAspectRatio = inputs.aspect;
		constants.depthInverted = inputs.depth_inverted ? sl::eTrue : sl::eFalse;
		constants.cameraMotionIncluded = sl::eTrue;
		constants.motionVectors3D = sl::eFalse;
		constants.reset = reset ? sl::eTrue : sl::eFalse;
		constants.orthographicProjection = sl::eFalse;
		constants.motionVectorsDilated = sl::eFalse;
		constants.motionVectorsJittered = sl::eFalse;

		sl::Resource depth{
			sl::ResourceType::eTex2d, inputs.depth, nullptr, nullptr,
			D3D12_RESOURCE_STATE_COMMON};
		sl::Resource motion{
			sl::ResourceType::eTex2d, inputs.motion, nullptr, nullptr,
			D3D12_RESOURCE_STATE_COMMON};
		sl::Resource hudless{
			sl::ResourceType::eTex2d, inputs.hudless, nullptr, nullptr,
			D3D12_RESOURCE_STATE_COMMON};
		sl::Resource backbuffer{
			sl::ResourceType::eTex2d, inputs.backbuffer, nullptr, nullptr,
			D3D12_RESOURCE_STATE_PRESENT};
		sl::Extent render_extent{0, 0, inputs.render_width, inputs.render_height};
		sl::Extent output_extent{0, 0, inputs.output_width, inputs.output_height};
		const auto constants_result = sl_set_constants_(constants, *token, viewport_);
		if (constants_result != sl::Result::eOk)
		{
			error = "slSetConstants failed: " +
			        std::to_string(static_cast<int>(constants_result));
			return false;
		}
		const sl::ResourceTag tags[]{
			{&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &render_extent},
			{&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &render_extent},
			{&hudless, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &output_extent},
			{&backbuffer, sl::kBufferTypeBackbuffer, sl::ResourceLifecycle::eValidUntilPresent, &output_extent},
		};
		const auto tag_result =
			sl_set_tag_for_frame_(*token, viewport_, tags, 4, command_list);
		if (tag_result != sl::Result::eOk)
		{
			error = "slSetTagForFrame failed: " +
			        std::to_string(static_cast<int>(tag_result));
			return false;
		}
		std::memcpy(previous_vp_, &current_vp, sizeof(previous_vp_));
		have_previous_ = true;
		return true;
	}

	bool DlssgHost::after_present(ID3D12CommandQueue *queue, std::string &error)
	{
		error.clear();
		if (!functions_ready_ || sl_dlssg_get_state_ == nullptr)
			return false;
		if (current_token_ != nullptr && sl_pcl_set_marker_ != nullptr)
			sl_pcl_set_marker_(sl::PCLMarker::ePresentEnd, *current_token_);
		current_token_ = nullptr;
		sl::DLSSGState state{};
		const auto result = sl_dlssg_get_state_(viewport_, state, nullptr);
		if (result != sl::Result::eOk)
		{
			error = "slDLSSGGetState failed: " +
			        std::to_string(static_cast<int>(result));
			return false;
		}
		have_state_ = true;
		last_status_ = static_cast<std::uint32_t>(state.status);
		last_frames_presented_ = state.numFramesActuallyPresented;
		max_frames_to_generate_ = state.numFramesToGenerateMax;
		if (state.lastPresentInputsProcessingCompletionFenceValue != 0)
		{
			if (queue == nullptr || state.inputsProcessingCompletionFence == nullptr)
			{
				error = "DLSS-G input retirement fence is unavailable";
				return false;
			}
			const auto wait_result = queue->Wait(
				static_cast<ID3D12Fence *>(state.inputsProcessingCompletionFence),
				state.lastPresentInputsProcessingCompletionFenceValue);
			if (FAILED(wait_result))
			{
				error = "DLSS-G input retirement wait failed";
				return false;
			}
		}
		if (state.status != sl::DLSSGStatus::eOk)
		{
			error = "DLSS-G status: " +
			        std::to_string(static_cast<std::uint32_t>(state.status));
			return false;
		}
		if (next_token_ == nullptr)
			issue_next_token();
		return true;
	}

	void DlssgHost::before_present_marker()
	{
		if (current_token_ == nullptr || sl_pcl_set_marker_ == nullptr)
			return;
		sl_pcl_set_marker_(sl::PCLMarker::eRenderSubmitEnd, *current_token_);
		sl_pcl_set_marker_(sl::PCLMarker::ePresentStart, *current_token_);
	}

	ID3D12Device *DlssgHost::proxy_device() const
	{
		return proxy_device_.Get();
	}

	IDXGIFactory2 *DlssgHost::proxy_factory() const
	{
		return proxy_factory_.Get();
	}

	bool DlssgHost::functions_ready() const
	{
		return functions_ready_;
	}

	bool DlssgHost::issue_next_token()
	{
		next_token_ = nullptr;
		if (sl_get_new_frame_token_ == nullptr)
			return false;
		const std::uint32_t frame_index = frame_counter_++;
		return sl_get_new_frame_token_(next_token_, &frame_index) == sl::Result::eOk &&
		       next_token_ != nullptr;
	}

	DlssgHostStatus DlssgHost::status() const
	{
		DlssgHostStatus result;
		result.initialized = initialized_;
		result.proxy_ready = proxy_ready_;
		result.dlssg_functions_ready = functions_ready_;
		result.reflex_ready = reflex_ready_;
		result.have_state = have_state_;
		result.last_status = last_status_;
		result.last_frames_presented = last_frames_presented_;
		result.max_frames_to_generate = max_frames_to_generate_;
		result.error = error_;
		return result;
	}

	HRESULT DlssgHost::create_swapchain(
		ID3D12CommandQueue *queue, HWND window, const DXGI_SWAP_CHAIN_DESC1 &desc,
		const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *fullscreen, IDXGIOutput *restrict_to,
		IDXGISwapChain4 **out)
	{
		if (out != nullptr)
			*out = nullptr;
		if (!proxy_factory_ || queue == nullptr || window == nullptr || out == nullptr)
			return E_FAIL;
		Microsoft::WRL::ComPtr<IDXGISwapChain1> chain;
		const HRESULT hr = proxy_factory_->CreateSwapChainForHwnd(
			queue, window, &desc, fullscreen, restrict_to, &chain);
		if (FAILED(hr) || !chain)
			return SUCCEEDED(hr) ? E_FAIL : hr;
		return chain->QueryInterface(__uuidof(IDXGISwapChain4), reinterpret_cast<void **>(out));
	}
}
