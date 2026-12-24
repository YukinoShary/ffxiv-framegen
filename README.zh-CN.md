# FFXIV Frame Generation

[English](README.md) | 简体中文

一个适用于 **Final Fantasy XIV（DirectX 11）** 的原生 C++20 ReShade 插件，提供
**2 倍 DLSS 帧生成（DLSS-G 2x）**。现有的 **Lightwarden** 和 ReShade 效果栈保持
不变。**RenoDX DLSS5 神经渲染（DLSSNR）** 现在是可选项：即使没有安装 RenoDX，
插件也可以自行加载随附的桥接分支版本，并驱动一个原生 DLSS-SR 镜像。

> **发布状态：v1.1.0（`directcomposition`）**
> 单进程路线已使用 MSVC 构建，并在 Windows 上的 FFXIV 中配合 ReShade 6.8.0、
> Lightwarden 实际运行，分别验证了有 RenoDX DLSS5 NR，以及没有 RenoDX、也没有
> 顶层桥接插件的情况。DirectComposition 是默认的发布呈现路径；popup 呈现器作为
> 开发者选项 `dev.display=popup` 保留。
>
> 在已测试的城内场景中，独立桥接模式的原生渲染约为 33 fps，插件把生成帧与真实
> 帧交替显示时约为 66 fps。标题画面、选角画面和载入/淡入阶段在进入世界实际负载
> 之前会快得多。
>
> 不需要工作进程，也不需要 Streamline 运行时。

## 工作原理

所有工作都在 `ffxiv_dx11.exe` 内部完成：

1. 在 ReShade 下方的游戏 Present 处，最终画面和桥接提供的深度/运动数据在 GPU 上
   复制到 D3D11/D3D12 共享纹理。
2. DLSS-G 直接通过 NVIDIA 的 NGX 调用（游戏已加载的驱动 `_nvngx.dll`），生成帧
   写入一张纹理。
3. 一个呈现线程在自己的交换链上依次显示生成帧和真实帧，再叠加到游戏画面上。
   `dev.display=composition`（默认）将 DirectComposition 图层挂到游戏自己的窗口，
   因此没有第二个窗口，也不处理焦点或鼠标输入。`dev.display=popup` 是 0.4.0 的
   独立点击穿透窗口，仅作为开发者选项保留。
4. 不替换游戏自己的交换链、ReShade、Lightwarden；如果安装了 RenoDX NR，也不替换
   它。任何一步失败时，图层或 popup 会隐藏，正常游戏画面仍然可见。

真实帧会延后约半个帧间隔，以便在两张真实帧之间显示生成的帧。这是帧生成固有的
节奏。

## 发布功能

- ReShade 6.8 插件注册、INI 配置、日志、实时诊断和游戏内叠加界面。叠加界面的
  **General** 分区可以在游戏中即时开启/关闭帧生成，并把选择写回 INI。
- 进程内 DLSS-G 2x：默认 `dev.ngx_session=bridge` 加入 `dlss5-bridge` 已打开的
  NGX 会话。
- 自包含桥接引导：如果没有已加载的 `dlss5-bridge.addon64`，且帧生成已开启，
  FFXIVFrameGen 会在启动时自行加载 `runtime\dlss5-bridge.addon64`。随附分支版本把游戏的原生 DLSS-SR 镜像到
  它自己的 D3D12 会话，因此没有安装 RenoDX 也能取得深度、运动矢量和抖动数据。
- 桥接契约 v2 提供深度、运动矢量、抖动和重置状态。
- 通过引擎排队的 jitter getter 捕获原生相机；Lightwarden 的深度和 DoF-bridge
  镜头数据作为后备。
- D3D11/D3D12 共享纹理交接、私有 D3D12 队列，以及按顺序、按节拍输出生成帧和
  真实帧的呈现线程。
- DirectComposition 在游戏窗口上呈现（默认）；另有点击穿透的 popup 呈现器
  （开发者选项）。
- 支持 SDR 与 HDR10 交换链格式。`R16G16B16A16_FLOAT` scRGB 输出会被拒绝，因为
  DLSS-G 不接受它作为输入。
- RTSS/MSI Afterburner 防护：检测到注入的 `RTSSHooks64.dll` 时插件保持关闭。
- `nvngx_dlssg.dll` 可从游戏目录加载，也可从插件私有的 `runtime` 目录加载，因此
  支持只读的游戏安装目录。

## 系统需求

