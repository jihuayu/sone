/*
 * Sone Real-Time Dual-Bluetooth Sync Engine (C11, MMCSS Pro Audio)
 *
 * Implements:
 *   - Lock-free stereo float32 SPSC ring buffer (`SoneSpscRing`)
 *   - Watermark PID + +/-0.5% fractional linear ASRC (`SoneAsrcPid`)
 *   - Tier 0 WASAPI Process Loopback (EXCLUDE_TARGET_PROCESS_TREE excluding self PID)
 *     with automatic fallback to standard WASAPI Loopback on older Windows builds
 *   - Tier 1 Signed Virtual Cable capture intake
 *   - Tier 2 Sone VAD WaveRT shared-memory intake (`Global\SoneVadSpeakerShm`)
 *   - Per-output 0..400ms delay line, gain/mute scaling, and pulse/tick calibration
 */
#define _CRT_SECURE_NO_WARNINGS

#include "sone_audio_pal.h"
#include "sone_vad_shm.h"

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <avrt.h>
#include <mmreg.h>

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* -------------------------------------------------------------------------- */
/* Local GUIDs & Cross-TU Helpers                                             */
/* -------------------------------------------------------------------------- */

static const CLSID SONE_SYNC_CLSID_MMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
};
static const IID SONE_SYNC_IID_IMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
};
static const IID SONE_SYNC_IID_IAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 }
};
static const IID SONE_SYNC_IID_IAudioRenderClient = {
    0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 }
};
static const IID SONE_SYNC_IID_IAudioCaptureClient = {
    0xc8adbd64, 0xe71e, 0x48a0, { 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17 }
};
static const IID SONE_SYNC_IID_IAudioClock = {
    0xcd63314f, 0x3fba, 0x4a1b, { 0x81, 0x2c, 0xef, 0x96, 0x35, 0x87, 0x28, 0xe7 }
};
static const IID SONE_SYNC_IID_IActivateCompletion = {
    0x41d949ab, 0x9862, 0x444a, { 0x80, 0xf6, 0xc2, 0x61, 0x33, 0x4d, 0xa5, 0xeb }
};
static const IID SONE_SYNC_IID_IAgileObject = {
    0x94ea2b94, 0xe9cc, 0x49e0, { 0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90 }
};

extern void sone_pal_internal_com_ensure(void);
extern int  sone_pal_internal_utf8_to_wide(const char *utf8, wchar_t *out, size_t cap);

