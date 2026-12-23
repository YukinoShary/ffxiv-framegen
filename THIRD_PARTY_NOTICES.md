# Third-party notices

- **ReShade API headers**: BSD-3-Clause OR MIT, Copyright (C) 2021 Patrick Mours
  and contributors. See the headers in `third_party/reshade/include`.
- **Dear ImGui headers**: MIT, Copyright (c) 2014-2025 Omar Cornut. See
  `third_party/imgui/LICENSE.txt`.
- **NVIDIA Streamline / NGX headers**: provided under NVIDIA's SDK terms. The
  headers are included for compilation; the runtime binaries are not part of
  this repository's source and must be obtained under NVIDIA's terms. See
  `third_party/streamline/LICENSE.txt`, `third_party/streamline/3rd-party-licenses.md`
  and `third_party/ngx/LICENSE.txt`. `nvsdk_ngx_defs_dlssg.h` comes from the public
  DLSS SDK 310.9.16 (`https://github.com/NVIDIA/DLSS`). This software contains
  source code provided by NVIDIA Corporation.
- **ReShade** itself is supplied by the user as `dxgi.dll`; it is not bundled in
  this repository.
- **dlss5-bridge** (MIT): upstream `https://github.com/NIGos/dlss5-bridge`,
  vendored at `third_party/dlss5-bridge` with a read-only frame export. See
  `third_party/dlss5-bridge/LICENSE`.
- **MinHook** (BSD-2-Clause), vendored inside
  `third_party/dlss5-bridge/src/minhook`; see its `LICENSE.txt`.
- **XIVRender** reference implementation: the queued DLSS jitter-getter
  callsite signature and Render.Camera field layout were cross-checked against
  the public XIVRender reference (GPL-3.0) for interoperability. The
  FFXIVFrameGen camera hook is independently implemented and does not include
  XIVRender source files.

FFXIV is a trademark of Square Enix. This project is an unofficial third-party
tool and is not affiliated with or endorsed by Square Enix, NVIDIA or ReShade.
