# Sone — Principal Architecture & Engineering Specification

> **Repository**: `D:\oss\sone` (`https://github.com/jihuayu/sone`)  
> **Product Brand**: **Sone** (Binary: `sone.exe`, Virtual Devices: `Sone Virtual Speaker` & `Sone Virtual Mic`, CLI: `sone`, `sone serve --port 8095`)  
> **Internal Stack**: Kova `0.5.0` + `kova-ui` (De-AI-ify Craft `C101–C108`) + Native C11 Windows Audio PAL (MSVC `/MT`, **0 external DLLs**)

---

## 1. Non-Negotiable Product, Toolchain & Compiler Rules

### 1.1 Product Branding Discipline (Enforced by `scripts/check_sone_layers.py`)
- **NEVER** put "Kova" in user-facing window titles, tooltips, UI copy, CLI help/banners, virtual device names, phone remote HTML titles, or `README.md`.
- User-facing names are strictly **Sone**, **Sone Virtual Speaker**, **Sone Virtual Mic**, and `sone.exe`.
- Internal package imports (`x.ui.*`, `x.app.service.*`, `x.pal.sys.*`) and the HTTP protocol version header (`X-Kova-Service-Major: 1` required by `x.app.service.http_adapter`) remain internal implementation details.

### 1.2 Kova 0.5.0 Compiler & Build Invariants
- **SDK**: `D:\oss\kova-sdk-nightly-202612242142\kova-v0.0.0-nightly.202612242142-windows-x86_64\bin\kova.exe` + VS 2022 `vcvars64.bat` (auto-discovered by `src/pal/build_native_pal.py`).
- **NO nested `Vec[Vec[T]]` or `Vec[StructWithVec]`** anywhere in Kova source or tests (causes codegen/drop issues in 0.5.0). Keep all domain structs flat (`x/sone/model/types.kova`).
- **NO `String +=` inside loops**: Always use `std.fmt.Buf` (`b.push_str(...)`, `b.finish()`) or `x.pal.sys.{sb_new, sb_byte, sb_finish}`.
- **NO package name ending in `.transfer`** (triggers `[E0152]`).
- **NO generic enum returns across CBPIR** (`Result[T, Err]` and `Option[T]` are fine; avoid custom generic enums as cross-package return types).
- **Static linking & 0 external DLLs**:
  - Compile all C11 PAL units with MSVC `/MT /O2 /Gy /Gw /Zc:inline /std:c11 /experimental:c11atomics /utf-8`.
  - Link `sone_audio_pal.lib` + `sone_render_pal.lib` + `D:\oss\kova-ui\build\window\sdk\lib\kova_window_shell.lib` + Windows OS system `.lib`s (`ole32.lib`, `avrt.lib`, `mmdevapi.lib`, `propsys.lib`, `uuid.lib`, `user32.lib`, `ws2_32.lib`, `winmm.lib`, D2D/DWrite/D3D11/DXGI/DComp/DWM/Shell) + `--link-lib=/OPT:REF --link-lib=/OPT:ICF`.
  - Verified by `dumpbin /dependents kova-out/bin/sone.exe` -> **0 non-OS DLLs**.
- **LF-only line endings** across all `.kova`, `.c`, `.h`, `.py`, `.md`, `.ps1`, `.json` files (`.inf` uses CRLF for Windows driver tooling).

---

## 2. Strict 5-Layer Architecture (L0–L4)

Enforced mechanically by `python scripts/check_sone_layers.py`. Higher layers may import lower layers; **L0–L3 must NEVER import `x.ui.*`, `x.sone.ui.*`, or `x.infra.*`**.

```mermaid
flowchart TB
    L4["L4 · Native UI & Entrypoint<br/>x/sone/ui/* · cmd/sone/main.kova<br/>De-AI-ify Studio UI, Tray Popover, Onboarding"]
    L3["L3 · Isomorphic Service & CLI<br/>x/sone/service/* · x/sone/cli/*<br/>0-JSON Typed Direct + HTTP/SSE Phone Gateway (:8095)"]
    L2["L2 · Authoritative Audio Engine & Domain<br/>x/sone/model/* · x/sone/routing/* · x/sone/sync/* · x/sone/profiles/*<br/>SoneEngine, ClientSession, Per-App Router, HFP Guard, Profiles"]
    L1["L1 · 3-Tier Virtual Bus Abstraction<br/>x/sone/bus/*<br/>VirtualBusBackend (Tier 0 Loopback / Tier 1 Signed Cable / Tier 2 Sone VAD)"]
    L0["L0 · Frozen Types & Native Audio FFI<br/>x/sone/model/types.kova · x/sone/pal/audio_ffi.kova<br/>src/pal/sone_audio_pal.h + C11 WASAPI/MMCSS/ASRC/DSP PAL"]
    DRV["Tier 2 Kernel Driver Scaffold<br/>driver/sone-vad/*<br/>SysVAD WaveRT + sone_vad_shm.h"]

    L4 --> L3
    L4 --> L2
    L3 --> L2
    L2 --> L1
    L1 --> L0
    L0 -. "SHM (Tier 2)" .-> DRV
```