static void sone_sync_copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* -------------------------------------------------------------------------- */
/* Lock-Free Stereo/Multi-Channel SPSC Ring Buffer                            */
/* -------------------------------------------------------------------------- */

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable: 4324)
#endif
struct SoneSpscRing {
    uint32_t capacity_frames;
    uint32_t mask;
    uint16_t channels;
    uint16_t reserved;
    float   *buffer;
    _Alignas(64) _Atomic uint32_t write_pos;
    _Alignas(64) _Atomic uint32_t read_pos;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

static bool sone_is_pow2(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

SoneSpscRing *sone_spsc_create(uint32_t capacity_frames, uint16_t channels) {
    if (!sone_is_pow2(capacity_frames) || channels == 0) {
        return NULL;
    }
    SoneSpscRing *r = (SoneSpscRing *)_aligned_malloc(sizeof(SoneSpscRing), 64);
    if (!r) {
        return NULL;
    }
    memset(r, 0, sizeof(*r));
    r->buffer = (float *)calloc((size_t)capacity_frames * (size_t)channels, sizeof(float));
    if (!r->buffer) {
        _aligned_free(r);
        return NULL;
    }
    r->capacity_frames = capacity_frames;
    r->mask = capacity_frames - 1u;
    r->channels = channels;
    atomic_init(&r->write_pos, 0u);
    atomic_init(&r->read_pos, 0u);
    return r;
}

void sone_spsc_destroy(SoneSpscRing *r) {
    if (!r) return;
    free(r->buffer);
    _aligned_free(r);
}

void sone_spsc_reset(SoneSpscRing *r) {
    if (!r) return;
    atomic_store_explicit(&r->write_pos, 0u, memory_order_release);
    atomic_store_explicit(&r->read_pos, 0u, memory_order_release);
}

uint32_t sone_spsc_available_read(const SoneSpscRing *r) {
    if (!r) return 0u;
    uint32_t w = atomic_load_explicit(&r->write_pos, memory_order_acquire);
    uint32_t rd = atomic_load_explicit(&r->read_pos, memory_order_relaxed);
    return w - rd;
}

uint32_t sone_spsc_available_write(const SoneSpscRing *r) {
    if (!r) return 0u;
    uint32_t w = atomic_load_explicit(&r->write_pos, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&r->read_pos, memory_order_acquire);
    return r->capacity_frames - (w - rd);
}

uint32_t sone_spsc_write(SoneSpscRing *r, const float *interleaved, uint32_t frames) {
    if (!r || !interleaved || frames == 0u) {
        return 0u;
    }
    uint32_t w = atomic_load_explicit(&r->write_pos, memory_order_relaxed);
    uint32_t rd = atomic_load_explicit(&r->read_pos, memory_order_acquire);
    uint32_t avail = r->capacity_frames - (w - rd);
    uint32_t to_write = (frames <= avail) ? frames : avail;
    if (to_write == 0u) {
        return 0u;
    }

    uint32_t start = w & r->mask;
    uint32_t first = r->capacity_frames - start;
    if (first > to_write) first = to_write;
    size_t ch = (size_t)r->channels;
    memcpy(r->buffer + (size_t)start * ch, interleaved, (size_t)first * ch * sizeof(float));
    if (to_write > first) {
        memcpy(r->buffer, interleaved + (size_t)first * ch, (size_t)(to_write - first) * ch * sizeof(float));
    }
    atomic_store_explicit(&r->write_pos, w + to_write, memory_order_release);
    return to_write;
}

uint32_t sone_spsc_read(SoneSpscRing *r, float *interleaved, uint32_t frames) {
    if (!r || !interleaved || frames == 0u) {
        return 0u;
    }
    uint32_t rd = atomic_load_explicit(&r->read_pos, memory_order_relaxed);
    uint32_t w = atomic_load_explicit(&r->write_pos, memory_order_acquire);
    uint32_t avail = w - rd;
    uint32_t to_read = (frames <= avail) ? frames : avail;
    if (to_read == 0u) {
        return 0u;
    }

    uint32_t start = rd & r->mask;
    uint32_t first = r->capacity_frames - start;
    if (first > to_read) first = to_read;
    size_t ch = (size_t)r->channels;
    memcpy(interleaved, r->buffer + (size_t)start * ch, (size_t)first * ch * sizeof(float));
    if (to_read > first) {
        memcpy(interleaved + (size_t)first * ch, r->buffer, (size_t)(to_read - first) * ch * sizeof(float));
    }
    atomic_store_explicit(&r->read_pos, rd + to_read, memory_order_release);
    return to_read;
}

/* -------------------------------------------------------------------------- */
/* PID Watermark Drift Controller + Fractional Stereo ASRC (+/- 0.5%)         */
/* -------------------------------------------------------------------------- */

#define SONE_ASRC_MIN_RATIO 0.995
#define SONE_ASRC_MAX_RATIO 1.005
#define SONE_ASRC_MAX_DELTA 0.005

void sone_asrc_pid_init(SoneAsrcPid *st, double target_fill_frames) {
    if (!st) return;
    st->target_fill_frames = target_fill_frames;
    /* Critically damped tuning for 48 kHz Bluetooth oscillator drift (+/-500 ppm) */
    st->kp = 0.000012;
    st->ki = 0.0000015;
    st->kd = 0.0000005;
    st->integral = 0.0;
    st->prev_error = 0.0;
    st->ratio = 1.0;
    st->phase = 0.0;
    st->prev_l = 0.0f;
    st->prev_r = 0.0f;
}

double sone_asrc_pid_update(SoneAsrcPid *st, double current_fill_frames, double dt_sec) {
    if (!st) return 1.0;
    if (dt_sec <= 0.0 || dt_sec > 1.0) {
        dt_sec = 0.01;
    }
    double err = current_fill_frames - st->target_fill_frames;
    st->integral += err * dt_sec;

    /* Anti-windup clamp matching +/-0.5% actuator authority */
    double max_i = (st->ki > 0.0) ? (SONE_ASRC_MAX_DELTA / st->ki) : 0.0;
    if (st->integral > max_i) st->integral = max_i;
    if (st->integral < -max_i) st->integral = -max_i;

    double deriv = (err - st->prev_error) / dt_sec;
    st->prev_error = err;

    double delta = st->kp * err + st->ki * st->integral + st->kd * deriv;
    if (delta > SONE_ASRC_MAX_DELTA) delta = SONE_ASRC_MAX_DELTA;
    if (delta < -SONE_ASRC_MAX_DELTA) delta = -SONE_ASRC_MAX_DELTA;

    st->ratio = 1.0 + delta;
    if (st->ratio < SONE_ASRC_MIN_RATIO) st->ratio = SONE_ASRC_MIN_RATIO;
    if (st->ratio > SONE_ASRC_MAX_RATIO) st->ratio = SONE_ASRC_MAX_RATIO;
    return st->ratio;
}

uint32_t sone_asrc_process_stereo(
    SoneAsrcPid *st,
    const float *in_lr,
    uint32_t in_frames,
    float *out_lr,
    uint32_t out_frames,
    uint32_t *out_consumed
) {
    if (out_consumed) *out_consumed = 0u;
    if (!st || !in_lr || !out_lr || in_frames == 0u || out_frames == 0u) {
        return 0u;
    }

    double ratio = st->ratio;
    if (ratio < SONE_ASRC_MIN_RATIO) ratio = SONE_ASRC_MIN_RATIO;
    if (ratio > SONE_ASRC_MAX_RATIO) ratio = SONE_ASRC_MAX_RATIO;

    double pos = st->phase;
    uint32_t produced = 0u;

    for (uint32_t o = 0u; o < out_frames; ++o) {
        uint32_t i0 = (uint32_t)pos;
        double frac = pos - (double)i0;
        if (i0 >= in_frames) {
            break;
        }
        if (i0 + 1u >= in_frames && frac > 1e-9) {
            break;
        }
        float l0 = in_lr[i0 * 2u];
        float r0 = in_lr[i0 * 2u + 1u];
        float l1 = (i0 + 1u < in_frames) ? in_lr[(i0 + 1u) * 2u] : l0;
        float r1 = (i0 + 1u < in_frames) ? in_lr[(i0 + 1u) * 2u + 1u] : r0;
        float f = (float)frac;
        out_lr[o * 2u] = l0 + (l1 - l0) * f;
        out_lr[o * 2u + 1u] = r0 + (r1 - r0) * f;
        pos += ratio;
        produced++;
    }

    uint32_t consumed = (uint32_t)pos;
    if (consumed > in_frames) {
        consumed = in_frames;
    }
    if (consumed > 0u) {
        st->prev_l = in_lr[(consumed - 1u) * 2u];
        st->prev_r = in_lr[(consumed - 1u) * 2u + 1u];
    }
    st->phase = pos - (double)consumed;
    if (st->phase < 0.0) st->phase = 0.0;
    if (out_consumed) *out_consumed = consumed;
    return produced;
}

/* -------------------------------------------------------------------------- */
/* Real-Time Dual-BT Fan-Out Engine State                                     */
/* -------------------------------------------------------------------------- */

#define SONE_SYNC_RING_FRAMES 65536u  /* ~1.36s @ 48 kHz; holds 400ms delay + jitter */
#define SONE_SYNC_BASE_JITTER_MS 40.0
#define SONE_SYNC_SAMPLE_RATE 48000u

typedef struct SoneSyncSlot {
    char             endpoint_id[SONE_MAX_ID_LEN];
    SoneSpscRing    *ring;
    HANDLE           thread;
    _Atomic bool     active;
    _Atomic bool     enabled;
    _Atomic bool     muted;
    _Atomic bool     asrc_enabled;
    _Atomic int32_t  gain_milli;
    _Atomic int32_t  delay_tenth_ms;

    /* Telemetry (written by slot RT thread, read lock-free by UI) */
    _Atomic int32_t  drift_centi_ppm;
    _Atomic int32_t  asrc_ppm_offset;
    _Atomic int32_t  fill_permille;
    _Atomic int32_t  peak_dbfs_centi;
    _Atomic uint32_t callback_us_p99;
    _Atomic uint64_t underruns;
    _Atomic uint64_t overruns;
} SoneSyncSlot;

static _Atomic bool     g_sync_running     = false;
static _Atomic bool     g_sync_stop_flag   = false;
static _Atomic int32_t  g_sync_tier        = SONE_BUS_TIER0_LOOPBACK;
static char             g_sync_source_id[SONE_MAX_ID_LEN];
static HANDLE           g_capture_thread   = NULL;
static SoneSyncSlot     g_sync_slots[SONE_MAX_SYNC_TARGETS];
static SRWLOCK          g_sync_lock        = SRWLOCK_INIT;

/* Calibration pulse state (atomic, lock-free on audio thread) */
static _Atomic bool     g_calib_active     = false;
static _Atomic uint32_t g_calib_bpm        = 90u;
static _Atomic int32_t  g_calib_gain_milli = 500;
static _Atomic uint32_t g_calib_mask       = 0xFu;
static _Atomic uint64_t g_calib_sample_idx = 0u;

static void sone_inject_calib_pulse(float *buf_lr, uint32_t frames, uint32_t sr, uint64_t base_sample) {
    if (!atomic_load_explicit(&g_calib_active, memory_order_relaxed) || sr == 0u) {
        return;
    }
    uint32_t bpm = atomic_load_explicit(&g_calib_bpm, memory_order_relaxed);
    if (bpm < 30u) bpm = 30u;
    if (bpm > 240u) bpm = 240u;
    float gain = (float)atomic_load_explicit(&g_calib_gain_milli, memory_order_relaxed) * 0.001f;
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.0f) gain = 1.0f;

    uint64_t period = ((uint64_t)sr * 60u) / (uint64_t)bpm;
    uint64_t pulse_len = ((uint64_t)sr * 15u) / 1000u; /* 15 ms crisp click */
    if (period == 0u || pulse_len == 0u) return;

    for (uint32_t i = 0u; i < frames; ++i) {
        uint64_t pos = (base_sample + (uint64_t)i) % period;
        if (pos < pulse_len) {
            double t = (double)pos / (double)sr;
            double win = 0.5 * (1.0 - cos((2.0 * M_PI * (double)pos) / (double)pulse_len));
            float s = (float)(sin(2.0 * M_PI * 1200.0 * t) * win) * gain;
            float l = buf_lr[i * 2u] + s;
            float r = buf_lr[i * 2u + 1u] + s;
            if (l > 0.99f) l = 0.99f;
            if (l < -0.99f) l = -0.99f;
            if (r > 0.99f) r = 0.99f;
            if (r < -0.99f) r = -0.99f;
            buf_lr[i * 2u] = l;
            buf_lr[i * 2u + 1u] = r;
        }
    }
}

static void sone_fanout_frames(const float *buf_lr, uint32_t frames) {
    if (!buf_lr || frames == 0u) return;
    for (uint32_t s = 0u; s < SONE_MAX_SYNC_TARGETS; ++s) {
        SoneSyncSlot *slot = &g_sync_slots[s];
        if (!atomic_load_explicit(&slot->active, memory_order_acquire) || !slot->ring) {
            continue;
        }
        uint32_t wrote = sone_spsc_write(slot->ring, buf_lr, frames);
        if (wrote < frames) {
            atomic_fetch_add_explicit(&slot->overruns, (uint64_t)(frames - wrote), memory_order_relaxed);
        }
    }
}

/* -------------------------------------------------------------------------- */
/* IActivateAudioInterfaceCompletionHandler (Tier 0 Process Loopback)         */
/* -------------------------------------------------------------------------- */

typedef struct SoneActivateHandler {
    IActivateAudioInterfaceCompletionHandler iface;
    LONG     ref_count;
    HANDLE   event;
    HRESULT  activate_hr;
    IAudioClient *audio_client;
} SoneActivateHandler;

static HRESULT STDMETHODCALLTYPE sone_act_qi(
    IActivateAudioInterfaceCompletionHandler *self,
    REFIID riid,
    void **ppv
) {
    if (!ppv) return E_POINTER;
    if (IsEqualIID(riid, &IID_IUnknown) ||
        IsEqualIID(riid, &SONE_SYNC_IID_IActivateCompletion) ||
        IsEqualIID(riid, &SONE_SYNC_IID_IAgileObject)) {
        *ppv = self;
        IActivateAudioInterfaceCompletionHandler_AddRef(self);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE sone_act_addref(IActivateAudioInterfaceCompletionHandler *self) {
    SoneActivateHandler *h = (SoneActivateHandler *)self;
    return (ULONG)InterlockedIncrement(&h->ref_count);
}

static ULONG STDMETHODCALLTYPE sone_act_release(IActivateAudioInterfaceCompletionHandler *self) {
    SoneActivateHandler *h = (SoneActivateHandler *)self;
    LONG rc = InterlockedDecrement(&h->ref_count);
    if (rc == 0) {
        if (h->audio_client) IAudioClient_Release(h->audio_client);
        if (h->event) CloseHandle(h->event);
        free(h);
    }
    return (ULONG)rc;
}

static HRESULT STDMETHODCALLTYPE sone_act_completed(
    IActivateAudioInterfaceCompletionHandler *self,
    IActivateAudioInterfaceAsyncOperation *op
) {
    SoneActivateHandler *h = (SoneActivateHandler *)self;
    HRESULT hr_act = E_FAIL;
    IUnknown *unk = NULL;
    if (op && SUCCEEDED(IActivateAudioInterfaceAsyncOperation_GetActivateResult(op, &hr_act, &unk))) {
        h->activate_hr = hr_act;
        if (SUCCEEDED(hr_act) && unk) {
            IUnknown_QueryInterface(unk, &SONE_SYNC_IID_IAudioClient, (void **)&h->audio_client);
            IUnknown_Release(unk);
        }
    } else {
        h->activate_hr = E_FAIL;
    }
    SetEvent(h->event);
    return S_OK;
}

static const IActivateAudioInterfaceCompletionHandlerVtbl g_sone_act_vtbl = {
    sone_act_qi,
    sone_act_addref,
    sone_act_release,
    sone_act_completed
};

static IAudioClient *sone_open_process_loopback_client(WAVEFORMATEX *out_fmt) {
    SoneActivateHandler *handler = (SoneActivateHandler *)calloc(1, sizeof(SoneActivateHandler));
    if (!handler) return NULL;
    handler->iface.lpVtbl = (IActivateAudioInterfaceCompletionHandlerVtbl *)&g_sone_act_vtbl;
    handler->ref_count = 1;
    handler->event = CreateEventW(NULL, TRUE, FALSE, NULL);
    handler->activate_hr = E_FAIL;
    if (!handler->event) {
        free(handler);
        return NULL;
    }

    AUDIOCLIENT_ACTIVATION_PARAMS params;
    memset(&params, 0, sizeof(params));
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    params.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
    params.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT pv;
    memset(&pv, 0, sizeof(pv));
    pv.vt = VT_BLOB;
    pv.blob.cbSize = (ULONG)sizeof(params);
    pv.blob.pBlobData = (BYTE *)&params;

    IActivateAudioInterfaceAsyncOperation *op = NULL;
    HRESULT hr = ActivateAudioInterfaceAsync(
        VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
        &SONE_SYNC_IID_IAudioClient,
        &pv,
        &handler->iface,
        &op
    );
    if (FAILED(hr) || !op) {
        IActivateAudioInterfaceCompletionHandler_Release(&handler->iface);
        return NULL;
    }
    WaitForSingleObject(handler->event, 3000);
    IActivateAudioInterfaceAsyncOperation_Release(op);

    IAudioClient *client = NULL;
    if (SUCCEEDED(handler->activate_hr) && handler->audio_client) {
        client = handler->audio_client;
        handler->audio_client = NULL;
    }
    IActivateAudioInterfaceCompletionHandler_Release(&handler->iface);
    if (!client) {
        return NULL;
    }

    memset(out_fmt, 0, sizeof(*out_fmt));
    out_fmt->wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    out_fmt->nChannels = 2;
    out_fmt->nSamplesPerSec = SONE_SYNC_SAMPLE_RATE;
    out_fmt->wBitsPerSample = 32;
    out_fmt->nBlockAlign = 8;
    out_fmt->nAvgBytesPerSec = SONE_SYNC_SAMPLE_RATE * 8;

    hr = IAudioClient_Initialize(
        client,
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
        200000, /* 20 ms */
        0,
        out_fmt,
        NULL
    );
    if (FAILED(hr)) {
        IAudioClient_Release(client);
        return NULL;
    }
    return client;
}

static IAudioClient *sone_open_wasapi_capture_client(int32_t tier, const char *source_id, WAVEFORMATEX **out_mix, bool *out_free_mix) {
    *out_mix = NULL;
    *out_free_mix = false;

    if (tier == SONE_BUS_TIER0_LOOPBACK && (!source_id || source_id[0] == '\0')) {
        WAVEFORMATEX *pl_fmt = (WAVEFORMATEX *)calloc(1, sizeof(WAVEFORMATEX));
        if (pl_fmt) {
            IAudioClient *pl = sone_open_process_loopback_client(pl_fmt);
            if (pl) {
                *out_mix = pl_fmt;
                *out_free_mix = false;
                return pl;
            }
            free(pl_fmt);
        }
    }

    IMMDeviceEnumerator *en = NULL;
    if (FAILED(CoCreateInstance(
            &SONE_SYNC_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
            &SONE_SYNC_IID_IMMDeviceEnumerator, (void **)&en)) || !en) {
        return NULL;
    }

    IMMDevice *dev = NULL;
    if (source_id && source_id[0] != '\0') {
        wchar_t wid[SONE_MAX_ID_LEN];
        sone_pal_internal_utf8_to_wide(source_id, wid, SONE_MAX_ID_LEN);
        IMMDeviceEnumerator_GetDevice(en, wid, &dev);
    }
    if (!dev) {
        IMMDeviceEnumerator_GetDefaultAudioEndpoint(
            en,
            (tier == SONE_BUS_TIER1_SIGNED_CABLE) ? eCapture : eRender,
            eConsole,
            &dev
        );
    }
    IMMDeviceEnumerator_Release(en);
    if (!dev) return NULL;

    IAudioClient *client = NULL;
    HRESULT hr = IMMDevice_Activate(dev, &SONE_SYNC_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    IMMDevice_Release(dev);
    if (FAILED(hr) || !client) return NULL;

    WAVEFORMATEX *mix = NULL;
    if (FAILED(IAudioClient_GetMixFormat(client, &mix)) || !mix) {
        IAudioClient_Release(client);
        return NULL;
    }
    DWORD flags = (tier == SONE_BUS_TIER1_SIGNED_CABLE) ? 0u : AUDCLNT_STREAMFLAGS_LOOPBACK;
    hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, flags, 200000, 0, mix, NULL);
    if (FAILED(hr)) {
        /* Retry without loopback in case source_id was a capture endpoint */
        hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, 0u, 200000, 0, mix, NULL);
    }
    if (FAILED(hr)) {
        CoTaskMemFree(mix);
        IAudioClient_Release(client);
        return NULL;
    }
    *out_mix = mix;
    *out_free_mix = true;
    return client;
}

static DWORD WINAPI sone_capture_thread_proc(LPVOID arg) {
    (void)arg;
    sone_pal_internal_com_ensure();
    DWORD task_idx = 0;
    HANDLE h_mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

    int32_t tier = atomic_load_explicit(&g_sync_tier, memory_order_acquire);
    char src_id[SONE_MAX_ID_LEN];
    AcquireSRWLockShared(&g_sync_lock);
    sone_sync_copy_str(src_id, sizeof(src_id), g_sync_source_id);
    ReleaseSRWLockShared(&g_sync_lock);

    /* Tier 2: zero-copy shared memory intake from Sone VAD WaveRT driver */
    if (tier == SONE_BUS_TIER2_SONE_VAD) {
        HANDLE hMap = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, SONE_VAD_SPEAKER_SHM_NAME);
        SoneVadShmHeader *hdr = hMap ? (SoneVadShmHeader *)MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, 0) : NULL;
        if (hdr && hdr->magic == SONE_VAD_SHM_MAGIC && hdr->version == SONE_VAD_SHM_VERSION &&
            sone_vad_is_pow2(hdr->capacity_frames)) {
            float tmp[1024 * 2];
            uint32_t mask = hdr->capacity_frames - 1u;
            const float *pcm = sone_vad_shm_pcm_ptr(hdr);
            while (!atomic_load_explicit(&g_sync_stop_flag, memory_order_acquire)) {
                uint32_t avail = sone_vad_shm_available_read(hdr);
                if (avail == 0u) {
                    Sleep(2);
                    continue;
                }
                uint32_t take = (avail > 1024u) ? 1024u : avail;
                uint32_t rd = sone_vad_shm_load_u32(&hdr->read_idx);
                for (uint32_t i = 0u; i < take; ++i) {
                    uint32_t idx = (rd + i) & mask;
                    tmp[i * 2u] = pcm[idx * hdr->channels];
                    tmp[i * 2u + 1u] = (hdr->channels >= 2u) ? pcm[idx * hdr->channels + 1u] : pcm[idx * hdr->channels];
                }
                sone_vad_shm_store_u32(&hdr->read_idx, rd + take);
                sone_fanout_frames(tmp, take);
            }
            UnmapViewOfFile(hdr);
            CloseHandle(hMap);
            if (h_mmcss) AvRevertMmThreadCharacteristics(h_mmcss);
            return 0;
        }
        if (hdr) UnmapViewOfFile(hdr);
        if (hMap) CloseHandle(hMap);
    }

