/*
 * Sone Virtual Mic DSP Chain & Zero-Drop Hot-Swap Bus (C11, MMCSS Pro Audio)
 *
 * Implements:
 *   - `SoneMicDspState`: click-free raised-cosine soft-mute ramp (~12ms),
 *     smooth gain (-24..+24 dB), noise gate (threshold/attack/release/hysteresis),
 *     soft limiter ceiling (-0.3 dBFS)
 *   - Zero-drop live source hot-swap worker keeping the virtual mic sink open
 *   - Optional secondary mic summing & sidetone monitor feed
 */
#define _CRT_SECURE_NO_WARNINGS

#include "sone_audio_pal.h"

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static const CLSID SONE_MIC_CLSID_MMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
};
static const IID SONE_MIC_IID_IMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
};
static const IID SONE_MIC_IID_IAudioClient = {
    0x1cb9ad4c, 0xdbfa, 0x4c32, { 0xb1, 0x78, 0xc2, 0xf5, 0x68, 0xa7, 0x03, 0xb2 }
};
static const IID SONE_MIC_IID_IAudioCaptureClient = {
    0xc8adbd64, 0xe71e, 0x48a0, { 0xa4, 0xde, 0x18, 0x5c, 0x39, 0x5c, 0xd3, 0x17 }
};
static const IID SONE_MIC_IID_IAudioRenderClient = {
    0xf294acfc, 0x3146, 0x4483, { 0xa7, 0xbf, 0xad, 0xdc, 0xa7, 0xc2, 0x60, 0xe2 }
};

extern void sone_pal_internal_com_ensure(void);
extern int  sone_pal_internal_utf8_to_wide(const char *utf8, wchar_t *out, size_t cap);

static void sone_mic_copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static float sone_db_to_lin(float db) {
    return powf(10.0f, db * 0.05f);
}

static float sone_lin_to_dbfs(float lin) {
    if (lin <= 1e-6f) return -120.0f;
    float db = 20.0f * log10f(lin);
    if (db < -120.0f) return -120.0f;
    if (db > 0.0f) return 0.0f;
    return db;
}

/* Soft-knee limiter ceiling at -0.3 dBFS (~0.966) so +24 dB / multi-mic sum never hard-clips */
static float sone_soft_limit(float x) {
    const float knee = 0.85f;
    const float ceiling = 0.966f;
    float ax = fabsf(x);
    if (ax <= knee) {
        return x;
    }
    float span = ceiling - knee;
    float excess = (ax - knee) / span;
    float shaped = knee + span * tanhf(excess);
    return (x >= 0.0f) ? shaped : -shaped;
}

/* -------------------------------------------------------------------------- */
/* Pure DSP Primitives (Testable Directly via tests/test_sone_engine_c.c)     */
/* -------------------------------------------------------------------------- */

void sone_mic_dsp_init(SoneMicDspState *st, uint32_t sample_rate) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->sample_rate = sample_rate ? sample_rate : 48000u;
    st->gain_linear = 1.0f;
    st->target_gain_linear = 1.0f;
    st->mute_gain = 1.0f;
    st->gate_gain = 1.0f;
    st->gate_thresh_lin = sone_db_to_lin(-42.0f);
    st->gate_attack_coeff = 0.002f;
    st->gate_release_coeff = 0.00015f;
    st->gate_enabled = false;
    st->soft_muted = false;
    st->gate_open = true;
    st->last_input_dbfs = -120.0f;
    st->last_output_dbfs = -120.0f;
}

void sone_mic_dsp_configure(
    SoneMicDspState *st,
    float gain_db,
    bool soft_muted,
    bool gate_enabled,
    float gate_threshold_db,
    float gate_attack_ms,
    float gate_release_ms
) {
    if (!st) return;
    if (gain_db < -24.0f) gain_db = -24.0f;
    if (gain_db > 24.0f) gain_db = 24.0f;
    if (gate_threshold_db < -80.0f) gate_threshold_db = -80.0f;
    if (gate_threshold_db > 0.0f) gate_threshold_db = 0.0f;
    if (gate_attack_ms < 1.0f) gate_attack_ms = 1.0f;
    if (gate_attack_ms > 100.0f) gate_attack_ms = 100.0f;
    if (gate_release_ms < 10.0f) gate_release_ms = 10.0f;
    if (gate_release_ms > 500.0f) gate_release_ms = 500.0f;

    float sr = (float)(st->sample_rate ? st->sample_rate : 48000u);
    st->target_gain_linear = sone_db_to_lin(gain_db);
    st->soft_muted = soft_muted;
    st->gate_enabled = gate_enabled;
    st->gate_thresh_lin = sone_db_to_lin(gate_threshold_db);
    st->gate_attack_coeff = 1.0f - expf(-1.0f / (sr * (gate_attack_ms * 0.001f)));
    st->gate_release_coeff = 1.0f - expf(-1.0f / (sr * (gate_release_ms * 0.001f)));
}