### Complete Package & Directory Map

| Layer | Path | Responsibility |
|---|---|---|
| **C11 PAL** | `src/pal/sone_audio_pal.h` | **FROZEN ABI** — C11 typed structs, DSP/SPSC primitives, flat TSV/scalar Kova FFI bridge |
| **C11 PAL** | `src/pal/sone_audio_pal.c` | COM/WASAPI `IMMDeviceEnumerator`, `IMMNotificationClient` (0% idle wakeup), `IPolicyConfig`, `IAudioEndpointVolume`, `IAudioMeterInformation`, `IAudioSessionManager2`, `IAudioPolicyConfigFactory`, BT HFP guard, 3-tier bus prober, TSV FFI bridge |
| **C11 PAL** | `src/pal/sone_sync_engine.c` | Lock-free stereo SPSC ring buffer, WASAPI Process Loopback (`EXCLUDE_TARGET_PROCESS_TREE` excluding self PID), Tier 1/2 capture intake, MMCSS `Pro Audio` render threads, 0–400ms delay line, `IAudioClock` + watermark PID + ±0.5% fractional cubic/linear ASRC, Pulse/Tick calibration generator |
| **C11 PAL** | `src/pal/sone_mic_dsp.c` | Virtual Mic hot-swap router (source hot-swap without closing virtual mic handle), soft-mute click-free ramp, -24..+24dB gain, noise gate (attack/release/threshold), secondary mic mixer, optional sidetone |
| **C11 PAL** | `src/pal/sone_win32_shell.c` | Global `RegisterHotKey` manager, in-memory synthesized chime playback (`waveOut`), Win32 `NOTIFYICONDATAW` system tray, DPAPI/atomic file IO, monotonic clock, CSPRNG |
| **Tier 2 Driver** | `driver/sone-vad/` | `sone_vad_shm.h` (zero-copy SHM ring header), `sone_vad.c` (clean SysVAD/WaveRT miniport scaffold), `sone_vad.inf`, `README.md` (dev test-signing + SignPath/WHQL guide) |
| **L0** | `x/sone/model/types.kova` | **FROZEN** flat domain structs & constants (`AudioEndpoint`, `AppAudioSession`, `BtHfpStatus`, `VirtualBusStatus`, `SyncOutputTarget`, `MicBusConfig`, `MicBusTelemetry`, `AudioProfile`, `AudioEventRecord`) |
| **L0** | `x/sone/pal/audio_ffi.kova` | **FROZEN** safe Kova FFI bindings over `sone_audio_pal.h` |
| **L1** | `x/sone/bus/backend.kova` | `VirtualBusBackend` state machine: Tier 0/1/2 detection, graceful fallback, virtual endpoint binding, Tier 1 driver guidance |
| **L2** | `x/sone/routing/router.kova` | Hardware default/comms switching, decoupled Mic/Speaker lock, Bluetooth HFP Auto-Protection policy, Per-App Audio Routing manager |
| **L2** | `x/sone/sync/controller.kova` | Dual-BT Sync session manager, per-slot 0–400ms delay & gain control, ASRC telemetry aggregation, Interactive Pulse/Tick Calibration controller, Virtual Mic DSP & hot-swap manager |
| **L2** | `x/sone/profiles/store.kova` | Built-in + user Profiles (`Desk Studio`, `Dual BT Movie Night`, `Meeting Focus`, `Stream & Mic Bus`), atomic JSON persistence to `%LOCALAPPDATA%\Sone\profiles.json`, global hotkey mapping |
| **L2** | `x/sone/model/engine.kova` | Authoritative `SoneEngine` + per-client `SoneClientSession` split (following `BS_REMOTE_CONTROL_ARCHITECTURE.md`), `TopicJournal` delta publisher, RBAC `SessionManager`, `Demo/Mock` mode for deterministic headless tests & screenshots |
| **L3** | `x/sone/service/contract.kova` | 0-JSON Typed Direct methods (`sone_direct_*`) + JSON wire codecs for B/S remote |
| **L3** | `x/sone/service/bs_server.kova` | `sone serve --port 8095` HTTP/SSE remote gateway with 6-digit pairing code, RBAC roles (`Admin`/`Listener`), SSE `/api/v1/stream`, and responsive mobile-first Phone Remote HTML/JS web app (independent Listener A / Listener B volume & ms offset sliders!) |
| **L3** | `x/sone/service/bs_client.kova` | Loopback HTTP/SSE test client recording `InvocationTrace` wire bytes vs. Direct 0-byte JSON proof |
| **L4** | `x/sone/ui/theme.kova` | Sone studio dark/light semantic tokens on top of `ShadcnTheme` + `LumTier`, restrained acoustic accent palette |
| **L4** | `x/sone/ui/motion.kova` | Zero-idle-CPU spring states (`RollingCounter` for active endpoints/ms readout, `SidebarSwitchState`, `InlineWaveState`, peak meter decay springs, toast transitions, `reduce_motion` 1-frame snap) |
| **L4** | `x/sone/ui/layout.kova` | 4px/8px optical grid metrics, `248px` sidebar rail + optical vertical spine, responsive studio cards, `SafeTriangle`, `ToolbarTooltipGroup` |
| **L4** | `x/sone/ui/views_studio.kova` | View 1: **Main Studio** (Hardware Speakers/Mics, 1-click Default/Comms, BT HFP Shield status, Profile quick bar, live dBFS meters) |
| **L4** | `x/sone/ui/views_sync.kova` | View 2: **Dual-BT Sync Console + Pulse Calibration** (Tier 0/1/2 selector, Target A & B 0–400ms sliders, live ASRC ppm drift + buffer fill gauges, interactive Pulse/Tick Calibration control, Phone Remote QR/Pairing card) |
| **L4** | `x/sone/ui/views_routing.kova` | View 3: **Virtual Mic Bus & Per-App Routing** (Physical Mic A/B hot-swap deck, DSP rack: Soft-Mute / Gain / Noise Gate / Sidetone, Per-App Audio Routing mixer) |
| **L4** | `x/sone/ui/overlays.kova` | **Tray Quick-Switch Popover** (`paint_floating_glass_panel` + `paint_craft_command_palette`, flush search, concentric radii, zero dividers) + **First-Run Onboarding** (3-step zero-driver & BT HFP wizard) + Global Mute HUD pill |
| **L4** | `x/sone/ui/app.kova` | Native desktop window loop (`x.ui.window_shell`), `WAIT_INFINITE` idle sleep, metering auto-pause when hidden, CLI screenshot capture flags (`--view`, `--popover`, `--onboarding`, `--screenshot`, `--width`, `--height`, `--demo`, `--auto-exit-ms`) |
| **L4** | `cmd/sone/main.kova` | CLI entrypoint (`sone`, `sone serve --port 8095`, `--version`, `--smoke`, `--view`, `--popover`, `--onboarding`, `--screenshot`, `--demo`) |

