# In-process "share existing Streamline 2.13 / NGX" route — static + log analysis (2026-12-22)

> 0.4.0 revisits this: DLSS-G does not need Streamline, it can be created as a
> plain NGX feature. See [INPROCESS.md](INPROCESS.md).

Question: can a game-process plugin reuse an existing Streamline 2.13 / NGX
instance that RenoDX / Lightwarden already use, and enable DLSS-G there
(avoiding the external worker's IPC/copy latency)?

Status: **not implemented and not shown to be feasible.** The evidence below
says the premise is largely wrong: RenoDX NR in this install is a direct NGX
D3D12 client, not a Streamline 2.13 client, and there is no existing
Streamline interposer to share.

## What actually runs in the game process

- `ffxiv_dx11.exe`: imports only `d3d11.dll` and `dxgi.dll`; no import of any
  `sl.*.dll`; its strings do not mention `sl.interposer`, `sl.dlss*`,
  `nvngx_dlss*` or `Streamline`.
- `Lightwarden.addon64`: dynamically calls `NVSDK_NGX_D3D11_*` from the
  driver's `_nvngx.dll` (ReShade.log shows wrappers on
  `DriverStore\...\_nvngx.dll`, version 32.0.16.1664) and `nvngx_dlss.dll`
  310.8.0.0. No Streamline references found.
- `dlss5-bridge.addon64`: hooks the game's D3D11 NGX CreateFeature /
  EvaluateFeature and mirrors the contract onto its own D3D12 NGX session
  opened on the same driver `_nvngx.dll`; it does not load Streamline. It only
  prints status if `sl.interposer.dll` happens to be loaded.
- `renodx-dlss5.addon64` (RenoDX DLSS 5 NR): imports only KERNEL32, calls
  `NVSDK_NGX_D3D12_CreateFeature/EvaluateFeature` directly and uses
  `nvngx_dlssnr.dll` 310.8.0.0. It optionally hooks a loaded
  `sl.interposer.dll` (`slEvaluateFeature`) if present. Its strings include
  `nvngx.dll`, `_nvngx.dll`, `nvngx_dlssnr.dll`, `sl.interposer.dll`,
  `sl.common.dll`; no evidence it loads the root 2.13 files.
- Game root contains an unused/dormant Streamline 2.13.0.0 set
  (`sl.interposer/common/dlss_g/dlss_nr/dlss/pcl/reflex/nis`) but **no
  `nvngx_dlssg.dll`**. All `FFXIVFrameGen.log` `AddonInit` lines say
  `Streamline interposer already loaded: no`; the only interposer known to be
  loaded before RenoDX armed in the 00:44 run was the private 2.14.16 one
  loaded by our probe at 00:44:03.763 (RenoDX's Streamline hook line appears
  at 00:44:07.289).

## What was tested

1. Early private Streamline 2.14.16 + DLSS-G in-process (probe config, real
   game 00:44):
   - `In-process NGX probe: private Streamline DLSS-G initialized early.
     initialized=1 proxy=1 functions=1 reflex=1` — early init succeeds.
   - Lightwarden shaders still work, but bridge logs
     `CreateFeature failed with result 0xBAD0000B, UnableToInitializeFeature`
     three times and then `disabled after repeated failures (resource build)`.
     RenoDX NR is therefore ineffective in this mode.
   - This is the second-Streamline case, not sharing an existing instance. It
     shows a private Streamline/DLSS-G session takes over NGX in a way that
     breaks bridge's D3D12 NR feature creation.
2. Root Streamline 2.13 files alone in the standalone worker:
   `slSetFeatureLoaded(DLSS-G) failed: 34` (no `nvngx_dlssg.dll` beside them).
3. Root 2.13 sl.* + our 2.14.16 `nvngx_dlssg.dll` 310.9.16.0 in the worker:
   first frame initialized (`status=0 presented=2`), then
   `display Present failed 0x887A0001`. Not a working combination; additionally
   our worker was compiled against 2.14 headers, so this is not proof about a
   matching 2.13 runtime.

## Answers

- **Which Streamline/NGX instance does RenoDX use?** None via Streamline in the
  normal path: it uses direct NGX D3D12 through the driver `_nvngx.dll` and
  `nvngx_dlssnr.dll` 310.8.0.0; bridge provides the D3D12 NGX session. The root
  2.13 Streamline files are not shown to be loaded or used by RenoDX.
- **Can that instance accept a DLSS-G feature?** Not demonstrated. DLSS-G is
  delivered by Streamline's `sl.dlss_g.dll` plugin and needs a Streamline
  interposer session + compatible `nvngx_dlssg.dll`; there is no existing
  Streamline session found in the normal (non-probe) stack. A second private
  Streamline is confirmed incompatible with RenoDX NR.
- **Which nvngx_dlssg version is needed?** Not present locally for 2.13; the
  only local copy is 310.9.16.0 (from 2.14.16). The 2.13 sl.dlss_g expects
  `nvngx_dlssg.dll` but has no matching model here; a matching 2.13-era
  NVIDIA runtime/`nvngx_dlssg.dll` would have to be obtained and tested.
- **NGX lifecycle conflict?** Confirmed for adding private Streamline/DLSS-G:
  bridge's NGX NR feature creation fails (`UnableToInitializeFeature`), bridge
  disables itself; Lightwarden's D3D11 NGX path remains working. Sharing the
  same existing NGX session is untested and would still require the DLSS-G
  Streamline plugin state; no evidence it is possible without breaking NR.

## Conclusion

The "share the existing 2.13/NGX instance in-process" route is not a validated
alternative. The only working configuration observed for RenoDX NR is the
clean game process with no private Streamline; the external worker is the
isolated way to run DLSS-G. If a further attempt is desired, it would need a
real Streamline 2.13 SDK + matching `nvngx_dlssg.dll` and a way to inject the
DLSS-G plugin into the running NGX lifecycle — not available here and not
attempted tonight (no game launch).
