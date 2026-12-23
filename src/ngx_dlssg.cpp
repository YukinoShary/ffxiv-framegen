#include "ffxiv_framegen/ngx_dlssg.hpp"

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <type_traits>

#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <nvsdk_ngx_defs_dlssg.h>

#include "ffxiv_framegen/environment.hpp"
#include "ffxiv_framegen/log.hpp"

namespace ffxiv_framegen
{
	namespace
	{
		constexpr NVSDK_NGX_Result kException = static_cast<NVSDK_NGX_Result>(0xBADFFFFFu);
		constexpr const char *kProjectId = "9c3f0e17-6d2a-4f6e-9d1d-9b9f3e6a0a71";

		// Signatures of the driver core's exports. They differ from the SDK's
		// static library: the version precedes the FeatureCommonInfo pointer.
		using PFN_InitProject = NVSDK_NGX_Result(NVSDK_CONV *)(
			const char *, int, const char *, const wchar_t *, ID3D12Device *, int, const void *);
		using PFN_GetParameters = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Parameter **);
		using PFN_DestroyParameters = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Parameter *);
		using PFN_CreateFeature = NVSDK_NGX_Result(NVSDK_CONV *)(
			ID3D12GraphicsCommandList *, int, NVSDK_NGX_Parameter *, NVSDK_NGX_Handle **);
		using PFN_EvaluateFeature = NVSDK_NGX_Result(NVSDK_CONV *)(
			ID3D12GraphicsCommandList *, const NVSDK_NGX_Handle *, const NVSDK_NGX_Parameter *, void *);
		using PFN_ReleaseFeature = NVSDK_NGX_Result(NVSDK_CONV *)(NVSDK_NGX_Handle *);

		struct Core
		{
			HMODULE module = nullptr;
			PFN_InitProject init = nullptr;
			PFN_GetParameters capabilities = nullptr;
			PFN_DestroyParameters destroy_parameters = nullptr;
			PFN_CreateFeature create = nullptr;
			PFN_EvaluateFeature evaluate = nullptr;
			PFN_ReleaseFeature release = nullptr;
		} g_core;

		// Set once NGX faulted. It may have died holding its locks, so nothing in
		// this process may call into it through us again.
		std::atomic<bool> g_faulted{false};

		// An access violation inside the driver must cost frame generation, not
		// the game. The callable may only hold trivially destructible state.
		template <typename Call>
		NVSDK_NGX_Result guarded(const Call &call)
		{
			if (g_faulted.load())
				return kException;
#if defined(_MSC_VER)
			__try
			{
				return call();
			}
			__except (EXCEPTION_EXECUTE_HANDLER)
			{
				g_faulted.store(true);
				return kException;
			}
#else
			return call();
#endif
		}

		std::string describe(NVSDK_NGX_Result result)
		{
			const char *name = "";
			switch (result)
			{
			case NVSDK_NGX_Result_Success: name = " Success"; break;
			case NVSDK_NGX_Result_FAIL_FeatureNotSupported: name = " FeatureNotSupported"; break;
			case NVSDK_NGX_Result_FAIL_PlatformError: name = " PlatformError"; break;
			case NVSDK_NGX_Result_FAIL_FeatureAlreadyExists: name = " FeatureAlreadyExists"; break;
			case NVSDK_NGX_Result_FAIL_FeatureNotFound: name = " FeatureNotFound"; break;
			case NVSDK_NGX_Result_FAIL_InvalidParameter: name = " InvalidParameter"; break;
			case NVSDK_NGX_Result_FAIL_NotInitialized: name = " NotInitialized"; break;
			case NVSDK_NGX_Result_FAIL_UnableToInitializeFeature: name = " UnableToInitializeFeature"; break;
			case NVSDK_NGX_Result_FAIL_OutOfDate: name = " OutOfDate"; break;
			case NVSDK_NGX_Result_FAIL_OutOfGPUMemory: name = " OutOfGPUMemory"; break;
			case NVSDK_NGX_Result_FAIL_UnsupportedFormat: name = " UnsupportedFormat"; break;
			case NVSDK_NGX_Result_FAIL_UnsupportedParameter: name = " UnsupportedParameter"; break;
			case NVSDK_NGX_Result_FAIL_Denied: name = " Denied"; break;
			default: break;
			}
			if (result == kException)
				name = " (exception inside NGX)";
			char text[96]{};
			std::snprintf(text, sizeof(text), "0x%08X%s", static_cast<unsigned>(result), name);
			return text;
		}

		void NVSDK_CONV ngx_log(const char *message, NVSDK_NGX_Logging_Level, NVSDK_NGX_Feature)
		{
			static std::atomic<int> budget{150};
			if (message == nullptr || budget.fetch_sub(1) <= 0)
				return;
			std::string text(message);
			while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
				text.pop_back();
			log_info("[NGX] " + text);
		}

		std::string narrow(const std::wstring &text)
		{
			if (text.empty())
				return {};
			const int size = WideCharToMultiByte(
				CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
			std::string out(static_cast<std::size_t>(size), '\0');
			WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(),
			                    size, nullptr, nullptr);
			return out;
		}

		void log_module(const wchar_t *name)
		{
			const HMODULE module = GetModuleHandleW(name);
			if (module == nullptr)
			{
				log_info("In-process FG: " + narrow(name) + " is not loaded.");
				return;
			}
			const auto path = module_path(module);
			log_info("In-process FG: " + narrow(path.wstring()) + " " + file_version_string(path));
		}

		// Same registry locations as the SDK's own loader. Only the test host
		// gets here: in the game, DLSS has loaded the core long before.
		HMODULE load_core_from_driver()
		{
			static constexpr const wchar_t *kLocations[][2] = {
				{L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\Parameters\\NGXCore", L"NGXPath"},
				{L"SYSTEM\\CurrentControlSet\\Services\\nvlddmkm\\NGXCore", L"NGXPath"},
				{L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath"},
			};
			for (const auto &location : kLocations)
			{
				wchar_t directory[MAX_PATH]{};
				DWORD size = sizeof(directory);
				if (RegGetValueW(HKEY_LOCAL_MACHINE, location[0], location[1], RRF_RT_REG_SZ, nullptr,
				                 directory, &size) != ERROR_SUCCESS)
					continue;
				const std::wstring path = std::wstring(directory) + L"\\_nvngx.dll";
				if (const HMODULE module =
				        LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH))
					return module;
			}
			return nullptr;
		}

		bool load_core(std::string &error)
		{
			if (g_core.evaluate != nullptr)
				return true;
			// Pinned: the function pointers are kept for the process lifetime.
			HMODULE module = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_PIN, L"_nvngx.dll", &module))
				module = load_core_from_driver();
			if (module == nullptr)
			{
				error = "the NGX core (_nvngx.dll) was not found; check the NVIDIA driver and enable DLSS in the game";
				return false;
			}
			const auto resolve = [module](auto &target, const char *name) {
				target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(
					reinterpret_cast<void *>(GetProcAddress(module, name)));
				return target != nullptr;
			};
			Core core;
			core.module = module;
			bool ok = resolve(core.init, "NVSDK_NGX_D3D12_Init_ProjectID");
			ok &= resolve(core.capabilities, "NVSDK_NGX_D3D12_GetCapabilityParameters");
			ok &= resolve(core.create, "NVSDK_NGX_D3D12_CreateFeature");
			ok &= resolve(core.evaluate, "NVSDK_NGX_D3D12_EvaluateFeature");
			ok &= resolve(core.release, "NVSDK_NGX_D3D12_ReleaseFeature");
			resolve(core.destroy_parameters, "NVSDK_NGX_D3D12_DestroyParameters");
			if (!ok)
			{
				error = "_nvngx.dll lacks a required D3D12 export";
				return false;
			}
			g_core = core;
			return true;
		}

		void log_capabilities(NVSDK_NGX_Parameter *parameters)
		{
			const auto text = [parameters](const char *name) -> std::string {
				unsigned value = 0;
				const NVSDK_NGX_Result result =
					guarded([&] { return parameters->Get(name, &value); });
				if (result != NVSDK_NGX_Result_Success)
					return "n/a";
				char out[32]{};
				std::snprintf(out, sizeof(out), value > 0xFFFFu ? "0x%08X" : "%u", value);
				return out;
			};
			log_info("In-process FG: NGX frame generation available=" +
			         text(NVSDK_NGX_Parameter_FrameGeneration_Available) + " init_result=" +
			         text(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult) + " needs_driver=" +
			         text(NVSDK_NGX_Parameter_FrameGeneration_NeedsUpdatedDriver) + " min_driver=" +
			         text(NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMajor) + "." +
			         text(NVSDK_NGX_Parameter_FrameGeneration_MinDriverVersionMinor) +
			         " max_generated=" + text(NVSDK_NGX_DLSSG_Parameter_MultiFrameCountMax));
		}
	}

	bool NgxDlssg::open(ID3D12Device *device, bool own_session, const std::wstring &runtime_dir,
	                    const std::wstring &game_dir, const std::wstring &data_dir, std::string &error)
	{
		close();
		if (!load_core(error))
			return false;
		log_module(L"_nvngx.dll");

		if (own_session)
		{
			// Function-local statics: the core may keep these pointers.
			static std::wstring runtime, game;
			runtime = runtime_dir;
			game = game_dir;
			static const wchar_t *paths[2];
			paths[0] = runtime.c_str();
			paths[1] = game.c_str();
			static NVSDK_NGX_FeatureCommonInfo info;
			info = {};
			info.PathListInfo.Path = paths;
			info.PathListInfo.Length = 2;
			info.LoggingInfo.LoggingCallback = &ngx_log;
			info.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;
			const wchar_t *data = data_dir.c_str();
			NVSDK_NGX_Result result = NVSDK_NGX_Result_Fail;
			// Older cores refuse newer API versions; 0x13 predates LoggingInfo.
			for (int version = NVSDK_NGX_Version_API; version >= 0x13; --version)
			{
				result = guarded([&] {
					return g_core.init(kProjectId, NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", data, device,
					                   version, &info);
				});
				log_info("In-process FG: NGX Init_ProjectID(version " + std::to_string(version) +
				         ") -> " + describe(result));
				if (result == NVSDK_NGX_Result_Success || result == kException)
					break;
			}
			if (result != NVSDK_NGX_Result_Success)
			{
				error = "NGX Init_ProjectID failed: " + describe(result);
				return false;
			}
		}

		const NVSDK_NGX_Result result = guarded([&] { return g_core.capabilities(&parameters_); });
		if (result != NVSDK_NGX_Result_Success || parameters_ == nullptr)
		{
			parameters_ = nullptr;
			error = "NGX GetCapabilityParameters failed: " + describe(result);
			return false;
		}
		// Logged, not trusted: these flags describe the moment the session was
		// opened. CreateFeature gives the authoritative answer.
		log_capabilities(parameters_);
		return true;
	}

	bool NgxDlssg::create(ID3D12GraphicsCommandList *list, const CreateInfo &info, std::string &error)
	{
		if (parameters_ == nullptr || list == nullptr)
		{
			error = "NGX session is not open";
			return false;
		}
		const NVSDK_NGX_Result result = guarded([&] {
			NVSDK_NGX_Parameter *p = parameters_;
			p->Set(NVSDK_NGX_Parameter_CreationNodeMask, 1u);
			p->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, 1u);
			p->Set(NVSDK_NGX_Parameter_Width, info.output.width);
			p->Set(NVSDK_NGX_Parameter_Height, info.output.height);
			p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFormat, static_cast<unsigned>(info.format));
			p->Set(NVSDK_NGX_DLSSG_Parameter_InternalWidth, info.render.width);
			p->Set(NVSDK_NGX_DLSSG_Parameter_InternalHeight, info.render.height);
			p->Set(NVSDK_NGX_DLSSG_Parameter_DynamicResolution, info.dynamic_resolution ? 1u : 0u);
			return g_core.create(list, NVSDK_NGX_Feature_FrameGeneration, p, &feature_);
		});
		log_module(L"nvngx_dlssg.dll");
		if (result != NVSDK_NGX_Result_Success || feature_ == nullptr)
		{
			feature_ = nullptr;
			error = "NGX CreateFeature(FrameGeneration) failed: " + describe(result);
			return false;
		}
		return true;
	}

	bool NgxDlssg::evaluate(ID3D12GraphicsCommandList *list, const EvaluateInfo &info,
	                        const CameraConstants &camera, std::string &error)
	{
		if (feature_ == nullptr)
		{
			error = "DLSS-G feature is not created";
			return false;
		}
		camera_ = camera;
		for (int r = 0; r < 4; ++r)
			for (int c = 0; c < 4; ++c)
				identity_[r][c] = r == c ? 1.0f : 0.0f;

		const NVSDK_NGX_Result result = guarded([&] {
			NVSDK_NGX_Parameter *p = parameters_;
			const auto resource = [p](const char *name, ID3D12Resource *value) { p->Set(name, value); };
			const auto uint = [p](const char *name, unsigned value) { p->Set(name, value); };
			const auto real = [p](const char *name, float value) { p->Set(name, value); };
			const auto matrix = [p](const char *name, float (&value)[4][4]) {
				p->Set(name, static_cast<void *>(&value[0][0]));
			};

			resource(NVSDK_NGX_DLSSG_Parameter_Backbuffer, info.color);
			resource(NVSDK_NGX_DLSSG_Parameter_Depth, info.depth);
			resource(NVSDK_NGX_DLSSG_Parameter_MVecs, info.motion);
			resource(NVSDK_NGX_DLSSG_Parameter_OutputInterpolated, info.output);
			// The capability map can be reused across sessions, so clear the
			// optional inputs instead of assuming they are absent.
			resource(NVSDK_NGX_DLSSG_Parameter_HUDLess, nullptr);
			resource(NVSDK_NGX_DLSSG_Parameter_UI, nullptr);
			resource(NVSDK_NGX_DLSSG_Parameter_UIAlpha, nullptr);
			resource(NVSDK_NGX_DLSSG_Parameter_BidirectionalDistortionField, nullptr);
			resource(NVSDK_NGX_DLSSG_Parameter_OutputReal, nullptr);
			resource(NVSDK_NGX_DLSSG_Parameter_OutputDisableInterpolation, nullptr);

			uint(NVSDK_NGX_DLSSG_Parameter_MultiFrameCount, 1);
			uint(NVSDK_NGX_DLSSG_Parameter_MultiFrameIndex, 1);
			p->Set(NVSDK_NGX_DLSSG_Parameter_BackbufferFrameID,
			       static_cast<unsigned long long>(info.frame_id));

			matrix(NVSDK_NGX_DLSSG_Parameter_CameraViewToClip, camera_.view_to_clip);
			matrix(NVSDK_NGX_DLSSG_Parameter_ClipToCameraView, camera_.clip_to_view);
			matrix(NVSDK_NGX_DLSSG_Parameter_ClipToLensClip, identity_);
			matrix(NVSDK_NGX_DLSSG_Parameter_ClipToPrevClip, camera_.clip_to_prev);
			matrix(NVSDK_NGX_DLSSG_Parameter_PrevClipToClip, camera_.prev_to_clip);

			real(NVSDK_NGX_DLSSG_Parameter_JitterOffsetX, info.jitter[0]);
			real(NVSDK_NGX_DLSSG_Parameter_JitterOffsetY, info.jitter[1]);
			// The DLSS-FG guide defines motion vectors in pixels of the motion
			// texture, so this is the texture-value -> pixels multiplier. (The
			// header's "[-1,1]" wording is Streamline's convention.)
			real(NVSDK_NGX_DLSSG_Parameter_MvecScaleX, info.motion_scale[0]);
			real(NVSDK_NGX_DLSSG_Parameter_MvecScaleY, info.motion_scale[1]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetX, 0.0f);
			real(NVSDK_NGX_DLSSG_Parameter_CameraPinholeOffsetY, 0.0f);
			real(NVSDK_NGX_DLSSG_Parameter_CameraPosX, camera_.position[0]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraPosY, camera_.position[1]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraPosZ, camera_.position[2]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraUpX, camera_.up[0]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraUpY, camera_.up[1]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraUpZ, camera_.up[2]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraRightX, camera_.right[0]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraRightY, camera_.right[1]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraRightZ, camera_.right[2]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraFwdX, camera_.forward[0]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraFwdY, camera_.forward[1]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraFwdZ, camera_.forward[2]);
			real(NVSDK_NGX_DLSSG_Parameter_CameraNear, info.near_plane);
			real(NVSDK_NGX_DLSSG_Parameter_CameraFar, info.far_plane);
			real(NVSDK_NGX_DLSSG_Parameter_CameraFOV, info.fov);
			real(NVSDK_NGX_DLSSG_Parameter_CameraAspectRatio, info.aspect);

			uint(NVSDK_NGX_DLSSG_Parameter_ColorBuffersHDR, info.hdr ? 1 : 0);
			uint(NVSDK_NGX_DLSSG_Parameter_DepthInverted, info.depth_inverted ? 1 : 0);
			uint(NVSDK_NGX_DLSSG_Parameter_CameraMotionIncluded, 1);
			uint(NVSDK_NGX_DLSSG_Parameter_Reset, info.reset ? 1 : 0);
			uint(NVSDK_NGX_DLSSG_Parameter_AutomodeOverrideReset, 0);
			uint(NVSDK_NGX_DLSSG_Parameter_NotRenderingGameFrames, 0);
			uint(NVSDK_NGX_DLSSG_Parameter_OrthoProjection, 0);
			real(NVSDK_NGX_DLSSG_Parameter_MvecInvalidValue, 0.0f);
			uint(NVSDK_NGX_DLSSG_Parameter_MvecDilated, 0);
			uint(NVSDK_NGX_DLSSG_Parameter_MenuDetectionEnabled, 0);
			real(NVSDK_NGX_DLSSG_Parameter_MinRelativeLinearDepthObjectSeparation, 40.0f);

			uint(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseX, 0);
			uint(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectBaseY, 0);
			uint(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectWidth, info.render.width);
			uint(NVSDK_NGX_DLSSG_Parameter_MVecsSubrectHeight, info.render.height);
			uint(NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseX, 0);
			uint(NVSDK_NGX_DLSSG_Parameter_DepthSubrectBaseY, 0);
			uint(NVSDK_NGX_DLSSG_Parameter_DepthSubrectWidth, info.render.width);
			uint(NVSDK_NGX_DLSSG_Parameter_DepthSubrectHeight, info.render.height);

			return g_core.evaluate(list, feature_, p, nullptr);
		});
		if (result != NVSDK_NGX_Result_Success)
		{
			error = "NGX EvaluateFeature(FrameGeneration) failed: " + describe(result);
			return false;
		}
		return true;
	}

	bool NgxDlssg::faulted()
	{
		return g_faulted.load();
	}

	void NgxDlssg::abandon()
	{
		feature_ = nullptr;
		parameters_ = nullptr;
	}

	void NgxDlssg::close()
	{
		if (feature_ != nullptr && g_core.release != nullptr)
		{
			NVSDK_NGX_Handle *feature = feature_;
			guarded([&] { return g_core.release(feature); });
		}
		feature_ = nullptr;
		if (parameters_ != nullptr && g_core.destroy_parameters != nullptr)
		{
			NVSDK_NGX_Parameter *parameters = parameters_;
			guarded([&] { return g_core.destroy_parameters(parameters); });
		}
		parameters_ = nullptr;
		// NVSDK_NGX_D3D12_Shutdown is deliberately never called: it would end
		// the session RenoDX NR runs on.
	}
}