---

## 3. Exact File-Ownership Matrix (3 Parallel Builders)

Zero overlapping file edits across the three builders:

| Builder | Exclusive File Ownership | Depends On (Frozen by Architect) |
|---|---|---|
| **`sone-engine-builder`** | `src/pal/sone_audio_pal.c`<br/>`src/pal/sone_sync_engine.c`<br/>`src/pal/sone_mic_dsp.c`<br/>`src/pal/sone_win32_shell.c`<br/>`driver/sone-vad/sone_vad_shm.h`<br/>`driver/sone-vad/sone_vad.c`<br/>`driver/sone-vad/sone_vad.inf`<br/>`driver/sone-vad/README.md`<br/>`tests/test_sone_engine_c.c` | `src/pal/sone_audio_pal.h`<br/>`src/pal/build_native_pal.py` |
| **`sone-core-builder`** | `x/sone/bus/backend.kova`<br/>`x/sone/routing/router.kova`<br/>`x/sone/sync/controller.kova`<br/>`x/sone/profiles/store.kova`<br/>`x/sone/model/engine.kova`<br/>`x/sone/service/contract.kova`<br/>`x/sone/service/bs_server.kova`<br/>`x/sone/service/bs_client.kova`<br/>`tests/test_sone_core.kova`<br/>`tests/test_sone_bs_remote.kova` | `x/sone/model/types.kova`<br/>`x/sone/pal/audio_ffi.kova`<br/>`x/app/service/*` |
| **`sone-ui-builder`** | `x/sone/ui/theme.kova`<br/>`x/sone/ui/motion.kova`<br/>`x/sone/ui/layout.kova`<br/>`x/sone/ui/views_studio.kova`<br/>`x/sone/ui/views_sync.kova`<br/>`x/sone/ui/views_routing.kova`<br/>`x/sone/ui/overlays.kova`<br/>`x/sone/ui/app.kova`<br/>`cmd/sone/main.kova`<br/>`tests/test_sone_ui_craft.kova` | `x/sone/model/types.kova`<br/>`x/sone/model/engine.kova` (interface contract in §6 below)<br/>`x/sone/service/*`<br/>`x/ui/shadcn/{craft,sidebar_widgets}.kova` |

> **Rule**: None of the builders modify `src/pal/sone_audio_pal.h`, `x/sone/model/types.kova`, `x/sone/pal/audio_ffi.kova`, `mod.kova`, or `scripts/check_sone_layers.py` without coordinator approval.

---

## 4. Deep-Dive Technical Specifications

