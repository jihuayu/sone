# Sone Virtual Audio Driver (`sone-vad`) — Tier 2 WaveRT Scaffold

An ultra-thin, zero-DSP Windows kernel WaveRT virtual audio driver providing native
**Sone Virtual Speaker** and **Sone Virtual Mic** endpoints backed by lock-free
shared-memory ring buffers (`sone_vad_shm.h`).

> **Status**: Tier 2 source scaffold. Out of the box, **Sone** uses Tier 0
> (Zero-Driver WASAPI Process Loopback) and auto-detects Tier 1 signed virtual
> audio cables (`VirtualDrivers/Virtual-Audio-Driver` / `VB-CABLE`). Tier 2 is
> designed for signed standalone builds with zero third-party driver installs.

## Shared-Memory Protocol (`sone_vad_shm.h`)

```
System Apps --> [Sone Virtual Speaker (WaveRT Render)]
                         |  write_idx (producer = kernel)
                         v
               Global\SoneVadSpeakerShm  (SONEVAD1, 128B header + float32 ring)
                         |  read_idx  (consumer = Sone user engine)
                         v
        [Sone C11 Sync Engine: Delay + PID + Fractional ASRC]
                         |
                         +--> Bluetooth Headphones A (MMCSS Pro Audio)
                         +--> Bluetooth Headphones B (MMCSS Pro Audio)

Physical Mic A/B --> [Sone C11 Mic DSP: Soft-Mute / Gain / Gate / Hot-Swap]
                         |  write_idx (producer = Sone user engine)
                         v
                 Global\SoneVadMicShm    (SONEVAD1, 128B header + float32 ring)
                         |  read_idx  (consumer = kernel)
                         v
           [Sone Virtual Mic (WaveRT Capture)] --> Zoom / Discord / OBS
```

### Header Layout Guarantees
- `SONE_VAD_SHM_MAGIC = 0x534F4E4556414431ULL` (`"SONEVAD1"`)
- `sizeof(SoneVadShmHeader) == 128` (2 cache lines, `_Static_assert`-checked)
- Cache line 0 (`0..63`): immutable format metadata + `active_flags` + `xrun_count` + `heartbeat_ns`
- Cache line 1 (`64..127`): hot SPSC `write_idx` / `read_idx` + diagnostic frame counters
- Payload (`128..`): power-of-2 interleaved IEEE float32 PCM ring (`48000 Hz`, `2 ch`, `16384` frames default)

## Building with WDK 11

Prerequisites:
- Visual Studio 2022 with C++ Desktop Workload
- Windows Driver Kit (WDK) for Windows 11 matching the installed Windows SDK (`10.0.26100.0`)

```powershell
# Compile as a KMDF/PortCls x64 driver against WDK headers and portcls.lib
# Include Microsoft SysVAD miniport base sources (Common, MiniportWaveRT, MiniportTopology)
# and link sone_vad.c with /D_KERNEL_MODE /W4 /WX
```

## Local Development Test-Signing

```powershell
# 1. Enable test-signing in an elevated prompt (requires reboot)
bcdedit /set testsigning on

# 2. Generate a local test certificate and sign the driver package
New-SelfSignedCertificate -Type CodeSigningCert -Subject "CN=Sone VAD Dev Test" -CertStoreLocation Cert:\CurrentUser\My
inf2cat /driver:. /os:10_X64
signtool sign /fd SHA256 /a /n "Sone VAD Dev Test" sone_vad.sys
signtool sign /fd SHA256 /a /n "Sone VAD Dev Test" sone_vad.cat

# 3. Install into Driver Store and create the root-enumerated device node
pnputil /add-driver sone_vad.inf /install
devcon install sone_vad.inf ROOT\SONEVAD
```

To uninstall during development:

```powershell
devcon remove ROOT\SONEVAD
pnputil /delete-driver sone_vad.inf /uninstall /force
```

## Production Signing (SignPath / WHQL Partner Center)

1. **Open-Source Signing (SignPath Foundation)** or **EV Code Signing Certificate**:
   - Configure reproducible MSBuild/WDK CI builds producing `sone_vad.sys`, `sone_vad.inf`, and `sone_vad.cat`.
   - Submit the artifact bundle for EV SHA-256 signing.
2. **Windows Hardware Dev Center (WHQL Attestation Signing)** — required for Secure Boot / Windows 11 without test-signing:
   - Register an EV certificate with Microsoft Partner Center Hardware Dashboard.
   - Package the driver into a `.cab` using `makecab`.
   - Submit for **Attestation Signing** (for initial releases) or run the **HLK (Hardware Lab Kit)** audio certification suite for full WHQL Logo signing.
   - Download the Microsoft-signed `.sys` + `.cat` bundle and ship it inside the Sone installer.
