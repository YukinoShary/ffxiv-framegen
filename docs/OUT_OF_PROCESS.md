# Out-of-process DLSS-G route (in progress)

> Superseded in 0.4.0 by [INPROCESS.md](INPROCESS.md). Only used with
> `dev.external_worker=1`.

## Why

0.2.4/0.2.6 showed two separate conflicts in the in-process presentation owner:

1. Loading private Streamline 2.14.16 in the game process before RenoDX makes the
   bridge's D3D12 `CreateFeature` fail (`UnableToInitializeFeature`) and the
   bridge stops with `resource build`. Loading Streamline after RenoDX also
   fails: NGX is already owned by RenoDX, Streamline reports `NGX indicates
   DLSS-G is not available`, and `slSetFeatureLoaded(DLSS-G)` returns 34.
2. Replacing the game's D3D11 swapchain with a hidden carrier + D3D12 display
   breaks Lightwarden's scene/HUD-less pipeline. Its techniques carry
   `lightwarden_stage="scene"` and Finish says "before the HUD-less marker".
   Result: bloom on the UI, missing glowing lights, and the 600-frame
   `Lightwarden-dlss-probe.txt` guard stays `trying`.

The target architecture therefore keeps the game's own swapchain, ReShade
runtime, RenoDX NR and Lightwarden scene pipeline untouched.

## Components to build

### Game add-on (lightweight)

- `frame_generation_enabled=1`, `own_presentation=0` enters the new path. The
  old `presentation_owner` is not installed.
- A factory hook observes the game swapchain and returns it **unchanged** (the
  ReShade `DXGISwapChain` proxy). ReShade 6.8 stores its native
  `IDXGISwapChain*` in the first pointer after the vtable (`_orig`, offset 8 in
  the open-source `DXGISwapChain` class). This pointer and the present hook must
  be validated at runtime before any frame is modified.
- Capture the final D3D11 color through ReShade's present/finish event, copy it
  into a shared D3D11 texture, and send depth/motion (from the existing bridge
  contract), camera, jitter, reset to the worker.
- After the game/ReShade/Lightwarden have presented their real frame, write the
  worker's generated result into the native swapchain's current back buffer and
  present it through the native `IDXGISwapChain` directly, bypassing
  ReShade/Lightwarden so effects are not applied twice.
- Only consider this path if the final color actually includes Lightwarden's
  final pass. A first check is to run with FG disabled and compare the shared
  capture with the displayed frame.

### Helper process `FFXIVFrameGenWorker.exe`

- Runs in its own process with its own D3D12 device. It is the only place that
  loads the private Streamline 2.14.16 runtime / NGX. RenoDX NR in the game
  process never sees its hooks.
- Receives shared final color, depth, motion, camera and frame metadata.
- Creates a hidden window and a Streamline proxy swapchain, calls the existing
  `DlssgHost::prepare`/`before_present_marker`/`display->Present`/
  `after_present` sequence with 2x (one generated frame).
- **Generated-frame capture (unfinished):** generated frames are presented
  internally by Streamline, not returned as an output texture. The planned
  capture point is a MinHook on the native DXGI Present below Streamline's
  proxy swapchain. Installed before `slInit`, it would sit under Streamline's
  proxy: every stream of a real/ generated frame to the swapchain passes
  through it, where the current backbuffer can be copied to a shared output
  texture before the real present. This needs a worker-local synthetic test.
- IPC: named shared memory for state and frame metadata; NT shared texture
  handles duplicated into the peer process; named events or sequence counters
  for frame handoff. Potential shared textures: one final color input, one
  depth input, one motion input, and a small ring of generated outputs.
  A 2x worker returns one generated frame per real input frame.

## Open blockers

### Progress log

- Built `FFXIVFrameGenWorkerProbe` (`tools/worker_probe.cpp`, target
  `FFXIVFrameGenWorkerProbe`, output `build/tools/Release/worker_probe.exe`).
  It is a console helper process that creates its own D3D12 device, hidden
  window and Streamline proxy swapchain, initializes the private runtime only
  inside that process, and feeds synthetic DLSS-G inputs for 60 frames.
- Ran it as a separate process against `test-run/runtime` on 2026-12-21:
  `Worker D3D12 device + private Streamline initialized.`, `frame 0 status=0
  presented=2 max=1`, `worker done: status=0 presented=2`. This confirms the
  worker-side private Streamline + DLSS-G 2x path works without ReShade or the
  game process.
