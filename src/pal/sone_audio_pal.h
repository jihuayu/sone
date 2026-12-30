/*
 * Sone Native Audio PAL - Frozen C11 ABI Contract (v1)
 *
 * Implemented by `src/pal/{sone_audio_pal.c, sone_sync_engine.c, sone_mic_dsp.c, sone_win32_shell.c}`
 * Consumed by:
 *   1. C11 unit & DSP tests (`tests/test_sone_engine_c.c`) via typed C structs
 *   2. Kova L0 FFI (`x/sone/pal/audio_ffi.kova`) via flat scalar + TSV bridge functions
 *
 * Realtime invariants (Audio callback / MMCSS `Pro Audio` threads):
 *   - ZERO heap allocations (malloc/calloc/free)
 *   - ZERO mutexes / blocking syscalls / COM calls on audio threads
 *   - Lock-free SPSC ring buffers (`_Atomic uint32_t`) + atomic parameter snapshots
 *   - Event-driven `IMMNotificationClient` wakeups -> 0% idle CPU when UI hidden / idle
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* Constants & Enumerations                                                   */
/* -------------------------------------------------------------------------- */

#define SONE_MAX_ID_LEN         128
#define SONE_MAX_NAME_LEN       128
#define SONE_MAX_ADAPTER_LEN     96
#define SONE_MAX_SYNC_TARGETS     4
#define SONE_MAX_ENDPOINTS       64
#define SONE_MAX_SESSIONS        64

/* Endpoint data flow */
typedef enum SoneFlow {
    SONE_FLOW_RENDER  = 0,  /* Speakers / Headphones / Virtual Speaker */
    SONE_FLOW_CAPTURE = 1,  /* Microphones / Virtual Mic */
    SONE_FLOW_ALL     = 2,
} SoneFlow;

/* Endpoint role bitmask for IPolicyConfig */
typedef enum SoneRoleMask {
    SONE_ROLE_CONSOLE        = 1 << 0,
    SONE_ROLE_MULTIMEDIA     = 1 << 1,
    SONE_ROLE_COMMUNICATIONS = 1 << 2,
    SONE_ROLE_DEFAULT_ALL    = (1 << 0) | (1 << 1),
    SONE_ROLE_ALL            = (1 << 0) | (1 << 1) | (1 << 2),
} SoneRoleMask;

/* Endpoint transport classification */
typedef enum SoneTransport {
    SONE_TRANSPORT_OTHER          = 0,
    SONE_TRANSPORT_USB            = 1,
    SONE_TRANSPORT_BLUETOOTH_A2DP = 2,
    SONE_TRANSPORT_BLUETOOTH_HFP  = 3,
    SONE_TRANSPORT_HDMI_DP        = 4,
    SONE_TRANSPORT_ANALOG         = 5,
    SONE_TRANSPORT_VIRTUAL_SYSVAD = 6,
    SONE_TRANSPORT_VIRTUAL_VBCABLE = 7,
    SONE_TRANSPORT_VIRTUAL_SONE   = 8,
} SoneTransport;

/* 3-Tier Virtual Bus Backend */
typedef enum SoneBusTier {
    SONE_BUS_TIER0_LOOPBACK     = 0,  /* Zero-Driver WASAPI Process Loopback (exclude self PID) */
    SONE_BUS_TIER1_SIGNED_CABLE = 1,  /* Signed Virtual-Audio-Driver / VB-CABLE dumb PCM pipe */
    SONE_BUS_TIER2_SONE_VAD     = 2,  /* Native Sone SysVAD WaveRT zero-copy SHM driver */
} SoneBusTier;

/* Event kinds pushed by IMMNotificationClient / hotkeys / tray */
typedef enum SoneEventKind {
    SONE_EV_NONE            = 0,
    SONE_EV_DEVICE_ADDED    = 1,
    SONE_EV_DEVICE_REMOVED  = 2,
    SONE_EV_DEVICE_STATE    = 3,
    SONE_EV_DEFAULT_CHANGED = 4,
    SONE_EV_PROPERTY_CHANGE = 5,
    SONE_EV_HOTKEY          = 6,
    SONE_EV_TRAY_ACTION     = 7,
    SONE_EV_HFP_GUARD_TRIP  = 8,
} SoneEventKind;

