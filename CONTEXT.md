# FFXIV DLSS Frame Generation ReShade Add-on

> **Current route (0.5.0):** in-process DLSS-G through NGX, shown on a
> DirectComposition layer or a popup, see [docs/INPROCESS.md](docs/INPROCESS.md). Code:
> `src/inprocess_fg.cpp`, `src/ngx_dlssg.cpp`, `src/overlay_window.cpp`,
> `frame_pacer.hpp`, `frame_math.hpp`. Not yet run on Windows. Older decisions
> below that require Streamline, a worker or swapchain ownership are superseded.

Project source folder:

```text
C:\Users\shary\OneDrive\Documents\deepseek-harness\default-workspace\ffxiv-framegen
```

## Objective

Create a new ReShade add-on for **Final Fantasy XIV (DirectX 11)** that implements
**DLSS Frame Generation (DLSS-G)** at 2x, with SDR and HDR support.

The add-on must coexist with the existing **RenoDX DLSS5 Neural Rendering
(DLSSNR)** plugin:

- DLSSNR remains the sole owner of DLSS Super Resolution / NGX / neural
  rendering hooks.
- The new add-on owns only frame generation and the final presentation path.
- It must not replace the game's `nvngx_dlss.dll`, overwrite DLSSNR settings, or
  install a second DLSS-SR hook chain.
- Generated frames must never re-enter the DLSSNR or ReShade effect chain.

## Confirmed target and environment

- Game: FFXIV CN, DX11 (`ffxiv_dx11.exe`, build 2026.11.25)
- GPU: NVIDIA RTX 4070, driver 616.64
- Display: 1920x1080, 240 Hz
- ReShade: 6.8.0 with full add-on support (`dxgi.dll`)
- HDR: handled by the existing **Lightwarden** present path; the new add-on
  must preserve HDR while adding frame generation.
- DLSSNR: RenoDX DLSS5 NR (`renodx-dlss5.addon64`, `dlss5-bridge.addon64`)
- Permission received from the user: RenoDX / `dlss5-bridge` may be modified to
  add a read-only data interface. If that cannot supply camera data, check
  Dalamud and Lightwarden as fallback sources.
- Frame generation: DLSS-G, 2x
- The installed game stack still has old Lightwarden 1.208.0 and
  `dlss5-bridge.addon64` 1.4.12. Neither is modified by this repository.
- The private Streamline runtime is staged under `runtime/`:
  - `sl.interposer.dll` 2.14.16.0
  - `sl.common.dll` 2.14.16.0
  - `sl.reflex.dll` 2.14.16.0
  - `sl.pcl.dll` 2.14.16.0
  - `sl.dlss_g.dll` 2.14.16.0
  - `nvngx_dlssg.dll` 310.9.16.0
- Runtime hashes are in [docs/RUNTIME.md](docs/RUNTIME.md).

## Hard conflict-avoidance rules

1. Do not hook DLSS-SR create/evaluate calls.
2. Do not replace or patch `nvngx_dlss.dll`.
3. Do not share DLLs, config, logs, or caches with SodiumXIV/DLSSNR.
4. Only the new add-on owns the frame-generation present path.
5. Detect duplicate frame-generation presenters and disable rather than running
   two presenters at once. The add-on now refuses presentation ownership when
   SodiumXIV modules are present and `reject_sodium_presenters=1`.
6. Turning frame generation off must leave the game, ReShade, and DLSSNR
   behaviour unchanged.

## Current implementation (v0.2.6, 2026-12-21)

- Native C++20 ReShade add-on (`FFXIVFrameGen.addon64`), built with MSVC 19.52
  / Visual Studio 18 2026 and CMake.
- Config and logging (`FFXIVFrameGen.ini`, `FFXIVFrameGen.log`), ReShade log
  mirroring, diagnostics overlay.
- Environment diagnostics: FFXIV process, ReShade version, DX11 swapchain,
  HDR/scRGB state, adapter, modules (RenoDX NR, bridge, Lightwarden, Sodium,
  Streamline/NGX), Lightwarden HDR/DLSS markers, private runtime completeness.