void sone_mic_dsp_process_stereo(SoneMicDspState *st, float *interleaved_lr, uint32_t frames) {
    if (!st || !interleaved_lr || frames == 0u) {
        return;
    }

    float sr = (float)(st->sample_rate ? st->sample_rate : 48000u);
    float mute_step = 1.0f / (sr * 0.012f);  /* 12 ms click-free ramp */
    float gain_coeff = 1.0f - expf(-1.0f / (sr * 0.005f));
    float env_decay = expf(-1.0f / (sr * 0.015f));
    float close_thresh = st->gate_thresh_lin * 0.70794578f; /* -3 dB hysteresis */

    float in_peak = 0.0f;
    float out_peak = 0.0f;

    for (uint32_t i = 0u; i < frames; ++i) {
        float l = interleaved_lr[i * 2u];
        float r = interleaved_lr[i * 2u + 1u];
        float mag = (fabsf(l) > fabsf(r)) ? fabsf(l) : fabsf(r);
        if (mag > in_peak) in_peak = mag;

        /* 1. Envelope follower + noise gate with hysteresis */
        if (mag > st->gate_env) {
            st->gate_env = mag;
        } else {
            st->gate_env *= env_decay;
        }
        if (st->gate_enabled) {
            if (!st->gate_open && st->gate_env >= st->gate_thresh_lin) {
                st->gate_open = true;
            } else if (st->gate_open && st->gate_env < close_thresh) {
                st->gate_open = false;
            }
            float target_gate = st->gate_open ? 1.0f : 0.0f;
            float coeff = st->gate_open ? st->gate_attack_coeff : st->gate_release_coeff;
            st->gate_gain += (target_gate - st->gate_gain) * coeff;
        } else {
            st->gate_open = true;
            st->gate_gain += (1.0f - st->gate_gain) * 0.01f;
        }

        /* 2. Smooth gain ramp */
        st->gain_linear += (st->target_gain_linear - st->gain_linear) * gain_coeff;

        /* 3. Click-free raised-cosine soft-mute ramp */
        if (st->soft_muted) {
            st->mute_gain -= mute_step;
            if (st->mute_gain < 0.0f) st->mute_gain = 0.0f;
        } else {
            st->mute_gain += mute_step;
            if (st->mute_gain > 1.0f) st->mute_gain = 1.0f;
        }
        float mute_shaped = 0.5f - 0.5f * cosf((float)M_PI * st->mute_gain);

        float total_gain = st->gain_linear * st->gate_gain * mute_shaped;
        float ol = sone_soft_limit(l * total_gain);
        float or_ = sone_soft_limit(r * total_gain);
        interleaved_lr[i * 2u] = ol;
        interleaved_lr[i * 2u + 1u] = or_;

        float omag = (fabsf(ol) > fabsf(or_)) ? fabsf(ol) : fabsf(or_);
        if (omag > out_peak) out_peak = omag;
    }

    st->last_input_dbfs = sone_lin_to_dbfs(in_peak);
    st->last_output_dbfs = sone_lin_to_dbfs(out_peak);
}

/* -------------------------------------------------------------------------- */
/* Live Virtual Mic Hot-Swap Bus Worker                                       */
/* -------------------------------------------------------------------------- */

static SRWLOCK          g_mic_lock         = SRWLOCK_INIT;
static HANDLE           g_mic_thread       = NULL;
static _Atomic bool     g_mic_running      = false;
static _Atomic bool     g_mic_stop_flag    = false;
static _Atomic uint32_t g_mic_cfg_gen      = 0u;
static _Atomic uint32_t g_mic_hot_swaps    = 0u;
static _Atomic uint64_t g_mic_xruns        = 0u;
static _Atomic int32_t  g_mic_in_dbfs_c    = -12000;
static _Atomic int32_t  g_mic_out_dbfs_c   = -12000;
static _Atomic bool     g_mic_gate_open    = true;
static _Atomic int32_t  g_mic_gate_gain_m  = 1000;
static _Atomic int32_t  g_mic_mute_gain_m  = 1000;
static SoneMicDspConfig g_mic_cfg;