- Windows 10/11 x64，以及支持 DLSS Frame Generation 的 NVIDIA RTX GPU。
- Final Fantasy XIV（DirectX 11），使用无边框窗口或窗口模式，不使用独占全屏。
- 在 Windows 设置 → 显示 → 图形 中开启硬件加速 GPU 计划。
- 已安装 [ReShade 6.8.0](https://reshade.me/) 的完整插件版，文件为 `dxgi.dll`。
- 发布压缩包已在 `runtime\` 内包含支持帧生成契约的 `dlss5-bridge.addon64`
  分支版本（`1.4.12-fgcontract2`）。没有已加载的桥接时，FFXIVFrameGen 会自动
  加载它；把分支版本放在顶层由 ReShade 加载也同样可用。原版桥接没有只读帧导出，
  必须替换为分支版本。
- 已安装并启用 Lightwarden。
- RenoDX DLSS5 NR（`renodx-dlss5.addon64`）是可选项。没有 RenoDX 时，随附桥接的
  D3D12 会话使用原生 DLSS-SR 镜像而不是神经渲染；帧生成仍然可用。
- `nvngx_dlssg.dll` 版本 **310.9.16.0**（取自现有 runtime）。不要替换
  游戏现有的 `nvngx_dlss.dll`；`nvngx_dlssnr.dll` 只在启用 RenoDX 时需要。
1.1.0 不使用旧的私有 Streamline 运行时（`sl.*.dll`）或
`FFXIVFrameGenWorker.exe` 路线。

## 安装

1. 关闭 FFXIV。
2. 保持现有 ReShade、Lightwarden 以及游戏已有的 `nvngx_dlss.dll` 安装不变。
   如果使用 RenoDX DLSS5 NR，也保持其插件与 `nvngx_dlssnr.dll`；RenoDX 不是必需的。
3. 将 `build\addon\Release\FFXIVFrameGen.addon64` 复制到游戏目录，与
   `ffxiv_dx11.exe` 同级（或放到 ReShade 的 `AddonPath` 指向的目录）。
4. 将发布压缩包中的 `dlss5-bridge.addon64`（`1.4.12-fgcontract2`）保留在
   `FFXIVFrameGen.addon64` 旁的 `runtime\dlss5-bridge.addon64`。ReShade 不会扫描
   该子目录，由 FFXIVFrameGen 自己加载它。把分支版本放在顶层由 ReShade 加载也
   可以；但顶层若还有原版桥接，必须替换。
5. 将 `nvngx_dlssg.dll` 310.9.16.0 放在 `ffxiv_dx11.exe` 同级目录，或放入插件的
   `runtime` 目录（`paths.runtime_dir=runtime` 时的默认位置）。放在私有目录时，
   插件会在桥接打开 NGX 前从该目录预加载它。随附的 runtime 桥接还需要在自身旁
   放有 `nvngx_dlss.dll`：如果 `runtime\nvngx_dlss.dll` 缺失、比游戏的版本旧或已
   损坏，FFXIVFrameGen 会在启动时把游戏现有的那份复制过去；您自己放入的更新版本
   会保留。发布压缩包不重新分发任何 NVIDIA DLL。
6. 以无边框窗口或窗口模式启动游戏。首次启动会生成 `FFXIVFrameGen.ini`，默认
   关闭帧生成；其余默认值已经可用：

   ```ini
   [general]
   frame_generation_enabled=0
   multiplier=2

   [dev]
   own_presentation=0
   inprocess_ngx_probe=0
   external_worker=0
   overlay_only=0
   ngx_session=bridge
   display=composition
   synthetic_dlssg_inputs=0
   ```

7. 打开 ReShade 叠加界面（默认快捷键 `Ctrl+0`），进入
   **FFXIV Frame Generation** 插件窗口，勾选
   **General → Frame generation enabled**。该操作会把
   `frame_generation_enabled=1` 写入 `FFXIVFrameGen.ini`。首次开启后请重启游戏，
   以便加载随附的桥接。也可以在启动前直接
   把 INI 中的该值设为 `1`。

如果游戏目录不可写，可以把 ReShade 的 `[ADDON] AddonPath` 指向一个可写的插件
目录，里面放各 add-on 和 `runtime\dlss5-bridge.addon64`，并把 `nvngx_dlssg.dll`
放在该目录的 `runtime` 子目录。游戏现有的 `nvngx_dlss.dll` 会自动复制到
`runtime`。这种布局不会改动游戏、RenoDX、Lightwarden 的原始文件和 shader。

RTSS、MSI Afterburner 等 HUD 叠加工具会与插件的呈现路径发生 **swapchain 抢占
冲突**（swapchain preemption conflict），导致帧生成无法使用；如需使用帧生成，
请先完全退出这些 HUD 工具。

## 配置

`FFXIVFrameGen.ini` 会生成在插件旁（插件目录不可写时则生成在 `%LOCALAPPDATA%`
下）。主要设置：

`[general]` 的设置也可以直接在 ReShade 叠加界面的 **FFXIV Frame Generation**
插件窗口中修改：**General → Frame generation enabled** 会把值写回
`FFXIVFrameGen.ini`，桥接已加载时立即生效；`general.multiplier` 在此显示为
固定的 2x。如果启动游戏时开关为关，则不会加载随附的桥接，游戏自身的 DLSS
不受影响；此时开启需要重启游戏。游戏中途关闭会停止帧生成，但桥接会保持加载，
直到游戏退出。下表中的其余设置仍只通过 INI 修改，重启后生效。

| 键 | 默认值 | 作用 |
|---|---|---|
| `general.frame_generation_enabled` | `0` | DLSS-G 2x 帧生成总开关，也可在 ReShade 叠加界面中即时修改。 |
| `general.multiplier` | `2` | 必须为 `2`；其他值会被拒绝并改回 `2`。在叠加界面中显示为固定的 2x。 |
| `compat.require_renodx_nr` | `0` | 可选检查：未加载 RenoDX DLSS5 NR 时拒绝启动。独立模式下保持 `0`。 |
| `compat.require_lightwarden` | `0` | 未加载 Lightwarden 时拒绝启动。 |
| `paths.runtime_dir` | `runtime` | 随附桥接、`nvngx_dlssg.dll` 以及自动暂存的 `nvngx_dlss.dll` 所在的私有目录，相对于插件目录。 |
| `dev.display` | `composition` | `composition` 在游戏窗口上使用 DirectComposition 图层；`popup` 使用独立的点击穿透窗口。 |
| `dev.ngx_session` | `bridge` | 加入桥接的 NGX 会话。`own` 会打开第二个会话，可能干扰 RenoDX NR。 |
| `dev.overlay_only` | `0` | 仅测试显示层：不生成帧。 |
| `dev.synthetic_dlssg_inputs` | `0` | 仅用于 test host 的合成 guide 输入。FFXIV 中请保持 `0`。 |
| `dev.external_worker` | `0` | 已被取代的 0.3 工作进程路线，仅供对照。 |
| `dev.own_presentation` | `0` | 已被取代的 0.2 交换链接管路线，仅供对照。 |
| `dev.inprocess_ngx_probe` | `0` | 早期进程内 NGX 探针，仅用于诊断。 |

`[logging]` 节支持 `write_log_file` 与 `mirror_log_to_reshade`。插件会把
`FFXIVFrameGen.log` 写到自身目录（或 `%LOCALAPPDATA%`），并可将日志同步到
ReShade。

## 构建

需求：带有 C++ 桌面开发工作负载的 Visual Studio 2026、CMake 3.25+ 和 Windows
SDK。`build.ps1` 选择 Visual Studio 18 2026 的 x64 生成器。1.1.0 源码树使用
MSVC 19.52 构建。

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
.\build\tools\Release\pure_logic_tests.exe
```

纯逻辑测试必须以 `0 failure(s)` 结束。构建产物：

- `build\addon\Release\FFXIVFrameGen.addon64` — ReShade 插件。
- `build\addon\Release\runtime\dlss5-bridge.addon64` — 由
  `third_party/dlss5-bridge` 源码构建的桥接分支版本。发布时请使用此文件，
  不要沿用旧的二进制文件。
- `build\tools\Release\pure_logic_tests.exe` — 帧节奏与相机数学测试。
- `build\testhost\Release\ffxiv_dx11.exe` — SDR DirectComposition test host。
- `build\tools\Release\streamline_probe.exe` — 历史 Streamline 探针。
- `build\tools\Release\worker_probe.exe` — 历史工作进程路线探针。
- `build\tools\Release\ipc_client_probe.exe` — 历史 IPC 探针。

test host 可以放在包含插件、ReShade 的 `dxgi.dll` 和 INI 的目录中运行。
`[dev] overlay_only=1` 只测试 DirectComposition 图层，不生成帧；
`[dev] synthetic_dlssg_inputs=1` 在插件自己的 NGX 会话上用合成 guide 输入测试
DLSS-G。这两个开发者开关都不用于正常 FFXIV 游玩。

## 桥接扩展与独立模式

随仓库附带的 `third_party/dlss5-bridge` 分支版本增加了只读导出：

```text
FfxivFgBridge_GetFrameV1(FfxivFgBridgeFrameV1*)
```

它返回最近一次成功 DLSS 评估的深度和运动纹理、共享句柄（契约 v2）、渲染尺寸、
抖动、MV 缩放、重置标志和生成帧 ID。该分支基于上游 `dlss5-bridge` 的 `1.4.12`
标签（提交 `28aed4099b0fe1c207b20b5fee5364c0773c25c2`）；请将构建出的分支版本
作为 `dlss5-bridge.addon64`（`1.4.12-fgcontract2`）安装。源码差异见
[docs/dlss5-bridge-fgcontract.patch](docs/dlss5-bridge-fgcontract.patch)。

存在顶层分支版本时，FFXIVFrameGen 直接使用它；否则在帧生成已开启时，会在 ReShade
初始化插件的过程中自行加载 `runtime\dlss5-bridge.addon64`。加载前，插件会让
`runtime\nvngx_dlss.dll` 与游戏的文件保持同步；测试中，如果该目录缺少此文件，
桥接的 NGX 会话无法初始化。未安装 RenoDX 时，桥接的 D3D12 会话就是普通的原生 DLSS-SR
镜像，仍会提供只读的深度/运动/抖动导出，FFXIVFrameGen 随后在该会话上创建 DLSS-G。

1.1.0 无论是否使用 RenoDX，都保持游戏交换链、ReShade 效果和 Lightwarden 不变；
不使用 Streamline、工作进程或托管运行时。

## 项目结构

```text
include/ffxiv_framegen/   公共项目头文件
src/                      插件、配置、日志、环境、进程内 NGX、DLSS-G host、
                          相机读取、呈现器、叠加界面
tests/                    纯逻辑测试（帧节奏与相机数学）
tools/                    test host 与独立探针
third_party/              ReShade API、Dear ImGui、Streamline/NGX 头文件、
                          MinHook 和 dlss5-bridge 分支版本
docs/                     架构、INPROCESS 与显示设计、桥接契约和历史路线说明
CMakeLists.txt            构建目标
build.ps1                 Windows 构建入口
LICENSE                   项目许可证（MIT）
THIRD_PARTY_NOTICES.md    第三方版权与许可证声明
```

## 许可证

FFXIVFrameGen 原创源码采用 **MIT License** 发布，见 [LICENSE](LICENSE)。第三方
组件仍按其各自的许可证授权，本项目不会重新许可它们。

## 第三方声明与许可证

本项目包含或依赖以下组件。它们各自的许可证文本随组件源码保存在对应目录：

- **ReShade API 头文件** — BSD-3-Clause OR MIT，Copyright (C) 2021 Patrick
  Mours 及贡献者。见 `third_party/reshade/include`。
- **Dear ImGui 头文件** — MIT，Copyright (c) 2014-2025 Omar Cornut。见
  `third_party/imgui/LICENSE.txt`。
- **NVIDIA Streamline / NGX 头文件** — 按 NVIDIA SDK 条款提供。这些头文件仅为
  编译而包含；运行时二进制不属于本仓库源码，需按 NVIDIA 条款自行获取。见
  `third_party/streamline/LICENSE.txt`、
  `third_party/streamline/3rd-party-licenses.md` 和
  `third_party/ngx/LICENSE.txt`。`nvsdk_ngx_defs_dlssg.h` 来自公开的 DLSS SDK
  310.9.16（https://github.com/NVIDIA/DLSS）。本软件包含 NVIDIA Corporation
  提供的源代码。
- **ReShade 本体** — 由用户以 `dxgi.dll` 形式提供；本仓库不打包 ReShade。
- **dlss5-bridge** — MIT。上游：https://github.com/NIGos/dlss5-bridge，在
  `third_party/dlss5-bridge` 中以只读帧导出补丁的形式内置。见
  `third_party/dlss5-bridge/LICENSE`。
- **MinHook** — BSD-2-Clause，位于
  `third_party/dlss5-bridge/src/minhook`。见其 `LICENSE.txt`。
- **XIVRender 参考实现** — 为互操作性，队列式 DLSS jitter-getter 的调用点签名
  和 `Render.Camera` 字段布局曾对照公开的 XIVRender 参考实现（GPL-3.0）核对。
  FFXIVFrameGen 的相机 hook 为独立实现，不包含 XIVRender 源文件。

FFXIV 是 Square Enix 的商标。本项目是非官方第三方工具，与 Square Enix、NVIDIA
或 ReShade 无关联，也未获其认可。完整声明见
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
