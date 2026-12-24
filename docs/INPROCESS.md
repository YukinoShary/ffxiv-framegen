# In-process route (default)

Status: 1.1.0 was built with MSVC and exercised in FFXIV on Windows, with and
without RenoDX (see README.md). Statements marked
*hypothesis* need the in-game logs to confirm.

## Data flow

```text
render thread (game Present, below ReShade)          presenter thread
  copy back buffer, depth, motion  -> slot n
  D3D11 Signal(copy fence), Flush
  evaluate queue: Wait(copy fence)
  NGX EvaluateFeature(FrameGeneration)
  Signal(ready fence)               -- job -->        wait(ready fence)
  original Present                                    show generated at T0
                                                      show real      at T0 + T/2
```

- Three slots. A slot is reused only after the GPU finished reading it, so the
  ring bounds how far the game can run ahead.
- Evaluate and present use separate queues. The evaluate queue stalls on the
  game's GPU work; the present queue must not.
- `FramePacer` places the generated frame half an interval after the previous
  real one and never holds a real frame for more than 0.75 intervals.
- A frame without fresh bridge data or camera (menu, loading) is shown real-only
  and forces a DLSS-G history reset. A reset frame's output is a plain copy, so
  it is not shown as a generated frame.

## NGX without Streamline

NVIDIA's DLSS SDK documents DLSS-G as an ordinary NGX feature (feature 11):
evaluate writes `DLSSG.OutputInterpolated` and the application presents it.
Streamline adds the swapchain proxy and pacing, which this add-on now does
itself. The driver's `_nvngx.dll` exports are used, as `dlss5-bridge` does.

Rules:

- NGX is not thread-safe, so every NGX call is made on the render thread, which
  is also where the bridge evaluates.
- NGX is only touched after the bridge has delivered a valid frame. The bridge
  (and RenoDX NR, when installed) therefore always initialises first.
- The bundled bridge is loaded inside `AddonInit`, never from a thread or a later
  callback: ReShade's add-on and event lists have no lock.
- `NVSDK_NGX_D3D12_Shutdown` is never called; it would end the bridge's session.

`dev.ngx_session` selects the session; there is no automatic fallback, because a
second session might break NR:

- `bridge` (default): create the feature on the bridge's session, i.e. on the
  process-wide D3D12 device without ReShade's proxy, without calling `Init`
  again. The bridge itself keeps the proxy with `unwrap=0`, with ReShade loaded
  as `d3d12.dll`, or for one RenoDX build it recognises by hash; creation may
  then be refused.
- `own`: a private D3D12 device with its own `Init_ProjectID`, passing
  `runtime_dir` and the game folder as search paths.

If NGX raises an exception, it is never called again in that process.

*Hypothesis* for the earlier failures (`UnableToInitializeFeature`, "DLSS-G is
not available"): NGX keeps the search paths of whoever initialises first. The
bridge passes none, and `nvngx_dlssg.dll` was only in `runtime\`. Hence the
installation step that places the file next to `ffxiv_dx11.exe`, the default
search location.

RenoDX also detours the NGX D3D12 create/evaluate exports and will see feature
11 pass through. Whether it ignores it is unverified.

## Display surface

`dev.display` selects one of two implementations of `DisplaySurface`. Capture,
DLSS-G and pacing are identical for both.

### `composition` (default on this branch)

`src/composition_surface.cpp`: a DirectComposition target bound to the game's
own window, showing a swapchain made with `CreateSwapChainForComposition`.

- Microsoft documents that such content is always composed on top of what the
  window itself presents, and that a window has one topmost layer. If another
  overlay already owns it, creation fails and the log says so.
- It moves, minimises and changes z-order with the game window, takes no input
  and has no thread requirement.
- It uses `FLIP_SEQUENTIAL`, as documented for composition swapchains. Tearing
  support (needed for VRR) is requested; if refused, creation is retried without
  it and logged.
- Open question for the Windows test: latency and VRR compared with the popup.

### `popup`

Alternatives and why the popup comes first: [DISPLAY_OPTIONS.md](DISPLAY_OPTIONS.md).

- `WS_POPUP`, `WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT`, class
  `STATIC` (answers hit tests with `HTTRANSPARENT`), owned by the game window.
- Not layered, so independent flip and VRR stay possible.
- Created only if the game presents from the thread that owns its window.
- Shown after two successful presents, hidden when the game is minimised or
  another process has focus, and it follows moves and size changes.
- It presents with sync interval 0. Tearing is allowed only when the game itself
  presents with sync interval 0.
- The game's own Present still runs underneath with its original arguments.

The window design follows the one publicly described by SodiumXIV. That
repository has no licence, so none of its code is used.

## Conventions to verify in game

- `DLSSG.MvecScaleX/Y` receives the bridge's `MV.Scale` (texture value to
  pixels), as in the DLSS-FG guide and dxvk-remix. The 0.3 worker used `1/width`
  and ignored the bridge's scale. If moving objects smear while a still scene
  looks right, check this first.
- Matrices are row-major with row vectors; the camera forward vector follows the
  sign of the projection's `w` row.