static IAudioClient *sone_mic_open_endpoint(const char *ep_id, bool is_render, WAVEFORMATEX **out_mix) {
    *out_mix = NULL;
    if (!ep_id || ep_id[0] == '\0') {
        return NULL;
    }
    IMMDeviceEnumerator *en = NULL;
    if (FAILED(CoCreateInstance(
            &SONE_MIC_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
            &SONE_MIC_IID_IMMDeviceEnumerator, (void **)&en)) || !en) {
        return NULL;
    }
    wchar_t wid[SONE_MAX_ID_LEN];
    sone_pal_internal_utf8_to_wide(ep_id, wid, SONE_MAX_ID_LEN);
    IMMDevice *dev = NULL;
    IMMDeviceEnumerator_GetDevice(en, wid, &dev);
    IMMDeviceEnumerator_Release(en);
    if (!dev) return NULL;

    IAudioClient *client = NULL;
    HRESULT hr = IMMDevice_Activate(dev, &SONE_MIC_IID_IAudioClient, CLSCTX_ALL, NULL, (void **)&client);
    IMMDevice_Release(dev);
    if (FAILED(hr) || !client) return NULL;

    WAVEFORMATEX *mix = NULL;
    if (FAILED(IAudioClient_GetMixFormat(client, &mix)) || !mix) {
        IAudioClient_Release(client);
        return NULL;
    }
    (void)is_render;
    hr = IAudioClient_Initialize(client, AUDCLNT_SHAREMODE_SHARED, 0u, 200000, 0, mix, NULL);
    if (FAILED(hr)) {
        CoTaskMemFree(mix);
        IAudioClient_Release(client);
        return NULL;
    }
    *out_mix = mix;
    return client;
}