### 4.1 Event-Driven Core Audio & 0% Idle CPU (`sone_audio_pal.c`)
- **COM Initialization**: Worker/UI initialization uses `CoInitializeEx(NULL, COINIT_MULTITHREADED)` (gracefully tolerating `RPC_E_CHANGED_MODE`).
- **IMMNotificationClient**: Registered once on `IMMDeviceEnumerator` during `sone_pal_init()`. Callbacks (`OnDeviceStateChanged`, `OnDeviceAdded`, `OnDeviceRemoved`, `OnDefaultDeviceChanged`, `OnPropertyValueChanged`) ONLY:
  1. Increment `_Atomic uint64_t g_device_gen`.
  2. Push a fixed `SoneAudioEvent` into a lock-free 64-slot ring queue.
  3. Trigger `PostMessageW(g_wake_hwnd, g_wake_msg, 0, 0)` (if registered) so the UI event loop wakes immediately from `WAIT_INFINITE`.
  4. If BT HFP Guard is enabled and `OnDefaultDeviceChanged` switches `eCommunications` capture to a Bluetooth HFP endpoint while a preferred physical desk/USB mic is active, enqueue `SONE_EV_HFP_GUARD_TRIP` and restore the preferred mic via `IPolicyConfig`.
- **IPolicyConfig (Undocumented Stable Win32 COM)**: Define exact IID/CLSID (`CLSID_CPolicyConfigClient = {870af99c-171d-4f9e-af0d-e63df40c2bc9}`, `IID_IPolicyConfig = {f8679f50-850a-41cf-9c72-430f290290c8}`) in pure C vtable layout; invoke `SetDefaultEndpoint(wszDeviceId, role)` for each bit in `role_mask` (`eConsole`, `eMultimedia`, `eCommunications`).
- **Per-App Routing (`IAudioSessionManager2` + `IAudioPolicyConfigFactory`)**:
  - Enumerate active sessions via `IAudioSessionManager2::GetSessionEnumerator` -> `IAudioSessionControl2::GetProcessId` + `QueryFullProcessImageNameW` + `ISimpleAudioVolume` + `IAudioMeterInformation`.
  - Route per-app endpoints via `IAudioPolicyConfigFactory` (`RoGetActivationFactory` dynamically loaded from `combase.dll` via `GetProcAddress`, zero static WinRT dependency!) -> `SetPersistedDefaultAudioEndpoint(pid, flow, role, hstring_device_id)`. If unavailable on older Windows builds, return a clean error code without crashing.
- **On-Demand Peak Metering**: `sone_pal_metering_set_enabled(false)` releases cached `IAudioMeterInformation` handles and makes `sone_pal_get_endpoint_peak()` return `-120 dBFS` in O(1) without touching COM — guaranteeing **0.0% idle CPU** when the window is minimized or hidden to tray.

### 4.2 Dual-Bluetooth Simultaneous Sync Engine (`sone_sync_engine.c`)
- **3-Tier Audio Capture Intake**:
  - **Tier 0 (Zero-Driver)**: Uses `ActivateAudioInterfaceAsync` with `VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK` and `AUDIOCLIENT_ACTIVATION_PARAMS` (`PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE` targeting `GetCurrentProcessId()`) so Sone captures all system playback **excluding Sone's own fan-out streams** — preventing acoustic/digital feedback with zero driver installation! Fallback to standard WASAPI loopback (`AUDCLNT_STREAMFLAGS_LOOPBACK`) if pre-Windows 10 20348.
  - **Tier 1 (Signed Virtual Cable)**: Captures from the detected virtual cable capture endpoint (`Virtual-Audio-Driver` / `VB-CABLE` loopback side) so system audio routes into **Sone Virtual Speaker** cleanly.
  - **Tier 2 (Sone VAD WaveRT SHM)**: Maps `Global\SoneVadSpeakerShm` (`sone_vad_shm.h`) and reads float32 stereo frames directly from the lock-free shared-memory ring.
- **Fan-Out Architecture (Zero Allocations, Zero Locks on RT Threads)**:
  - Each target slot (`0..3`) owns:
    - A pre-allocated power-of-2 lock-free `SoneSpscRing` (e.g., `65536` frames @ 48 kHz = ~1.36 seconds, comfortably holding `400 ms` delay + jitter headroom).
    - A dedicated render thread elevated via `AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx)`.
    - An atomic parameter block (`_Atomic int32_t gain_milli`, `delay_tenth_ms`, `muted`, `enabled`, `asrc_enabled`) updated lock-free from UI/phone remote threads.
  - **0–400ms Static Delay Line**: Implemented cleanly as the target watermark of the slot's SPSC ring buffer: `target_fill_frames = base_jitter_frames + (delay_ms / 1000.0) * sample_rate`. Smoothly adjusting `delay_ms` shifts the PID target watermark without clicks or buffer reallocation!
  - **Hardware Clock-Drift Compensation (`SoneAsrcPid`)**:
    - Every render callback measures the actual SPSC buffer fill (plus `IAudioClock::GetPosition` drift estimate) against `target_fill_frames`.
    - PID controller computes micro-adjustment `delta_ratio = clamp(kp * err + ki * integral + kd * deriv, -0.005, +0.005)`.
    - Resampling ratio `ratio = 1.0 + delta_ratio` is strictly clamped to **`[0.995, 1.005]` (±0.5%)** — completely inaudible pitch shift (< 8.6 cents), yet easily absorbs ±500 ppm Bluetooth crystal oscillator drift over 10+ hours of continuous playback!
    - Smooth stereo linear/Hermite-cubic fractional interpolation advances phase `phase += ratio` with zero allocations.
  - **Interactive Pulse/Tick Sync Calibration**:
    - When `sone_pal_calib_pulse_start(bpm, gain, target_mask)` is active, the intake/mix stage injects a crisp 15ms Hann-windowed 1200 Hz stereo sine click at exact beat intervals (`60.0 / bpm` seconds) into the selected output slots. Both listeners hear the pulse simultaneously and slide the 0–400ms offset until the double-click fuses into one single razor-sharp click!

