/*
 * Sone Virtual Audio Driver (sone-vad) - Shared Memory Ring Protocol (v1)
 *
 * Dual-mode header compatible with:
 *   - User-space C11 engine (`src/pal/sone_sync_engine.c`, `src/pal/sone_audio_pal.c`)
 *   - Kernel-mode WDM / PortCls WaveRT miniport (`driver/sone-vad/sone_vad.c`)
 *
 * Topology:
 *   - `Global\SoneVadSpeakerShm`: kernel WaveRT render -> user Sone engine capture
 *   - `Global\SoneVadMicShm`:     user Sone engine DSP -> kernel WaveRT capture
 *
 * All ring operations are single-producer single-consumer (SPSC) lock-free,
 * using monotonic wrapping 32-bit frame indices and acquire/release ordering.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef _KERNEL_MODE
#include <ntddk.h>
#else
#include <stdatomic.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------- */
/* Protocol Constants & Identifiers                                           */
/* -------------------------------------------------------------------------- */

#define SONE_VAD_SHM_MAGIC           0x534F4E4556414431ULL  /* "SONEVAD1" */
#define SONE_VAD_SHM_VERSION         1u

#define SONE_VAD_HARDWARE_ID         L"ROOT\\SONEVAD"
#define SONE_VAD_DEVICE_INTERFACE_SPK L"\\\\.\\SoneVadSpeaker"
#define SONE_VAD_DEVICE_INTERFACE_MIC L"\\\\.\\SoneVadMic"

#define SONE_VAD_SPEAKER_SHM_NAME    L"Global\\SoneVadSpeakerShm"
#define SONE_VAD_MIC_SHM_NAME        L"Global\\SoneVadMicShm"

#define SONE_VAD_DEFAULT_SAMPLE_RATE 48000u
#define SONE_VAD_DEFAULT_CHANNELS    2u
#define SONE_VAD_DEFAULT_CAP_FRAMES  16384u   /* ~341 ms @ 48 kHz, power of 2 */

/* SoneVadShmHeader.active_flags bits */
#define SONE_VAD_FLAG_DRIVER_READY     (1u << 0)
#define SONE_VAD_FLAG_STREAM_ACTIVE    (1u << 1)
#define SONE_VAD_FLAG_CLIENT_CONNECTED (1u << 2)
#define SONE_VAD_FLAG_FORMAT_LOCKED    (1u << 3)
#define SONE_VAD_FLAG_OVERFLOW_DROP    (1u << 4)

/* Control IOCTLs (METHOD_BUFFERED) */
#define SONE_VAD_IOCTL_BASE            0x8000u
#define IOCTL_SONE_VAD_GET_INFO        0x80002000u
#define IOCTL_SONE_VAD_SET_ACTIVE      0x80002004u
#define IOCTL_SONE_VAD_GET_XRUNS       0x80002008u

/* -------------------------------------------------------------------------- */
/* Cache-Line-Aligned Shared Memory Header (Exactly 128 bytes)                */
/* -------------------------------------------------------------------------- */

#ifdef _KERNEL_MODE
typedef volatile LONG SoneVadAtomicU32;
typedef volatile LONGLONG SoneVadAtomicU64;
#else
typedef _Atomic uint32_t SoneVadAtomicU32;
typedef _Atomic uint64_t SoneVadAtomicU64;
#endif

#if defined(_MSC_VER)
#define SONE_VAD_ALIGN64 __declspec(align(64))
#else
#define SONE_VAD_ALIGN64 _Alignas(64)
#endif

typedef struct SONE_VAD_ALIGN64 SoneVadShmHeader {
    /* Cache line 0: immutable format + producer/driver status (64 bytes) */
    uint64_t         magic;            /* SONE_VAD_SHM_MAGIC */
    uint32_t         version;          /* SONE_VAD_SHM_VERSION */
    uint32_t         sample_rate;      /* e.g. 48000 */
    uint32_t         channels;         /* e.g. 2 (interleaved float32 PCM) */
    uint32_t         capacity_frames;  /* Power-of-2 ring capacity in frames */
    uint32_t         frame_bytes;      /* channels * sizeof(float) */
    SoneVadAtomicU32 active_flags;     /* SONE_VAD_FLAG_* */
    SoneVadAtomicU32 xrun_count;       /* Underrun/overrun counter */
    uint32_t         reserved0;
    SoneVadAtomicU64 heartbeat_ns;     /* Producer monotonic timestamp */
    uint8_t          pad0[16];

    /* Cache line 1: hot SPSC indices (64 bytes) */
    SoneVadAtomicU32 write_idx;        /* Monotonic wrapping frame index */
    SoneVadAtomicU32 read_idx;         /* Monotonic wrapping frame index */
    SoneVadAtomicU64 frames_written;   /* Diagnostic cumulative counter */
    SoneVadAtomicU64 frames_read;      /* Diagnostic cumulative counter */
    uint8_t          pad1[40];
} SoneVadShmHeader;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(SoneVadShmHeader) == 128, "SoneVadShmHeader must be exactly 128 bytes (2 cache lines)");
_Static_assert(offsetof(SoneVadShmHeader, write_idx) == 64, "SoneVadShmHeader hot indices must start at cache line 1");
#endif

typedef struct SoneVadIoctlInfo {
    uint64_t magic;
    uint32_t version;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t capacity_frames;
    uint32_t active_flags;
    uint32_t xrun_count;
} SoneVadIoctlInfo;

/* -------------------------------------------------------------------------- */
/* Inline Helper Math (Safe in Both User C11 and Kernel WDK)                  */
/* -------------------------------------------------------------------------- */

static inline bool sone_vad_is_pow2(uint32_t x) {
    return x != 0u && (x & (x - 1u)) == 0u;
}

static inline size_t sone_vad_shm_total_bytes(uint32_t capacity_frames, uint32_t channels) {
    return sizeof(SoneVadShmHeader) + (size_t)capacity_frames * (size_t)channels * sizeof(float);
}

static inline float *sone_vad_shm_pcm_ptr(SoneVadShmHeader *hdr) {
    return (float *)((uint8_t *)hdr + sizeof(SoneVadShmHeader));
}

static inline uint32_t sone_vad_shm_load_u32(const SoneVadAtomicU32 *p) {
#ifdef _KERNEL_MODE
    return (uint32_t)InterlockedCompareExchange((volatile LONG *)p, 0, 0);
#else
    return atomic_load_explicit((SoneVadAtomicU32 *)p, memory_order_acquire);
#endif
}

static inline void sone_vad_shm_store_u32(SoneVadAtomicU32 *p, uint32_t v) {
#ifdef _KERNEL_MODE
    InterlockedExchange((volatile LONG *)p, (LONG)v);
#else
    atomic_store_explicit(p, v, memory_order_release);
#endif
}

static inline uint32_t sone_vad_shm_available_read(const SoneVadShmHeader *hdr) {
    uint32_t w = sone_vad_shm_load_u32(&hdr->write_idx);
    uint32_t r = sone_vad_shm_load_u32(&hdr->read_idx);
    uint32_t avail = w - r;
    return (avail <= hdr->capacity_frames) ? avail : 0u;
}

static inline uint32_t sone_vad_shm_available_write(const SoneVadShmHeader *hdr) {
    uint32_t avail_r = sone_vad_shm_available_read(hdr);
    return (avail_r <= hdr->capacity_frames) ? (hdr->capacity_frames - avail_r) : 0u;
}

#ifdef __cplusplus
}
#endif