    WAVEFORMATEX *mix = NULL;
    bool free_mix = false;
    IAudioClient *client = sone_open_wasapi_capture_client(tier, src_id, &mix, &free_mix);
    IAudioCaptureClient *cap = NULL;
    if (client) {
        if (FAILED(IAudioClient_GetService(client, &SONE_SYNC_IID_IAudioCaptureClient, (void **)&cap)) || !cap) {
            IAudioClient_Release(client);
            client = NULL;
        } else {
            IAudioClient_Start(client);
        }
    }

    float conv_buf[2048 * 2];
    while (!atomic_load_explicit(&g_sync_stop_flag, memory_order_acquire)) {
        if (!cap || !mix) {
            /* Graceful idle pulse loop so calibration still works without active capture */
            Sleep(10);
            memset(conv_buf, 0, 480u * 2u * sizeof(float));
            sone_fanout_frames(conv_buf, 480u);
            continue;
        }
        UINT32 pkt_frames = 0;
        if (FAILED(IAudioCaptureClient_GetNextPacketSize(cap, &pkt_frames))) {
            Sleep(5);
            continue;
        }
        if (pkt_frames == 0u) {
            Sleep(2);
            continue;
        }
        while (pkt_frames > 0u && !atomic_load_explicit(&g_sync_stop_flag, memory_order_acquire)) {
            BYTE *data = NULL;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(IAudioCaptureClient_GetBuffer(cap, &data, &frames, &flags, NULL, NULL))) {
                break;
            }
            UINT32 remaining = frames;
            UINT32 offset = 0;
            WORD ch = mix->nChannels;
            while (remaining > 0u) {
                uint32_t chunk = (remaining > 2048u) ? 2048u : remaining;
                if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                    memset(conv_buf, 0, (size_t)chunk * 2u * sizeof(float));
                } else {
                    const float *src = (const float *)data + (size_t)offset * ch;
                    for (uint32_t i = 0u; i < chunk; ++i) {
                        float l = src[i * ch];
                        float r = (ch >= 2) ? src[i * ch + 1u] : l;
                        conv_buf[i * 2u] = l;
                        conv_buf[i * 2u + 1u] = r;
                    }
                }
                sone_fanout_frames(conv_buf, chunk);
                offset += chunk;
                remaining -= chunk;
            }
            IAudioCaptureClient_ReleaseBuffer(cap, frames);
            if (FAILED(IAudioCaptureClient_GetNextPacketSize(cap, &pkt_frames))) {
                break;
            }
        }
    }

    if (client) {
        IAudioClient_Stop(client);
    }
    if (cap) IAudioCaptureClient_Release(cap);
    if (client) IAudioClient_Release(client);
    if (mix) {
        if (free_mix) CoTaskMemFree(mix);
        else free(mix);
    }
    if (h_mmcss) AvRevertMmThreadCharacteristics(h_mmcss);
    return 0;
}