### 4.3 Virtual Mic Hot-Swap & DSP Chain (`sone_mic_dsp.c`)
- **Zero-Drop Hot-Swap**: Applications (Zoom, Discord, Teams, WeChat, OBS) open **Sone Virtual Mic** (Tier 1 signed cable or Tier 2 Sone VAD). Sone's capture thread reads from `active_source_id`, runs the DSP chain, and feeds the virtual mic sink continuously. When the user switches `active_source_id` from USB Mic A to Boom Mic B, Sone cross-fades out over 10ms, opens Mic B, and cross-fades in — **never closing or resetting the virtual mic endpoint**!
- **DSP Block (`sone_mic_dsp_process_stereo`)**:
  1. **Secondary Mic Mix**: Optional weighted sum (`secondary_mix_gain`) from `secondary_source_id`.
  2. **Noise Gate**: Peak/RMS envelope follower with configurable threshold (`-80..0 dB`), attack (`1..100 ms`), release (`10..500 ms`), and hysteresis (`3 dB`) to prevent chatter.
  3. **Input Gain**: Smoothly ramped `-24 dB .. +24 dB` (`powf(10.0f, gain_db / 20.0f)`), with soft-clip ceiling at `-0.3 dBFS`.
  4. **Click-Free Soft-Mute**: Smooth 12ms linear/cosine gain ramp (`1.0 <-> 0.0`) so toggling global mute never produces a DC thump.
  5. **Optional Sidetone**: Copies post-DSP mono/stereo frames to a secondary sidetone ring buffer for low-latency headphone monitoring.

### 4.4 Tier 2 Native SysVAD WaveRT Driver Scaffold (`driver/sone-vad/`)
- **`sone_vad_shm.h`**: Shared C11/WDK header defining `SONE_VAD_SHM_MAGIC = 0x534F4E4556414431ULL` ("SONEVAD1"), `SONE_VAD_SHM_VERSION = 1`, cache-line-aligned (`64B`) header with `_Atomic uint32_t write_idx`, `read_idx`, `sample_rate`, `channels`, `capacity_frames`, `active_flags`, `xrun_count`, followed by contiguous interleaved `float` PCM ring storage for both `Sone Virtual Speaker` (kernel -> user) and `Sone Virtual Mic` (user -> kernel).
- **`sone_vad.c` + `sone_vad.inf` + `README.md`**: Clean WDM/PortCls WaveRT miniport scaffold documenting IOCTL/Section shared-memory mapping, INF hardware IDs (`ROOT\SONEVAD`), `bcdedit /set testsigning on` + `makecert`/`signtool` local dev signing, and SignPath Foundation / Microsoft WHQL EV submission checklist.

---

## 5. Isomorphic B/S Phone Remote Control (`sone serve --port 8095`)

Following `D:\oss\kova-ui\docs\BS_REMOTE_CONTROL_ARCHITECTURE.md`:

1. **Authoritative Engine vs. Client Session Split (`x/sone/model/engine.kova`)**:
   - **`SoneEngine`** (Authoritative, shared by Native Desktop + Phone Gateway): owns hardware endpoint snapshot, virtual bus tier, dual-BT sync targets (`0..3`), calibration pulse state, virtual mic DSP config, per-app sessions, profiles, BT HFP guard status, `TopicJournal`, `SessionManager`, `epoch`, and `revision`.
   - **`SoneClientSession`** (Per-client isolated): owns `session_id`, `device_id`, `principal`, `role` (`Admin` or `Listener`), `bound_target_slot` (e.g., Listener A owns Slot 0, Listener B owns Slot 1), and local UI preferences.
2. **0-JSON Native Direct Proof**:
   - Desktop UI invokes `sone_direct_*` functions in `x/sone/service/contract.kova`, recording `InvocationTrace` with `direct_calls > 0`, `http_calls == 0`, `wire_codec_calls == 0`, `json_encode_bytes == 0`, `json_decode_bytes == 0`.
