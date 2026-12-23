#include "ffxiv_framegen/camera_provider.hpp"

#include <windows.h>
#include <DirectXMath.h>
#include <MinHook.h>
#include <intrin.h>

#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>

namespace ffxiv_framegen
{
	namespace
	{
		constexpr const wchar_t *kDepthMappingName = L"Local\\Lightwarden.Depth.v1";
		constexpr const wchar_t *kAtmosMappingName = L"Local\\Lightwarden.Atmos.v1";
		constexpr const wchar_t *kDofMappingName = L"Local\\FFXIVDofBridge.v1";

		constexpr std::uint32_t kDepthMagic = 0x4D44574Cu;
		constexpr std::size_t kDepthMappingSize = 16384;
		constexpr float kFallbackNearPlane = 0.1f;

		constexpr std::uint32_t kAtmosMagic = 0x5441574Cu;
		constexpr std::uint32_t kAtmosVersion = 1;
		constexpr std::size_t kAtmosMappingSize = 4096;
		constexpr std::size_t kAtmosSurfacesSequence = 1152;
		constexpr std::size_t kAtmosSurfacesRoofOk = 1248;
		constexpr std::size_t kAtmosSurfacesCamera = 1252;
		constexpr std::size_t kAtmosSurfacesLook = 1268;

		constexpr std::uint32_t kDofMagic = 0x42464F44u;
		constexpr std::uint32_t kDofMinimumVersion = 3;
		constexpr std::size_t kDofMappingSize = 4096;
		constexpr std::size_t kDofSequence = 8;
		constexpr std::size_t kDofFov = 64;
		constexpr std::size_t kDofAspect = 68;
		constexpr std::size_t kDofNear = 72;

		struct MappingView
		{
			void *mapping = nullptr;
			HANDLE handle = nullptr;
		};

		MappingView g_depth_mapping;
		MappingView g_atmos_mapping;
		MappingView g_dof_mapping;
		std::mutex g_mapping_mutex;

		// Native camera capture. The engine calls a jitter getter with the
		// active Render.Camera; observing it is read-only and does not touch
		// NGX/DLSS-SR state. The callsite and getter body are validated before
		// any hook is enabled.
		constexpr std::uint8_t kGetterCallsitePattern[] = {
			0xE8, 0x00, 0x00, 0x00, 0x00, 0x0F, 0x57, 0xC0, 0x41, 0xBD, 0xC4, 0x03, 0x02};
		constexpr std::uint8_t kGetterBody[] = {0x48, 0x8B, 0x81, 0x78, 0x02, 0x00, 0x00, 0xC3};
		using NativeGetter = void *(*)(std::uintptr_t);

		NativeGetter g_native_getter = nullptr;
		std::uintptr_t g_native_callsite_return = 0;
		std::mutex g_native_camera_mutex;
		CameraSample g_native_camera;
		ULONGLONG g_native_camera_tick = 0;

		bool safe_read(std::uintptr_t at, void *output, std::size_t size)
		{
			if (at < 0x10000 || output == nullptr || size == 0)
				return false;
			SIZE_T copied = 0;
			return ReadProcessMemory(
				       GetCurrentProcess(), reinterpret_cast<const void *>(at), output, size,
				       &copied) &&
			       copied == size;
		}

		template <class T>
		bool safe_read(std::uintptr_t at, T &output)
		{
			return safe_read(at, &output, sizeof(output));
		}

		bool ensure_mapping(
			MappingView &cache, const wchar_t *name, std::size_t size, std::string &error)
		{
			// Caller holds g_mapping_mutex.
			if (cache.mapping != nullptr)
				return true;
			cache.handle = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
			if (cache.handle == nullptr)
			{
				error = "OpenFileMapping(Lightwarden shared memory) failed";
				return false;
			}
			cache.mapping = MapViewOfFile(cache.handle, FILE_MAP_READ, 0, 0, size);
			if (cache.mapping == nullptr)
			{
				CloseHandle(cache.handle);
				cache.handle = nullptr;
				error = "MapViewOfFile(Lightwarden mapping) failed";
				return false;
			}
			return true;
		}