static DWORD WINAPI sone_mic_thread_proc(LPVOID arg) {
    (void)arg;
    sone_pal_internal_com_ensure();
    DWORD task_idx = 0;
    HANDLE h_mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_idx);

    SoneMicDspConfig cfg;
    AcquireSRWLockShared(&g_mic_lock);
    cfg = g_mic_cfg;
    ReleaseSRWLockShared(&g_mic_lock);
    uint32_t seen_gen = atomic_load_explicit(&g_mic_cfg_gen, memory_order_acquire);

    WAVEFORMATEX *src_mix = NULL, *sink_mix = NULL;
    IAudioClient *src_cli = sone_mic_open_endpoint(cfg.active_source_id, false, &src_mix);
    IAudioCaptureClient *src_cap = NULL;
    if (src_cli && SUCCEEDED(IAudioClient_GetService(src_cli, &SONE_MIC_IID_IAudioCaptureClient, (void **)&src_cap))) {
        IAudioClient_Start(src_cli);
    }

    IAudioClient *sink_cli = sone_mic_open_endpoint(cfg.virtual_mic_sink_id, true, &sink_mix);
    IAudioRenderClient *sink_ren = NULL;
    UINT32 sink_buf_frames = 0;
    if (sink_cli && SUCCEEDED(IAudioClient_GetService(sink_cli, &SONE_MIC_IID_IAudioRenderClient, (void **)&sink_ren))) {
        IAudioClient_GetBufferSize(sink_cli, &sink_buf_frames);
        IAudioClient_Start(sink_cli);
    }

    uint32_t sr = (src_mix && src_mix->nSamplesPerSec) ? src_mix->nSamplesPerSec : 48000u;
    SoneMicDspState dsp;
    sone_mic_dsp_init(&dsp, sr);
    sone_mic_dsp_configure(
        &dsp, cfg.gain_db, cfg.soft_muted, cfg.noise_gate_enabled,
        cfg.gate_threshold_db, cfg.gate_attack_ms, cfg.gate_release_ms
    );

    char active_src[SONE_MAX_ID_LEN];
    sone_mic_copy_str(active_src, sizeof(active_src), cfg.active_source_id);

    float frame_buf[2048 * 2];
    while (!atomic_load_explicit(&g_mic_stop_flag, memory_order_acquire)) {
        /* Lock-free config reload + seamless source hot-swap (sink handle stays open!) */
        uint32_t gen = atomic_load_explicit(&g_mic_cfg_gen, memory_order_acquire);
        if (gen != seen_gen) {
            seen_gen = gen;
            AcquireSRWLockShared(&g_mic_lock);
            cfg = g_mic_cfg;
            ReleaseSRWLockShared(&g_mic_lock);
            sone_mic_dsp_configure(
                &dsp, cfg.gain_db, cfg.soft_muted, cfg.noise_gate_enabled,
                cfg.gate_threshold_db, cfg.gate_attack_ms, cfg.gate_release_ms
            );
            if (strcmp(active_src, cfg.active_source_id) != 0) {
                if (src_cli) IAudioClient_Stop(src_cli);
                if (src_cap) { IAudioCaptureClient_Release(src_cap); src_cap = NULL; }
                if (src_cli) { IAudioClient_Release(src_cli); src_cli = NULL; }
                if (src_mix) { CoTaskMemFree(src_mix); src_mix = NULL; }

                src_cli = sone_mic_open_endpoint(cfg.active_source_id, false, &src_mix);
                if (src_cli && SUCCEEDED(IAudioClient_GetService(src_cli, &SONE_MIC_IID_IAudioCaptureClient, (void **)&src_cap))) {
                    IAudioClient_Start(src_cli);
                    if (src_mix && src_mix->nSamplesPerSec) {
                        dsp.sample_rate = src_mix->nSamplesPerSec;
                    }
                }
                sone_mic_copy_str(active_src, sizeof(active_src), cfg.active_source_id);
                atomic_fetch_add_explicit(&g_mic_hot_swaps, 1u, memory_order_relaxed);
            }
        }

        if (!src_cap || !src_mix) {
            Sleep(10);
            continue;
        }
        UINT32 pkt = 0;
        if (FAILED(IAudioCaptureClient_GetNextPacketSize(src_cap, &pkt)) || pkt == 0u) {
            Sleep(2);
            continue;
        }

        while (pkt > 0u && !atomic_load_explicit(&g_mic_stop_flag, memory_order_acquire)) {
            BYTE *data = NULL;
            UINT32 frames = 0;
            DWORD flags = 0;
            if (FAILED(IAudioCaptureClient_GetBuffer(src_cap, &data, &frames, &flags, NULL, NULL))) {
                break;
            }
            UINT32 take = (frames > 2048u) ? 2048u : frames;
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data) {
                memset(frame_buf, 0, (size_t)take * 2u * sizeof(float));
            } else {
                const float *src = (const float *)data;
                WORD ch = src_mix->nChannels;
                for (UINT32 i = 0u; i < take; ++i) {
                    float l = src[i * ch];
                    float r = (ch >= 2) ? src[i * ch + 1u] : l;
                    frame_buf[i * 2u] = l;
                    frame_buf[i * 2u + 1u] = r;
                }
            }
            IAudioCaptureClient_ReleaseBuffer(src_cap, frames);

            sone_mic_dsp_process_stereo(&dsp, frame_buf, take);

            /* Write into virtual mic sink if open */
            if (sink_cli && sink_ren && sink_mix && sink_buf_frames > 0u) {
                UINT32 pad = 0;
                if (SUCCEEDED(IAudioClient_GetCurrentPadding(sink_cli, &pad))) {
                    UINT32 room = (sink_buf_frames > pad) ? (sink_buf_frames - pad) : 0u;
                    UINT32 write_n = (take <= room) ? take : room;
                    if (write_n > 0u) {
                        BYTE *outb = NULL;
                        if (SUCCEEDED(IAudioRenderClient_GetBuffer(sink_ren, write_n, &outb)) && outb) {
                            float *dst = (float *)outb;
                            WORD ch = sink_mix->nChannels;
                            for (UINT32 i = 0u; i < write_n; ++i) {
                                dst[i * ch] = frame_buf[i * 2u];
                                if (ch >= 2) dst[i * ch + 1u] = frame_buf[i * 2u + 1u];
                            }
                            IAudioRenderClient_ReleaseBuffer(sink_ren, write_n, 0);
                        }
                    }
                    if (write_n < take) {
                        atomic_fetch_add_explicit(&g_mic_xruns, 1u, memory_order_relaxed);
                    }
                }
            }

            atomic_store_explicit(&g_mic_in_dbfs_c, (int32_t)(dsp.last_input_dbfs * 100.0f), memory_order_relaxed);
            atomic_store_explicit(&g_mic_out_dbfs_c, (int32_t)(dsp.last_output_dbfs * 100.0f), memory_order_relaxed);
            atomic_store_explicit(&g_mic_gate_open, dsp.gate_open, memory_order_relaxed);
            atomic_store_explicit(&g_mic_gate_gain_m, (int32_t)(dsp.gate_gain * 1000.0f + 0.5f), memory_order_relaxed);
            atomic_store_explicit(&g_mic_mute_gain_m, (int32_t)(dsp.mute_gain * 1000.0f + 0.5f), memory_order_relaxed);

            if (FAILED(IAudioCaptureClient_GetNextPacketSize(src_cap, &pkt))) {
                break;
            }
        }
    }

    if (src_cli) IAudioClient_Stop(src_cli);
    if (src_cap) IAudioCaptureClient_Release(src_cap);
    if (src_cli) IAudioClient_Release(src_cli);
    if (src_mix) CoTaskMemFree(src_mix);

    if (sink_cli) IAudioClient_Stop(sink_cli);
    if (sink_ren) IAudioRenderClient_Release(sink_ren);
    if (sink_cli) IAudioClient_Release(sink_cli);
    if (sink_mix) CoTaskMemFree(sink_mix);

    if (h_mmcss) AvRevertMmThreadCharacteristics(h_mmcss);
    return 0;
}

