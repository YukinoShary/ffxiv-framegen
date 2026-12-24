# FFXIV Frame Generation

English | [简体中文](README.zh-CN.md)

A native C++20 ReShade add-on for **Final Fantasy XIV (DirectX 11)** that adds
**DLSS Frame Generation (DLSS-G) at 2x**. The existing **Lightwarden** and
ReShade effect stack stay in place. **RenoDX DLSS5 Neural Rendering (DLSSNR)**
is optional: the add-on can load its own bridge fork and drive a native
DLSS-SR mirror without RenoDX installed.

> **Release status: v1.1.0 (`directcomposition`)**
> The single-process route has been built with MSVC and exercised in FFXIV on
> Windows with ReShade 6.8.0 and Lightwarden, both with RenoDX DLSS5 NR and
> without RenoDX or a top-level bridge add-on. DirectComposition is the default
> release presentation path. The popup presenter remains available as the
> developer option `dev.display=popup`.
>
> In the tested in-world scenes, the standalone bridge ran at about 33 fps
> natively and the add-on displayed generated and real frames at about 66 fps.
> Opening title, character-select and loading/fade screens run much faster
> before the in-world workload begins.
>
> No worker process and no Streamline runtime are required.

## How it works

Everything runs inside `ffxiv_dx11.exe`:

1. Below ReShade, at the game's Present, the finished frame and the bridge's
   depth/motion are copied on the GPU into shared D3D11/D3D12 textures.
2. DLSS-G is called directly through NVIDIA's NGX (the driver's `_nvngx.dll`
   that the game already loaded). It writes the generated frame into a texture.
3. A presenter thread shows generated, then real, on its own swapchain placed
   over the game. `dev.display=composition` (the default) attaches a
   DirectComposition layer to the game's own window, so there is no second
   window and no focus or mouse handling. `dev.display=popup` is the separate
   click-through window from 0.4.0, kept as a developer option.
4. The game's own swapchain, ReShade, Lightwarden and (when present) RenoDX NR are not
   replaced. If anything fails, the layer or popup hides and the normal game
   remains visible.

The real frame is held back by about half a frame interval so the generated one
can be shown between two real frames. That pacing is inherent to frame
generation.

## Release features

- ReShade 6.8 add-on registration, INI configuration, logging, live diagnostics
  and an in-game overlay. The overlay's **General** section can enable or
  disable frame generation live and saves the choice back to the INI.
- In-process DLSS-G 2x through NGX, joining the `dlss5-bridge` NGX session with
  `dev.ngx_session=bridge` by default.
- Self-contained bridge bootstrap: when no `dlss5-bridge.addon64` is loaded,
  FFXIVFrameGen loads `runtime\dlss5-bridge.addon64` itself at startup, provided
  frame generation is enabled. The bundled fork
  mirrors the game's native DLSS-SR into its own D3D12 session, so depth,
  motion and jitter remain available with no RenoDX plugin installed.
- Depth, motion vectors, jitter and reset state from the bridge's contract v2.
- Native camera capture from the engine's queued jitter getter, with
  Lightwarden depth and DoF-bridge lens data as fallbacks.
- A D3D11/D3D12 shared-texture handoff, a private D3D12 queue and a paced
  presenter that emits generated and real frames in order.
- DirectComposition presentation on the game window (default) and a
  click-through popup presenter (developer option).
- SDR and HDR10 swapchain formats. `R16G16B16A16_FLOAT` scRGB output is refused
  because DLSS-G does not accept it as input.
- A safeguard for RTSS/MSI Afterburner: the add-on stays off while
  `RTSSHooks64.dll` is injected.
- `nvngx_dlssg.dll` can be loaded from the game directory or from the add-on's
  private `runtime` directory, so read-only game installations are supported.

## Requirements

- Windows 10/11 x64 and an NVIDIA RTX GPU with DLSS Frame Generation support.
- Final Fantasy XIV (DirectX 11), using borderless-windowed or windowed mode
  rather than exclusive fullscreen.
- Hardware-accelerated GPU scheduling enabled in Windows Settings > Display >
  Graphics.