/* Global hotkey action IDs */
typedef enum SoneHotkeyAction {
    SONE_HK_NONE            = 0,
    SONE_HK_CYCLE_MIC       = 1,
    SONE_HK_GLOBAL_MUTE     = 2,
    SONE_HK_CYCLE_SPEAKER   = 3,
    SONE_HK_TOGGLE_SYNC     = 4,
    SONE_HK_QUICK_POPOVER   = 5,
} SoneHotkeyAction;

/* Chime audio cue kinds (synthesized in memory, 0 external assets) */
typedef enum SoneChimeKind {
    SONE_CHIME_MUTE_ON      = 0,
    SONE_CHIME_MUTE_OFF     = 1,
    SONE_CHIME_MIC_SWAP     = 2,
    SONE_CHIME_PROFILE      = 3,
} SoneChimeKind;

/* System tray action IDs */
typedef enum SoneTrayAction {
    SONE_TRAY_NONE          = 0,
    SONE_TRAY_LEFT_CLICK    = 1,  /* Toggle Tray Quick-Switch Popover */
    SONE_TRAY_RIGHT_CLICK   = 2,  /* Context menu / show main window */
    SONE_TRAY_DOUBLE_CLICK  = 3,  /* Restore & focus main window */
    SONE_TRAY_QUIT          = 4,
} SoneTrayAction;

/* -------------------------------------------------------------------------- */
/* Flat C11 Data Transfer Structs (POD)                                       */
/* -------------------------------------------------------------------------- */

typedef struct SoneEndpointInfo {
    char     id[SONE_MAX_ID_LEN];
    char     name[SONE_MAX_NAME_LEN];
    char     adapter[SONE_MAX_ADAPTER_LEN];
    int32_t  flow;                  /* SoneFlow */
    int32_t  state;                 /* 1=Active, 2=Disabled, 4=NotPresent, 8=Unplugged */
    int32_t  transport;             /* SoneTransport */
    bool     is_default_console;
    bool     is_default_multimedia;
    bool     is_default_comms;
    bool     is_bluetooth;
    bool     is_hfp_profile;
    bool     is_virtual_cable;
    float    volume_scalar;         /* 0.0 .. 1.0 */
    bool     muted;
    uint32_t sample_rate;           /* e.g. 48000 */
    uint16_t channels;              /* e.g. 2 */
    uint16_t reserved;
} SoneEndpointInfo;

typedef struct SoneAudioSessionInfo {
    uint32_t pid;
    char     process_name[96];
    char     display_name[SONE_MAX_NAME_LEN];
    char     render_endpoint_id[SONE_MAX_ID_LEN];
    char     capture_endpoint_id[SONE_MAX_ID_LEN];
    float    volume_scalar;
    bool     muted;
    float    peak_level;            /* 0.0 .. 1.0 */
    bool     is_active;
    bool     is_system_sounds;
} SoneAudioSessionInfo;

typedef struct SoneBtHfpStatus {
    bool     guard_enabled;
    bool     bt_a2dp_active;
    bool     bt_hfp_detected;
    bool     hfp_protected;         /* true when desk mic locked as default comms -> A2DP preserved */
    char     bt_device_name[SONE_MAX_NAME_LEN];
    char     preferred_mic_id[SONE_MAX_ID_LEN];
    uint32_t interventions;
} SoneBtHfpStatus;

typedef struct SoneBusBackendInfo {
    int32_t  detected_tier;         /* Highest available SoneBusTier */
    int32_t  active_tier;           /* Currently selected SoneBusTier */
    char     driver_name[96];       /* e.g. "WASAPI Loopback", "Virtual-Audio-Driver", "VB-CABLE", "Sone VAD" */
    char     virtual_speaker_id[SONE_MAX_ID_LEN];
    char     virtual_mic_id[SONE_MAX_ID_LEN];
    bool     tier1_available;
    bool     tier2_available;
    bool     shm_connected;
    char     status_text[128];
} SoneBusBackendInfo;