		bool read_u32(const std::uint8_t *base, std::size_t offset, std::uint32_t &out)
		{
			std::memcpy(&out, base + offset, sizeof(out));
			return true;
		}

		bool read_float(const std::uint8_t *base, std::size_t offset, float &out)
		{
			std::memcpy(&out, base + offset, sizeof(out));
			return std::isfinite(out);
		}

		bool read_float3(const std::uint8_t *base, std::size_t offset, DirectX::XMFLOAT3 &out)
		{
			std::memcpy(&out, base + offset, sizeof(out));
			return std::isfinite(out.x) && std::isfinite(out.y) && std::isfinite(out.z);
		}

		DirectX::XMFLOAT4X4 make_projection(float tan_x, float tan_y, float near_plane)
		{
			const float cot = (tan_y > 1e-6f) ? (1.0f / tan_y) : 1.0f;
			const float aspect = (tan_y > 1e-6f) ? (tan_x / tan_y) : 1.0f;
			DirectX::XMFLOAT4X4 projection{};
			projection.m[0][0] = cot / aspect;
			projection.m[1][1] = cot;
			projection.m[2][2] = 0.0f;
			projection.m[2][3] = -1.0f;
			projection.m[3][2] = near_plane;
			projection.m[3][3] = 0.0f;
			return projection;
		}

		bool read_fov_lens(float &fov, float &aspect, float &near_plane, std::string &error)
		{
			std::lock_guard lock(g_mapping_mutex);
			if (!ensure_mapping(g_dof_mapping, kDofMappingName, kDofMappingSize, error))
				return false;

			const auto *base = static_cast<const std::uint8_t *>(g_dof_mapping.mapping);
			std::uint32_t magic = 0, version = 0;
			read_u32(base, 0, magic);
			read_u32(base, 4, version);
			if (magic != kDofMagic || version < kDofMinimumVersion)
			{
				error = "Lightwarden DoF bridge has an unexpected header";
				return false;
			}

			// SharedBridge.Publish is a simple sequence counter, not an
			// odd/even seqlock. Retry until the same sequence is observed
			// before and after the fields.
			for (int attempt = 0; attempt < 4; ++attempt)
			{
				std::uint32_t sequence_before = 0, sequence_after = 0;
				read_u32(base, kDofSequence, sequence_before);
				if (!read_float(base, kDofFov, fov) || !read_float(base, kDofAspect, aspect) ||
				    !read_float(base, kDofNear, near_plane))
				{
					error = "Lightwarden DoF bridge lens is non-finite";
					return false;
				}
				read_u32(base, kDofSequence, sequence_after);
				if (sequence_before != 0 && sequence_before == sequence_after &&
				    fov > 0.05f && fov < 3.1f && aspect > 0.25f && aspect < 8.0f &&
				    near_plane > 0.001f && near_plane < 100.0f)
					return true;
			}
			error = "Lightwarden DoF bridge has no stable current lens";
			return false;
		}

