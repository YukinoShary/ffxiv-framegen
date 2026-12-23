# FFXIV Frame Generation

A native C++20 ReShade add-on for **Final Fantasy XIV (DirectX 11)** implementing
**DLSS Frame Generation (DLSS-G) at 2x**, with SDR and HDR swapchain formats.
The existing **RenoDX DLSS5 Neural Rendering (DLSSNR)** plugin remains the sole
owner of DLSS Super Resolution and NGX.

> **Status: v0.5.0 (branch `directcomposition`) — single-process route, not yet
> run on Windows.** DLSS-G is called directly through NGX and shown on its own
> swapchain over the game, through a DirectComposition layer or a click-through
> popup; no worker process and no Streamline. Start with
> [README.txt](README.txt) (install and test steps) and
> [docs/INPROCESS.md](docs/INPROCESS.md) (design).
>
> The sections below describe the superseded 0.2 presentation-owner route and
> are kept as a record. The 0.3 worker route is in
> [docs/OUT_OF_PROCESS.md](docs/OUT_OF_PROCESS.md) and
> [docs/HISTORY_0.3.txt](docs/HISTORY_0.3.txt).

Project source folder:

```text
C:\Users\shary\OneDrive\Documents\deepseek-harness\default-workspace\ffxiv-framegen
```

## Hard boundaries

- C++ only; no managed runtime in the Present/GPU path.
- No DLSS-SR create/evaluate hooks.
- No replacement of the game's `nvngx_dlss.dll`.
- No shared DLLs, config, caches or logs with SodiumXIV.
- DLSS-G runtime is loaded from a private directory.
- The add-on owns frame generation and presentation only.
- Generated frames never re-enter the ReShade/DLSSNR effect chain.

## Implemented path

- ReShade 6.8 add-on registration, config, logging and live diagnostics overlay.
- Private Streamline 2.14.16 runtime with `kFeatureDLSS_G`, Reflex and PCL.
- A hidden D3D11 carrier swapchain for the game/ReShade render path.
- The carrier swapchain's Present path is invoked so ReShade effects and its
  overlay run normally; a `reshade_present` callback copies the final
  post-overlay image into the D3D12 presentation input.
- A private D3D12 device, queue and display swapchain created through the
  Streamline DXGI factory proxy (kept out of ReShade's D3D12 runtime).
- DLSS-G 2x (`numFramesToGenerate = 1`) with:
  - depth and motion vectors from the `dlss5-bridge` fork (contract v2 handles);
  - jitter and reset flags from the same contract;
  - native camera: the engine's queued jitter getter is observed (read-only,
    never replaced) to capture the active `Render.Camera` view/projection/lens;
    Lightwarden's depth/Atmos camera data and the DoF-bridge lens are kept as
    fallbacks;
  - HUD-less/color input currently taken from the final ReShade frame.