typedef struct SoneOutputTargetConfig {
    char     endpoint_id[SONE_MAX_ID_LEN];
    bool     enabled;
    float    gain_scalar;           /* 0.0 .. 1.5 */
    bool     muted;
    float    delay_ms;              /* 0.0 .. 400.0 ms static latency offset */
    bool     asrc_enabled;          /* Hardware clock-drift PID + fractional ASRC */
} SoneOutputTargetConfig;

typedef struct SoneOutputTargetStats {
    char     endpoint_id[SONE_MAX_ID_LEN];
    bool     active;
    float    delay_ms;
    float    measured_drift_ppm;    /* Estimated clock drift in ppm (e.g. -12.4) */
    float    asrc_ratio;            /* 0.995 .. 1.005 (+/- 0.5% micro-adjustment) */
    float    buffer_fill_pct;       /* 0.0 .. 100.0 */
    uint64_t underruns;
    uint64_t overruns;
    float    peak_dbfs;             /* -120.0 .. 0.0 */
    uint32_t callback_us_p99;       /* Audio thread callback latency p99 in microseconds */
} SoneOutputTargetStats;

typedef struct SoneMicDspConfig {
    char     active_source_id[SONE_MAX_ID_LEN];
    char     secondary_source_id[SONE_MAX_ID_LEN];
    float    secondary_mix_gain;    /* 0.0 .. 1.0 */
    char     virtual_mic_sink_id[SONE_MAX_ID_LEN];
    float    gain_db;               /* -24.0 .. +24.0 dB */
    bool     soft_muted;            /* Click-free cosine/linear ramp mute */
    bool     noise_gate_enabled;
    float    gate_threshold_db;     /* -80.0 .. 0.0 dB */
    float    gate_attack_ms;        /* 1.0 .. 100.0 ms */
    float    gate_release_ms;       /* 10.0 .. 500.0 ms */
    bool     sidetone_enabled;
    float    sidetone_gain;         /* 0.0 .. 1.0 */
    char     sidetone_output_id[SONE_MAX_ID_LEN];
} SoneMicDspConfig;

typedef struct SoneMicDspStats {
    bool     running;
    float    input_dbfs;            /* -120.0 .. 0.0 */
    float    output_dbfs;           /* -120.0 .. 0.0 */
    bool     gate_open;
    float    gate_gain_linear;      /* 0.0 .. 1.0 */
    float    soft_mute_gain;        /* 0.0 .. 1.0 */
    uint32_t hot_swap_count;
    uint64_t xruns;
} SoneMicDspStats;

typedef struct SoneAudioEvent {
    int32_t  kind;                  /* SoneEventKind */
    int32_t  arg_i32;               /* HotkeyAction / TrayAction / Flow */
    char     endpoint_id[SONE_MAX_ID_LEN];
} SoneAudioEvent;

/* -------------------------------------------------------------------------- */
/* Core C11 PAL API (Typed Structs - Used Directly by C11 Unit Tests)         */
/* -------------------------------------------------------------------------- */

/* Lifecycle & event-driven wakeup (0% idle CPU) */
int32_t  sone_pal_init(uint32_t flags);
void     sone_pal_shutdown(void);
void     sone_pal_register_wake_hwnd(uintptr_t hwnd, uint32_t wm_msg);
uint64_t sone_pal_device_generation(void);
uint32_t sone_pal_poll_events(SoneAudioEvent *out_events, uint32_t max_events);

/* Hardware endpoint management (IMMDeviceEnumerator + IPolicyConfig + EndpointVolume) */
int32_t  sone_pal_enum_endpoints(int32_t flow_filter, SoneEndpointInfo *out_buf, uint32_t cap);
int32_t  sone_pal_set_default_endpoint(const char *endpoint_id, int32_t role_mask);
int32_t  sone_pal_set_endpoint_volume(const char *endpoint_id, float scalar_0_1);
int32_t  sone_pal_set_endpoint_mute(const char *endpoint_id, bool muted);
int32_t  sone_pal_get_endpoint_volume_mute(const char *endpoint_id, float *out_vol, bool *out_muted);

