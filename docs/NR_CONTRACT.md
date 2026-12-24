# Bridge and RenoDX DLSS5 NR contract

## Rule

`dlss5-bridge` hooks the game's DLSS Super Resolution and owns the D3D12 NGX
session. RenoDX DLSS5 NR is optional: when installed, it remains the sole owner
of neural rendering on that session. Without it, the session is a plain DLSS-SR
mirror.

FFXIVFrameGen:

- does not hook DLSS-SR create/evaluate;
- does not replace `nvngx_dlss.dll`;
- does not load `sl.dlss.dll`;
- consumes read-only frame metadata and resources produced by the bridge fork;
- never feeds generated frames back into the NR or ReShade effect chain.

## Implemented bridge export

The project vendors a fork of `NIGos/dlss5-bridge` (MIT, upstream commit
`d1cc508a7097534c5c0e01a868ebe3b6657b932b`) and adds:

```c
bool FfxivFgBridge_GetFrameV1(FfxivFgBridgeFrameV1* out);
```

Contract version 2 returns the latest successful DLSS evaluation's:

- depth and motion-vector D3D11 textures (borrowed, AddRef'd; caller Releases);
- duplicate shared NT handles for those depth/motion resources (caller closes);
- depth/motion dimensions and formats;
- color/render/output dimensions;
- jitter, motion-vector scale, reset flag;
- frame ID and resource generation.

The add-on opens the shared handles on its private D3D12 device, tags the
resources for DLSS-G, and closes the handles after opening. It does not modify
DLSS-SR/NR state.

The fork source difference is recorded in
[dlss5-bridge-fgcontract.patch](dlss5-bridge-fgcontract.patch). The installed
game bridge (`1.4.12`) has no such export. The fork builds as
`1.4.12-fgcontract2` (based on upstream 1.4.12); `build.ps1` places it in
`build/addon/Release/runtime/`.

## Camera data

The bridge contract does not include camera matrices. The add-on's primary
camera source is therefore the game's native `Render.Camera`:

- the engine calls a queued DLSS jitter getter with the active camera pointer;
- FFXIVFrameGen installs a read-only hook on that getter, validates the current
  `ffxiv_dx11.exe` callsite/getter signature, passes the original result through
  and reads the camera's view/projection/lens fields;
- the camera hook is installed only when frame generation is enabled and the
  presentation owner is active.

Lightwarden camera data remains a fallback:

- `Local\Lightwarden.Depth.v1` native depth-bridge camera rows;
- `Local\Lightwarden.Atmos.v1` Surfaces origin/look-at;
- `Local\FFXIVDofBridge.v1` FOV/aspect/near.

The Lightwarden fallback can be unavailable outside cutscenes/GPose or when its
camera surfaces are not being published, which is why it is no longer the
primary source. The native hook has not yet been exercised in a running game
session and must be revalidated after game updates.

## Still missing / open

- HUD-less color is currently the final ReShade frame, so UI is included.
- HDR content from Lightwarden has not been validated end-to-end.
- The bridge fork has not yet been tested in-game alongside the current RenoDX
  DLSS5 NR add-on.
