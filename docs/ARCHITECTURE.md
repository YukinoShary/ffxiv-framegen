# Architecture

## Frame path

```text
FFXIV DX11 game
    -> RenoDX DLSS5 NR (owns DLSS SR / NGX / neural rendering)
    -> ReShade effects / Lightwarden HDR/UI
    -> FFXIVFrameGen presentation owner
         -> hidden D3D11 carrier swapchain (game + ReShade render here)
         -> shared D3D11 -> D3D12 final image
         -> private D3D12 display swapchain via Streamline DXGI factory proxy
              -> Streamline DLSS-G 2x (private 2.14.16 runtime)
              -> real + generated frames presented to the real window
```

DLSS-G input resources:

```text
dlss5-bridge fork (contract v2)
    -> depth and motion-vector D3D12 resources (shared handles)
    -> jitter, MV scale, reset, frame id
game queued DLSS jitter getter (read-only observation)
    -> active Render.Camera
    -> native view/projection/FOV/aspect/near/far/depth flags
Lightwarden camera bridges (fallback)
    -> Local\Lightwarden.Depth.v1 / .Atmos.v1 + Local\FFXIVDofBridge.v1
FFXIVFrameGen
    -> final ReShade frame as HUD-less/color input (HUD currently included)
    -> slSetConstants + slSetTagForFrame + present
```

The add-on never calls DLSS-SR create/evaluate and never replaces the game's
`nvngx_dlss.dll`. RenoDX remains the owner of the SR path.

## Main components

- `src/addon.cpp` — ReShade registration, events, status aggregation, config and
  compatibility gating.
- `src/presentation_owner.cpp` — DXGI factory hooks, carrier window/swapchain,
  private D3D12 device via `D3D12DeviceFactory`, Streamline proxy factory,
  per-Present copy and DLSS-G submission, RTSS guard, exit handling.
- `src/dlssg_host.cpp` — private Streamline initialization, device/factory
  upgrade, DLSS-G options, frame tokens, PCL/Reflex markers, constants, tags and
  state queries.
- `src/camera_provider.cpp` — read-only native Render.Camera observation through
  the queued jitter getter, plus Lightwarden depth/Atmos/DoF fallbacks.
- `src/nr_bridge.cpp` — read-only bridge contract reader (handles + textures).
- `src/interop.cpp` — independent D3D11 -> D3D12 capture probe.
- `src/environment.cpp`, `src/overlay.cpp`, `src/config.cpp`, `src/log.cpp` —
  diagnostics, overlay and configuration.

## Presentation ownership

The factory hooks wrap the game's D3D11 swapchain with an `IDXGISwapChain4`
implementation. The game/ReShade render into a hidden D3D11 carrier chain. A
private D3D12 device/queue and a three-buffer display swapchain present on the
real window. New frames are copied through a shared texture and synchronized
with a D3D11/D3D12 shared fence.

The private D3D12 device is created with `D3D12GetInterface` /
`CLSID_D3D12DeviceFactory`, not `D3D12CreateDevice`, so ReShade does not attach a
D3D12 effect runtime to the internal display chain. ReShade still owns the
D3D11 game/effect chain.

Each wrapper Present invokes `carrier->Present(0, flags)` so ReShade's Present
path runs on the D3D11 carrier. ReShade renders its effects and overlay there;
an add-on `reshade_present` callback copies the post-overlay backbuffer into
the shared image before the D3D12 display present. The add-on's own `present`
event is also delivered by that carrier Present.

The display chain is created through `slUpgradeInterface`-upgraded DXGI factory
and device proxies. DLSS-G options request three back buffers and
`eBlockPresentingClientQueue`.

## DLSS-G submission sequence

For each real frame:

1. Copy the final D3D11 carrier image to the D3D12 shared image.
2. Build `sl::Constants` from the camera and the bridge jitter:
   projection-based view/clip matrices, previous-frame clip transform, camera
   position/axes, near/far, FOV/aspect, depth inversion and reset.
3. Acquire the next frame token, call Reflex sleep and PCL markers, set
   constants and tag depth, motion, HUD-less color and backbuffer.
4. Execute the copy/barrier list and mark render-submit-end / present-start.
5. Present through the Streamline display chain.
6. Mark present-end, query `slDLSSGGetState`, and queue a wait on DLSS-G's input
   retirement fence before the shared HUD-less image is overwritten.

With the PCL/Reflex marker sequence in place, the test host reports two frames
presented per real Present (`numFramesActuallyPresented = 2`) and no missing
constant/tag warnings.

## Known engineering constraints

- RTSS/RivaTuner injects a D3D11On12 hook that crashed the DLSS-G worker in
  testing. The add-on refuses presentation ownership when RTSS is loaded.
- Streamline 2.14.16 `slShutdown` hung after a DLSS-G swapchain in testing.
  When FG was initialized, the add-on terminates the process through an
  `ExitProcess` / `RtlExitUserProcess` hook to bypass Streamline's DLL teardown.
- HDR formats (`R10G10B10A2_UNORM`, `R16G16B16A16_FLOAT`) are accepted and were
  format-tested, but in-game Lightwarden HDR behavior has not been verified.
- The final frame includes HUD; UI-alpha recomposition/HUD-less extraction is
  not implemented.

## Validation gates still open

1. FFXIV in-game test with the bridge fork, Lightwarden and RenoDX DLSS5 NR.
2. Camera quality and HDR/Lightwarden correctness.
3. Alt-Tab, resize, cutscene, focus transitions and 240 Hz pacing.
4. Long-run stability of the process-exit workaround and NR/FG coexistence.
