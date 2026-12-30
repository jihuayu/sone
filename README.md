# Sone

**Precision Native Windows Audio Routing, Dual-Bluetooth Sync & Virtual Mic Studio**

[English](#english) · [简体中文](#简体中文)

---

<a name="english"></a>
## English

**Sone** (`sone.exe`) is a lightweight, zero-external-DLL native Windows desktop audio control center built for instant device switching, Bluetooth A2DP protection, synchronized dual-Bluetooth headphone playback, hot-swappable virtual microphones, and per-app audio routing — while consuming **0% idle CPU**.

### Key Capabilities

1. **Instant Hardware Audio Control (Zero Driver Required)**
   - **Event-Driven Core Audio**: Pure `IMMNotificationClient` wakeups with zero background polling and on-demand dBFS peak metering (automatically paused when hidden).
   - **1-Click Default & Communications Switching**: Independently assign Default Playback (`eConsole`/`eMultimedia`) and Communications (`eCommunications`), with decoupled Mic/Speaker locking and saved Profiles.
   - **Per-App Audio Routing**: Pin individual applications (browsers, games, Discord, Zoom, OBS) to specific speakers or microphones with per-app volume and mute controls.
   - **Bluetooth HFP Auto-Protection**: Automatically locks your physical USB/desk mic as the communications input so Bluetooth headphones stay in high-fidelity **A2DP Stereo** instead of degrading to muffled 8kHz/16kHz HFP Hands-Free mode.
   - **Global Hotkeys & Tray Quick-Switch Popover**: Cycle favorite microphones, toggle global hard-mute with a subtle synthesized chime, or open the floating glass tray popover instantly.

2. **Dual-Bluetooth Simultaneous Sync & Virtual Mic Hot-Swap (3-Tier Virtual Bus)**
   - **Tier 0 — Zero-Driver Mode (Out-of-the-Box)**: Pure user-space WASAPI Process Loopback (automatically excluding Sone's own PID to prevent feedback) fanning audio out to 2+ Bluetooth headphones or speakers with zero driver install or admin privileges.
   - **Tier 1 — Full Virtual Device Mode**: Auto-detects signed virtual audio drivers (`Virtual-Audio-Driver` / `VB-CABLE`) and elevates them into **Sone Virtual Speaker** and **Sone Virtual Mic** — enabling seamless physical mic hot-swapping without breaking Zoom, Teams, Discord, WeChat, or OBS audio handles.
   - **Tier 2 — Native WaveRT Virtual Driver (`driver/sone-vad/`)**: Clean SysVAD/WaveRT kernel driver source and zero-copy shared-memory ring buffer (`sone_vad_shm.h`) with test-signing and WHQL/SignPath packaging guides.
   - **Pro-Grade Sync Engine**: Lock-free SPSC ring buffers on MMCSS `Pro Audio` threads, **0–400ms** per-headphone static latency sliders, an interactive **Pulse/Tick Sync Calibration** tool, and hardware clock-drift compensation (**PID + ±0.5% fractional ASRC**) so dual Bluetooth headphones stay phase-aligned for hours without pops or drift.
   - **Virtual Mic DSP Chain**: Click-free soft-mute ramp, input gain (`-24 dB` to `+24 dB`), configurable noise gate (threshold/attack/release), secondary mic mixing, and optional low-latency sidetone monitor.

3. **Phone Remote Control (`sone serve`)**
   - Launch `sone serve --port 8095` (or toggle Remote Control in the desktop app) and pair with a 6-digit code from any phone on your LAN.
   - Two people watching a movie on dual Bluetooth headphones can each adjust their own headphone volume and millisecond sync offset directly from their phones.

### Quick Start

```powershell
# Build sone.exe (MSVC /MT, 0 external DLLs) and run full test + layer + DLL verification
.\scripts\build.ps1 -All

# Run the desktop application
.\sone.exe

# Start LAN phone remote control gateway
.\sone.exe serve --port 8095
```

### Architecture Overview

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for the complete 5-layer architecture (`L0`–`L4`), frozen C11 PAL ABI (`src/pal/sone_audio_pal.h`), DSP & ASRC math, and Tier 2 WaveRT driver design.

---

<a name="简体中文"></a>
## 简体中文

**Sone**（`sone.exe`）是一款零外部 DLL 依赖的 Windows 原生音频控制中心，专注于极速音频设备切换、蓝牙 A2DP 音质保护、双蓝牙耳机精准同步、虚拟麦克风热切换与应用级独立路由，并在空闲时保持 **0% CPU 占用**。

### 核心特性

1. **硬件音频极速管理（免驱动、即开即用）**
   - **纯事件驱动 Core Audio**：基于 `IMMNotificationClient` 唤醒，零后台轮询；实时 dBFS 电平表在窗口隐藏时自动暂停，彻底实现 0% 空闲 CPU。
   - **一键切换默认与通信设备**：独立管理默认播放/通信设备，支持麦克风/扬声器解耦锁定与多场景 Profile 快速切换。
   - **应用级音频路由（Per-App Routing）**：将单个应用（浏览器、游戏、会议软件、OBS 等）固定到指定扬声器或麦克风，并独立调节音量与静音。
   - **蓝牙 HFP 自动防降级**：检测到桌面/USB 物理麦克风在线时自动锁定通信输入，防止蓝牙耳机被强制切入 8kHz/16kHz 的 HFP 免提低音质模式，持久保持 A2DP 立体声。
   - **全局热键与托盘毛玻璃快切面板**：支持循环切换常用麦克风、全局硬静音（内置合成轻提示音）以及托盘一键快切浮层。

2. **双蓝牙耳机同步输出与虚拟麦克风无缝热切换（三层虚拟总线架构）**
   - **Tier 0（免驱模式）**：基于 WASAPI 进程回环（自动排除 Sone 自身 PID 杜绝啸叫），无需安装任何驱动或管理员权限即可同时推送音频到 2 副以上蓝牙耳机。
   - **Tier 1（完整虚拟设备模式）**：自动识别并接管已签名的虚拟声卡驱动（`Virtual-Audio-Driver` / `VB-CABLE`），提供 **Sone Virtual Speaker** 与 **Sone Virtual Mic**——通话或直播期间随时热切换物理麦克风，会议与推流软件绝不断流。
   - **Tier 2（自研 WaveRT 虚拟驱动脚手架）**：内置 `driver/sone-vad/` SysVAD/WaveRT 源码、零拷贝共享内存环形缓冲头文件（`sone_vad_shm.h`）以及测试签名与 WHQL/SignPath 打包指南。
   - **专业级双蓝牙同步引擎**：MMCSS `Pro Audio` 实时线程 + 无锁 SPSC 环形缓冲 + 单通道 **0–400ms** 静态延迟滑块 + 交互式**节拍脉冲校准工具** + 硬件时钟漂移补偿（**PID + ±0.5% 分数倍 ASRC 重采样**），长时间观影不漂移、无爆音。
   - **虚拟麦克风 DSP 链路**：无爆音软静音斜坡、输入增益（`-24 dB` ~ `+24 dB`）、可调门限/起音/释放噪声门、双麦混音以及低延迟耳返监听。

3. **手机局域网遥控（`sone serve`）**
   - 运行 `sone serve --port 8095` 或在桌面端开启远程控制，手机扫码/输入 6 位配对码即可接入。
   - 两人佩戴两副蓝牙耳机共同观影时，可各自用手机独立调节自己耳机的音量与毫秒级同步延迟。

### License

Dual-licensed under MIT and Apache-2.0.