- Next worker task: capture the frames Streamline presents internally (real +
  generated) so they can be handed back through shared textures.
- Implemented that worker-side capture path in `worker_probe`:
  - before `slInit`, a tiny dummy swapchain is used to get the native
    `IDXGISwapChain::Present` / `Present1` vtable entries; MinHook hooks are
    installed there **below** Streamline's proxy;
  - a dedicated COPY queue, D3D12 fence and readback buffer copy the native
    backbuffer at each native Present before forwarding to the original;
  - with synthetic alternating clear colors (38,31,71 vs 102,31,71) the hook
    saw 18 native presents for 10 app frames and captured intermediate
    `65,31,71` frames: these are DLSS-G interpolated frames, not the real
    inputs. The test confirms generated frames can be captured below
    Streamline from the worker process.
  - `eShowOnlyInterpolatedFrame` was tried; this driver still presented both
    real and generated frames, so the flag was reverted. The worker will need
    to distinguish generated frames by comparing against the submitted real
    color (or capture/handoff all native presents and tag them).

- Built the game-side no-ownership path (`src/external_fg.cpp`). It is selected
  when `frame_generation_enabled=1` and `own_presentation=0`: the old
  presentation owner is not installed. The add-on listens to ReShade's
  `init_swapchain` event and takes the native `IDXGISwapChain*` from
  `swapchain->get_native()` (no ReShade-proxy `_orig` offset is needed), then
  MinHooks the native Present/Present1 function below ReShade's
  `DXGISwapChain` proxy. This hook sees the final ReShade + Lightwarden image.
- Local test host with `own_presentation=0`, `frame_generation_enabled=1`,
  `synthetic_dlssg_inputs=1` and the tint effect: log showed `External FG:
  native Present hook reached below ReShade (sync=0, flags=0).` After the
  original native Present, the hook cleared the native current back buffer to
  solid green, called the original Present directly and slept 80 ms. The
  test-host window showed solid green with **no ReShade red tint**, proving an
  extra frame can be appended to the untouched game swapchain after
  ReShade/Lightwarden without reprocessing it. Test host ran to normal exit
  (118 app frames, ReShade unloaded cleanly). The green debug frame is only
  enabled with synthetic_dlssg_inputs=1.
- Worker-side generated-frame capture below Streamline and the game-side extra
  native Present are now both validated separately. The synthetic green frame
  still needs to be replaced by the worker's generated frame via IPC/shared
  textures.
- Added `worker_ipc.hpp` + `FFXIVFrameGenWorkerProbe --ipc` mode + a console
  `ipc_client_probe` to validate a full two-process handshake. Client creates
  a named mapping and three D3D11 NT-shared inputs (R8G8B8A8 color, R32_FLOAT
  depth, R16G16_FLOAT motion), duplicates their handles into the worker, and
  consumes the four-slot RGBA8 output ring from shared memory. Repeated
  40-frame runs passed: e.g. `produced=78 generated=37 real=41`, generated
  center `65,31,71`, 35 steady generated frames, `RESULT: PASS`.
  - Worker publishes every native Present; classification uses a FNV hash of
    the captured image against the last 16 real-input hashes because
    Streamline's native Present hook is asynchronous. First ~8 outputs are
    warm-up and are ignored by the add-on client.
  - The worker originally had to make its transparent 2x2 window foreground.
    That would steal focus from FFXIV. Replaced it with a MinHook of
    `GetForegroundWindow` inside the worker that returns the worker window;
    only Streamline's focus gate sees the fake foreground, the real desktop
    foreground is not changed. The IPC client probe still passes (20/20).