- Optional D3D11 -> D3D12 shared-texture capture probe.
- Isolated Streamline/DLSS-G startup probe.
- Local D3D11 ReShade test host.
- DXGI swapchain ownership behind `[dev] own_presentation=1` (default off):
  hidden D3D11 carrier -> shared texture -> private D3D12 display swapchain.
  Presentation uses a private D3D12 device created via `D3D12DeviceFactory`, so
  ReShade does not attach a D3D12 runtime to the display chain.
  The wrapper invokes `carrier->Present` each frame so ReShade's Present path
  (effects, overlay, input) runs; a `reshade_present` add-on callback copies the
  post-overlay D3D11 backbuffer before the D3D12 display present.
- Private Streamline DLSS-G 2x:
  - `slInit` with DLSS-G, Reflex and PCL, manual hooking, DXGI factory proxy and
    frame-based tagging;
  - DLSS-G options `eOn`, `numFramesToGenerate=1`, three back buffers;
  - per-frame common constants, depth/motion/HUD-less/backbuffer tags;
  - Reflex sleep plus PCL simulation/render/present markers;
  - post-present state query and input retirement fence wait.
- Read-only frame contract from the `dlss5-bridge` fork:
  - `FfxivFgBridge_GetFrameV1` returns depth/motion D3D11 textures, D3D12 shared
    handles (contract v2), jitter, MV scale, reset and generation IDs;
  - the add-on opens the shared handles on its private D3D12 device.
- Camera source:
  - primary: capture the active `Render.Camera` from the engine's queued
    DLSS jitter-getter call; hook is read-only (the original getter result is
    pass-through) and the callsite/getter body are signature-validated;
  - the native Render.Camera gives exact view/projection matrices, FOV,
    aspect, near/far, reverse-Z and infinite-depth flags, so normal gameplay
    does not depend on Lightwarden's depth map or weather effects;
  - fallback: Lightwarden `Local\Lightwarden.Depth.v1` native camera rows, and
    `Local\Lightwarden.Atmos.v1` Surfaces origin/look-at + `Local\FFXIVDofBridge.v1`
    FOV/aspect/near.
- Format support: `R8G8B8A8_UNORM` / `_SRGB`, `B8G8R8A8_UNORM` / `_SRGB`,
  `R10G10B10A2_UNORM`, `R16G16B16A16_FLOAT`. HDR color-space handling is
  delegated to ReShade/Lightwarden's existing `SetColorSpace1` path.
- RTSS/RivaTuner guard: if `RTSSHooks64.dll`/`RTSSHooks.dll` is injected, the
  add-on refuses to install the presentation hooks. RTSS's D3D11On12 hook
  crashed the DLSS-G worker during testing.
- Presentation ownership is also refused when the configured compatibility
  checks fail (Sodium presenters, required modules, incomplete private runtime).

## Validation completed

- SDR test host (1280x720, ReShade 6.8):
  - swapchain wrapped, private Streamline initialized, first D3D12 present;
  - DLSS-G state `status=0`, `factors_max=1`, `frames_presented=2` on repeated
    frames (one generated frame per real frame);
  - no "missing common constants" or "resource tags" warnings after the token /
    PCL-marker sequence was corrected.