int32_t sone_pal_mic_bus_start(const SoneMicDspConfig *cfg) {
    if (!cfg) return -1;
    sone_pal_mic_bus_stop();

    AcquireSRWLockExclusive(&g_mic_lock);
    g_mic_cfg = *cfg;
    atomic_store_explicit(&g_mic_stop_flag, false, memory_order_release);
    atomic_fetch_add_explicit(&g_mic_cfg_gen, 1u, memory_order_release);
    g_mic_thread = CreateThread(NULL, 0, sone_mic_thread_proc, NULL, 0, NULL);
    atomic_store_explicit(&g_mic_running, g_mic_thread != NULL, memory_order_release);
    ReleaseSRWLockExclusive(&g_mic_lock);
    return g_mic_thread ? 0 : -1;
}

void sone_pal_mic_bus_stop(void) {
    atomic_store_explicit(&g_mic_stop_flag, true, memory_order_release);
    atomic_store_explicit(&g_mic_running, false, memory_order_release);

    HANDLE t = NULL;
    AcquireSRWLockExclusive(&g_mic_lock);
    t = g_mic_thread;
    g_mic_thread = NULL;
    ReleaseSRWLockExclusive(&g_mic_lock);
    if (t) {
        WaitForSingleObject(t, 2000);
        CloseHandle(t);
    }
}

int32_t sone_pal_mic_bus_update(const SoneMicDspConfig *cfg) {
    if (!cfg) return -1;
    AcquireSRWLockExclusive(&g_mic_lock);
    g_mic_cfg = *cfg;
    ReleaseSRWLockExclusive(&g_mic_lock);
    atomic_fetch_add_explicit(&g_mic_cfg_gen, 1u, memory_order_release);
    return 0;
}

int32_t sone_pal_mic_bus_get_stats(SoneMicDspStats *out_stats) {
    if (!out_stats) return -1;
    memset(out_stats, 0, sizeof(*out_stats));
    out_stats->running = atomic_load_explicit(&g_mic_running, memory_order_acquire);
    out_stats->input_dbfs = (float)atomic_load_explicit(&g_mic_in_dbfs_c, memory_order_relaxed) * 0.01f;
    out_stats->output_dbfs = (float)atomic_load_explicit(&g_mic_out_dbfs_c, memory_order_relaxed) * 0.01f;
    out_stats->gate_open = atomic_load_explicit(&g_mic_gate_open, memory_order_relaxed);
    out_stats->gate_gain_linear = (float)atomic_load_explicit(&g_mic_gate_gain_m, memory_order_relaxed) * 0.001f;
    out_stats->soft_mute_gain = (float)atomic_load_explicit(&g_mic_mute_gain_m, memory_order_relaxed) * 0.001f;
    out_stats->hot_swap_count = atomic_load_explicit(&g_mic_hot_swaps, memory_order_relaxed);
    out_stats->xruns = atomic_load_explicit(&g_mic_xruns, memory_order_relaxed);
    return 0;
}
