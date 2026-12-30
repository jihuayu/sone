/*
 * Sone Virtual Audio Driver (sone-vad) - Tier 2 WaveRT Miniport Scaffold
 *
 * Ultra-thin WDM / PortCls WaveRT miniport exposing:
 *   - "Sone Virtual Speaker" (Render endpoint -> writes PCM to Global\SoneVadSpeakerShm)
 *   - "Sone Virtual Mic"     (Capture endpoint <- reads PCM from Global\SoneVadMicShm)
 *
 * Zero DSP runs in kernel space. All routing, delay compensation, PID/ASRC
 * clock-drift control, noise gating, and hot-swap logic remain in Sone's
 * user-space C11 engine (`src/pal/`).
 *
 * Build target: Windows Driver Kit (WDK 11) with KMDF / PortCls (`portcls.lib`).
 * When compiled outside WDK (no `_KERNEL_MODE`), this file acts as a cleanly
 * documented reference scaffold with zero unresolved kernel symbols.
 */
#include "sone_vad_shm.h"

#ifdef _KERNEL_MODE

#include <portcls.h>
#include <stdunk.h>

#define SONE_VAD_POOL_TAG 'enoS'

typedef struct SoneVadSection {
    HANDLE            section_handle;
    PVOID             kernel_view;
    SIZE_T            view_size;
    SoneVadShmHeader *header;
} SoneVadSection;

typedef struct SoneVadDeviceContext {
    PDEVICE_OBJECT physical_device;
    SoneVadSection speaker_shm;
    SoneVadSection mic_shm;
    ULONG          sample_rate;
    ULONG          channels;
    ULONG          capacity_frames;
} SoneVadDeviceContext;

static NTSTATUS sone_vad_create_shm_section(
    SoneVadSection *sec,
    PCWSTR name,
    ULONG sample_rate,
    ULONG channels,
    ULONG capacity_frames
) {
    if (!sec || !name || !sone_vad_is_pow2(capacity_frames)) {
        return STATUS_INVALID_PARAMETER;
    }

    SIZE_T total_bytes = sone_vad_shm_total_bytes(capacity_frames, channels);
    LARGE_INTEGER max_size;
    max_size.QuadPart = (LONGLONG)total_bytes;

    UNICODE_STRING section_name;
    RtlInitUnicodeString(&section_name, name);

    OBJECT_ATTRIBUTES obj_attr;
    InitializeObjectAttributes(
        &obj_attr,
        &section_name,
        OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE,
        NULL,
        NULL
    );

    HANDLE h_section = NULL;
    NTSTATUS status = ZwCreateSection(
        &h_section,
        SECTION_ALL_ACCESS,
        &obj_attr,
        &max_size,
        PAGE_READWRITE,
        SEC_COMMIT,
        NULL
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }

    PVOID view = NULL;
    SIZE_T view_size = total_bytes;
    status = ZwMapViewOfSection(
        h_section,
        ZwCurrentProcess(),
        &view,
        0,
        total_bytes,
        NULL,
        &view_size,
        ViewUnmap,
        0,
        PAGE_READWRITE
    );
    if (!NT_SUCCESS(status)) {
        ZwClose(h_section);
        return status;
    }

    RtlZeroMemory(view, total_bytes);
    SoneVadShmHeader *hdr = (SoneVadShmHeader *)view;
    hdr->magic           = SONE_VAD_SHM_MAGIC;
    hdr->version         = SONE_VAD_SHM_VERSION;
    hdr->sample_rate     = sample_rate;
    hdr->channels        = channels;
    hdr->capacity_frames = capacity_frames;
    hdr->frame_bytes     = channels * (ULONG)sizeof(float);
    sone_vad_shm_store_u32(&hdr->write_idx, 0u);
    sone_vad_shm_store_u32(&hdr->read_idx, 0u);
    sone_vad_shm_store_u32(&hdr->active_flags, SONE_VAD_FLAG_DRIVER_READY);

    sec->section_handle = h_section;
    sec->kernel_view    = view;
    sec->view_size      = view_size;
    sec->header         = hdr;
    return STATUS_SUCCESS;
}

static VOID sone_vad_destroy_shm_section(SoneVadSection *sec) {
    if (!sec) {
        return;
    }
    if (sec->header) {
        sone_vad_shm_store_u32(&sec->header->active_flags, 0u);
    }
    if (sec->kernel_view) {
        ZwUnmapViewOfSection(ZwCurrentProcess(), sec->kernel_view);
        sec->kernel_view = NULL;
    }
    if (sec->section_handle) {
        ZwClose(sec->section_handle);
        sec->section_handle = NULL;
    }
    sec->header = NULL;
    sec->view_size = 0;
}

/*
 * WaveRT Render Hook: copies interleaved float32 PCM from the kernel cyclic
 * DMA buffer into Global\SoneVadSpeakerShm (producer = kernel driver).
 */