		bool read_atmos_camera(CameraSample &out, std::string &error)
		{
			DirectX::XMFLOAT3 position{};
			DirectX::XMFLOAT3 look_at{};
			{
				std::lock_guard lock(g_mapping_mutex);
				if (!ensure_mapping(g_atmos_mapping, kAtmosMappingName, kAtmosMappingSize, error))
					return false;

				const auto *base = static_cast<const std::uint8_t *>(g_atmos_mapping.mapping);
				std::uint32_t magic = 0, version = 0;
				read_u32(base, 0, magic);
				read_u32(base, 4, version);
				if (magic != kAtmosMagic || version != kAtmosVersion)
				{
					error = "Lightwarden Atmos bridge has an unexpected header";
					return false;
				}

				bool stable = false;
				for (int attempt = 0; attempt < 4; ++attempt)
				{
					std::uint32_t sequence_before = 0, sequence_after = 0, roof_ok = 0;
					read_u32(base, kAtmosSurfacesSequence, sequence_before);
					if ((sequence_before & 1u) != 0)
						continue;
					read_u32(base, kAtmosSurfacesRoofOk, roof_ok);
					const bool have_camera = read_float3(base, kAtmosSurfacesCamera, position);
					const bool have_look = read_float3(base, kAtmosSurfacesLook, look_at);
					read_u32(base, kAtmosSurfacesSequence, sequence_after);
					if (sequence_before == sequence_after && have_camera && have_look &&
					    (roof_ok & 6u) == 6u)
					{
						stable = true;
						break;
					}
				}
				if (!stable)
				{
					error = "Lightwarden Atmos bridge has no stable latest camera";
					return false;
				}
			}

			const DirectX::XMVECTOR origin = DirectX::XMVectorSet(position.x, position.y, position.z, 1.0f);
			const DirectX::XMVECTOR target = DirectX::XMVectorSet(look_at.x, look_at.y, look_at.z, 1.0f);
			const DirectX::XMVECTOR direction = DirectX::XMVectorSubtract(target, origin);
			const float direction_length = DirectX::XMVectorGetX(DirectX::XMVector3Length(direction));
			if (!(direction_length > 1e-4f) || !std::isfinite(direction_length))
			{
				error = "Lightwarden Atmos camera origin and look-at coincide";
				return false;
			}
			const DirectX::XMVECTOR forward = DirectX::XMVectorScale(direction, 1.0f / direction_length);
			// FFXIV's normal gameplay camera does not roll; Lightwarden does
			// not publish its up vector, so use the world up for the ordinary
			// camera and a stable perpendicular for a straight-down/up view.
			const float forward_y = DirectX::XMVectorGetY(forward);
			const DirectX::XMVECTOR world_up =
				(std::fabs(forward_y) > 0.999f)
					? DirectX::XMVectorSet(0.0f, 0.0f, 1.0f, 0.0f)
					: DirectX::XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);

			DirectX::XMFLOAT4X4 view{};
			DirectX::XMStoreFloat4x4(&view, DirectX::XMMatrixLookToRH(origin, forward, world_up));

			float fov = 0.0f, aspect = 0.0f, near_plane = 0.0f;
			std::string lens_error;
			if (!read_fov_lens(fov, aspect, near_plane, lens_error))
			{
				error = lens_error;
				return false;
			}

			const float tan_y = std::tan(fov * 0.5f);
			const float tan_x = tan_y * aspect;
			if (!(tan_y > 0.0f) || !std::isfinite(tan_y) || !(tan_x > 0.0f) || !std::isfinite(tan_x))
			{
				error = "Lightwarden camera lens is degenerate";
				return false;
			}
			const DirectX::XMFLOAT4X4 projection = make_projection(tan_x, tan_y, near_plane);

			out.valid = true;
			std::memcpy(out.view.data(), &view, sizeof(view));
			std::memcpy(out.projection.data(), &projection, sizeof(projection));
			out.fov = fov;
			out.aspect = aspect;
			out.near_plane = near_plane;
			out.far_plane = std::numeric_limits<float>::infinity();
			out.infinite = true;
			out.inverted = true;
			return true;
		}