/* On-demand live dBFS peak metering (paused when UI hidden -> 0% idle CPU) */
void     sone_pal_metering_set_enabled(bool enabled);
bool     sone_pal_metering_is_enabled(void);
int32_t  sone_pal_get_endpoint_peak(const char *endpoint_id, float *out_l, float *out_r, float *out_dbfs);

/* Bluetooth HFP Auto-Protection */
int32_t  sone_pal_bt_hfp_guard_set(bool enabled, const char *preferred_desk_mic_id);
int32_t  sone_pal_bt_hfp_guard_status(SoneBtHfpStatus *out_status);

/* Per-App Audio Routing (IAudioSessionManager2 + IAudioPolicyConfigFactory) */
int32_t  sone_pal_enum_app_sessions(SoneAudioSessionInfo *out_buf, uint32_t cap);
int32_t  sone_pal_set_app_volume(uint32_t pid, float scalar_0_1, bool muted);
int32_t  sone_pal_set_app_routing(uint32_t pid, int32_t flow, const char *endpoint_id);

/* 3-Tier Virtual Bus Backend */
int32_t  sone_pal_bus_probe(SoneBusBackendInfo *out_info);
int32_t  sone_pal_bus_set_tier(int32_t tier);

/* Dual-Bluetooth Simultaneous Sync Engine (MMCSS Pro Audio, SPSC, PID + Fractional ASRC) */
int32_t  sone_pal_sync_start(
    int32_t tier,
    const char *source_endpoint_id,
    const SoneOutputTargetConfig *targets,
    uint32_t target_count
);
void     sone_pal_sync_stop(void);
int32_t  sone_pal_sync_update_target(uint32_t slot_idx, const SoneOutputTargetConfig *cfg);
int32_t  sone_pal_sync_get_stats(SoneOutputTargetStats *out_stats, uint32_t max_slots, bool *out_running);

/* Interactive Pulse/Tick Sync Calibration */
int32_t  sone_pal_calib_pulse_start(uint32_t bpm, float pulse_gain, uint32_t target_mask);
void     sone_pal_calib_pulse_stop(void);

/* Virtual Mic Hot-Swap & DSP Chain */
int32_t  sone_pal_mic_bus_start(const SoneMicDspConfig *cfg);
void     sone_pal_mic_bus_stop(void);
int32_t  sone_pal_mic_bus_update(const SoneMicDspConfig *cfg);
int32_t  sone_pal_mic_bus_get_stats(SoneMicDspStats *out_stats);

/* Global Hotkeys, Synthesized Chimes, System Tray & Persistence Utilities */
int32_t  sone_pal_hotkey_register(int32_t action_id, uint32_t modifiers, uint32_t vk);
void     sone_pal_hotkey_unregister_all(void);
int32_t  sone_pal_hotkey_poll(void);
void     sone_pal_play_chime(int32_t kind);

int32_t  sone_pal_tray_init(uintptr_t hwnd, const char *tooltip_utf8);
void     sone_pal_tray_update(const char *tooltip_utf8, bool mic_muted, bool sync_active);
void     sone_pal_tray_remove(void);
int32_t  sone_pal_tray_poll_action(void);

char    *sone_pal_os_locale(size_t *out_len);
char    *sone_pal_app_data_dir(size_t *out_len);
char    *sone_pal_file_read(const char *path_utf8, size_t *out_len);
bool     sone_pal_file_write_atomic(const char *path_utf8, const char *data, size_t n);
bool     sone_pal_file_exists(const char *path_utf8);
uint64_t sone_pal_monotonic_ns(void);
int64_t  sone_pal_unix_now_s(void);
bool     sone_pal_random_bytes(uint8_t *out, size_t n);
void     sone_pal_free(void *p);