3. **Phone Remote HTTP + SSE Gateway (`x/sone/service/bs_server.kova`)**:
   - Endpoints:
     - `GET /` — Compact, mobile-first dark-glass **Sone Remote** web UI (< 12 KiB, zero external CDN/JS deps) with 6-digit pairing input, Listener A / Listener B tabs, tactile volume slider, **0–400ms Sync Offset** fine-tune buttons (`-10ms`, `-1ms`, `+1ms`, `+10ms`) + slider, Calibration Pulse trigger, and Global Mic Mute toggle.
     - `POST /api/v1/auth/pair/begin` & `POST /api/v1/auth/pair/confirm` — 6-digit pairing code flow issuing short-lived bearer token (`x.app.service.session.SessionManager`).
     - `POST /api/v1/auth/revoke` — Instant session revocation.
     - `POST /api/v1/service/snapshot` — Full Sone studio state snapshot (endpoints, sync targets, mic bus, HFP status, profiles).
     - `POST /api/v1/service/set_default` — Switch Default/Comms speaker or mic (`Admin`).
     - `POST /api/v1/service/set_volume` — Set endpoint volume/mute (`Admin`).
     - `POST /api/v1/service/sync_target` — Update Listener A/B headphone volume, mute, or `delay_ms` (`Admin` or `Listener` scoped to their slot!).
     - `POST /api/v1/service/calib_pulse` — Start/stop pulse sync calibration.
     - `POST /api/v1/service/mic_dsp` — Soft-mute, gain, noise gate, or hot-swap active physical mic (`Admin`).
     - `POST /api/v1/service/app_route` — Pin app PID to endpoint (`Admin`).
     - `POST /api/v1/service/apply_profile` — Activate saved profile (`Admin`).
     - `GET /api/v1/stream?epoch=...&last_seq=...` — Live SSE incremental state patch stream backed by `TopicJournal`.

---

## 6. Frozen L2 `SoneEngine` Public Contract (Bridge Between `sone-core-builder` and `sone-ui-builder`)

So `sone-core-builder` and `sone-ui-builder` can develop **100% in parallel**, both builders build against these exact L2 entrypoints in `x/sone/model/engine.kova` and `x/sone/service/contract.kova`:

```kova
// In x/sone/model/engine.kova:
pub struct SoneEngine {
    pub demo_mode: bool,
    pub endpoints: Vec[AudioEndpoint],
    pub sessions: Vec[AppAudioSession],
    pub bus: VirtualBusStatus,
    pub hfp: BtHfpStatus,
    pub sync_running: bool,
    pub sync_source_id: String,
    pub sync_targets: Vec[SyncOutputTarget],
    pub calib_running: bool,
    pub calib_bpm: u32,
    pub mic_cfg: MicBusConfig,
    pub mic_stats: MicBusTelemetry,
    pub profiles: Vec[AudioProfile],
    pub active_profile_id: String,
    pub lock_decoupled_mic: bool,
    pub global_mic_muted: bool,
    pub remote_running: bool,
    pub remote_port: u16,
    pub pairing_code: String,
    pub last_device_gen: u64,
    pub epoch: u64,
    pub revision: u64,
    pub status_banner: String,
    pub journal: TopicJournal,
    pub auth_sessions: SessionManager,
}

// Required methods on SoneEngine:
//   SoneEngine.new_live() -> SoneEngine           (@io, initializes real PAL + loads profiles)
//   SoneEngine.new_demo() -> SoneEngine           (rich realistic studio fixture: Sony WH-1000XM5,
//                                                  AirPods Pro 2, Shure MV7 USB, Elgato Wave:3,
//                                                  Sone Virtual Speaker/Mic, 5 active apps)
//   engine.refresh_if_changed() -> bool           (@io, event-driven via pal_device_generation())
//   engine.poll_meters() -> void                  (@io, only when UI visible & metering enabled)
//   engine.set_default_endpoint(id: String, role_mask: i32) -> Result[bool, String]
//   engine.set_endpoint_volume(id: String, scalar: f32) -> Result[bool, String]
//   engine.set_endpoint_mute(id: String, muted: bool) -> Result[bool, String]
//   engine.toggle_global_mic_mute() -> bool
//   engine.cycle_favorite_mic() -> String
//   engine.set_bt_hfp_guard(enabled: bool, preferred_mic_id: String) -> Result[bool, String]
//   engine.set_app_route(pid: u32, flow: i32, endpoint_id: String) -> Result[bool, String]
//   engine.set_app_volume(pid: u32, scalar: f32, muted: bool) -> Result[bool, String]
//   engine.set_bus_tier(tier: i32) -> Result[bool, String]
//   engine.start_sync() -> Result[bool, String]
//   engine.stop_sync() -> void
//   engine.update_sync_target(slot_idx: i64, gain: f32, muted: bool, delay_ms: f32, asrc: bool) -> Result[bool, String]
//   engine.toggle_calib_pulse(bpm: u32) -> Result[bool, String]
//   engine.apply_mic_dsp(cfg: MicBusConfig) -> Result[bool, String]
//   engine.hot_swap_mic(new_source_id: String) -> Result[bool, String]
//   engine.apply_profile(profile_id: String) -> Result[bool, String]
```