		bool read_depth_camera(CameraSample &out, std::string &error)
		{
			{
				std::lock_guard lock(g_mapping_mutex);
				if (!ensure_mapping(g_depth_mapping, kDepthMappingName, kDepthMappingSize, error))
					return false;

				const auto *base = static_cast<const std::uint8_t *>(g_depth_mapping.mapping);
				std::uint32_t magic = 0, version = 0, sequence = 0, number = 0;
				std::uint32_t width = 0, height = 0, map_frame = 0, frame_now = 0;
				read_u32(base, 0, magic);
				read_u32(base, 4, version);
				read_u32(base, 64, sequence);
				read_u32(base, 72, number);
				read_u32(base, 76, map_frame);
				read_u32(base, 80, width);
				read_u32(base, 84, height);
				read_u32(base, 156, frame_now);
				if (magic != kDepthMagic || version != 1 || (sequence & 1u) != 0 || number == 0 ||
				    width == 0 || height == 0 ||
				    static_cast<std::uint32_t>(frame_now - map_frame) > 30u)
				{
					error = "Lightwarden depth mapping has no current camera frame";
					return false;
				}

				std::array<float, 12> rows{};
				std::memcpy(rows.data(), base + 96, sizeof(rows));
				float tan_x = 0.0f, tan_y = 0.0f;
				if (!read_float(base, 144, tan_x) || !read_float(base, 148, tan_y) ||
				    !(tan_x > 0.0f) || !(tan_y > 0.0f))
				{
					error = "Lightwarden depth mapping camera FOV is invalid";
					return false;
				}
				for (const float value : rows)
				{
					if (!std::isfinite(value))
					{
						error = "Lightwarden depth mapping camera basis is non-finite";
						return false;
					}
				}

				// Lightwarden stores the game camera's view->world rows:
				//   right = (r0, r4, r8), up = (r1, r5, r9), forward = -(r2, r6, r10),
				//   position = (r3, r7, r11).
				const DirectX::XMFLOAT3 right{rows[0], rows[4], rows[8]};
				const DirectX::XMFLOAT3 up{rows[1], rows[5], rows[9]};
				const DirectX::XMFLOAT3 forward{-rows[2], -rows[6], -rows[10]};
				const DirectX::XMFLOAT3 position{rows[3], rows[7], rows[11]};
				const float basis_length =
					std::sqrt(right.x * right.x + right.y * right.y + right.z * right.z);
				if (!(basis_length > 0.5f) || !std::isfinite(basis_length))
				{
					error = "Lightwarden depth mapping camera basis is degenerate";
					return false;
				}

				DirectX::XMFLOAT4X4 view{};
				DirectX::XMStoreFloat4x4(
					&view,
					DirectX::XMMatrixLookToRH(
						DirectX::XMVectorSet(position.x, position.y, position.z, 1.0f),
						DirectX::XMVectorSet(forward.x, forward.y, forward.z, 0.0f),
						DirectX::XMVectorSet(up.x, up.y, up.z, 0.0f)));
				const DirectX::XMFLOAT4X4 projection =
					make_projection(tan_x, tan_y, kFallbackNearPlane);

				out.valid = true;
				std::memcpy(out.view.data(), &view, sizeof(view));
				std::memcpy(out.projection.data(), &projection, sizeof(projection));
				out.fov = 2.0f * std::atan(tan_y);
				out.aspect = tan_x / tan_y;
				out.near_plane = kFallbackNearPlane;
				out.far_plane = std::numeric_limits<float>::infinity();
				out.infinite = true;
				out.inverted = true;
				return true;
			}
		}