/* -------------------------------------------------------------------------- */
/* Pure DSP / SPSC Testable Primitives (Implemented in sone_sync_engine.c &   */
/* sone_mic_dsp.c - Exercised directly by tests/test_sone_engine_c.c)         */
/* -------------------------------------------------------------------------- */

/* Lock-free stereo float32 SPSC ring buffer (capacity MUST be power-of-2 frames) */
typedef struct SoneSpscRing SoneSpscRing;

SoneSpscRing *sone_spsc_create(uint32_t capacity_frames, uint16_t channels);
void          sone_spsc_destroy(SoneSpscRing *r);
void          sone_spsc_reset(SoneSpscRing *r);
uint32_t      sone_spsc_write(SoneSpscRing *r, const float *interleaved, uint32_t frames);
uint32_t      sone_spsc_read(SoneSpscRing *r, float *interleaved, uint32_t frames);
uint32_t      sone_spsc_available_read(const SoneSpscRing *r);
uint32_t      sone_spsc_available_write(const SoneSpscRing *r);

/* Fractional ASRC + PID drift controller (bounded to [0.995, 1.005] = +/-0.5%) */
typedef struct SoneAsrcPid {
    double target_fill_frames;
    double kp;
    double ki;
    double kd;
    double integral;
    double prev_error;
    double ratio;          /* Current resampling ratio (1.0 = nominal) */
    double phase;          /* Fractional read phase [0.0, 1.0) */
    float  prev_l;
    float  prev_r;
} SoneAsrcPid;

void     sone_asrc_pid_init(SoneAsrcPid *st, double target_fill_frames);
double   sone_asrc_pid_update(SoneAsrcPid *st, double current_fill_frames, double dt_sec);
uint32_t sone_asrc_process_stereo(
    SoneAsrcPid *st,
    const float *in_lr,
    uint32_t in_frames,
    float *out_lr,
    uint32_t out_frames,
    uint32_t *out_consumed
);

/* Virtual Mic DSP block processor (soft-mute cosine ramp, gain, noise gate) */
typedef struct SoneMicDspState {
    uint32_t sample_rate;
    float    gain_linear;
    float    target_gain_linear;
    float    mute_gain;         /* Smooth ramp 0.0 <-> 1.0 */
    float    gate_env;          /* Envelope follower */
    float    gate_gain;         /* Current gate gain 0.0 .. 1.0 */
    float    gate_thresh_lin;
    float    gate_attack_coeff;
    float    gate_release_coeff;
    bool     gate_enabled;
    bool     soft_muted;
    bool     gate_open;
    float    last_input_dbfs;
    float    last_output_dbfs;
} SoneMicDspState;

void     sone_mic_dsp_init(SoneMicDspState *st, uint32_t sample_rate);
void     sone_mic_dsp_configure(
    SoneMicDspState *st,
    float gain_db,
    bool soft_muted,
    bool gate_enabled,
    float gate_threshold_db,
    float gate_attack_ms,
    float gate_release_ms
);
void     sone_mic_dsp_process_stereo(SoneMicDspState *st, float *interleaved_lr, uint32_t frames);

/* -------------------------------------------------------------------------- */
/* Flat Kova FFI Bridge (UTF-8 TSV / Scaled-Int Encoding, Zero Struct ABI     */
/* Drift; All Returned `char*` Buffers Must Be Freed via `sone_pal_free`)     */
/* -------------------------------------------------------------------------- */

/*
 * TSV Row Format - `sone_ffi_enum_endpoints_tsv(flow_filter, &out_len)`:
 *   Each line (`\n`-terminated, tabs escaped as spaces):
 *   id \t name \t adapter \t flow \t state \t transport \t
 *   def_console(0/1) \t def_mm(0/1) \t def_comms(0/1) \t
 *   is_bt(0/1) \t is_hfp(0/1) \t is_virt(0/1) \t
 *   vol_milli(0..1000) \t muted(0/1) \t sample_rate \t channels
 */
char    *sone_ffi_enum_endpoints_tsv(int32_t flow_filter, size_t *out_len);

