# Testing

## Build

```powershell
cmake -S . -B build -G "Visual Studio 18 2026" -A x64
cmake --build build --config Release --parallel
```

## Isolated Streamline probe

```powershell
.\build\tools\Release\streamline_probe.exe .\runtime
```

Expected on the RTX 4070 test system:

- `slInit: 0`
- `slSetD3DDevice: 0`
- features 1000, 3 and 4 supported with result 0
- `slGetFeatureFunction(slDLSSGGetState): 0, function=present`
- DLSS-G maximum generated frames: 1 (2x).

The probe does not create a swapchain and does not test interpolation.

## ReShade test host

Create a test folder containing:

- `dxgi.dll` (ReShade 6.8.0 with full add-ons)
- `ReShade.ini`
- `FFXIVFrameGen.addon64`
- `FFXIVFrameGen.ini`
- `ffxiv_dx11.exe` from `build/testhost/Release`
- a `runtime/` folder with the six private Streamline 2.14.16 files
- optionally a bridge fork for contract diagnostics

The test host config used for the synthetic DLSS-G test:

```ini
[general]
frame_generation_enabled=1
multiplier=2

[paths]
runtime_dir=runtime

[dev]
own_presentation=1
probe_shared_textures=1
allow_non_ffxiv_process=0
synthetic_dlssg_inputs=1
```

`own_presentation=1` with `synthetic_dlssg_inputs=1` bypasses the camera and
bridge requirements for test-host validation. Never enable the synthetic switch
in FFXIV.

### Diagnostics / capture probe

- ReShade registers "FFXIV Frame Generation".
- `FFXIVFrameGen.log` reports the DX11 swapchain.
- With `dev.probe_shared_textures=1`, the D3D11 -> D3D12 capture probe reports
  ready.
- The host exits through the add-on's `ExitProcess` hook when DLSS-G is active.

### DLSS-G 2x test (SDR)

Expected:

- `Presentation owner hooks installed`
- `Private Streamline DLSS-G initialized`
- `Presentation owner presented the first D3D12 frame`
- `DLSS-G state: status=0, factors_max=1, frames_presented=2`
- no `missing common constants` or `resource tags for frame` warnings in
  `runtime/sl.log`.

Last result: passed. The host reached 2 frames presented per real Present with
the synthetic depth/MV/camera inputs.

### Format checks

The test host was also run with:

- `DXGI_FORMAT_R10G10B10A2_UNORM`
- `DXGI_FORMAT_R16G16B16A16_FLOAT`

Both created the D3D12 display chain and enabled DLSS-G with status 0 and no
missing-input warnings. The test host did not set an HDR color space, so this
validates the format path only, not HDR color correctness.

### RTSS guard test

With MSI Afterburner/RTSS running, the add-on must not install presentation
hooks:

- expected log: `Presentation owner hook install failed: RivaTuner Statistics
  Server is injected...`
- expected behavior: the game/test host uses the original swapchain and exits
  normally (exit code 0).

Last result: passed with RTSS loaded.

## Camera testing

A synthetic `Local\Lightwarden.Depth.v1` mapping with a known camera basis and
tanX/tanY was parsed by the Lightwarden fallback:

- `ok=1`
- expected FOV/aspect and view/projection matrices.

The live Lightwarden `Local\Lightwarden.Atmos.v1` Surfaces camera
(origin/look-at) and `Local\FFXIVDofBridge.v1` lens (FOV/aspect/near) were also
read successfully while FFXIV was running. That fallback only publishes camera
data under some Lightwarden settings/weather, so the normal path is the native
camera.

Native camera:

- The installed `ffxiv_dx11.exe` contains the queued jitter-getter callsite
  pattern used by the reference FFXIV frame-generation implementation, exactly
  once, and its getter body matches the expected `mov rax,[rcx+0x278]; ret`.
- The add-on installs a read-only hook on that getter when frame generation is
  enabled. It validates the callsite, passes the original result through, and
  reads the active `Render.Camera` only for that callsite.
- In-game validation after replacing the add-on is still required; the hook has
  not yet been exercised in a running FFXIV session.

## ReShade present / overlay test

The presentation wrapper must call the carrier swapchain Present so ReShade's
effects, overlay and input path run. It captures the final D3D11 backbuffer
through the `reshade_present` add-on event (after ReShade renders its overlay)
before presenting through D3D12.

Local ReShade 6.8 test host result with 0.2.2:

- the `reshade_present` callback fires;
- the test-host ReShade overlay is open by default and its text is visibly
  present in the D3D12-presented image;
- the overlay hint and the game `ReShade.ini` bind the toggle to `Ctrl+0`
  (`KeyOverlay=48,1,0,0`), not `Home`. The key toggle itself was not validated.

0.2.2 findings and 0.2.3 fix:

- 0.2.2's test-host overlay had opened itself (with no effects loaded), so it
  did not prove that the toggle works. With a test tint effect loaded and the
  host window actually focused (foreground HWND checked), Ctrl+0 did not open
  the overlay in 0.2.2.
- Cause: ReShade registers the swapchain's HWND as its input window and its
  `handle_window_message` only finds windows in that registry, their children,
  or their parent. 0.2.2's carrier was a separate hidden popup, so game input
  was never routed to ReShade. The overlay could render, but no key or mouse
  reached it.
- 0.2.3 makes the hidden carrier a WS_CHILD of the real game window (still not
  visible). With the same test host, physical Ctrl+0 opens the ReShade overlay
  showing the FFXIV Frame Generation v0.2.3 tab over the tinted frame. The
  tint survives a 1280x720 -> 1920x1080 swapchain resize.
- 0.2.3 also rebases the bridge fork from 1.4.13-pre8 to upstream 1.4.12 to
  match the installed RenoDX add-on, which had logged NGX hook and resource
  build failures with the pre8 base.
- 0.2.4: after the same 1280x720 -> 1920x1080 resize, the hidden carrier child
  reports client size 1920x1080 (probe: `GetClientRect` on
  `FFXIVFrameGenCarrierWindow`). This is required because ReShade's
  `runtime_gui.cpp` scales the mouse by
  `imgui_io.DisplaySize / GetClientRect(input_window)`. With 0.2.3's stale
  1280x720 window the overlay pointer drifted from the game pointer. The
  add-on also logs `ReShade effects state: enabled/DISABLED` when that state
  changes.

The first in-game 0.2.1 run (RTSS removed) logged
`Presentation owner` present and `Native FFXIV camera hook installed`, but it
did not have the ReShade Present/overlay path; 0.2.2 adds it.

## In-game validation (still required)

The add-on has not yet been validated inside FFXIV. Required checks:

- SDR first, then HDR with Lightwarden.
- DLSSNR only, FG only, and both.
- Focus/unfocus, Alt+Tab, resize, fullscreen/windowed transitions.
- Cutscenes and camera transitions.
- RTSS excluded/disabled.
- 1920x1080 at 240 Hz.
- Real/generated frame counts from PresentMon or `slDLSSGGetState`.
- HUD quality (current HUD is included in the HUD-less color input).
- Bridge fork runs with the game's RenoDX DLSS5 NR version.