		bool read_native_camera(std::uintptr_t camera_address, CameraSample &out)
		{
			if (camera_address < 0x10000)
				return false;

			std::array<float, 16> view{};
			std::array<float, 16> projection{};
			std::array<float, 5> lens{};
			std::array<unsigned char, 5> flags{};
			if (!safe_read(camera_address + 0x10, view.data(), sizeof(view)) ||
			    !safe_read(camera_address + 0x1a0, projection.data(), sizeof(projection)) ||
			    !safe_read(camera_address + 0x1e8, lens.data(), sizeof(lens)) ||
			    !safe_read(camera_address + 0x200, flags.data(), sizeof(flags)))
				return false;

			// The engine stores three-component affine rows with a 16-byte
			// stride; supply the implicit homogeneous column for our 4x4.
			view[3] = view[7] = view[11] = 0.0f;
			view[15] = 1.0f;
			for (const float value : view)
				if (!std::isfinite(value))
					return false;
			for (const float value : projection)
				if (!std::isfinite(value))
					return false;
			if (flags[0] != 0)
				return false;

			float fov = lens[0], aspect = lens[2], near_plane = lens[3], far_plane = lens[4];
			if (!(fov > 0.05f && fov < 3.1f) && std::isfinite(projection[5]) &&
			    projection[5] > 0.05f)
				fov = 2.0f * std::atan(1.0f / projection[5]);
			if (!(fov > 0.05f && fov < 3.1f && aspect > 0.25f && aspect < 8.0f &&
			      near_plane > 0.0f && near_plane < 100.0f))
				return false;

			const bool inverted = flags[3] == 0, infinite = flags[4] == 0;
			if (!infinite && (!std::isfinite(far_plane) || far_plane <= near_plane))
				return false;

			const DirectX::XMVECTOR basis0 =
				DirectX::XMVectorSet(view[0], view[1], view[2], 0.0f);
			const DirectX::XMVECTOR basis1 =
				DirectX::XMVectorSet(view[4], view[5], view[6], 0.0f);
			const DirectX::XMVECTOR basis2 =
				DirectX::XMVectorSet(view[8], view[9], view[10], 0.0f);
			const auto unit_length = [](DirectX::FXMVECTOR value) {
				const float length = DirectX::XMVectorGetX(DirectX::XMVector3Length(value));
				return std::isfinite(length) && std::fabs(length - 1.0f) < 0.02f;
			};
			const auto orthogonal = [](DirectX::FXMVECTOR a, DirectX::FXMVECTOR b) {
				const float dot = DirectX::XMVectorGetX(DirectX::XMVector3Dot(a, b));
				return std::isfinite(dot) && std::fabs(dot) < 0.02f;
			};
			if (!unit_length(basis0) || !unit_length(basis1) || !unit_length(basis2) ||
			    !orthogonal(basis0, basis1) || !orthogonal(basis0, basis2) ||
			    !orthogonal(basis1, basis2))
				return false;
			const float handedness = DirectX::XMVectorGetX(
				DirectX::XMVector3Dot(DirectX::XMVector3Cross(basis0, basis1), basis2));
			if (!std::isfinite(handedness) || std::fabs(handedness - 1.0f) >= 0.02f)
				return false;
			if (std::fabs(projection[15]) >= 0.001f ||
			    std::fabs(std::fabs(projection[11]) - 1.0f) >= 0.01f ||
			    projection[0] <= 0.0f || projection[5] <= 0.0f ||
			    std::fabs(projection[5] / projection[0] - aspect) >= 0.05f)
				return false;

			out = {};
			out.valid = true;
			std::memcpy(out.view.data(), view.data(), sizeof(view));
			std::memcpy(out.projection.data(), projection.data(), sizeof(projection));
			out.fov = fov;
			out.aspect = aspect;
			out.near_plane = near_plane;
			out.far_plane = infinite ? std::numeric_limits<float>::infinity() : far_plane;
			out.infinite = infinite;
			out.inverted = inverted;
			return true;
		}

		bool pattern_matches(
			const std::uint8_t *at, std::size_t size, const std::uint8_t *pattern,
			std::size_t pattern_size)
		{
			if (size < pattern_size)
				return false;
			// The only wildcard bytes in this callsite pattern are the four
			// bytes of the relative call displacement (pattern indices 1..4).
			for (std::size_t i = 0; i < pattern_size; ++i)
			{
				if (i >= 1 && i <= 4)
					continue;
				if (at[i] != pattern[i])
					return false;
			}
			return true;
		}

