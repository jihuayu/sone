/*
 * Sone C11 Engine, DSP, Ring Buffer & Live Core Audio Unit Tests
 *
 * Compiled with MSVC /W4 /WX /MT /std:c11 /experimental:c11atomics /utf-8
 */
#define _CRT_SECURE_NO_WARNINGS

#include "sone_audio_pal.h"
#include "sone_vad_shm.h"

#include <windows.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int g_tests_run = 0;
static int g_tests_failed = 0;

#define CHECK(cond, msg) do { \
    if (!(cond)) { \
        fprintf(stderr, "  FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg)); \
        g_tests_failed++; \
        return; \
    } \
} while (0)

#define RUN_TEST(fn) do { \
    g_tests_run++; \
    int before = g_tests_failed; \
    fn(); \
    if (g_tests_failed == before) { \
        printf("  PASS %s\n", #fn); \
    } \
} while (0)

static int count_tsv_cols(const char *line) {
    if (!line || line[0] == '\0') return 0;
    int cols = 1;
    for (const char *p = line; *p != '\0' && *p != '\n'; ++p) {
        if (*p == '\t') cols++;
    }
    return cols;
}

/* -------------------------------------------------------------------------- */
/* 1. Tier 2 Shared-Memory Header Layout                                      */
/* -------------------------------------------------------------------------- */

static void test_vad_shm_layout(void) {
    _Static_assert(sizeof(SoneVadShmHeader) == 128u, "SoneVadShmHeader size must be 128 bytes");
    _Static_assert(offsetof(SoneVadShmHeader, write_idx) == 64u, "write_idx must lie on cache line 1");
    _Static_assert(SONE_VAD_SHM_MAGIC == 0x534F4E4556414431ULL, "SONE_VAD_SHM_MAGIC mismatch");
    CHECK(sone_vad_is_pow2(SONE_VAD_DEFAULT_CAP_FRAMES), "default cap must be pow2");
    CHECK(!sone_vad_is_pow2(1000u), "1000 must not be pow2");

    size_t total = sone_vad_shm_total_bytes(16384u, 2u);
    CHECK(total == 128u + 16384u * 2u * sizeof(float), "total shm byte calculation mismatch");

    uint8_t *raw = (uint8_t *)calloc(1, sone_vad_shm_total_bytes(64u, 2u));
    CHECK(raw != NULL, "calloc failed");
    SoneVadShmHeader *hdr = (SoneVadShmHeader *)raw;
    hdr->capacity_frames = 64u;
    hdr->channels = 2u;
    sone_vad_shm_store_u32(&hdr->write_idx, 60u);
    sone_vad_shm_store_u32(&hdr->read_idx, 50u);
    CHECK(sone_vad_shm_available_read(hdr) == 10u, "avail read mismatch");
    CHECK(sone_vad_shm_available_write(hdr) == 54u, "avail write mismatch");
    /* Wrap past UINT32_MAX */
    sone_vad_shm_store_u32(&hdr->write_idx, 4u);
    sone_vad_shm_store_u32(&hdr->read_idx, UINT32_MAX - 5u);
    CHECK(sone_vad_shm_available_read(hdr) == 10u, "wrap avail read mismatch");
    CHECK(sone_vad_shm_available_write(hdr) == 54u, "wrap avail write mismatch");
    free(raw);
}

/* -------------------------------------------------------------------------- */
/* 2. Lock-Free SPSC Ring Buffer (Wrap + 2-Thread Concurrency)                */
/* -------------------------------------------------------------------------- */

static void test_spsc_wrap_and_integrity(void) {
    CHECK(sone_spsc_create(1000u, 2u) == NULL, "non-pow2 capacity must return NULL");
    CHECK(sone_spsc_create(64u, 0u) == NULL, "zero channels must return NULL");

    SoneSpscRing *r = sone_spsc_create(64u, 2u);
    CHECK(r != NULL, "spsc create failed");
    CHECK(sone_spsc_available_read(r) == 0u, "initial read must be 0");
    CHECK(sone_spsc_available_write(r) == 64u, "initial write must be 64");

    float in[40 * 2];
    float out[40 * 2];
    uint32_t seq = 0u;
    for (int iter = 0; iter < 500; ++iter) {
        for (uint32_t i = 0u; i < 40u; ++i) {
            in[i * 2u] = (float)(seq + i);
            in[i * 2u + 1u] = -(float)(seq + i);
        }
        uint32_t w = sone_spsc_write(r, in, 40u);
        CHECK(w == 40u, "expected full 40-frame write");
        CHECK(sone_spsc_available_read(r) == 40u, "expected 40 readable");
        uint32_t rd = sone_spsc_read(r, out, 40u);
        CHECK(rd == 40u, "expected full 40-frame read");
        for (uint32_t i = 0u; i < 40u; ++i) {
            CHECK(out[i * 2u] == in[i * 2u] && out[i * 2u + 1u] == in[i * 2u + 1u], "sample corruption on wrap");
        }
        seq += 40u;
    }

    /* Full saturation test */
    float big[80 * 2];
    memset(big, 0, sizeof(big));
    CHECK(sone_spsc_write(r, big, 80u) == 64u, "write must clamp to capacity");
    CHECK(sone_spsc_available_write(r) == 0u, "ring must report full");
    CHECK(sone_spsc_write(r, big, 1u) == 0u, "write to full ring must return 0");
    CHECK(sone_spsc_read(r, big, 80u) == 64u, "read must clamp to available");
    CHECK(sone_spsc_available_read(r) == 0u, "ring must report empty");
    sone_spsc_destroy(r);
}

typedef struct SpscThreadCtx {
    SoneSpscRing *ring;
    uint32_t total_frames;
    int corrupted;
} SpscThreadCtx;

static DWORD WINAPI spsc_producer_thread(LPVOID arg) {
    SpscThreadCtx *ctx = (SpscThreadCtx *)arg;
    float buf[128 * 2];
    uint32_t sent = 0u;
    while (sent < ctx->total_frames) {
        uint32_t chunk = (ctx->total_frames - sent > 128u) ? 128u : (ctx->total_frames - sent);
        for (uint32_t i = 0u; i < chunk; ++i) {
            float v = (float)((sent + i) & 0xFFFFu);
            buf[i * 2u] = v;
            buf[i * 2u + 1u] = v + 0.5f;
        }
        uint32_t w = sone_spsc_write(ctx->ring, buf, chunk);
        sent += w;
        if (w == 0u) SwitchToThread();
        else if (w < chunk) {
            /* Keep partial progress exact */
            for (uint32_t r = 0u; r < chunk - w; ++r) {
                /* Remaining frames will be rewritten next iteration */
                (void)r;
            }
        }
    }
    return 0;
}

static void test_spsc_multithreaded(void) {
    SoneSpscRing *r = sone_spsc_create(1024u, 2u);
    CHECK(r != NULL, "spsc create failed");

    SpscThreadCtx ctx = { r, 262144u, 0 };
    HANDLE prod = CreateThread(NULL, 0, spsc_producer_thread, &ctx, 0, NULL);
    CHECK(prod != NULL, "producer thread failed");

    float buf[97 * 2]; /* prime chunk size stresses wrap boundaries */
    uint32_t got_total = 0u;
    while (got_total < ctx.total_frames) {
        uint32_t want = (ctx.total_frames - got_total > 97u) ? 97u : (ctx.total_frames - got_total);
        uint32_t n = sone_spsc_read(r, buf, want);
        for (uint32_t i = 0u; i < n; ++i) {
            float exp_v = (float)((got_total + i) & 0xFFFFu);
            if (buf[i * 2u] != exp_v || buf[i * 2u + 1u] != exp_v + 0.5f) {
                ctx.corrupted = 1;
                break;
            }
        }
        got_total += n;
        if (n == 0u) SwitchToThread();
    }
    WaitForSingleObject(prod, 5000);
    CloseHandle(prod);
    sone_spsc_destroy(r);
    CHECK(ctx.corrupted == 0, "multithreaded SPSC sample integrity failed");
}

/* -------------------------------------------------------------------------- */
/* 3. Delay Line Exact Sample Offset                                          */
/* -------------------------------------------------------------------------- */

static void test_delay_line_exact_offset(void) {
    const uint32_t sr = 48000u;
    const uint32_t delay_ms = 120u;
    const uint32_t delay_frames = (sr * delay_ms) / 1000u; /* 5760 frames */

    SoneSpscRing *r = sone_spsc_create(16384u, 2u);
    CHECK(r != NULL, "spsc create failed");

    /* Pre-fill silence matching target delay offset */
    float *zeros = (float *)calloc((size_t)delay_frames * 2u, sizeof(float));
    CHECK(zeros != NULL, "calloc failed");
    CHECK(sone_spsc_write(r, zeros, delay_frames) == delay_frames, "prefill failed");
    free(zeros);

    float impulse[2] = { 1.0f, -1.0f };
    CHECK(sone_spsc_write(r, impulse, 1u) == 1u, "impulse write failed");

    int32_t found_at = -1;
    for (uint32_t i = 0u; i < delay_frames + 10u; ++i) {
        float frame[2] = { 0.0f, 0.0f };
        if (sone_spsc_read(r, frame, 1u) == 1u) {
            if (frame[0] == 1.0f && frame[1] == -1.0f) {
                found_at = (int32_t)i;
                break;
            }
        }
    }
    sone_spsc_destroy(r);
    CHECK(found_at == (int32_t)delay_frames, "impulse did not arrive at exact 120ms (5760-frame) offset");
}

/* -------------------------------------------------------------------------- */
/* 4. PID + Fractional ASRC Drift Immunity (+/-300 ppm over 60 seconds)       */
/* -------------------------------------------------------------------------- */

static void simulate_clock_drift(double drift_ppm) {
    const double fs = 48000.0;
    const double dt = 0.01; /* 10 ms callback cadence */
    const double target_fill = 4800.0; /* 100 ms target watermark */
    const double max_fill = 16384.0;

    SoneAsrcPid pid;
    sone_asrc_pid_init(&pid, target_fill);

    double fill = target_fill;
    double block_out = fs * dt;
    double block_in = block_out * (1.0 + drift_ppm * 1e-6);
    int underruns = 0;
    int overruns = 0;

    for (int step = 0; step < 6000; ++step) { /* 60 seconds */
        double ratio = sone_asrc_pid_update(&pid, fill, dt);
        CHECK(ratio >= 0.995 && ratio <= 1.005, "ASRC ratio escaped +/-0.5% bound");
        fill += block_in - block_out * ratio;
        if (fill <= 0.0) { underruns++; fill = 0.0; }
        if (fill >= max_fill) { overruns++; fill = max_fill; }
    }

    CHECK(underruns == 0, "ASRC suffered underrun under +/-300ppm drift");
    CHECK(overruns == 0, "ASRC suffered overrun under +/-300ppm drift");
    CHECK(fabs(fill - target_fill) < 120.0, "ASRC failed to converge near target watermark");
    double expected_ratio = 1.0 + drift_ppm * 1e-6;
    CHECK(fabs(pid.ratio - expected_ratio) < 0.0001, "ASRC steady-state ratio did not track drift");
}

static void test_asrc_pid_drift_plus_300ppm(void) {
    simulate_clock_drift(+300.0);
}

static void test_asrc_pid_drift_minus_300ppm(void) {
    simulate_clock_drift(-300.0);
}

static void test_asrc_resampler_accuracy(void) {
    SoneAsrcPid pid;
    sone_asrc_pid_init(&pid, 1024.0);
    pid.ratio = 1.0;

    float in_lr[256 * 2];
    float out_lr[256 * 2];
    for (uint32_t i = 0u; i < 256u; ++i) {
        in_lr[i * 2u] = sinf(2.0f * (float)M_PI * (float)i / 64.0f);
        in_lr[i * 2u + 1u] = cosf(2.0f * (float)M_PI * (float)i / 64.0f);
    }

    uint32_t consumed = 0u;
    uint32_t prod = sone_asrc_process_stereo(&pid, in_lr, 256u, out_lr, 256u, &consumed);
    CHECK(prod == 256u && consumed == 256u, "nominal 1.0 ratio must consume/produce exact count");
    for (uint32_t i = 0u; i < 256u; ++i) {
        CHECK(fabsf(out_lr[i * 2u] - in_lr[i * 2u]) < 1e-6f, "nominal L must be bit-accurate");
        CHECK(fabsf(out_lr[i * 2u + 1u] - in_lr[i * 2u + 1u]) < 1e-6f, "nominal R must be bit-accurate");
    }

    /* High ratio (+0.5%) should consume more input frames than output frames */
    sone_asrc_pid_init(&pid, 1024.0);
    pid.ratio = 1.005;
    float in_big[1024 * 2];
    float out_big[1000 * 2];
    for (uint32_t i = 0u; i < 1024u; ++i) {
        in_big[i * 2u] = (float)i * 0.0005f;
        in_big[i * 2u + 1u] = -(float)i * 0.0005f;
    }
    prod = sone_asrc_process_stereo(&pid, in_big, 1024u, out_big, 1000u, &consumed);
    CHECK(prod == 1000u, "expected 1000 output frames");
    CHECK(fabs(((double)consumed + pid.phase) - 1005.0) < 1e-6, "exact phase conservation failed at ratio 1.005");
    CHECK(consumed == 1004u || consumed == 1005u, "expected 1004..1005 input frames consumed at ratio 1.005");

    /* Chunk boundary continuity: two 500-frame blocks match a single 1000-frame block */
    SoneAsrcPid pid2;
    sone_asrc_pid_init(&pid2, 1024.0);
    pid2.ratio = 1.005;
    float out_split[1000 * 2];
    uint32_t c1 = 0u, c2 = 0u;
    uint32_t p1 = sone_asrc_process_stereo(&pid2, in_big, 1024u, out_split, 500u, &c1);
    uint32_t p2 = sone_asrc_process_stereo(&pid2, in_big + c1 * 2u, 1024u - c1, out_split + 500 * 2, 500u, &c2);
    CHECK(p1 == 500u && p2 == 500u, "split ASRC block output count mismatch");
    for (uint32_t i = 0u; i < 1000u; ++i) {
        CHECK(fabsf(out_split[i * 2u] - out_big[i * 2u]) < 1e-5f, "chunk boundary discontinuity in ASRC L");
        CHECK(fabsf(out_split[i * 2u + 1u] - out_big[i * 2u + 1u]) < 1e-5f, "chunk boundary discontinuity in ASRC R");
    }
}

/* -------------------------------------------------------------------------- */
/* 5. Virtual Mic DSP (Soft-Mute Ramp, Noise Gate, Gain & Soft Limiter)       */
/* -------------------------------------------------------------------------- */

static void test_mic_dsp_soft_mute_click_free(void) {
    SoneMicDspState dsp;
    sone_mic_dsp_init(&dsp, 48000u);
    sone_mic_dsp_configure(&dsp, 0.0f, true, false, -42.0f, 5.0f, 120.0f);

    const uint32_t frames = 960u; /* 20 ms (> 12 ms ramp) */
    float *buf = (float *)malloc((size_t)frames * 2u * sizeof(float));
    CHECK(buf != NULL, "malloc failed");
    for (uint32_t i = 0u; i < frames; ++i) {
        buf[i * 2u] = 0.5f;
        buf[i * 2u + 1u] = 0.5f;
    }
    sone_mic_dsp_process_stereo(&dsp, buf, frames);

    float max_step = 0.0f;
    for (uint32_t i = 1u; i < frames; ++i) {
        float step = fabsf(buf[i * 2u] - buf[(i - 1u) * 2u]);
        if (step > max_step) max_step = step;
    }
    float end_sample = fabsf(buf[(frames - 1u) * 2u]);
    free(buf);
    CHECK(max_step < 0.005f, "soft-mute ramp had a click/discontinuity");
    CHECK(end_sample < 1e-5f, "soft-mute did not reach silence after 20ms");
    CHECK(dsp.mute_gain == 0.0f, "mute_gain must settle at 0.0");
}

static void test_mic_dsp_noise_gate_and_limiter(void) {
    SoneMicDspState dsp;
    sone_mic_dsp_init(&dsp, 48000u);
    sone_mic_dsp_configure(&dsp, 0.0f, false, true, -30.0f, 2.0f, 25.0f);

    /* Feed very quiet noise (-60 dBFS) for 200ms -> gate must close */
    float buf[960 * 2];
    for (int blk = 0; blk < 10; ++blk) {
        for (uint32_t i = 0u; i < 960u; ++i) {
            buf[i * 2u] = 0.001f;
            buf[i * 2u + 1u] = 0.001f;
        }
        sone_mic_dsp_process_stereo(&dsp, buf, 960u);
    }
    CHECK(!dsp.gate_open, "noise gate must close on -60 dBFS signal");
    CHECK(dsp.gate_gain < 0.05f, "gate gain must attenuate silence");

    /* Feed loud speech (-6 dBFS) for 40ms -> gate must open */
    for (int blk = 0; blk < 2; ++blk) {
        for (uint32_t i = 0u; i < 960u; ++i) {
            buf[i * 2u] = 0.5f;
            buf[i * 2u + 1u] = 0.5f;
        }
        sone_mic_dsp_process_stereo(&dsp, buf, 960u);
    }
    CHECK(dsp.gate_open, "noise gate must open on -6 dBFS signal");
    CHECK(dsp.gate_gain > 0.9f, "gate gain must recover to near 1.0");

    /* Extreme +24 dB boost must be soft-limited below 1.0 */
    sone_mic_dsp_configure(&dsp, 24.0f, false, false, -60.0f, 2.0f, 50.0f);
    for (uint32_t i = 0u; i < 960u; ++i) {
        buf[i * 2u] = 0.8f;
        buf[i * 2u + 1u] = -0.8f;
    }
    sone_mic_dsp_process_stereo(&dsp, buf, 960u);
    CHECK(fabsf(buf[959 * 2]) <= 0.97f && fabsf(buf[959 * 2 + 1]) <= 0.97f, "soft limiter failed to cap +24dB boost");
}

/* -------------------------------------------------------------------------- */
/* 6. Live Windows Core Audio, Bus Probe & FFI TSV Round-Trip                 */
/* -------------------------------------------------------------------------- */

static void test_live_core_audio_and_ffi_tsv(void) {
    CHECK(sone_pal_init(0u) == 0, "sone_pal_init failed");

    SoneEndpointInfo eps[SONE_MAX_ENDPOINTS];
    int32_t n = sone_pal_enum_endpoints(SONE_FLOW_ALL, eps, SONE_MAX_ENDPOINTS);
    CHECK(n >= 0, "sone_pal_enum_endpoints failed");
    printf("    [live] enumerated %d Windows Core Audio endpoint(s)\n", (int)n);
    for (int32_t i = 0; i < n; ++i) {
        CHECK(eps[i].id[0] != '\0', "endpoint id must not be empty");
        CHECK(eps[i].volume_scalar >= -0.01f && eps[i].volume_scalar <= 1.01f, "endpoint vol out of range");
        CHECK(eps[i].sample_rate > 0u, "endpoint sample rate must be > 0");
    }

    /* Metering paused -> O(1) -120 dBFS fast path */
    sone_pal_metering_set_enabled(false);
    CHECK(!sone_pal_metering_is_enabled(), "metering should be disabled");
    if (n > 0) {
        float l = 1.0f, r = 1.0f, db = 0.0f;
        CHECK(sone_pal_get_endpoint_peak(eps[0].id, &l, &r, &db) == 0, "idle peak failed");
        CHECK(l == 0.0f && r == 0.0f && db == -120.0f, "idle peak must return silence");
        int32_t lm = 1, rm = 1, dbc = 0;
        CHECK(sone_ffi_get_endpoint_peak_i32(eps[0].id, &lm, &rm, &dbc) == 0, "ffi peak failed");
        CHECK(lm == 0 && rm == 0 && dbc == -12000, "ffi idle peak mismatch");
    }

    /* FFI TSV round-trip column checks */
    size_t len = 0u;
    char *ep_tsv = sone_ffi_enum_endpoints_tsv(SONE_FLOW_ALL, &len);
    CHECK(ep_tsv != NULL, "ep_tsv NULL");
    if (n > 0) {
        CHECK(count_tsv_cols(ep_tsv) == 16, "enum_endpoints_tsv must have 16 columns");
    }
    sone_pal_free(ep_tsv);

    char *bus_tsv = sone_ffi_bus_probe_tsv(&len);
    CHECK(bus_tsv != NULL && count_tsv_cols(bus_tsv) == 9, "bus_probe_tsv must have 9 columns");
    printf("    [live] bus probe: %s\n", bus_tsv);
    sone_pal_free(bus_tsv);

    char *hfp_tsv = sone_ffi_bt_hfp_status_tsv(&len);
    CHECK(hfp_tsv != NULL && count_tsv_cols(hfp_tsv) == 7, "bt_hfp_status_tsv must have 7 columns");
    sone_pal_free(hfp_tsv);

    char *sess_tsv = sone_ffi_enum_sessions_tsv(&len);
    CHECK(sess_tsv != NULL, "sess_tsv NULL");
    if (len > 0u) {
        CHECK(count_tsv_cols(sess_tsv) == 10, "enum_sessions_tsv must have 10 columns");
    }
    sone_pal_free(sess_tsv);

    int32_t running = -1;
    char *sync_tsv = sone_ffi_sync_stats_tsv(&running, &len);
    CHECK(sync_tsv != NULL && running == 0 && count_tsv_cols(sync_tsv) == 10, "sync_stats_tsv must have 10 columns");
    sone_pal_free(sync_tsv);

    char *mic_tsv = sone_ffi_mic_bus_stats_tsv(&len);
    CHECK(mic_tsv != NULL && count_tsv_cols(mic_tsv) == 8, "mic_bus_stats_tsv must have 8 columns");
    sone_pal_free(mic_tsv);

    char *ev_tsv = sone_ffi_poll_events_tsv(&len);
    CHECK(ev_tsv != NULL, "ev_tsv NULL");
    sone_pal_free(ev_tsv);

    /* Calibration pulse toggle */
    CHECK(sone_pal_calib_pulse_start(90u, 0.4f, 0x3u) == 0, "calib start failed");
    sone_pal_calib_pulse_stop();

    sone_pal_shutdown();
}

/* -------------------------------------------------------------------------- */
/* 7. Win32 Utilities (Clock, CSPRNG, Atomic File IO)                         */
/* -------------------------------------------------------------------------- */

static void test_win32_utilities(void) {
    uint64_t t0 = sone_pal_monotonic_ns();
    Sleep(5);
    uint64_t t1 = sone_pal_monotonic_ns();
    CHECK(t1 > t0, "monotonic clock must advance");

    int64_t now = sone_pal_unix_now_s();
    CHECK(now > 1700000000LL, "unix_now_s out of range");

    uint8_t rnd[32] = { 0 };
    CHECK(sone_pal_random_bytes(rnd, sizeof(rnd)), "CSPRNG failed");
    int nonzero = 0;
    for (size_t i = 0u; i < sizeof(rnd); ++i) {
        if (rnd[i] != 0u) nonzero++;
    }
    CHECK(nonzero > 0, "CSPRNG returned all zeros");

    size_t dlen = 0u;
    char *dir = sone_pal_app_data_dir(&dlen);
    CHECK(dir != NULL && dlen > 0u, "app_data_dir failed");

    char path[MAX_PATH * 2];
    snprintf(path, sizeof(path), "%s\\sone_test_atomic.tmpcheck", dir);
    const char *payload = "sone-atomic-test-payload\n";
    CHECK(sone_pal_file_write_atomic(path, payload, strlen(payload)), "atomic write failed");
    CHECK(sone_pal_file_exists(path), "written file must exist");

    size_t rlen = 0u;
    char *got = sone_pal_file_read(path, &rlen);
    CHECK(got != NULL && rlen == strlen(payload) && strcmp(got, payload) == 0, "atomic readback mismatch");
    sone_pal_free(got);
    remove(path);
    CHECK(!sone_pal_file_exists(path), "removed file must not exist");
    sone_pal_free(dir);
}

int main(void) {
    printf("=== Sone C11 Engine & DSP Unit Tests ===\n");
    RUN_TEST(test_vad_shm_layout);
    RUN_TEST(test_spsc_wrap_and_integrity);
    RUN_TEST(test_spsc_multithreaded);
    RUN_TEST(test_delay_line_exact_offset);
    RUN_TEST(test_asrc_pid_drift_plus_300ppm);
    RUN_TEST(test_asrc_pid_drift_minus_300ppm);
    RUN_TEST(test_asrc_resampler_accuracy);
    RUN_TEST(test_mic_dsp_soft_mute_click_free);
    RUN_TEST(test_mic_dsp_noise_gate_and_limiter);
    RUN_TEST(test_live_core_audio_and_ffi_tsv);
    RUN_TEST(test_win32_utilities);

    printf("=== Summary: %d/%d passed (%d failed) ===\n",
           g_tests_run - g_tests_failed, g_tests_run, g_tests_failed);
    return (g_tests_failed == 0) ? 0 : 1;
}