- Reflex sleep and PCL frame markers around simulation/render/present.
- SDR plus `R10G10B10A2_UNORM` and `R16G16B16A16_FLOAT` swapchain format support.
- RTSS/RivaTuner guard: if RTSS is injected, the add-on refuses to take over the
  swapchain (RTSS's D3D11On12 hook crashes the DLSS-G worker).
- ReShade test host proving real + generated frame presentation.

## Requirements for FFXIV

- ReShade 6.8.0 with full add-on support (`dxgi.dll`).
- The six private Streamline 2.14.16 runtime files next to the add-on:
  `sl.interposer.dll`, `sl.common.dll`, `sl.reflex.dll`, `sl.pcl.dll`,
  `sl.dlss_g.dll`, `nvngx_dlssg.dll`.
- The forked `dlss5-bridge.addon64` (1.4.12-fgcontract2) installed in the game
  folder. The original bridge has no frame contract.
- Lightwarden loaded for the existing HDR/effect stack. The normal camera path
  comes from the native `Render.Camera` observation; Lightwarden camera
  shared-memory data is only a fallback.
- **RTSS / MSI Afterburner overlay must be disabled or excluded for
  `ffxiv_dx11.exe`.**
- Both switches enabled in `FFXIVFrameGen.ini`:
  ```ini
  [general]
  frame_generation_enabled=1
  [dev]
  own_presentation=1
  ```

Do not replace `nvngx_dlss.dll`, and do not remove `renodx-dlss5.addon64`.

## Validation performed

- MSVC 19.52 / Visual Studio 18 2026 CMake build succeeds.
- ReShade 6.8 test host, SDR (1280x720):
  - swapchain ownership works;
  - private Streamline initialization succeeds;
  - DLSS-G reports `numFramesToGenerateMax = 1` (2x);
  - repeated `slDLSSGGetState` results report `2` frames actually presented per
    real Present (real + one generated frame);
  - no "missing common constants" or "resource tags" warnings.
- Test host format checks for `R8G8B8A8_UNORM`,
  `R10G10B10A2_UNORM` and `R16G16B16A16_FLOAT` all reach DLSS-G with a
  successful swapchain takeover.
- RTSS guard test: with RTSS loaded the add-on does not hook the swapchain and
  the host exits cleanly.
- Camera parser tests succeed for both a synthetic Lightwarden depth mapping
  and the live Lightwarden Atmos/DoF mappings. The native camera hook's
  callsite signature was verified against the installed `ffxiv_dx11.exe`.
- ReShade pipeline regression test (0.2.3, local test host): with a test tint
  effect loaded the tint survives a 1280x720 -> 1920x1080 swapchain resize and
  is present in the final D3D12 image. With the test host window actually
  focused, physical `Ctrl+0` opens the ReShade overlay (the screenshot shows
  the FFXIV Frame Generation v0.2.3 tab over the tinted frame). 0.2.2 failed
  this: its hidden carrier was a free-floating popup, so ReShade never saw
  keyboard/mouse messages from the real game window. 0.2.3 makes the hidden
  carrier a child of the real window, which is what ReShade's input lookup
  traverses. In-game validation is still required.
- 0.2.4 mouse regression check: after a 1280x720 -> 1920x1080 resize the hidden
  carrier child has client size 1920x1080. ReShade scales its ImGui mouse
  position by `imgui_io.DisplaySize / GetClientRect(input_window)`; 0.2.3 left
  the child at 1280x720, so the overlay cursor was offset from the game cursor.
  0.2.4 calls SetWindowPos on the carrier child after every successful
  swapchain ResizeBuffers. The log also reports ReShade's effects-enabled
  state (an `F9` / Effects-toggle off is the first check if Lightwarden's
  ReShade post effects are missing).
- 0.2.5 deferred Streamline test: in the synthetic test host the runtime was
  initialized only after the first frame and the existing native 3-buffer
  display swapchain was replaced by the Streamline proxy display swapchain
  (the retained old swapchain had to be released completely first; otherwise
  DXGI returned E_ACCESSDENIED). DLSS-G accepted inputs and reported
  `frames_presented=1`. In FFXIV, the isolation run with
  `frame_generation_enabled=0` confirmed the bridge/NR work when the private
  Streamline is not loaded: bridge `feature ready`, RenoDX NR visibly active.
  With FG enabled, 0.2.5 now waits for that valid bridge frame before slInit.
  This in-game path still needs validation.
- 0.2.5 in-game result: delayed slInit still failed. Streamline logged
  `NGX indicates DLSS-G is not available - DLSS-G cannot run` and
  `slSetFeatureLoaded(DLSS-G) failed: 34` because NGX was already initialized
  by RenoDX. NR/bridge stayed working, but no DLSS-G was available. 0.2.6
  therefore keeps the private Streamline off in FFXIV until a different
  coexistence path exists. The synthetic test host remains early-init tested.
- 0.2.6 Lightwarden compatibility attempt: the carrier swapchain is now created
  through the live factory vtable rather than our below-hook trampoline, so
  add-ons loaded after us (Lightwarden) can see the carrier the way they see
  the game's own swapchain. This targets Lightwarden's stuck 600-frame
  "trying" guard and missing present-stage lighting/emissive glow. Awaiting
  user in-game validation.
- 0.2.6 in-game result: Lightwarden still missed partial lighting, and its
  bloom was visibly applied to the game UI (which does not happen with normal
  Lightwarden). Its Lightwarden shaders are annotated `lightwarden_stage =
  "scene"` and Finish says it is last before the HUD-less marker, so the
  presentation owner is not giving Lightwarden the scene/HUD-less stage it
  expects. A post-Present carrier capture was tried and rejected: a held
  reference to the already-presented flip buffer read back corrupt (the local
  test host went white/noisy), so it was not shipped.

## Known limitations / open validation

- **No completed in-game FG validation yet.** FFXIV, Lightwarden HDR, Dalamud
  and RenoDX DLSS5 NR with FG active remain unvalidated. 0.2.2's in-game
  attempt rendered the ReShade effects but could not receive input; 0.2.3
  fixes that and returns the bridge fork to the installed 1.4.12 base.
- **Open Lightwarden issue (0.2.4 isolation run, FG off, own_presentation=1):**
  RenoDX NR visibly worked and ReShade effects stayed enabled, but Lightwarden
  still reported much of its lighting as missing and its DLSS-controls guard
  file remained `trying` past 600 frames. `own_presentation=0` isolation and
  the fix are still pending. The add-on's hidden carrier/display replacement
  is the leading suspect for the guard and present-stage effects.
- The first in-game 0.2.1 run (after RTSS was removed) showed the DLSS-G
  pipeline initializing but no ReShade overlay and no frame generation; the
  bridge also logged a transient `resource build` failure. 0.2.2 restored the
  ReShade Present/effects path, but its hidden popup carrier could not receive
  ReShade input, so the overlay stayed closed and the effects could not be
  controlled. 0.2.3 makes the carrier a hidden child of the real game window;
  the game run still needs to be repeated.
- The final ReShade frame is used as HUD-less color. HUD elements are therefore
  interpolated with the scene; UI-alpha recomposition is not implemented.
- The native camera hook depends on the current `ffxiv_dx11.exe` jitter-getter
  signature and must be revalidated after game updates. It has not yet been
  exercised in a running game session. If it is unavailable, the Lightwarden
  fallback may only provide data during cutscenes/GPose or when its camera
  surfaces are published.
- Streamline 2.14.16's `slShutdown` was observed to hang after a DLSS-G
  swapchain. When frame generation is active, the add-on bypasses Streamline's
  loader teardown by hooking `ExitProcess`/`RtlExitUserProcess` and terminating
  the process with the requested exit code. This skips Streamline's DllMain
  teardown (and other late process cleanup).
- RTSS is incompatible and refused. This is a hard guard, not an optional
  warning.
- HDR swapchain formats are accepted, but the full HDR presentation path with
  Lightwarden's HDR output has not been tested in game.
- The HDR formats are format-tested only; no HDR content/nits correctness has
  been validated.

## Build

Requirements:

- Windows 10/11 x64
- Visual Studio 2022/2026 with the C++ desktop workload
- CMake 3.25+
- ReShade 6.8.0 with full add-on support (runtime)

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release --parallel
```

Outputs:

- `build/addon/Release/FFXIVFrameGen.addon64`
- `build/testhost/Release/ffxiv_dx11.exe`
- `build/tools/Release/streamline_probe.exe`

Test host (with `FFXIVFrameGen.ini` and ReShade 6.8 `dxgi.dll` beside it):

```powershell
.\build\testhost\Release\ffxiv_dx11.exe
```

For the local synthetic validation, use
`[dev] own_presentation=1`, `[general] frame_generation_enabled=1` and
`[dev] synthetic_dlssg_inputs=1`. The synthetic option is for the test host
only and must remain off in FFXIV.

## Local validation

Build and run the Streamline probe:

```powershell
.\build\tools\Release\streamline_probe.exe .\runtime
```

ReShade test host smoke test:

- copy `build/addon/Release/FFXIVFrameGen.addon64` and ReShade 6.8's
  `dxgi.dll` into a test folder;
- copy the test host output as `ffxiv_dx11.exe` there;
- copy a private `runtime/` folder and the test-host `FFXIVFrameGen.ini`;
- run it. The add-on registers, wraps the swapchain, initializes DLSS-G and
  presents generated frames.

## Configuration

The add-on creates `FFXIVFrameGen.ini` beside the add-on. Key settings:

- `general.frame_generation_enabled` — master switch for DLSS-G 2x.
- `general.multiplier` — must be `2`.
- `compat.require_renodx_nr`, `compat.require_lightwarden` — startup checks for
  coexistence modules. If enabled and missing, presentation ownership is
  disabled.
- `compat.reject_sodium_presenters` — refuse to run next to Sodium presenters.
- `paths.runtime_dir` — private Streamline runtime directory.
- `dev.probe_shared_textures` — enable the capture probe.
- `dev.own_presentation` — own the DXGI swapchain and present through D3D12.
- `dev.synthetic_dlssg_inputs` — developer test host only; feed synthetic
  depth/MV/camera.
- `dev.allow_non_ffxiv_process` — test-host only.

## Project layout

```text
include/ffxiv_framegen/   public project headers
src/                      add-on, config, logging, environment, interoperability,
                          DLSS-G host, camera reader, presentation owner, overlay
tools/                    test host, isolated Streamline probe
third_party/              ReShade, Dear ImGui, Streamline, NGX headers, MinHook
third_party/dlss5-bridge/ forked MIT RenoDX bridge with the read-only frame export
runtime/                  private Streamline 2.14.16 runtime (not in git)
docs/                     architecture, runtime and validation notes
dist/                     staged diagnostics/package files
```

## RenoDX bridge extension

The fork at `third_party/dlss5-bridge` adds:

```text
FfxivFgBridge_GetFrameV1(FfxivFgBridgeFrameV1*)
```

It returns read-only depth/motion textures, shared handles (contract v2),
render extent, jitter, MV scale, reset and generation IDs for the latest
successful DLSS evaluation. The installed game bridge (`1.4.12`) has no such
export; install `dist/optional_bridge/dlss5-bridge.addon64`
(`1.4.12-fgcontract2`) and keep a backup of the old file.
The fork is based on the same upstream `1.4.12` tag as the installed RenoDX
bridge (commit `28aed4099b0fe1c207b20b5fee5364c0773c25c2`). 0.2.2 used a
1.4.13-pre8 base; the installed RenoDX add-on logged
`Failed to find NVSDK_NGX_D3D12_EvaluateFeature_C` and the bridge logged
`resource build` failures, so 0.2.3 drops the pre8 base and keeps only the
frame-export additions on 1.4.12.

The fork source difference is in
[docs/dlss5-bridge-fgcontract.patch](docs/dlss5-bridge-fgcontract.patch).

## Third-party notices

ReShade, Dear ImGui, NVIDIA Streamline/NGX and their licenses retain their own
terms. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md). The runtime files
must be obtained under NVIDIA's terms and must not be redistributed without
permission.