		void *hook_native_getter(std::uintptr_t camera)
		{
			if (g_native_getter == nullptr)
				return nullptr;
			void *result = g_native_getter(camera);
			if (reinterpret_cast<std::uintptr_t>(_ReturnAddress()) == g_native_callsite_return)
			{
				CameraSample sample;
				if (read_native_camera(camera, sample))
				{
					std::lock_guard lock(g_native_camera_mutex);
					g_native_camera = sample;
					g_native_camera_tick = GetTickCount64();
				}
			}
			return result;
		}
	}

	bool install_native_camera_hook(std::string &error)
	{
		error.clear();
		if (g_native_getter != nullptr)
			return true;

		const auto module = reinterpret_cast<const std::uint8_t *>(GetModuleHandleW(nullptr));
		if (module == nullptr)
		{
			error = "GetModuleHandle(NULL) failed";
			return false;
		}
		const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(module);
		if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		{
			error = "host executable has no DOS header";
			return false;
		}
		const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(module + dos->e_lfanew);
		if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
		{
			error = "host executable has no PE64 header";
			return false;
		}
		const auto image_end =
			reinterpret_cast<std::uintptr_t>(module) + nt->OptionalHeader.SizeOfImage;

		std::uintptr_t callsite = 0;
		std::uintptr_t getter = 0;
		const auto *sections = IMAGE_FIRST_SECTION(nt);
		for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index)
		{
			const auto &section = sections[index];
			if ((section.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0)
				continue;
			const auto *bytes = module + section.VirtualAddress;
			const std::size_t size =
				section.Misc.VirtualSize != 0 ? section.Misc.VirtualSize : section.SizeOfRawData;
			for (std::size_t offset = 0;
			     offset + sizeof(kGetterCallsitePattern) <= size; ++offset)
			{
				const auto *at = bytes + offset;
				if (at[0] != 0xE8 ||
				    !pattern_matches(at, size - offset, kGetterCallsitePattern,
				                     sizeof(kGetterCallsitePattern)))
					continue;
				std::int32_t relative = 0;
				std::memcpy(&relative, at + 1, sizeof(relative));
				const auto target =
					reinterpret_cast<std::uintptr_t>(at) + 5 + static_cast<std::intptr_t>(relative);
				if (target < reinterpret_cast<std::uintptr_t>(module) || target + 8 > image_end)
					continue;
				std::array<std::uint8_t, 8> body{};
				if (!safe_read(target, body.data(), body.size()) ||
				    std::memcmp(body.data(), kGetterBody, sizeof(kGetterBody)) != 0)
					continue;
				if (callsite == 0)
				{
					callsite = reinterpret_cast<std::uintptr_t>(at);
					getter = target;
				}
				else
				{
					error = "queued jitter-getter signature is not unique";
					return false;
				}
			}
		}
		if (callsite == 0 || getter == 0)
		{
			error = "queued jitter-getter signature was not found";
			return false;
		}

		const MH_STATUS initialized = MH_Initialize();
		if (initialized != MH_OK && initialized != MH_ERROR_ALREADY_INITIALIZED)
		{
			error = "MinHook initialization failed";
			return false;
		}
		if (MH_CreateHook(
				reinterpret_cast<void *>(getter),
				reinterpret_cast<void *>(&hook_native_getter),
				reinterpret_cast<void **>(&g_native_getter)) != MH_OK)
		{
			error = "native camera hook creation failed";
			return false;
		}
		g_native_callsite_return = callsite + 5;
		if (MH_EnableHook(reinterpret_cast<void *>(getter)) != MH_OK)
		{
			error = "native camera hook enable failed";
			g_native_getter = nullptr;
			return false;
		}
		return true;
	}

	bool read_ffxiv_camera(CameraSample &out, std::string &error)
	{
		out = {};
		error.clear();
		{
			std::lock_guard lock(g_native_camera_mutex);
			if (g_native_camera.valid && g_native_camera_tick != 0 &&
			    GetTickCount64() - g_native_camera_tick <= 1500)
			{
				out = g_native_camera;
				return true;
			}
		}

		std::string lightwarden_error;
		if (read_lightwarden_camera(out, lightwarden_error))
			return true;
		error = "native camera hook has no current sample; " + lightwarden_error;
		return false;
	}

	bool read_lightwarden_camera(CameraSample &out, std::string &error)
	{
		out = {};
		error.clear();

		// Prefer the native view rows when Lightwarden's depth bridge is active
		// (cutscenes / GPose with its depth map enabled). In normal gameplay it
		// is intentionally not published, so use the always-on camera bridge:
		// origin/look-at from Atmos surfaces and lens from FFXIVDofBridge.
		std::string depth_error;
		if (read_depth_camera(out, depth_error))
			return true;
		std::string atmos_error;
		if (read_atmos_camera(out, atmos_error))
			return true;
		error = "Lightwarden camera unavailable (depth: " + depth_error +
		        "; atmos: " + atmos_error + ")";
		return false;
	}
}