---

## 7. High-Craft De-AI-ify UI Blueprint (`C101–C108`)

Follows `C:\Users\Lox\.agents\skills\kova-ui-craft\SKILL.md` and `D:\oss\kova-ui\x\ui\shadcn\{craft,sidebar_widgets}.kova` strictly:

### 7.1 Visual Craft & Restraint Rules
- **3-Tier Surface Luminance (No Harsh Borders)**:
  - Dark Studio (default): Sidebar `#0B0C10`, Main Canvas `#111216`, Elevated Card `#17181E`, Floating Glass via `paint_floating_glass_panel` (top `1px` specular highlight + wide soft ambient drop shadow).
  - Light Studio (`--light`): Sidebar `#F6F6F8`, Main Canvas `#FFFFFF`, Elevated Card `#FBFBFD`.
- **3-Tier Text & Icon Luminance (`LumTier`)**:
  - `Primary`: device names, active metrics, section headers (calm sentence case: `Output devices`, `Dual-Bluetooth sync`).
  - `Icon`: monochrome `IconId` line art (`#9CA3AF` dark / `#52525B` light). **Zero rainbow icon tiles (`C104`).**
  - `Meta`: sample rates (`48 kHz · 2ch`), transport tags (`USB`, `BT A2DP`), bare shortcut hints (`Ctrl+Shift+M`, no keycap boxes `C105`), bare counts (no gray count pills).
  - **Saturated color reserved strictly for signal**: live active dot (`#10B981` Emerald), BT A2DP Shield (`#38BDF8` Sky), Soft-Mute / Clip alert (`#F43F5E` Rose), Calibration Pulse (`#F59E0B` Amber).
- **Concentric Radii (`C101`)**: Every active row pill inside a rounded container uses `concentric_radius(r_outer, inset)` (`14 - 6 = 8px` or `16 - 6 = 10px`).
- **Optical Vertical Spine (`248px` Left Sidebar)**:
  - Top Sone wordmark + acoustic wave glyph aligned to `x = 20px`.
  - Navigation items (single clean vertical spine, `40px` row rhythm):
    1. `Studio` (Hardware Speakers, Mics, Profiles, BT HFP Shield)
    2. `Dual-BT sync` (Simultaneous Output, 0–400ms Sliders, ASRC Telemetry, Pulse Calibration)
    3. `Mic bus & apps` (Virtual Mic Hot-Swap, DSP Rack, Per-App Routing)
  - **Strictly `<= 3` Sidebar Micro-Widgets (`C108`)**:
    1. **Inline Audio Activity Waveform** (`InlineWaveState`) on the active output/mic summary row (animates ONLY while audio/metering is active; settles to `at_rest` when silent -> 0% idle CPU).
    2. **38-Tick Mechanical Sync Health / Master Level Gauge** (`paint_discrete_tick_bar`) showing live sync buffer fill / master output level with protruding precision needle.
    3. **Inline High-Frequency Switches** (`SidebarSwitchState`): `BT HFP Guard` + `Phone Remote (:8095)` directly in the sidebar footer with a compact status dot (zero extra page jumps!).
  - **ToolbarTooltipGroup** (`400ms -> 0ms -> 300ms` warmup/grace, `0ms` click dismiss, `8px` edge clamp, `0px` flush hit strip) on top-bar action buttons (Theme, Calibration, Tray Popover, Onboarding, Remote).

### 7.2 Five Core Views & 4 Verification Screenshots (`1440x900`)
1. **Shot 1 — Main Studio View (`--demo --view studio --screenshot kova-out/shot_studio_1440x900.png`)**:
   - Top calm bar: breadcrumb `Sone / Studio`, active Profile capsule pills (`Desk Studio`, `Dual BT Movie Night`, `Meeting Focus`), quick action toolbar (`0px` flush hit strip).
   - Two-column clean studio canvas (separated by generous `20px` whitespace, no heavy box-in-box borders):
     - Left column: **Output devices** (`40px`+ breathing rows, Default & Comms quick-assign badges, inline volume slider, live stereo dBFS bar, BT A2DP Shield status banner).
     - Right column: **Input devices** (Physical USB/desk mics, favorite star for hotkey cycling, global soft-mute control, live input peak meter, decoupled Mic/Speaker lock indicator).