VOID sone_vad_copy_speaker_to_shm(
    SoneVadShmHeader *hdr,
    const float *src_pcm,
    ULONG frames
) {
    if (!hdr || !src_pcm || frames == 0 || !sone_vad_is_pow2(hdr->capacity_frames)) {
        return;
    }

    ULONG cap = hdr->capacity_frames;
    ULONG mask = cap - 1u;
    ULONG avail_w = sone_vad_shm_available_write(hdr);
    if (frames > avail_w) {
        InterlockedIncrement(&hdr->xrun_count);
        frames = avail_w;
    }
    if (frames == 0) {
        return;
    }

    float *dst = sone_vad_shm_pcm_ptr(hdr);
    ULONG w = sone_vad_shm_load_u32(&hdr->write_idx);
    ULONG start = w & mask;
    ULONG first = cap - start;
    if (first > frames) {
        first = frames;
    }
    ULONG ch = hdr->channels;
    RtlCopyMemory(dst + (SIZE_T)start * ch, src_pcm, (SIZE_T)first * ch * sizeof(float));
    if (frames > first) {
        RtlCopyMemory(dst, src_pcm + (SIZE_T)first * ch, (SIZE_T)(frames - first) * ch * sizeof(float));
    }
    sone_vad_shm_store_u32(&hdr->write_idx, w + frames);
}

/*
 * WaveRT Capture Hook: reads interleaved float32 PCM from Global\SoneVadMicShm
 * into the kernel cyclic DMA buffer (consumer = kernel driver). Outputs
 * silence on underrun so calling apps never hear stale ring data.
 */
VOID sone_vad_copy_shm_to_mic(
    SoneVadShmHeader *hdr,
    float *dst_pcm,
    ULONG frames
) {
    if (!dst_pcm || frames == 0) {
        return;
    }
    if (!hdr || !sone_vad_is_pow2(hdr->capacity_frames)) {
        RtlZeroMemory(dst_pcm, (SIZE_T)frames * SONE_VAD_DEFAULT_CHANNELS * sizeof(float));
        return;
    }

    ULONG ch = hdr->channels;
    ULONG cap = hdr->capacity_frames;
    ULONG mask = cap - 1u;
    ULONG avail_r = sone_vad_shm_available_read(hdr);
    ULONG to_copy = (frames <= avail_r) ? frames : avail_r;

    if (to_copy > 0) {
        const float *src = sone_vad_shm_pcm_ptr(hdr);
        ULONG r = sone_vad_shm_load_u32(&hdr->read_idx);
        ULONG start = r & mask;
        ULONG first = cap - start;
        if (first > to_copy) {
            first = to_copy;
        }
        RtlCopyMemory(dst_pcm, src + (SIZE_T)start * ch, (SIZE_T)first * ch * sizeof(float));
        if (to_copy > first) {
            RtlCopyMemory(
                dst_pcm + (SIZE_T)first * ch,
                src,
                (SIZE_T)(to_copy - first) * ch * sizeof(float)
            );
        }
        sone_vad_shm_store_u32(&hdr->read_idx, r + to_copy);
    }

    if (to_copy < frames) {
        InterlockedIncrement(&hdr->xrun_count);
        RtlZeroMemory(
            dst_pcm + (SIZE_T)to_copy * ch,
            (SIZE_T)(frames - to_copy) * ch * sizeof(float)
        );
    }
}

static NTSTATUS sone_vad_add_device(PDRIVER_OBJECT driver_obj, PDEVICE_OBJECT pdo) {
    UNREFERENCED_PARAMETER(driver_obj);
    /*
     * PortCls registration steps:
     *   1. PcAddAdapterDevice(driver_obj, pdo, sone_vad_start_device, 4, sizeof(SoneVadDeviceContext))
     *   2. Create speaker & mic WaveRT topology + wave miniport subdevices via PcRegisterSubdevice
     *   3. Connect topology <-> wave physical connections via PcRegisterPhysicalConnection
     */
    UNREFERENCED_PARAMETER(pdo);
    return STATUS_SUCCESS;
}

static NTSTATUS sone_vad_start_device(PDEVICE_OBJECT fdo, PIRP irp, PRESOURCELIST res) {
    UNREFERENCED_PARAMETER(fdo);
    UNREFERENCED_PARAMETER(irp);
    UNREFERENCED_PARAMETER(res);

    SoneVadSection spk = { 0 };
    SoneVadSection mic = { 0 };
    NTSTATUS status = sone_vad_create_shm_section(
        &spk,
        SONE_VAD_SPEAKER_SHM_NAME,
        SONE_VAD_DEFAULT_SAMPLE_RATE,
        SONE_VAD_DEFAULT_CHANNELS,
        SONE_VAD_DEFAULT_CAP_FRAMES
    );
    if (!NT_SUCCESS(status)) {
        return status;
    }
    status = sone_vad_create_shm_section(
        &mic,
        SONE_VAD_MIC_SHM_NAME,
        SONE_VAD_DEFAULT_SAMPLE_RATE,
        SONE_VAD_DEFAULT_CHANNELS,
        SONE_VAD_DEFAULT_CAP_FRAMES
    );
    if (!NT_SUCCESS(status)) {
        sone_vad_destroy_shm_section(&spk);
        return status;
    }
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver_obj, PUNICODE_STRING registry_path) {
    return PcInitializeAdapterDriver(driver_obj, registry_path, sone_vad_add_device);
}

#else

/* User-mode compile guard so linting / static analysis succeeds without WDK headers. */
int sone_vad_scaffold_protocol_version(void) {
    return (int)SONE_VAD_SHM_VERSION;
}

#endif
