# How to display the generated frame: options

Design discussion, 2026-12-23. Based on API knowledge and the 0.2/0.3 test
notes. **None of the alternatives has been tested, and the popup has not yet run
on Windows.** Capture, DLSS-G and most of the pacing do not depend on this choice.

| Method | Advantages | Problems |
|---|---|---|
| **Popup window** (0.4.0) | Own swapchain and timing; game pipeline untouched | Must handle focus, z-order, window moves, alt-tab; some capture tools miss it |
| **DirectComposition layer on the game's window** | Own swapchain and timing, no second window, so no focus, mouse or window tracking | Less control over tearing and VRR; may be composited, adding around one refresh (about 4 ms at 240 Hz) |
| **Extra Presents on the game's swapchain** | Simplest display path; nothing on top of the game | Hard to pace evenly |
| **Replace the game's swapchain** (Streamline, FSR 3) | Standard design: one window, full control of timing | Most work and compatibility risk; 0.2 did this and broke Lightwarden |

> Branch `directcomposition` (0.5.0) implements the DirectComposition option and
> keeps the popup behind `dev.display=popup`. Not yet run on Windows.

## Notes

- **Extra Presents:** the generated and real frames must appear about half a
  frame apart. The real frame sits in the game's back buffer, so the render
  thread has to wait out that gap, which costs frame rate, especially when the
  CPU is the limit. Presenting from another thread is not a clean fix, because
  each Present changes which buffer the game draws into. 0.3 displayed frames
  this way, although its worker process added most of the delay.
- **Replacing the swapchain:** a better version would sit *below* ReShade, so
  ReShade and Lightwarden still see what looks like the normal swapchain. That
  might avoid the 0.2 problems, but is close to a rewrite.
- **DirectComposition:** mainly the window and swapchain creation would change
  (`src/overlay_window.cpp`, `Session::create_swapchain`).
- **NVIDIA Smooth Motion** (driver feature, no code) should support the RTX 4070.
  It does not use the game's depth or motion vectors, so lower quality than
  DLSS-G is expected, but it is a useful baseline.

## Recommendation

1. Keep the popup for the first test. The bigger unknown is whether DLSS-G runs
   alongside RenoDX, which is the same for every in-process method here.
2. If DLSS-G works, try DirectComposition next. Compare latency, VRR and
   smoothness, and keep the better one.
3. Replace the swapchain only if both fall short.

If the popup feels smooth and causes no focus or capture problems, there is
little reason to change it.
