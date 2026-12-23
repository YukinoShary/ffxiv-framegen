FFXIV Frame Generation 0.5.0 - single-process DLSS-G 2x
Branch: directcomposition

STATUS: written and cross-compiled on macOS. It has NOT been built with MSVC
and has NOT been run on Windows, on a GPU or in the game. Only the frame pacing
and camera math have been tested. Treat the first run as a test run.

How it works
------------
Everything runs inside ffxiv_dx11.exe. No worker process, no IPC, no CPU
readback, no Streamline.

1. Below ReShade, at the game's Present, the finished frame and the bridge's
   depth/motion are copied on the GPU into shared D3D11/D3D12 textures.
2. DLSS-G is called directly through NVIDIA's NGX (the driver's _nvngx.dll that
   the game already loaded). It writes the generated frame into a texture.
3. A presenter thread shows generated, then real, on its own swapchain placed
   over the game. [dev] display selects how:
      composition  (default) a DirectComposition layer on the game's own window.
                   No second window, so no focus or mouse handling.
      popup        the separate click-through window from 0.4.0.
4. The game's own swapchain, ReShade, RenoDX NR and Lightwarden are not
   replaced. If anything fails, the layer or popup hides and you see the
   normal game.

The real frame is held back by about half a frame interval so that the generated
one can be shown between two real ones. That is inherent to frame generation.

Build (Windows, Visual Studio 2026)
-----------------------------------
   powershell -File build.ps1
   build\tools\Release\pure_logic_tests.exe      (must end with 0 failure(s))

Install (close FFXIV first)
---------------------------
1. Copy build\addon\Release\FFXIVFrameGen.addon64 next to ffxiv_dx11.exe.
2. Copy nvngx_dlssg.dll (310.9.16.0, from your existing runtime folder) next to
   ffxiv_dx11.exe as well. Required: dlss5-bridge opens NGX first and does not
   know about our runtime folder. The add-on stays off if the file is missing.
   Do not touch nvngx_dlss.dll or nvngx_dlssnr.dll.
3. Keep the bridge fork (dlss5-bridge.addon64 1.4.12-fgcontract2).
4. In FFXIVFrameGen.ini:
      [general]
      frame_generation_enabled=1
      [dev]
      own_presentation=0
      inprocess_ngx_probe=0
      external_worker=0
      overlay_only=0
      ngx_session=bridge
      display=composition
5. Fully exit RTSS / MSI Afterburner.
6. Use borderless or windowed mode, not exclusive fullscreen.
7. Windows Settings > Display > Graphics: Hardware-accelerated GPU scheduling on.

The FFXIVFrameGenWorker folder and the sl.*.dll files are no longer used.

Test in this order
------------------
Each step isolates one thing. Stop at the first one that fails and send the log.

A. Test host, display only. Put the add-on, ReShade's dxgi.dll and
   build\testhost\Release\ffxiv_dx11.exe in one folder, with an INI that has
   frame_generation_enabled=1 and overlay_only=1. Run: ffxiv_dx11.exe 30
   Expect "running 1280x720 ... display test ... DirectComposition layer" and
   visible=1 in the stats line. The picture must look normal, not black or frozen.
B. Test host with DLSS-G. Same folder plus nvngx_dlssg.dll, overlay_only=0,
   synthetic_dlssg_inputs=1. Expect "DLSS-G feature created on own NGX session"
   and display fps about twice the game fps.
C. Game, overlay_only=1. Checks the layer in FFXIV: mouse, keyboard, alt-tab,
   ReShade menu, resizing. Frame rate does not change.
D. Game, overlay_only=0 and synthetic_dlssg_inputs=0. The real thing. Also check
   that RenoDX NR is still active.
E. Repeat D with display=popup and compare smoothness, latency, VRR (your
   monitor's refresh-rate display) and screen recording.

Log lines (FFXIVFrameGen.log)
-----------------------------
Good:
  native Present hooked below ReShade
  DLSS-G feature created on bridge's NGX session
  running 1920x1080 format 28, guides 1920x1080, motion scale ...
  In-process FG stats: game 60 fps, display 120 fps, visible=1, ...
Problems:
  waiting for bridge / waiting for camera   no depth/motion or camera yet
  DLSS-G is unavailable on the ...          NGX refused; the reason follows
  CreateTargetForHwnd failed                another overlay owns the window's
                                            layer; use display=popup
  refused tearing support                   works, but without VRR
  the game presents from a thread that ...  popup only: cannot attach safely
In the stats line, "slot wait" is time the game waited for the presenter, "late"
counts generated frames shown over 2 ms late, "dropped" counts skipped frames.

If DLSS-G is unavailable on the bridge's session, one more thing to try is
ngx_session=own. It opens a second NGX session, which may make RenoDX NR stop
until the game is restarted; that is why it is not automatic.

If RenoDX NR stops working, set frame_generation_enabled=0 and send
FFXIVFrameGen.log and dlss5-bridge.log.

Known limits
------------
- The HUD is part of the frame given to DLSS-G, so it is interpolated too and
  can shimmer when the camera moves.
- 2x only. No Reflex.
- HDR10 is implemented but untested. scRGB (FP16) output is refused, because
  NVIDIA's guide rules it out as DLSS-G input.
- Tools that hook the game's own Present record only real frames. Capture the
  display instead. With display=popup, window capture may also miss them.
- With display=popup, the popup hides while another application has focus.

The 0.3.x worker-process notes are in docs\HISTORY_0.3.txt. That route is still
in the add-on behind external_worker=1 for comparison.