typedef struct SoneRenderThreadArg {
    uint32_t slot_idx;
} SoneRenderThreadArg;

static DWORD WINAPI sone_render_thread_proc(LPVOID arg) {
    SoneRenderThreadArg *ra = (SoneRenderThreadArg *)arg;
    uint32_t slot_idx = ra->slot_idx;
    free(ra);

    SoneSyncSlot *slot = &g_sync_slots[slot_idx];
    sone_pal_internal_com_ensure();
    DWORD task_idx = 0;
    HANDLE h_mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

    IMMDeviceEnumerator *en = NULL;
    IMMDevice *dev = NULL;
    IAudioClient *client = NULL;
    IAudioRenderClient *ren = NULL;
    IAudioClock *clk = NULL;
    HANDLE h_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    WAVEFORMATEX *mix = NULL;
    UINT32 buf_frames = 0;
    uint32_t sr = SONE_SYNC_SAMPLE_RATE;

    if (SUCCEEDED(CoCreateInstance(
            &SONE_SYNC_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
            &SONE_SYNC_IID_IMMDeviceEnumerator, (void **)&en)) && en) {
        wchar_t wid[SONE_MAX_ID_LEN];
        sone_pal_internal_utf8_to_wide(slot->endpoint_id, wid, SONE_MAX_ID_LEN);
        if (wid[0] != L'\0') {
            IMMDeviceEnumerator_GetDevice(en, wid, &dev);
        }
        IMMDeviceEnumerator_Release(en);
    }
    if (dev) {
        IMMDevice_Activate(dev, &SONE_SYNC_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
        IMMDevice_Release(dev);
    }
    if (client && SUCCEEDED(IAudioClient_GetMixFormat(client, &mix)) && mix) {
        sr = mix->nSamplesPerSec ? mix->nSamplesPerSec : SONE_SYNC_SAMPLE_RATE;
        HRESULT hr = IAudioClient_Initialize(
            client,
            AUDCLNT_SHAREMODE_SHARED,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            200000, /* 20 ms */
            0,
            mix,
            NULL
        );
        if (SUCCEEDED(hr) && h_ev) {
            IAudioClient_SetEventHandle(client, h_ev);
            IAudioClient_GetBufferSize(client, &buf_frames);
            IAudioClient_GetService(client, &SONE_SYNC_IID_IAudioRenderClient, (void **)&ren);
            IAudioClient_GetService(client, &SONE_SYNC_IID_IAudioClock, (void **)&clk);
            IAudioClient_Start(client);
        }
    }

    SoneAsrcPid pid;
    double delay_ms = (double)atomic_load_explicit(&slot->delay_tenth_ms, memory_order_relaxed) * 0.1;
    double target = ((SONE_SYNC_BASE_JITTER_MS + delay_ms) * 0.001) * (double)sr;
    sone_asrc_pid_init(&pid, target);

    LARGE_INTEGER qpf, t_start, t_now, t_cb0, t_cb1;
    QueryPerformanceFrequency(&qpf);
    QueryPerformanceCounter(&t_start);

    uint64_t clk_freq = 0;
    uint64_t clk_pos0 = 0;
    bool clk_ready = false;
    if (clk && SUCCEEDED(IAudioClock_GetFrequency(clk, &clk_freq)) && clk_freq > 0) {
        if (SUCCEEDED(IAudioClock_GetPosition(clk, &clk_pos0, NULL))) {
            clk_ready = true;
        }
    }

    float in_lr[2048 * 2];
    float out_lr[2048 * 2];
    uint32_t max_cb_us = 0u;
    uint64_t sample_cursor = 0u;

    while (!atomic_load_explicit(&g_sync_stop_flag, memory_order_acquire) &&
           atomic_load_explicit(&slot->active, memory_order_acquire)) {
        if (h_ev && client && ren) {
            WaitForSingleObject(h_ev, 50);
        } else {
            Sleep(10);
            continue;
        }
        QueryPerformanceCounter(&t_cb0);

        UINT32 padding = 0;
        if (FAILED(IAudioClient_GetCurrentPadding(client, &padding))) {
            continue;
        }
        UINT32 avail_out = (buf_frames > padding) ? (buf_frames - padding) : 0u;
        if (avail_out == 0u) {
            continue;
        }
        if (avail_out > 2048u) avail_out = 2048u;

        BYTE *dst_bytes = NULL;
        if (FAILED(IAudioRenderClient_GetBuffer(ren, avail_out, &dst_bytes)) || !dst_bytes) {
            continue;
        }

        double cur_delay = (double)atomic_load_explicit(&slot->delay_tenth_ms, memory_order_relaxed) * 0.1;
        if (cur_delay < 0.0) cur_delay = 0.0;
        if (cur_delay > 400.0) cur_delay = 400.0;
        pid.target_fill_frames = ((SONE_SYNC_BASE_JITTER_MS + cur_delay) * 0.001) * (double)sr;

        uint32_t fill = sone_spsc_available_read(slot->ring);
        double ratio = 1.0;
        if (atomic_load_explicit(&slot->asrc_enabled, memory_order_relaxed)) {
            ratio = sone_asrc_pid_update(&pid, (double)fill, (double)avail_out / (double)sr);
        } else {
            pid.ratio = 1.0;
        }

        uint32_t want_in = (uint32_t)ceil((double)avail_out * ratio) + 2u;
        if (want_in > 2048u) want_in = 2048u;
        if (want_in > fill) want_in = fill;

        uint32_t produced = 0u;
        if (want_in > 0u) {
            uint32_t got = sone_spsc_read(slot->ring, in_lr, want_in);
            uint32_t consumed = 0u;
            produced = sone_asrc_process_stereo(&pid, in_lr, got, out_lr, avail_out, &consumed);
        }
        if (produced < avail_out) {
            memset(out_lr + (size_t)produced * 2u, 0, (size_t)(avail_out - produced) * 2u * sizeof(float));
            atomic_fetch_add_explicit(&slot->underruns, (uint64_t)(avail_out - produced), memory_order_relaxed);
        }

        bool muted = atomic_load_explicit(&slot->muted, memory_order_relaxed) ||
                     !atomic_load_explicit(&slot->enabled, memory_order_relaxed);
        float gain = muted ? 0.0f : ((float)atomic_load_explicit(&slot->gain_milli, memory_order_relaxed) * 0.001f);
        if (gain < 0.0f) gain = 0.0f;
        if (gain > 1.5f) gain = 1.5f;

        float peak = 0.0f;
        for (uint32_t i = 0u; i < avail_out; ++i) {
            out_lr[i * 2u] *= gain;
            out_lr[i * 2u + 1u] *= gain;
            float al = fabsf(out_lr[i * 2u]);
            float ar = fabsf(out_lr[i * 2u + 1u]);
            if (al > peak) peak = al;
            if (ar > peak) peak = ar;
        }

        uint32_t mask = atomic_load_explicit(&g_calib_mask, memory_order_relaxed);
        if ((mask & (1u << slot_idx)) != 0u) {
            sone_inject_calib_pulse(out_lr, avail_out, sr, sample_cursor);
        }
        sample_cursor += avail_out;

        float *dst = (float *)dst_bytes;
        WORD ch = mix->nChannels;
        for (uint32_t i = 0u; i < avail_out; ++i) {
            dst[i * ch] = out_lr[i * 2u];
            if (ch >= 2) dst[i * ch + 1u] = out_lr[i * 2u + 1u];
            for (WORD c = 2; c < ch; ++c) dst[i * ch + c] = 0.0f;
        }
        IAudioRenderClient_ReleaseBuffer(ren, avail_out, 0);

        /* Publish telemetry lock-free */
        float fill_pct = (slot->ring->capacity_frames > 0u)
            ? ((float)fill * 100.0f / (float)slot->ring->capacity_frames)
            : 0.0f;
        float dbfs = (peak > 1e-6f) ? (20.0f * log10f(peak)) : -120.0f;
        if (dbfs < -120.0f) dbfs = -120.0f;
        if (dbfs > 0.0f) dbfs = 0.0f;
        atomic_store_explicit(&slot->fill_permille, (int32_t)(fill_pct * 10.0f + 0.5f), memory_order_relaxed);
        atomic_store_explicit(&slot->asrc_ppm_offset, (int32_t)lround((ratio - 1.0) * 1000000.0), memory_order_relaxed);
        atomic_store_explicit(&slot->peak_dbfs_centi, (int32_t)(dbfs * 100.0f), memory_order_relaxed);

        if (clk_ready && clk) {
            uint64_t pos = 0;
            if (SUCCEEDED(IAudioClock_GetPosition(clk, &pos, NULL))) {
                QueryPerformanceCounter(&t_now);
                double wall_s = (double)(t_now.QuadPart - t_start.QuadPart) / (double)qpf.QuadPart;
                if (wall_s > 0.5) {
                    double hw_s = (double)(pos - clk_pos0) / (double)clk_freq;
                    double ppm = ((hw_s - wall_s) / wall_s) * 1000000.0;
                    if (ppm > 5000.0) ppm = 5000.0;
                    if (ppm < -5000.0) ppm = -5000.0;
                    atomic_store_explicit(&slot->drift_centi_ppm, (int32_t)lround(ppm * 100.0), memory_order_relaxed);
                }
            }
        }

        QueryPerformanceCounter(&t_cb1);
        uint32_t cb_us = (uint32_t)(((t_cb1.QuadPart - t_cb0.QuadPart) * 1000000LL) / qpf.QuadPart);
        if (cb_us > max_cb_us) max_cb_us = cb_us;
        atomic_store_explicit(&slot->callback_us_p99, max_cb_us, memory_order_relaxed);
    }

    if (client) IAudioClient_Stop(client);
    if (clk) IAudioClock_Release(clk);
    if (ren) IAudioRenderClient_Release(ren);
    if (client) IAudioClient_Release(client);
    if (mix) CoTaskMemFree(mix);
    if (h_ev) CloseHandle(h_ev);
    if (h_mmcss) AvRevertMmThreadCharacteristics(h_mmcss);
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Public Sync & Calibration API                                              */
/* -------------------------------------------------------------------------- */

int32_t sone_pal_sync_start(
    int32_t tier,
    const char *source_endpoint_id,
    const SoneOutputTargetConfig *targets,
    uint32_t target_count
) {
    sone_pal_sync_stop();
    if (!targets || target_count == 0u) {
        return -1;
    }
    if (target_count > SONE_MAX_SYNC_TARGETS) {
        target_count = SONE_MAX_SYNC_TARGETS;
    }

    AcquireSRWLockExclusive(&g_sync_lock);
    atomic_store_explicit(&g_sync_tier, tier, memory_order_release);
    atomic_store_explicit(&g_sync_stop_flag, false, memory_order_release);
    sone_sync_copy_str(g_sync_source_id, sizeof(g_sync_source_id), source_endpoint_id);

    for (uint32_t i = 0u; i < target_count; ++i) {
        SoneSyncSlot *slot = &g_sync_slots[i];
        memset(slot, 0, sizeof(*slot));
        sone_sync_copy_str(slot->endpoint_id, sizeof(slot->endpoint_id), targets[i].endpoint_id);
        atomic_init(&slot->enabled, targets[i].enabled);
        atomic_init(&slot->muted, targets[i].muted);
        atomic_init(&slot->asrc_enabled, targets[i].asrc_enabled);
        atomic_init(&slot->gain_milli, (int32_t)(targets[i].gain_scalar * 1000.0f + 0.5f));
        float d = targets[i].delay_ms;
        if (d < 0.0f) d = 0.0f;
        if (d > 400.0f) d = 400.0f;
        atomic_init(&slot->delay_tenth_ms, (int32_t)(d * 10.0f + 0.5f));
        atomic_init(&slot->peak_dbfs_centi, -12000);
        slot->ring = sone_spsc_create(SONE_SYNC_RING_FRAMES, 2u);
        if (slot->ring && targets[i].enabled && slot->endpoint_id[0] != '\0') {
            atomic_store_explicit(&slot->active, true, memory_order_release);
            SoneRenderThreadArg *ra = (SoneRenderThreadArg *)malloc(sizeof(SoneRenderThreadArg));
            if (ra) {
                ra->slot_idx = i;
                slot->thread = CreateThread(NULL, 0, sone_render_thread_proc, ra, 0, NULL);
                if (!slot->thread) {
                    free(ra);
                    atomic_store_explicit(&slot->active, false, memory_order_release);
                }
            }
        }
    }

    g_capture_thread = CreateThread(NULL, 0, sone_capture_thread_proc, NULL, 0, NULL);
    atomic_store_explicit(&g_sync_running, g_capture_thread != NULL, memory_order_release);
    ReleaseSRWLockExclusive(&g_sync_lock);
    return g_capture_thread ? 0 : -1;
}

void sone_pal_sync_stop(void) {
    atomic_store_explicit(&g_sync_stop_flag, true, memory_order_release);
    atomic_store_explicit(&g_sync_running, false, memory_order_release);

    HANDLE cap_t = NULL;
    HANDLE slot_t[SONE_MAX_SYNC_TARGETS] = { 0 };
    AcquireSRWLockExclusive(&g_sync_lock);
    cap_t = g_capture_thread;
    g_capture_thread = NULL;
    for (uint32_t i = 0u; i < SONE_MAX_SYNC_TARGETS; ++i) {
        atomic_store_explicit(&g_sync_slots[i].active, false, memory_order_release);
        slot_t[i] = g_sync_slots[i].thread;
        g_sync_slots[i].thread = NULL;
    }
    ReleaseSRWLockExclusive(&g_sync_lock);

    if (cap_t) {
        WaitForSingleObject(cap_t, 2000);
        CloseHandle(cap_t);
    }
    for (uint32_t i = 0u; i < SONE_MAX_SYNC_TARGETS; ++i) {
        if (slot_t[i]) {
            WaitForSingleObject(slot_t[i], 2000);
            CloseHandle(slot_t[i]);
        }
        if (g_sync_slots[i].ring) {
            sone_spsc_destroy(g_sync_slots[i].ring);
            g_sync_slots[i].ring = NULL;
        }
    }
}

int32_t sone_pal_sync_update_target(uint32_t slot_idx, const SoneOutputTargetConfig *cfg) {
    if (slot_idx >= SONE_MAX_SYNC_TARGETS || !cfg) {
        return -1;
    }
    SoneSyncSlot *slot = &g_sync_slots[slot_idx];
    atomic_store_explicit(&slot->enabled, cfg->enabled, memory_order_release);
    atomic_store_explicit(&slot->muted, cfg->muted, memory_order_release);
    atomic_store_explicit(&slot->asrc_enabled, cfg->asrc_enabled, memory_order_release);
    float g = cfg->gain_scalar;
    if (g < 0.0f) g = 0.0f;
    if (g > 1.5f) g = 1.5f;
    atomic_store_explicit(&slot->gain_milli, (int32_t)(g * 1000.0f + 0.5f), memory_order_release);
    float d = cfg->delay_ms;
    if (d < 0.0f) d = 0.0f;
    if (d > 400.0f) d = 400.0f;
    atomic_store_explicit(&slot->delay_tenth_ms, (int32_t)(d * 10.0f + 0.5f), memory_order_release);
    return 0;
}

int32_t sone_pal_sync_get_stats(SoneOutputTargetStats *out_stats, uint32_t max_slots, bool *out_running) {
    if (out_running) {
        *out_running = atomic_load_explicit(&g_sync_running, memory_order_acquire);
    }
    if (!out_stats || max_slots == 0u) {
        return 0;
    }
    uint32_t count = (max_slots < SONE_MAX_SYNC_TARGETS) ? max_slots : SONE_MAX_SYNC_TARGETS;
    for (uint32_t i = 0u; i < count; ++i) {
        SoneSyncSlot *slot = &g_sync_slots[i];
        SoneOutputTargetStats *st = &out_stats[i];
        memset(st, 0, sizeof(*st));
        sone_sync_copy_str(st->endpoint_id, sizeof(st->endpoint_id), slot->endpoint_id);
        st->active = atomic_load_explicit(&slot->active, memory_order_acquire);
        st->delay_ms = (float)atomic_load_explicit(&slot->delay_tenth_ms, memory_order_relaxed) * 0.1f;
        st->measured_drift_ppm = (float)atomic_load_explicit(&slot->drift_centi_ppm, memory_order_relaxed) * 0.01f;
        st->asrc_ratio = 1.0f + (float)atomic_load_explicit(&slot->asrc_ppm_offset, memory_order_relaxed) * 1e-6f;
        st->buffer_fill_pct = (float)atomic_load_explicit(&slot->fill_permille, memory_order_relaxed) * 0.1f;
        st->underruns = atomic_load_explicit(&slot->underruns, memory_order_relaxed);
        st->overruns = atomic_load_explicit(&slot->overruns, memory_order_relaxed);
        st->peak_dbfs = (float)atomic_load_explicit(&slot->peak_dbfs_centi, memory_order_relaxed) * 0.01f;
        st->callback_us_p99 = atomic_load_explicit(&slot->callback_us_p99, memory_order_relaxed);
    }
    return (int32_t)count;
}

int32_t sone_pal_calib_pulse_start(uint32_t bpm, float pulse_gain, uint32_t target_mask) {
    if (bpm < 30u) bpm = 30u;
    if (bpm > 240u) bpm = 240u;
    if (pulse_gain < 0.0f) pulse_gain = 0.0f;
    if (pulse_gain > 1.0f) pulse_gain = 1.0f;
    atomic_store_explicit(&g_calib_bpm, bpm, memory_order_release);
    atomic_store_explicit(&g_calib_gain_milli, (int32_t)(pulse_gain * 1000.0f + 0.5f), memory_order_release);
    atomic_store_explicit(&g_calib_mask, target_mask ? target_mask : 0xFu, memory_order_release);
    atomic_store_explicit(&g_calib_sample_idx, 0u, memory_order_release);
    atomic_store_explicit(&g_calib_active, true, memory_order_release);
    return 0;
}

void sone_pal_calib_pulse_stop(void) {
    atomic_store_explicit(&g_calib_active, false, memory_order_release);
}