- Integrated the worker into `external_fg.cpp`:
  - `FFXIVFrameGenWorker.exe` lives in its own subfolder
    `FFXIVFrameGenWorker\` (critical: placing it next to `ffxiv_dx11.exe` made
    Windows load the game's ReShade `dxgi.dll` into the worker, pulling
    ReShade/add-ons back into the NGX process; the subfolder keeps the worker
    clean).
  - On `init_swapchain`, the add-on launches the worker with `--ipc`, creates
    the shared textures/mapping, duplicates handles and waits for state 3.
    On `destroy_swapchain` (resize) it stops the worker and starts a fresh one
    at the new size.
  - At the native Present hook it copies the final ReShade/Lightwarden
    backbuffer to shared color, copies bridge depth/motion + camera metadata
    into the mapping, calls the original real Present, harvests worker output
    frames, and appends a generated frame by `UpdateSubresource` into the next
    native backbuffer + original Present. Old outputs can be ignored; only
    generated flagged frames after warm-up are used.
  - Full add-on ↔ worker synthetic test in the local ReShade test host
    (`own_presentation=0`, enabled, synthetic test inputs): first session
    `1280x720`, then after resize `1920x1080`; logs show
    `External FG worker running: 1280x720`, `appended worker generated frame
    after real Present (hr=0, center=65,31,71)`, then `1920x1080` and another
    `center=65,31,71` appended. Worker processed 266 frames, produced 528
    native captures, generated=263, real=265; test host exited cleanly. This
    validates the full add-on → worker → generated frame → native append path
    end-to-end with synthetic inputs.
- Still NOT validated inside FFXIV: real bridge depth/motion copy, camera,
  Lightwarden coexistence, and real game pacing. The 0.3.0 test package is
  being prepared for the user.
- After the 0.3.0 package was built, the add-on Present ordering was changed in
  the working tree (not yet in the 0.3.0 zip): the old code presented the real
  frame first and appended a generated frame after it, which is temporally
  backwards. The new code saves the real frame, waits up to 50 ms for a
  generated frame from that input, overwrites the current backbuffer with the
  generated frame and presents it through the original Present, then restores
  the saved real frame into the next backbuffer and presents it. It also does
  a short quiet drain of worker outputs after the real frame. Synthetic test
  (1280x720 then resize 1920x1080) logs:
  `presented worker generated frame before real Present (gen_hr=0, real_hr=0,
  center=65,31,71)` for both sizes; worker processed 181 frames, 359 outputs
  (178 generated, 181 real), test host exited 0. This is likely more correct
  but adds latency; it remains a prototype.
- Investigated the user's in-process/plugin question: the game root has a
  Streamline 2.13 set (including sl.dlss_g.dll) but no nvngx_dlssg.dll.
  Running the worker with the 2.13 sl.* + our 2.14 nvngx_dlssg got
  `display Present failed 0x887A0001`; 2.13 sl.* alone failed
  `slSetFeatureLoaded(DLSS-G) failed: 34`. So reusing the 2.13 set for
  DLSS-G is not viable as-is. A true in-process plugin would need to share
  the existing NGX/Streamline 2.14.16 instance, initialize DLSS-G before
  RenoDX, or otherwise avoid the second-NGX conflict that 0.2.5 hit. Not
  attempted/validated yet.
- Built the early in-process NGX probe into the 0.3.1 add-on:
  `dev.inprocess_ngx_probe=1` (config field added). At `AddonInit`, before
  ReShade add-ons/RenoDX are initialized, it creates a D3D12 device/factory
  and calls `DlssgHost::initialize` with the private runtime **without any
  swapchain or presentation**. 0.3.1 package adds
  `FFXIVFrameGen-probe.ini` (frame_generation=0, own_presentation=0,
  inprocess_ngx_probe=1) to run this diagnostic in the real game.
  Local test host: `In-process NGX probe: private Streamline DLSS-G
  initialized early. initialized=1 proxy=1 functions=1 reflex=1`. This proves
  the early private DLSS-G init itself works; whether RenoDX NR/bridge still
  gets frames in the same process is the open question the user must test.
- Packaged 0.3.1 (full + update zips): addon with generated-before-real
  ordering, worker, runtime, bridge, external INI, probe INI and README.
- Added a worker fast mode (mapping header reserved0=1, set by the add-on):
  after the first 6 warm-up native Presents, odd native presents are
  generated and even ones real; fast mode forwards warm-up/real without any
  readback/hash and publishes generated-only slots. Input full-frame readback
  and hash were removed in fast mode (center row only for a warning check).
  Client probe 1920x1080: fast ~53.5 input fps vs default ~41.6 fps (about
  +28%); default mode/regression and older-worker compatibility still PASS.
  Add-on + fast worker synthetic integration: 273 inputs processed in ~9.2 s
  (was 181 in ~9.2 s), 269 generated outputs, all center 65,31,71, test host
  exited 0. Still ~30 fps in that synthetic test; not 60.
- Packaged 0.3.2 (full + update zips) with the fast worker, generated-before-
  real ordering, probe INI and README. Still no in-game validation; user has
  not yet copied any 0.3.x files into the game folder (checked at round 9).
- First real in-game run (2026-12-22 00:44, user installed 0.3.2 and ran the
  probe INI): in-process probe early init SUCCEEDED
  (`private Streamline DLSS-G initialized early. initialized=1 proxy=1
  functions=1 reflex=1`), Lightwarden lighting shaders worked, but RenoDX
  NR failed. Bridge log: `CreateFeature failed with result 0xBAD0000B,
  UnableToInitializeFeature` -> `disabled after repeated failures (resource
  build)`. This confirms the second in-process Streamline/NGX instance
  breaks RenoDX NR; the process-internal plugin route via private 2.14.16 is
  ruled out. The run had no external worker active (probe config disables it).
- Also found the user had copied `FFXIVFrameGenWorker.exe` into the game root
  instead of `FFXIVFrameGenWorker\`. Added 0.3.3 self-heal: if the subfolder
  worker is missing and a game-root copy exists, the add-on copies it into
  `FFXIVFrameGenWorker\` before launching. Tested in local test host: log
  `copied misplaced game-root worker into FFXIVFrameGenWorker\`, then worker
  ran at 1280x720 and 1920x1080 and generated frames appended; 294 fast
  outputs in ~9 s. Probe INI moved to `diagnostics\` so it cannot be confused
  with the normal config. Packaged 0.3.3.
- Round "continue after XIVLauncherCN": finally ran the EXTERNAL worker route
  in the real game. Because the game folder is not writable from the agent,
  used ReShade's supported `[ADDON] AddonPath=` in the writable `ReShade.ini`
  to load a full mirror (`live-addons/`) containing all four addons + 0.3.3
  external config + worker + runtime. Launched via XIVLauncherCN (saved
  credentials, no auth prompt) and navigated title -> character -> world with
  synthetic mouse/keyboard input.
  - First two runs failed at worker IPC: `OpenFileMapping failed:
    all_access_error=5`. Diagnostic in worker showed it runs at **Low
    integrity (S-1-16-4096)** while the game is Medium, even though it is the
    game's child. Fixed by creating the mapping with an explicit DACL and low
    mandatory label: `D:P(A;;GA;;;WD)S:(ML;;NW;;;LW)`. After that worker
    started and stayed alive.
  - Next issue: with RTSS/MSI Afterburner overlay active, the native Present
    hook was hit ONCE and then never again; worker stayed idle. Killing
    RTSS/RTSSHooksLoader64/MSIAfterburner/EncoderServer and restarting made
    the same build work: hook hits every frame, `ipc_active=1`.
  - Real in-game result (Limsa Lominsa, 1920x1080 SDR): bridge delivered
    valid depth/motion, native camera hook worked, RenoDX NR stayed active
    (no `UnableToInitializeFeature`), worker processed ~3,000 inputs /
    ~6,000 native presents, generated captures had centres differing from
    real inputs, and the add-on logged `presented worker generated frame
    before real Present`. Before/after moving the character screenshots
    looked normal.
  - In-game pacing: bridge reported ~47-51 ms frame interval (~20 fps) with
    external FG active, worker ~19-20 app frames/s. Since add-on presents a
    generated frame before each real frame, displayed cadence is ~40 fps.
    Baseline on title screen was ~34 fps; not a clean 2x in this first build.
  - Packaged 0.3.4 with low-integrity mapping security, RTSS detection/error
    log, diagnostics, README and in-game notes. `ReShade.ini` is left pointing
    at `live-addons/` (0.3.4) for immediate user testing; original backup at
    `diag/ReShade.ini.before-live-addons`.
- Frame pacing (how many generated frames per display refresh, sync interval,
  backpressure while the worker computes) is not designed beyond a synchronous
  first prototype.
- HDR path still unvalidated; start with SDR R8G8B8A8_UNORM.
- HUD-less color is still the final Lightwarden/ReShade frame (UI included) for
  the first prototype; DLSS-G may interpolate UI, as in earlier builds.

## Current safe state

0.2.6 packages remain the latest delivered binaries. With
`FFXIVFrameGen-own-off.ini` (both switches 0) the add-on does not take over
presentation; NR/Lightwarden work on their original path and DLSS-G is
disabled. The Lightwarden state file was reset to `armed` after the last run.
