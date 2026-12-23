#pragma once

// Shared-memory contract between the (future) game-side client and the
// out-of-process DLSS-G worker.  Only POD types live in the mapped region so
// both processes see the same layout regardless of STL / compiler version.
//
// Ownership and lifetime:
//   * The client creates the named file mapping (PAGE_READWRITE) and keeps it
//     alive for the whole session.  The worker opens it read/write.
//   * The client owns state transitions 0 -> 1 (worker) -> 2 (client) ->
//     3 (worker).  Either side may publish state 4 + a NUL-terminated error.
//     The client publishes state 5 to ask the worker to stop.
//   * The client writes input_* and input_seq; the worker only reads them.
//   * The worker writes processed_*, produced_seq and the output slots; the
//     client consumes slots and advances consumed_seq.
//   * processed_seq only means the worker finished the app-frame call
//     (prepare / display Present / after_present / its own fences).  Streamline
//     2.14.16 invokes the native DXGI Present hook from its own thread, so
//     native outputs can be published after processed_seq has advanced.  A
//     client must drain the ring independently (including a short quiet
//     drain before setting state 5) instead of assuming all slots are present
//     when processed_seq reaches a value.
//
// Pixel ring:
//   * ffxiv_fg_ipc_pixels(header) points at slot 0.  Four slots follow, each
//     width * height * 4 bytes of tightly packed R8G8B8A8_UNORM pixels (no
//     row padding).  A published sequence number `seq` (1-based) lives in
//     slot (seq - 1) % kOutputSlotCount.
//   * produced_seq / consumed_seq / input_seq / processed_seq are monotonically
//     increasing counts: input/processed is the number of app frames handed
//     off/completed.  In default mode (Header::reserved0 == 0) produced/consumed
//     counts native frames (real + generated) published/consumed into the ring.
//     In fast mode (Header::reserved0 == 1) the worker publishes only generated
//     frames, each with is_generated == 1, and produced/consumed counts those
//     generated frames only (still one monotonic sequence in the same ring).
//
// The worker-local shared texture HANDLE values below are NT handles already
// duplicated into the worker process.  They are not valid in the client.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace ffxiv_framegen::worker_ipc
{
	inline constexpr std::uint32_t kMagic = 0x50494746u; // 'FGIP' in memory
	inline constexpr std::uint32_t kVersion = 1u;
	inline constexpr std::uint32_t kOutputSlotCount = 4u;
	inline constexpr std::uint32_t kErrorChars = 256u;

	// Values stored in Header::state (volatile LONG).
	enum State : LONG
	{
		kStateInit = 0,       // mapping created, worker not ready yet
		kStateWorkerReady = 1, // worker runtime initialized; wants input handles
		kStateHandlesSet = 2, // client duplicated the 3 input handles into worker
		kStateRunning = 3,    // worker opened inputs and is serving frame requests
		kStateError = 4,      // one side failed; Header::error says why
		kStateStop = 5,       // client asks the worker to exit
	};

	struct alignas(8) InputMetadata
	{
		float view[16];
		float projection[16];
		float near_plane;
		float far_plane;
		float fov;
		float aspect;
		float jitter_x;
		float jitter_y;
		float mvec_scale_x;
		float mvec_scale_y;
		std::uint32_t render_width;
		std::uint32_t render_height;
		std::uint32_t output_width;
		std::uint32_t output_height;
		std::uint32_t color_format; // DXGI_FORMAT of the shared R8G8B8A8 color
		std::uint32_t depth_format; // DXGI_FORMAT of the shared R32_FLOAT depth
		std::uint32_t motion_format; // DXGI_FORMAT of the shared R16G16_FLOAT motion
		std::uint32_t reset; // non-zero -> reset DLSS-G history for this frame
	};

	struct alignas(8) OutputSlotMeta
	{
		volatile LONG64 seq; // 0 = empty, otherwise 1-based produced sequence
		std::uint32_t width;
		std::uint32_t height;
		std::uint32_t format; // DXGI_FORMAT_R8G8B8A8_UNORM
		std::uint32_t is_generated; // 1 = generated frame (always 1 in fast mode)
		std::uint32_t reserved;
	};

	struct alignas(16) Header
	{
		std::uint32_t magic; // kMagic
		std::uint32_t version; // kVersion
		std::uint32_t header_size; // sizeof(Header)
		std::uint32_t reserved0; // 0 = default full capture; 1 = fast mode:
		                         // publish generated frames only (worker_probe)
		volatile LONG state; // State
		std::uint32_t client_pid;
		std::uint32_t worker_pid;
		std::uint32_t width;
		std::uint32_t height;
		char error[kErrorChars]; // NUL-terminated when state == kStateError

		// NT handles valid in the worker process, duplicated by the client.
		HANDLE color_handle; // R8G8B8A8_UNORM, width x height, also the hudless input
		HANDLE depth_handle; // R32_FLOAT, width x height
		HANDLE motion_handle; // R16G16_FLOAT, width x height

		volatile LONG64 input_seq; // last app frame submitted by the client
		volatile LONG64 processed_seq; // last app frame fully processed by the worker
		volatile LONG64 produced_seq; // number of native frames published to the ring
		volatile LONG64 consumed_seq; // number of native frames released by the client

		InputMetadata input; // valid while input_seq > processed_seq
		OutputSlotMeta slots[kOutputSlotCount];
	};

	constexpr std::size_t ffxiv_fg_ipc_align_up(std::size_t value, std::size_t alignment) noexcept
	{
		return (value + alignment - 1) & ~(alignment - 1);
	}

	// Offset of slot 0's pixels from the start of the mapped Header.  Always
	// 16-byte aligned; currently 672 for the v1 layout.
	constexpr std::size_t ffxiv_fg_ipc_pixels_offset() noexcept
	{
		return ffxiv_fg_ipc_align_up(sizeof(Header), 16);
	}

	// Bytes occupied by one tightly packed width x height RGBA8 slot.
	constexpr std::size_t ffxiv_fg_ipc_slot_bytes(std::uint32_t width, std::uint32_t height) noexcept
	{
		return static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 4u;
	}

	// Total number of bytes the client must pass to CreateFileMappingW.
	constexpr std::size_t ffxiv_fg_ipc_mapping_size(std::uint32_t width, std::uint32_t height) noexcept
	{
		return ffxiv_fg_ipc_pixels_offset() +
		       static_cast<std::size_t>(kOutputSlotCount) * ffxiv_fg_ipc_slot_bytes(width, height);
	}

	// Start of the 4-slot pixel ring.
	inline std::uint8_t *ffxiv_fg_ipc_pixels(Header *header) noexcept
	{
		return reinterpret_cast<std::uint8_t *>(header) + ffxiv_fg_ipc_pixels_offset();
	}

	inline const std::uint8_t *ffxiv_fg_ipc_pixels(const Header *header) noexcept
	{
		return reinterpret_cast<const std::uint8_t *>(header) + ffxiv_fg_ipc_pixels_offset();
	}

	// Pixels of the slot that holds 1-based sequence `seq`.
	inline std::uint8_t *ffxiv_fg_ipc_slot_pixels(Header *header, LONG64 seq) noexcept
	{
		const std::size_t slot = static_cast<std::size_t>((seq - 1) % kOutputSlotCount);
		return ffxiv_fg_ipc_pixels(header) + slot * ffxiv_fg_ipc_slot_bytes(header->width, header->height);
	}

	inline const std::uint8_t *ffxiv_fg_ipc_slot_pixels(const Header *header, LONG64 seq) noexcept
	{
		const std::size_t slot = static_cast<std::size_t>((seq - 1) % kOutputSlotCount);
		return ffxiv_fg_ipc_pixels(header) + slot * ffxiv_fg_ipc_slot_bytes(header->width, header->height);
	}

	inline LONG64 ffxiv_fg_ipc_load_seq(volatile LONG64 *value) noexcept
	{
		return InterlockedCompareExchange64(value, 0, 0);
	}

	inline void ffxiv_fg_ipc_store_seq(volatile LONG64 *value, LONG64 next) noexcept
	{
		InterlockedExchange64(value, next);
	}

	static_assert(sizeof(InputMetadata) == 192, "worker IPC InputMetadata layout changed");
	static_assert(sizeof(OutputSlotMeta) == 32, "worker IPC OutputSlotMeta layout changed");
	static_assert(offsetof(Header, state) == 16, "worker IPC Header state offset changed");
	static_assert(offsetof(Header, color_handle) == 296, "worker IPC Header handle offset changed");
	static_assert(offsetof(Header, input_seq) == 320, "worker IPC Header sequence offset changed");
	static_assert(offsetof(Header, input) == 352, "worker IPC Header input offset changed");
	static_assert(offsetof(Header, slots) == 544, "worker IPC Header slots offset changed");
	static_assert(sizeof(Header) == 672, "worker IPC Header layout changed");
	static_assert(ffxiv_fg_ipc_pixels_offset() % 16 == 0, "worker IPC pixels must be 16-byte aligned");
}

namespace ffxiv_framegen
{
	namespace ipc = worker_ipc;
	using worker_ipc::ffxiv_fg_ipc_mapping_size;
	using worker_ipc::ffxiv_fg_ipc_pixels;
	using worker_ipc::ffxiv_fg_ipc_slot_bytes;
	using worker_ipc::ffxiv_fg_ipc_slot_pixels;
}