- Format checks in the test host:
  - `R8G8B8A8_UNORM` produced 2x frames;
  - `R10G10B10A2_UNORM` and `R16G16B16A16_FLOAT` swapchains reached DLSS-G with
    status 0 and no missing-input warnings. HDR content / color-space correctness
    was not validated.
  - Camera parser unit test with a synthetic Lightwarden mapping succeeded
    (FOV, aspect, view and projection matrices as expected);
  - the Lightwarden Atmos/DoF fallback was read successfully from the live
    game process while the game was running.
  - ReShade effects and overlay content appear in the D3D12-presented image.
    The game's overlay key is `Ctrl+0` (`KeyOverlay=48,1,0,0`); `Home` is not
    the configured toggle. 0.2.2 still could not receive input because its
    hidden carrier window was a free-floating popup. 0.2.3 makes the hidden
    carrier a child of the real window, so ReShade's child-window input lookup
    routes game keyboard/mouse messages to the overlay. Local test host:
    physical Ctrl+0 opens the overlay (FFXIV Frame Generation v0.2.3 tab).
    0.2.4 also resizes that child to the swapchain after every ResizeBuffers;
    ReShade divides mouse positions by GetClientRect(input_window), so 0.2.3's
    stale 1280x720 child made the overlay cursor drift from the game cursor
    after the game resized to 1920x1080.
    0.2.5 no longer loads the private Streamline runtime at swapchain creation
    in FFXIV. The 0.2.4 in-game isolation run with `frame_generation_enabled=0`
    (so no slInit) made the bridge reach `feature ready` and RenoDX DLSS NR
    visibly work; with FG enabled, slInit before RenoDX made the bridge fail
    with `CreateFeature ... UnableToInitializeFeature` and `resource build`.
    0.2.5 waits until the bridge exports a valid frame with depth/motion and
    the native camera is readable, then calls slInit and switches to the
    Streamline proxy queue/display swapchain. Synthetic test-host deferred
    init was validated; in-game validation pending.
    0.2.5 in-game result: late slInit failed again (Streamline: `NGX indicates
    DLSS-G is not available`; slSetFeatureLoaded 34) because NGX was already
    initialized by RenoDX. NR/bridge remained ready. 0.2.6 disables the
    deferred attempt (`kDeferredStreamlineEnabled=false`) until a working
    coexistence path exists.
    Lightwarden isolation (FG off, early Streamline off) still showed missing
    glow/present-stage lighting and its 600-frame guard stayed `trying`.
    0.2.6 creates the carrier swapchain through the live factory vtable instead
    of g_original_create_hwnd, so later-loaded Lightwarden hooks can see it.
    0.2.6 in-game result: Lightwarden still missed partial lighting, bloom was
    applied to UI, and its guard remained trying. Its `.fx` techniques carry
    `lightwarden_stage="scene"` and Finish says "before the HUD-less marker";
    the carrier/presentation path is not compatible with its scene/HUD-less
    pipeline. Post-Present capture from the already-presented backbuffer was
    tested and rejected (invalid image in the local host).
- RTSS guard with RTSS loaded: no presentation hooks installed, test host ran
  and exited with code 0.
- Process exit with DLSS-G active: `ExitProcess` hook terminates the process
  before Streamline's loader teardown; exit code 0 in the test host.

## Known limitations / remaining validation

- No in-game FFXIV test yet. Lightwarden HDR, Dalamud, RenoDX DLSS5 NR with FG
  active, Alt-Tab/resize, and camera quality remain unvalidated.
- The final ReShade frame (with HUD) is used as HUD-less color, so HUD elements
  are interpolated with the scene. UI-alpha recomposition is not implemented.
- The native camera hook depends on the current `ffxiv_dx11.exe` jitter-getter
  signature and has not yet been exercised in a running game session; it must
  be revalidated after game updates. If it fails, the Lightwarden fallback may
  only provide camera data in cutscenes/GPose or when its roof-camera surfaces
  are published.
- Streamline 2.14.16 `slShutdown` hangs after a DLSS-G swapchain in this setup.
  The add-on therefore uses an `ExitProcess`/`RtlExitUserProcess` hook to call
  `TerminateProcess` when frame generation was initialized. This skips
  Streamline's DllMain teardown and other late process cleanup.
- RTSS must be disabled or excluded for `ffxiv_dx11.exe`.
- HDR swapchain formats are accepted but the HDR path has only been
  format-tested, not validated with Lightwarden's HDR output.
- `own_presentation` and `frame_generation_enabled` both default to off.

## Installation notes

- Nothing has been copied into the real FFXIV game folder by this work.
- `dist/` contains the staged add-on, runtime, config, README and
  `optional_bridge/`.
- For frame generation, the game must use the fork
  `dist/optional_bridge/dlss5-bridge.addon64` (1.4.12-fgcontract2, based on
  the same upstream 1.4.12 tag as the installed bridge) instead of the
  installed 1.4.12 bridge. Back up the old file.
- Enable `general.frame_generation_enabled=1` and `dev.own_presentation=1`.
- Keep `nvngx_dlss.dll` and `renodx-dlss5.addon64` unchanged.
