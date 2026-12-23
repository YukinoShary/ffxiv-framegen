# Private runtime

Milestone 1 uses a private Streamline runtime under `runtime/` beside the
add-on. The game-root files are only inspected; they are not loaded by this
project.

## Source and version

- Archive: `streamline-sdk-v2.14.16.zip`
- Streamline version: 2.14.16
- DLSS-G runtime (`nvngx_dlssg.dll`): 310.9.16.0

The archive used for the workspace is:

```text
C:\Users\shary\OneDrive\Documents\deepseek-harness\default-workspace\sodiumxiv\downloads\streamline-sdk-v2.14.16.zip
```

The six production files were extracted from `bin/x64`:

| File | Size | SHA-256 |
| --- | ---: | --- |
| `nvngx_dlssg.dll` | 7,506,544 | `8D59D49B36410DD6B62FEF2503A5871D347415BD85D943FA0848563A95DD50C7` |
| `sl.common.dll` | 843,904 | `38EEA3B4209AFC455636EA372B5933D65FCC13BECEC6C84D101DCFC4D8648F75` |
| `sl.dlss_g.dll` | 637,056 | `3ED9538DF724993BEA8A050195A6A78B9C8C8A566D5B05ADE477AAB3C390E90F` |
| `sl.interposer.dll` | 652,928 | `B1D7395AEBD7B9722841D64DCF7433680020B6A8E421F851C16D5BA0C2182EDF` |
| `sl.pcl.dll` | 360,064 | `5698C38E722318681F215C9FE68E45B9BEDD51378ACC699D8EEE26E961E57770` |
| `sl.reflex.dll` | 388,736 | `443577E869352436FF7EC8F4D9C90418D3E95368436CE219261E0F4F07A38122` |

Do not mix a Streamline 2.14.16 interposer with a different `sl.dlss_g.dll` or
`nvngx_dlssg.dll`.

## Validation result

The isolated probe confirmed on this machine:

```text
Adapter: NVIDIA GeForce RTX 4070
slInit: 0
slSetD3DDevice: 0
Feature 1000 supported: 0
Feature 3 supported: 0
Feature 4 supported: 0
slGetFeatureFunction(slDLSSGGetState): 0, function=present
```

The Streamline log also reports:

```text
Multi-frame not supported, max generated frames 1
```

That is the expected 2x DLSS-G capability for this configuration. The probe
does not create or present a swapchain.

`slShutdown` is intentionally skipped in the isolated probe because it has no
presentation owner; the process exits after recording the result.

With the presentation owner active, Streamline 2.14.16's `slShutdown` was also
observed to hang after the DLSS-G swapchain was retired, even after options
were disabled, Reflex was turned off, resources were freed and the DLSS-G
plugin was unloaded. The add-on therefore bypasses Streamline's loader
teardown at process exit by hooking `ExitProcess` / `RtlExitUserProcess` and
calling `TerminateProcess` when frame generation was initialized. This is a
temporary engineering workaround; it is not a clean SDK shutdown.