/*
 * TSV Row Format - `sone_ffi_enum_sessions_tsv(&out_len)`:
 *   pid \t process_name \t display_name \t render_ep_id \t capture_ep_id \t
 *   vol_milli(0..1000) \t muted(0/1) \t peak_milli(0..1000) \t
 *   is_active(0/1) \t is_system(0/1)
 */
char    *sone_ffi_enum_sessions_tsv(size_t *out_len);

/*
 * Single-Line TSV - `sone_ffi_bus_probe_tsv(&out_len)`:
 *   detected_tier \t active_tier \t driver_name \t virtual_speaker_id \t
 *   virtual_mic_id \t tier1_avail(0/1) \t tier2_avail(0/1) \t
 *   shm_conn(0/1) \t status_text
 */
char    *sone_ffi_bus_probe_tsv(size_t *out_len);

/*
 * Single-Line TSV - `sone_ffi_bt_hfp_status_tsv(&out_len)`:
 *   guard_enabled(0/1) \t bt_a2dp_active(0/1) \t bt_hfp_detected(0/1) \t
 *   hfp_protected(0/1) \t bt_device_name \t preferred_mic_id \t interventions
 */
char    *sone_ffi_bt_hfp_status_tsv(size_t *out_len);

/*
 * Peak helper returning scaled ints (peak_l_milli, peak_r_milli, dbfs_centi).
 */
int32_t  sone_ffi_get_endpoint_peak_i32(
    const char *endpoint_id,
    int32_t *out_l_milli,
    int32_t *out_r_milli,
    int32_t *out_dbfs_centi
);

/*
 * Sync start / live slot update / TSV stats:
 *   `targets_tsv` lines: endpoint_id \t enabled(0/1) \t gain_milli(0..1500) \t muted(0/1) \t delay_tenth_ms(0..4000) \t asrc(0/1)
 */
int32_t  sone_ffi_sync_start_tsv(int32_t tier, const char *source_endpoint_id, const char *targets_tsv);
int32_t  sone_ffi_sync_update_slot(
    uint32_t slot_idx,
    const char *endpoint_id,
    bool enabled,
    int32_t gain_milli,
    bool muted,
    int32_t delay_tenth_ms,
    bool asrc_enabled
);

/*
 * TSV Row Format - `sone_ffi_sync_stats_tsv(&out_running, &out_len)`:
 *   endpoint_id \t active(0/1) \t delay_tenth_ms \t drift_centi_ppm \t
 *   asrc_ppm_offset \t fill_permille(0..1000) \t underruns \t overruns \t
 *   peak_dbfs_centi \t callback_us_p99
 */
char    *sone_ffi_sync_stats_tsv(int32_t *out_running, size_t *out_len);

/*
 * Virtual Mic Bus start/update via scalar params + TSV stats:
 */
int32_t  sone_ffi_mic_bus_apply(
    bool start_if_stopped,
    const char *active_source_id,
    const char *secondary_source_id,
    int32_t secondary_mix_milli,
    const char *virtual_mic_sink_id,
    int32_t gain_tenth_db,
    bool soft_muted,
    bool noise_gate_enabled,
    int32_t gate_threshold_tenth_db,
    int32_t gate_attack_ms,
    int32_t gate_release_ms,
    bool sidetone_enabled,
    int32_t sidetone_gain_milli,
    const char *sidetone_output_id
);

/*
 * Single-Line TSV - `sone_ffi_mic_bus_stats_tsv(&out_len)`:
 *   running(0/1) \t input_dbfs_centi \t output_dbfs_centi \t gate_open(0/1) \t
 *   gate_gain_milli \t soft_mute_milli \t hot_swap_count \t xruns
 */
char    *sone_ffi_mic_bus_stats_tsv(size_t *out_len);

/*
 * Poll pending event queue as TSV lines:
 *   kind \t arg_i32 \t endpoint_id
 */
char    *sone_ffi_poll_events_tsv(size_t *out_len);

#ifdef __cplusplus
}
#endif
