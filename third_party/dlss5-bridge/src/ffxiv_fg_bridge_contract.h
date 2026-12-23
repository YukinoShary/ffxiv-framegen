// Read-only frame export for FFXIVFrameGen.
//
// This is an extension to the MIT-licensed dlss5-bridge add-on. It exposes the
// game's DLSS inputs that the bridge already mirrors to its private D3D12 NGX
// session. The bridge remains the owner of the original DLSS-SR/evaluate path.
//
// A caller must:
//   * set `struct_size` to sizeof(FfxivFgBridgeFrameV1) before the call;
//   * Release both returned textures after use;
//   * treat the data as the latest successful DLSS evaluation, not as a
//     guaranteed one-to-one match with a later Present (the bridge may run
//     several DLSS views per game frame).

#pragma once

#include <windows.h>
#include <d3d11.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FFXIV_FG_BRIDGE_CONTRACT_VERSION 2u

typedef struct FfxivFgBridgeFrameV1
{
    uint32_t struct_size;
    uint32_t version;
    uint32_t valid;
    uint32_t source;             /* 1 = mirror of game DLSS, 2 = synthetic */

    uint64_t frame_id;           /* bridge frames_done at this result */
    uint64_t resource_generation;

    uint32_t color_width;
    uint32_t color_height;
    uint32_t render_width;
    uint32_t render_height;
    uint32_t output_width;
    uint32_t output_height;

    uint32_t depth_width;
    uint32_t depth_height;
    uint32_t depth_format;       /* D3D11 shared depth-copy format */
    uint32_t motion_width;
    uint32_t motion_height;
    uint32_t motion_format;      /* D3D11 shared motion-copy format */

    float jitter_x;
    float jitter_y;
    float motion_scale_x;
    float motion_scale_y;
    uint32_t reset;

    uint32_t depth_is_placeholder;
    uint32_t reserved;

    /* Borrowed references with one AddRef each. Caller must Release. */
    ID3D11Texture2D *depth;
    ID3D11Texture2D *motion;

    /* Duplicated kernel handles to the same shared resources, one each.
       Caller must CloseHandle both. Version 2 and newer. */
    HANDLE depth_handle;
    HANDLE motion_handle;
} FfxivFgBridgeFrameV1;

typedef bool(__cdecl *PFN_FfxivFgBridge_GetFrameV1)(FfxivFgBridgeFrameV1 *out);

__declspec(dllexport) bool __cdecl FfxivFgBridge_GetFrameV1(FfxivFgBridgeFrameV1 *out);

#ifdef __cplusplus
}
#endif