2. **Shot 2 — Dual-BT Sync Console + Pulse Calibration (`--demo --view sync --screenshot kova-out/shot_sync_1440x900.png`)**:
   - Bus Tier selector strip (`Tier 0 Zero-Driver Loopback` | `Tier 1 Signed Virtual Cable` | `Tier 2 Sone WaveRT SHM`) with live status badge.
   - Dual-Headphone Target Deck (**Listener A: Sony WH-1000XM5** & **Listener B: AirPods Pro 2**):
     - Independent Volume slider (`0–150%`) + Mute toggle.
     - Precision **0–400ms Latency Offset** slider + `-10ms / -1ms / +1ms / +10ms` micro-nudge buttons + `RollingCounter` ms readout.
     - Live **Clock-Drift & ASRC Telemetry Strip**: `Drift -8.4 ppm`, `ASRC 1.00008x`, 38-tick buffer fill gauge (`50%` centered), `0 underruns`, `p99 380 us`.
   - **Interactive Pulse/Tick Sync Calibration Card**: BPM selector (`60 / 90 / 120 BPM`), Start/Stop calibration click, live visual phase-alignment beat indicator.
   - **Phone Remote Control Card**: LAN URL `http://192.168.1.42:8095`, 6-digit pairing code (`482 917`), connected listener pills.
3. **Shot 3 — Virtual Mic Bus & Per-App Routing (`--demo --view routing --screenshot kova-out/shot_routing_1440x900.png`)**:
   - Upper stage: **Sone Virtual Mic — Seamless Hot-Swap & DSP Chain**:
     - Physical Source Selector (`Shure MV7 USB` -> `Elgato Wave:3` 1-click hot-swap with `0 dropped handles` badge).
     - Clean horizontal DSP Rack: `Soft-Mute` (12ms ramp), `Gain (-24..+24 dB)`, `Noise Gate (-42 dB, Open/Closed LED)`, `Secondary Mix`, `Sidetone`.
     - Dual Input/Output dBFS precision meter bar.
   - Lower stage: **Per-App Audio Routing**:
     - Active app rows (`Chrome`, `Discord`, `Spotify`, `OBS Studio`, `Cyberpunk 2077`) with live per-app peak bar, volume slider, mute toggle, and 1-click pinned Output/Input dropdown selector (with `SafeTriangle` aim guard on popovers).
4. **Shot 4 — Tray Quick-Switch Glass Popover (`--demo --popover --screenshot kova-out/shot_popover_1440x900.png`)**:
   - Floating frosted glass surface rendered with `paint_floating_glass_panel` + `paint_craft_command_palette` over the dimmed studio stage.
   - Strictly obeys `C101–C106`: flush `0px` margin top search input, zero horizontal group divider lines (`12px` pure whitespace between `Outputs`, `Inputs`, `Profiles`, `Quick actions`), `40px` rows, concentric active highlight (`r_inner = 14 - 6 = 8px`), monochrome icons, bare right-aligned shortcuts (`Ctrl+Shift+M`, `Alt+F1`).
5. **View 5 — First-Run Onboarding Overlay (`--demo --onboarding`)**:
   - Compact 3-step floating glass sheet: (1) Zero-Driver instant scan, (2) BT A2DP HFP Guard setup, (3) Optional Tier 1 Signed Virtual Cable detection for full `Sone Virtual Speaker` / `Sone Virtual Mic`.

---

## 8. Verification & Acceptance Criteria

All 5 gates MUST pass before completion:

1. **Layer, Invariant & Branding Gate**:
   ```powershell
   python scripts/check_sone_layers.py
   ```
   Must report `PASS ... 0 violations` (L0–L4 DAG, no nested `Vec[Vec]`, no `String +=` in loops, LF-only, zero `Kova` brand leakage).
2. **C11 Native Audio/DSP/Sync Unit Tests**:
   ```powershell
   .\scripts\build.ps1 -TestC
   ```
   Must verify: SPSC lock-free ring buffer wrap/full/empty/data integrity, PID + ±0.5% fractional ASRC convergence under simulated ±250 ppm clock drift without underruns, Virtual Mic DSP soft-mute click-free ramp + noise gate open/close + gain dB accuracy, COM endpoint enumeration smoke test, and `sone_vad_shm.h` layout assertions.
3. **Kova Core, Routing & B/S Remote Tests**:
   ```powershell
   .\scripts\build.ps1 -TestKova
   ```
   Must verify: 3-tier bus detection & fallback, decoupled Mic/Speaker lock, BT HFP Guard intervention, Profile save/load/apply, **0-JSON Native Direct proof** (`direct_calls > 0`, `http_calls == 0`, `json_encode_bytes == 0`, `json_decode_bytes == 0`), and live loopback `sone serve` 6-digit pairing + RBAC Listener A/B independent sync offset/volume control + SSE delta stream!
4. **Release Build & 0 External DLLs Proof**:
   ```powershell
   .\scripts\build.ps1 -AppOnly -VerifyZeroDll
   ```
   `dumpbin /dependents kova-out/bin/sone.exe` MUST list strictly Windows OS system DLLs only (**0 external DLLs**).
5. **Visual Craft Verification (4 High-Res `1440x900` PNGs)**:
   Capture and visually inspect all 4 PNGs (`shot_studio_1440x900.png`, `shot_sync_1440x900.png`, `shot_routing_1440x900.png`, `shot_popover_1440x900.png`) against the `C101–C108` De-AI-ify checklist + `--smoke` zero-idle-CPU verification.