- [ReShade 6.8.0](https://reshade.me/) with full add-on support installed as
  `dxgi.dll`.
- The fork `dlss5-bridge.addon64` (`1.4.12-fgcontract2`) is included under
  `runtime\` in the release archive. FFXIVFrameGen loads it automatically when
  no bridge add-on is already loaded; a top-level fork loaded by ReShade also
  works. The stock bridge lacks the read-only frame export and must be
  replaced by the fork.
- Lightwarden installed and enabled.
- RenoDX DLSS5 NR (`renodx-dlss5.addon64`) is optional. Without it, the
  bundled bridge's D3D12 session uses a native DLSS-SR mirror instead of
  neural rendering; frame generation still works.
- `nvngx_dlssg.dll` version **310.9.16.0** (from the existing runtime). Do not
  replace the game's `nvngx_dlss.dll`; `nvngx_dlssnr.dll` is only needed when
  using RenoDX.
The old private Streamline runtime (`sl.*.dll`) and the
`FFXIVFrameGenWorker.exe` route are not used by 1.1.0.

## Installation

1. Close FFXIV.
2. Keep your ReShade, Lightwarden and the game's existing `nvngx_dlss.dll`
   installation as it is. If you use RenoDX DLSS5 NR, keep its add-on and
   `nvngx_dlssnr.dll` too; RenoDX is not required.
3. Copy `FFXIVFrameGen.addon64` from `build\addon\Release` into the game folder
   beside `ffxiv_dx11.exe` (or into the folder selected by ReShade's
   `AddonPath`).
4. Keep the forked `dlss5-bridge.addon64` (`1.4.12-fgcontract2`) from the
   archive at `runtime\dlss5-bridge.addon64` beside FFXIVFrameGen.addon64.
   ReShade does not scan that subdirectory, so FFXIVFrameGen loads it itself.
   Putting the fork at the top level where ReShade loads add-ons also works;
   a stock bridge in that location must be replaced.
5. Put `nvngx_dlssg.dll` 310.9.16.0 beside `ffxiv_dx11.exe`, or in the add-on's
   `runtime` directory (the default `paths.runtime_dir=runtime`). In the latter
   case the add-on preloads it from that private directory before the bridge
   opens NGX. The bundled runtime bridge also needs `nvngx_dlss.dll` beside
   itself: if `runtime\nvngx_dlss.dll` is missing, older than the game's or
   damaged, FFXIVFrameGen copies the game's existing file there on startup. A
   newer file you placed there yourself is kept. The release archive does not
   redistribute any NVIDIA DLLs.
6. Start the game in borderless-windowed or windowed mode. The first launch
   creates `FFXIVFrameGen.ini` with frame generation off; the rest of the
   defaults are ready to use:

   ```ini
   [general]
   frame_generation_enabled=0
   multiplier=2

   [dev]
   own_presentation=0
   inprocess_ngx_probe=0
   external_worker=0
   overlay_only=0
   ngx_session=bridge
   display=composition
   synthetic_dlssg_inputs=0
   ```

7. Open the ReShade overlay (`Ctrl+0` by default), open the
   **FFXIV Frame Generation** add-on window and tick
   **General → Frame generation enabled**. It writes
   `frame_generation_enabled=1` to `FFXIVFrameGen.ini`. Restart the game after
   enabling it for the first time, so that the bundled bridge can be loaded.
   Alternatively, set that value to `1` in the INI before launching.

If the game directory is not writable, point ReShade's `[ADDON] AddonPath` at a
writable add-on folder containing the add-ons and `runtime\dlss5-bridge.addon64`,
and keep `nvngx_dlssg.dll` in that folder's `runtime` directory. The game's
existing `nvngx_dlss.dll` is staged into `runtime` automatically. RenoDX,
Lightwarden and the game's shader files remain unchanged by this layout.

HUD overlays such as RTSS and MSI Afterburner conflict with the add-on over
swapchain preemption: their injection conflicts with the presentation path, so
frame generation cannot be used while such HUD overlays are active. Fully exit
them before enabling frame generation.

## Configuration

`FFXIVFrameGen.ini` is created beside the add-on (or under `%LOCALAPPDATA%` when
the add-on folder is not writable). The main settings are:

The `[general]` settings are also available in the add-on's **FFXIV Frame
Generation** window in the ReShade overlay. **General → Frame generation
enabled** saves the value back to `FFXIVFrameGen.ini` and applies immediately
when the bridge is already loaded; `general.multiplier` is shown there as fixed 2x.
If the game was started with the switch off, the bundled bridge is not loaded
and the game's DLSS is left untouched; enabling it then needs a restart.
Switching it off during a session stops generation, but the bridge stays loaded
until the game closes. The settings below remain INI-only and take
effect on restart.

| Key | Default | Purpose |
|---|---|---|
| `general.frame_generation_enabled` | `0` | Master switch for DLSS-G 2x generation. Also editable live in the ReShade overlay. |
| `general.multiplier` | `2` | Must be `2`; any other value is rejected and replaced with `2`. Shown as fixed 2x in the overlay. |
| `compat.require_renodx_nr` | `0` | Optional opt-in guard: refuse to start if RenoDX DLSS5 NR is not loaded. Leave at `0` for standalone use. |
| `compat.require_lightwarden` | `0` | Refuse to start if Lightwarden is not loaded. |
| `paths.runtime_dir` | `runtime` | Private directory for the bundled bridge, `nvngx_dlssg.dll` and the staged `nvngx_dlss.dll`; relative to the add-on. |
| `dev.display` | `composition` | `composition` uses a DirectComposition layer on the game window; `popup` uses a separate click-through window. |
| `dev.ngx_session` | `bridge` | Join the bridge's NGX session. `own` opens a second session and may disturb RenoDX NR. |
| `dev.overlay_only` | `0` | Display-layer test only: no frames are generated. |
| `dev.synthetic_dlssg_inputs` | `0` | Test-host-only synthetic guide inputs. Keep `0` in FFXIV. |
| `dev.external_worker` | `0` | Superseded 0.3 worker route, kept for comparison only. |
| `dev.own_presentation` | `0` | Superseded 0.2 swapchain-ownership route, kept for comparison only. |
| `dev.inprocess_ngx_probe` | `0` | Early in-process NGX probe; diagnostics only. |

The `[logging]` section accepts `write_log_file` and `mirror_log_to_reshade`.
The add-on writes `FFXIVFrameGen.log` beside itself (or in `%LOCALAPPDATA%`) and
can mirror log lines to ReShade.

## Build

Requirements: Visual Studio 2026 with the C++ desktop workload, CMake 3.25+ and
the Windows SDK. `build.ps1` selects the Visual Studio 18 2026 x64 generator.
The 1.1.0 tree was built with MSVC 19.52.

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
.\build\tools\Release\pure_logic_tests.exe
```

The pure-logic tests must end with `0 failure(s)`. Build outputs:

- `build\addon\Release\FFXIVFrameGen.addon64` — ReShade add-on.
- `build\addon\Release\runtime\dlss5-bridge.addon64` — bridge fork, built from
  `third_party/dlss5-bridge`. Ship this file; do not reuse an older binary.
- `build\tools\Release\pure_logic_tests.exe` — frame pacer and camera math tests.
- `build\testhost\Release\ffxiv_dx11.exe` — SDR DirectComposition test host.
- `build\tools\Release\streamline_probe.exe` — historical Streamline probe.
- `build\tools\Release\worker_probe.exe` — historical worker-route probe.
- `build\tools\Release\ipc_client_probe.exe` — historical IPC probe.

The test host can be run inside a folder containing the add-on, ReShade's
`dxgi.dll` and an INI. `[dev] overlay_only=1` exercises the DirectComposition
layer without generation; `[dev] synthetic_dlssg_inputs=1` exercises DLSS-G on
the add-on's own NGX session with synthetic guide inputs. Neither developer
switch is used in normal FFXIV play.

## Bridge extension and standalone mode

The vendored fork at `third_party/dlss5-bridge` adds the read-only export:

```text
FfxivFgBridge_GetFrameV1(FfxivFgBridgeFrameV1*)
```

It returns depth and motion textures, shared handles (contract v2), render
extent, jitter, MV scale, reset flag and generation IDs for the latest
successful DLSS evaluation. The fork is based on upstream `dlss5-bridge` tag
`1.4.12` at commit `28aed4099b0fe1c207b20b5fee5364c0773c25c2`; install a build
of the fork as `dlss5-bridge.addon64` (`1.4.12-fgcontract2`). The source
difference is in
[docs/dlss5-bridge-fgcontract.patch](docs/dlss5-bridge-fgcontract.patch).

FFXIVFrameGen uses a loaded top-level fork when present; otherwise it loads
`runtime\dlss5-bridge.addon64` itself while ReShade initializes it, if frame
generation is enabled. Before loading it, the add-on brings
`runtime\nvngx_dlss.dll` up to date with the game's file; without a copy there
the bridge's NGX session failed to initialize in testing. With RenoDX absent, the bridge's D3D12
session is a normal native DLSS-SR mirror; it still supplies the read-only
depth/motion/jitter export, and FFXIVFrameGen creates DLSS-G on that session.

1.1.0 keeps the game's swapchain, ReShade effects and Lightwarden intact, with
or without RenoDX. It does not include Streamline, a worker process or a
managed runtime.

## Project layout

```text
include/ffxiv_framegen/   public project headers
src/                      add-on, config, logging, environment, in-process NGX,
                          DLSS-G host, camera reader, presenters, overlay
tests/                    pure logic tests (frame pacing and camera math)
tools/                    test host and isolated probes
third_party/              ReShade API, Dear ImGui, Streamline/NGX headers,
                          MinHook and the dlss5-bridge fork
docs/                     architecture, INPROCESS and display design notes,
                          bridge contract and historical route notes
CMakeLists.txt            build targets
build.ps1                 Windows build entry point
LICENSE                   project license (MIT)
README.zh-CN.md           Simplified Chinese README
THIRD_PARTY_NOTICES.md    third-party copyright and license notices
```

## License

Original FFXIVFrameGen source is released under the **MIT License**; see
[LICENSE](LICENSE). Third-party components remain under their own licenses and
are not relicensed by this project.

## Third-party notices and licenses

The following components are included in, or are required by, this project.
Their own license texts are kept with the component sources:

- **ReShade API headers** — BSD-3-Clause OR MIT, Copyright (C) 2021 Patrick
  Mours and contributors. See `third_party/reshade/include`.
- **Dear ImGui headers** — MIT, Copyright (c) 2014-2025 Omar Cornut. See
  `third_party/imgui/LICENSE.txt`.
- **NVIDIA Streamline / NGX headers** — provided under NVIDIA's SDK terms.
  The headers are included for compilation; runtime binaries are not part of
  this repository's source and must be obtained under NVIDIA's terms. See
  `third_party/streamline/LICENSE.txt`,
  `third_party/streamline/3rd-party-licenses.md` and
  `third_party/ngx/LICENSE.txt`. `nvsdk_ngx_defs_dlssg.h` comes from the public
  DLSS SDK 310.9.16 (https://github.com/NVIDIA/DLSS). This software contains
  source code provided by NVIDIA Corporation.
- **ReShade** itself — supplied by the user as `dxgi.dll`; it is not bundled
  in this repository.
- **dlss5-bridge** — MIT. Upstream: https://github.com/NIGos/dlss5-bridge,
  vendored at `third_party/dlss5-bridge` with a read-only frame export. See
  `third_party/dlss5-bridge/LICENSE`.
- **MinHook** — BSD-2-Clause, vendored inside
  `third_party/dlss5-bridge/src/minhook`. See its `LICENSE.txt`.
- **XIVRender reference implementation** — the queued DLSS jitter-getter
  callsite signature and `Render.Camera` field layout were cross-checked
  against the public XIVRender reference (GPL-3.0) for interoperability. The
  FFXIVFrameGen camera hook is independently implemented and does not include
  XIVRender source files.

FFXIV is a trademark of Square Enix. This project is an unofficial third-party
tool and is not affiliated with or endorsed by Square Enix, NVIDIA or ReShade.
See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the full notices.
