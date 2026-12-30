/*
 * Sone Native Audio PAL - Windows Core Audio / WASAPI & Kova FFI Bridge
 *
 * Implements:
 *   - IMMDeviceEnumerator + IMMNotificationClient (event-driven wakeups, 0% idle CPU)
 *   - IPolicyConfig default/communications endpoint switching
 *   - IAudioEndpointVolume + on-demand IAudioMeterInformation (auto-paused when hidden)
 *   - IAudioSessionManager2 + dynamic IAudioPolicyConfigFactory per-app routing
 *   - Bluetooth A2DP vs HFP topology detection + HFP Auto-Protection
 *   - 3-Tier Virtual Bus detection (Tier 0 Loopback / Tier 1 Signed Cable / Tier 2 Sone VAD SHM)
 *   - Flat UTF-8 TSV / scaled-integer Kova FFI bridge (`sone_ffi_*`)
 */
#define _CRT_SECURE_NO_WARNINGS

#include "sone_audio_pal.h"
#include "sone_vad_shm.h"

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <endpointvolume.h>
#include <propsys.h>
#include <mmreg.h>
#include <ksmedia.h>
#include <psapi.h>

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Local GUIDs & Property Keys (avoids duplicate INITGUID with uuid.lib)      */
/* -------------------------------------------------------------------------- */

static const CLSID SONE_CLSID_MMDeviceEnumerator = {
    0xbcde0395, 0xe52f, 0x467c, { 0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e }
};
static const IID SONE_IID_IMMDeviceEnumerator = {
    0xa95664d2, 0x9614, 0x4f35, { 0xa7, 0x46, 0xde, 0x8d, 0xb6, 0x36, 0x17, 0xe6 }
};
static const IID SONE_IID_IMMNotificationClient = {
    0x7991eec9, 0x7e89, 0x4d85, { 0x83, 0x90, 0x6c, 0x70, 0x3c, 0xec, 0x60, 0xc0 }
};
static const IID SONE_IID_IAudioEndpointVolume = {
    0x5cdf2c82, 0x841e, 0x4546, { 0x97, 0x22, 0x0c, 0xf7, 0x40, 0x78, 0x22, 0x9a }
};
static const IID SONE_IID_IAudioMeterInformation = {
    0xc02216f6, 0x8c67, 0x4b5b, { 0x9d, 0x00, 0xd0, 0x08, 0xe7, 0x3e, 0x00, 0x64 }
};
static const IID SONE_IID_IAudioSessionManager2 = {
    0x77aa99a0, 0x1bd6, 0x484f, { 0x8b, 0xc7, 0x2c, 0x65, 0x4c, 0x9a, 0x9b, 0x6f }
};
static const IID SONE_IID_IAudioSessionControl2 = {
    0xbfb7ff88, 0x7239, 0x4fc9, { 0x8f, 0xa2, 0x07, 0xc9, 0x50, 0xbe, 0x9c, 0x6d }
};
static const IID SONE_IID_ISimpleAudioVolume = {
    0x87ce5498, 0x68d6, 0x44e5, { 0x92, 0x15, 0x6d, 0xa4, 0x7e, 0xf8, 0x83, 0xd8 }
};

/* Undocumented stable Win32 IPolicyConfig (Windows 7/8/10/11) */
static const CLSID SONE_CLSID_CPolicyConfigClient = {
    0x870af99c, 0x171d, 0x4f9e, { 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9 }
};
static const IID SONE_IID_IPolicyConfig = {
    0xf8679f50, 0x850a, 0x41cf, { 0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8 }
};

/* Undocumented Windows.Media.Internal.AudioPolicyConfig factory IIDs */
static const IID SONE_IID_IAudioPolicyConfigFactory_V2 = {
    0xab3d4648, 0xe242, 0x459f, { 0xb0, 0x2f, 0x54, 0x1c, 0x70, 0x30, 0x63, 0x24 }
};
static const IID SONE_IID_IAudioPolicyConfigFactory_V1 = {
    0x2a59116d, 0x6c4f, 0x45e0, { 0xa7, 0x4f, 0x70, 0x7e, 0x3f, 0xef, 0x92, 0x58 }
};

static const PROPERTYKEY SONE_PKEY_Device_FriendlyName = {
    { 0xa45c254e, 0xdf1c, 0x4efd, { 0x80, 0x20, 0x67, 0xd1, 0x46, 0xa8, 0x50, 0xe0 } }, 14
};
static const PROPERTYKEY SONE_PKEY_DeviceInterface_FriendlyName = {
    { 0x026e516e, 0xb814, 0x414b, { 0x83, 0xcd, 0x85, 0x6d, 0x6f, 0xef, 0x48, 0x22 } }, 2
};
static const PROPERTYKEY SONE_PKEY_AudioEngine_DeviceFormat = {
    { 0xf19f064d, 0x082c, 0x4e27, { 0xbc, 0x73, 0x68, 0x82, 0xa1, 0xbb, 0x8e, 0x4c } }, 0
};

/* -------------------------------------------------------------------------- */
/* IPolicyConfig & IAudioPolicyConfigFactory C Vtables                        */
/* -------------------------------------------------------------------------- */

typedef struct SoneIPolicyConfig SoneIPolicyConfig;
typedef struct SoneIPolicyConfigVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(SoneIPolicyConfig *self, REFIID riid, void **ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(SoneIPolicyConfig *self);
    ULONG   (STDMETHODCALLTYPE *Release)(SoneIPolicyConfig *self);
    HRESULT (STDMETHODCALLTYPE *GetMixFormat)(SoneIPolicyConfig *self, PCWSTR id, WAVEFORMATEX **ppFormat);
    HRESULT (STDMETHODCALLTYPE *GetDeviceFormat)(SoneIPolicyConfig *self, PCWSTR id, INT def, WAVEFORMATEX **ppFormat);
    HRESULT (STDMETHODCALLTYPE *ResetDeviceFormat)(SoneIPolicyConfig *self, PCWSTR id);
    HRESULT (STDMETHODCALLTYPE *SetDeviceFormat)(SoneIPolicyConfig *self, PCWSTR id, WAVEFORMATEX *pEpFmt, WAVEFORMATEX *pMixFmt);
    HRESULT (STDMETHODCALLTYPE *GetProcessingPeriod)(SoneIPolicyConfig *self, PCWSTR id, INT def, PINT64 pDef, PINT64 pMin);
    HRESULT (STDMETHODCALLTYPE *SetProcessingPeriod)(SoneIPolicyConfig *self, PCWSTR id, PINT64 pPeriod);
    HRESULT (STDMETHODCALLTYPE *GetShareMode)(SoneIPolicyConfig *self, PCWSTR id, void *pMode);
    HRESULT (STDMETHODCALLTYPE *SetShareMode)(SoneIPolicyConfig *self, PCWSTR id, void *pMode);
    HRESULT (STDMETHODCALLTYPE *GetPropertyValue)(SoneIPolicyConfig *self, PCWSTR id, const PROPERTYKEY *key, PROPVARIANT *val);
    HRESULT (STDMETHODCALLTYPE *SetPropertyValue)(SoneIPolicyConfig *self, PCWSTR id, const PROPERTYKEY *key, PROPVARIANT *val);
    HRESULT (STDMETHODCALLTYPE *SetDefaultEndpoint)(SoneIPolicyConfig *self, PCWSTR id, ERole role);
    HRESULT (STDMETHODCALLTYPE *SetEndpointVisibility)(SoneIPolicyConfig *self, PCWSTR id, INT visible);
} SoneIPolicyConfigVtbl;

struct SoneIPolicyConfig {
    const SoneIPolicyConfigVtbl *lpVtbl;
};

/* Minimal HSTRING typedef so we avoid linking runtimeobject.lib / windowsapp.lib */
typedef void *SONE_HSTRING;
typedef HRESULT (WINAPI *PFN_RoGetActivationFactory)(SONE_HSTRING acid, REFIID iid, void **factory);
typedef HRESULT (WINAPI *PFN_WindowsCreateString)(LPCWSTR src, UINT32 len, SONE_HSTRING *out);
typedef HRESULT (WINAPI *PFN_WindowsDeleteString)(SONE_HSTRING str);

typedef struct SoneIAudioPolicyConfigFactory SoneIAudioPolicyConfigFactory;
typedef struct SoneIAudioPolicyConfigFactoryVtbl {
    /* IUnknown (0..2) */
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(SoneIAudioPolicyConfigFactory *self, REFIID riid, void **ppv);
    ULONG   (STDMETHODCALLTYPE *AddRef)(SoneIAudioPolicyConfigFactory *self);
    ULONG   (STDMETHODCALLTYPE *Release)(SoneIAudioPolicyConfigFactory *self);
    /* IInspectable (3..5) */
    HRESULT (STDMETHODCALLTYPE *GetIids)(SoneIAudioPolicyConfigFactory *self, ULONG *count, IID **iids);
    HRESULT (STDMETHODCALLTYPE *GetRuntimeClassName)(SoneIAudioPolicyConfigFactory *self, SONE_HSTRING *name);
    HRESULT (STDMETHODCALLTYPE *GetTrustLevel)(SoneIAudioPolicyConfigFactory *self, int *trust);
    /* Reserved factory slots (6..24) - exact layout for Win10 2004+ / Win11 */
    void *reserved[19];
    /* Slot 25: SetPersistedDefaultAudioEndpoint */
    HRESULT (STDMETHODCALLTYPE *SetPersistedDefaultAudioEndpoint)(
        SoneIAudioPolicyConfigFactory *self,
        UINT32 processId,
        EDataFlow flow,
        ERole role,
        SONE_HSTRING deviceId
    );
} SoneIAudioPolicyConfigFactoryVtbl;

struct SoneIAudioPolicyConfigFactory {
    const SoneIAudioPolicyConfigFactoryVtbl *lpVtbl;
};

/* -------------------------------------------------------------------------- */
/* Cross-TU Internal Helpers (declared extern in sibling PAL .c files)        */
/* -------------------------------------------------------------------------- */

extern void sone_win32_shell_shutdown(void);

static void sone_copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void sone_pal_internal_sanitize_tsv(char *s) {
    if (!s) {
        return;
    }
    for (char *p = s; *p != '\0'; ++p) {
        if (*p == '\t' || *p == '\r' || *p == '\n') {
            *p = ' ';
        }
    }
}

int sone_pal_internal_utf8_to_wide(const char *utf8, wchar_t *out, size_t cap) {
    if (!out || cap == 0) {
        return 0;
    }
    out[0] = L'\0';
    if (!utf8 || utf8[0] == '\0') {
        return 0;
    }
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out, (int)cap);
    if (n <= 0) {
        out[0] = L'\0';
        return 0;
    }
    return n - 1;
}

int sone_pal_internal_wide_to_utf8(const wchar_t *w, char *out, size_t cap) {
    if (!out || cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (!w || w[0] == L'\0') {
        return 0;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
    if (n <= 0) {
        out[0] = '\0';
        return 0;
    }
    return n - 1;
}

static bool sone_ci_contains(const char *haystack, const char *needle) {
    if (!haystack || !needle || needle[0] == '\0') {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *h = haystack; *h != '\0'; ++h) {
        size_t i = 0;
        while (i < nlen && h[i] != '\0' &&
               tolower((unsigned char)h[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

bool sone_pal_internal_is_virtual_name(const char *name, const char *adapter, int32_t *out_transport) {
    const char *a = name ? name : "";
    const char *b = adapter ? adapter : "";
    if (sone_ci_contains(a, "Sone Virtual") || sone_ci_contains(b, "Sone Virtual") ||
        sone_ci_contains(b, "SoneVad")) {
        if (out_transport) {
            *out_transport = SONE_TRANSPORT_VIRTUAL_SONE;
        }
        return true;
    }
    if (sone_ci_contains(a, "VB-Audio") || sone_ci_contains(b, "VB-Audio") ||
        sone_ci_contains(a, "CABLE Input") || sone_ci_contains(a, "CABLE Output") ||
        sone_ci_contains(a, "CABLE In ") || sone_ci_contains(b, "VB-CABLE")) {
        if (out_transport) {
            *out_transport = SONE_TRANSPORT_VIRTUAL_VBCABLE;
        }
        return true;
    }
    if (sone_ci_contains(a, "Virtual-Audio-Driver") || sone_ci_contains(b, "Virtual-Audio-Driver") ||
        sone_ci_contains(a, "Virtual Audio Driver") || sone_ci_contains(b, "Virtual Audio Driver") ||
        sone_ci_contains(a, "Virtual Speaker") || sone_ci_contains(a, "Virtual Mic") ||
        sone_ci_contains(b, "SysVAD") || sone_ci_contains(a, "Steam Streaming") ||
        sone_ci_contains(b, "VoiceMeeter") || sone_ci_contains(a, "VoiceMeeter")) {
        if (out_transport) {
            *out_transport = SONE_TRANSPORT_VIRTUAL_SYSVAD;
        }
        return true;
    }
    return false;
}

bool sone_pal_internal_is_bt_name(const char *name, const char *adapter, bool *out_is_hfp) {
    const char *a = name ? name : "";
    const char *b = adapter ? adapter : "";
    bool hfp = sone_ci_contains(a, "Hands-Free") || sone_ci_contains(b, "Hands-Free") ||
               sone_ci_contains(a, "AG Audio") || sone_ci_contains(b, "AG Audio") ||
               sone_ci_contains(a, "HFP") || sone_ci_contains(b, "HFP");
    bool bt = hfp ||
              sone_ci_contains(a, "Bluetooth") || sone_ci_contains(b, "Bluetooth") ||
              sone_ci_contains(a, "AirPods") || sone_ci_contains(a, "WH-1000") ||
              sone_ci_contains(a, "WF-1000") || sone_ci_contains(a, "A2DP") ||
              sone_ci_contains(b, "BTHENUM") || sone_ci_contains(a, "Headphones") ||
              sone_ci_contains(a, "Headset");
    if (sone_ci_contains(a, "Headset") && !sone_ci_contains(a, "USB") &&
        !sone_ci_contains(b, "USB") && !sone_ci_contains(a, "Stereo")) {
        hfp = true;
    }
    /* Avoid misclassifying wired "Realtek Headphones" / "USB Headset" as Bluetooth */
    if (!sone_ci_contains(a, "Bluetooth") && !sone_ci_contains(b, "Bluetooth") &&
        !sone_ci_contains(a, "AirPods") && !sone_ci_contains(a, "WH-1000") &&
        !sone_ci_contains(a, "WF-1000") && !sone_ci_contains(a, "Hands-Free") &&
        !sone_ci_contains(b, "Hands-Free") && !sone_ci_contains(a, "AG Audio") &&
        !sone_ci_contains(b, "AG Audio") && !sone_ci_contains(a, "A2DP") &&
        !sone_ci_contains(a, "HFP")) {
        if (sone_ci_contains(b, "Realtek") || sone_ci_contains(b, "USB") ||
            sone_ci_contains(a, "USB") || sone_ci_contains(b, "High Definition Audio")) {
            bt = false;
            hfp = false;
        }
    }
    if (out_is_hfp) {
        *out_is_hfp = hfp;
    }
    return bt;
}

static int32_t sone_classify_transport(
    const char *name,
    const char *adapter,
    bool *out_is_bt,
    bool *out_is_hfp,
    bool *out_is_virt
) {
    int32_t vt = SONE_TRANSPORT_OTHER;
    if (sone_pal_internal_is_virtual_name(name, adapter, &vt)) {
        if (out_is_bt) *out_is_bt = false;
        if (out_is_hfp) *out_is_hfp = false;
        if (out_is_virt) *out_is_virt = true;
        return vt;
    }
    bool is_hfp = false;
    bool is_bt = sone_pal_internal_is_bt_name(name, adapter, &is_hfp);
    if (is_bt) {
        if (out_is_bt) *out_is_bt = true;
        if (out_is_hfp) *out_is_hfp = is_hfp;
        if (out_is_virt) *out_is_virt = false;
        return is_hfp ? SONE_TRANSPORT_BLUETOOTH_HFP : SONE_TRANSPORT_BLUETOOTH_A2DP;
    }
    if (out_is_bt) *out_is_bt = false;
    if (out_is_hfp) *out_is_hfp = false;
    if (out_is_virt) *out_is_virt = false;

    const char *a = name ? name : "";
    const char *b = adapter ? adapter : "";
    if (sone_ci_contains(a, "HDMI") || sone_ci_contains(b, "HDMI") ||
        sone_ci_contains(a, "DisplayPort") || sone_ci_contains(b, "Display") ||
        sone_ci_contains(b, "NVIDIA") || sone_ci_contains(b, "AMD High Definition")) {
        return SONE_TRANSPORT_HDMI_DP;
    }
    if (sone_ci_contains(a, "USB") || sone_ci_contains(b, "USB") ||
        sone_ci_contains(a, "Yeti") || sone_ci_contains(a, "MV7") ||
        sone_ci_contains(a, "Wave:3") || sone_ci_contains(a, "HyperX")) {
        return SONE_TRANSPORT_USB;
    }
    if (sone_ci_contains(b, "Realtek") || sone_ci_contains(a, "Speakers") ||
        sone_ci_contains(a, "Line In") || sone_ci_contains(a, "Microphone Array")) {
        return SONE_TRANSPORT_ANALOG;
    }
    return SONE_TRANSPORT_OTHER;
}

void sone_pal_internal_com_ensure(void) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    (void)hr; /* S_OK, S_FALSE, or RPC_E_CHANGED_MODE are all safe to proceed. */
}

/* -------------------------------------------------------------------------- */
/* Dynamic Growable String Buffer for TSV FFI Responses                       */
/* -------------------------------------------------------------------------- */

typedef struct SoneStrBuf {
    char  *data;
    size_t len;
    size_t cap;
} SoneStrBuf;

static bool sone_sb_reserve(SoneStrBuf *sb, size_t extra) {
    if (!sb) {
        return false;
    }
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) {
        return true;
    }
    size_t ncap = sb->cap ? sb->cap : 512;
    while (ncap < need) {
        ncap *= 2;
    }
    char *p = (char *)realloc(sb->data, ncap);
    if (!p) {
        return false;
    }
    sb->data = p;
    sb->cap = ncap;
    return true;
}

static void sone_sb_append_str(SoneStrBuf *sb, const char *s) {
    if (!s) {
        return;
    }
    size_t n = strlen(s);
    if (!sone_sb_reserve(sb, n)) {
        return;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sone_sb_append_clean(SoneStrBuf *sb, const char *s) {
    if (!s) {
        return;
    }
    size_t n = strlen(s);
    if (!sone_sb_reserve(sb, n)) {
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if (c == '\t' || c == '\r' || c == '\n') {
            c = ' ';
        }
        sb->data[sb->len++] = c;
    }
    sb->data[sb->len] = '\0';
}

static void sone_sb_append_fmt(SoneStrBuf *sb, const char *fmt, ...) {
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    size_t copy = (size_t)n;
    if (copy >= sizeof(tmp)) {
        copy = sizeof(tmp) - 1;
    }
    if (!sone_sb_reserve(sb, copy)) {
        return;
    }
    memcpy(sb->data + sb->len, tmp, copy);
    sb->len += copy;
    sb->data[sb->len] = '\0';
}

static char *sone_sb_finish(SoneStrBuf *sb, size_t *out_len) {
    if (!sb->data) {
        sb->data = (char *)malloc(1);
        if (sb->data) {
            sb->data[0] = '\0';
        }
        sb->len = 0;
    }
    if (out_len) {
        *out_len = sb->len;
    }
    char *ret = sb->data;
    sb->data = NULL;
    sb->len = 0;
    sb->cap = 0;
    return ret;
}

/* -------------------------------------------------------------------------- */
/* Global PAL State & Event Queue                                             */
/* -------------------------------------------------------------------------- */

#define SONE_EVENT_QUEUE_CAP 64u

static SRWLOCK               g_state_lock       = SRWLOCK_INIT;
static SRWLOCK               g_ev_lock          = SRWLOCK_INIT;
static SRWLOCK               g_meter_lock       = SRWLOCK_INIT;

static _Atomic bool          g_initialized      = false;
static _Atomic uint64_t      g_device_gen       = 1;
static _Atomic uintptr_t     g_wake_hwnd        = 0;
static _Atomic uint32_t      g_wake_msg         = 0;
static _Atomic bool          g_metering_enabled = false;
static _Atomic int32_t       g_active_bus_tier  = SONE_BUS_TIER0_LOOPBACK;

static _Atomic bool          g_hfp_guard_on     = true;
static _Atomic bool          g_hfp_restoring    = false;
static _Atomic uint32_t      g_hfp_interventions = 0;
static char                  g_hfp_pref_mic_id[SONE_MAX_ID_LEN];

static IMMDeviceEnumerator  *g_enumerator       = NULL;
static IMMNotificationClient *g_notif_client    = NULL;

static SoneAudioEvent        g_ev_ring[SONE_EVENT_QUEUE_CAP];
static uint32_t              g_ev_head          = 0;
static uint32_t              g_ev_tail          = 0;

typedef struct SoneMeterCacheEntry {
    char                    id[SONE_MAX_ID_LEN];
    IAudioMeterInformation *meter;
} SoneMeterCacheEntry;

static SoneMeterCacheEntry   g_meter_cache[SONE_MAX_ENDPOINTS];
static uint32_t              g_meter_cache_count = 0;

void sone_pal_internal_wake_ui(void) {
    HWND hwnd = (HWND)atomic_load_explicit(&g_wake_hwnd, memory_order_acquire);
    uint32_t msg = atomic_load_explicit(&g_wake_msg, memory_order_acquire);
    if (hwnd && msg != 0) {
        PostMessageW(hwnd, (UINT)msg, 0, 0);
    }
}

void sone_pal_internal_push_event(int32_t kind, int32_t arg_i32, const char *endpoint_id) {
    AcquireSRWLockExclusive(&g_ev_lock);
    uint32_t next_head = (g_ev_head + 1u) % SONE_EVENT_QUEUE_CAP;
    if (next_head == g_ev_tail) {
        g_ev_tail = (g_ev_tail + 1u) % SONE_EVENT_QUEUE_CAP;
    }
    SoneAudioEvent *ev = &g_ev_ring[g_ev_head];
    ev->kind = kind;
    ev->arg_i32 = arg_i32;
    sone_copy_str(ev->endpoint_id, sizeof(ev->endpoint_id), endpoint_id);
    g_ev_head = next_head;
    ReleaseSRWLockExclusive(&g_ev_lock);

    sone_pal_internal_wake_ui();
}

static void sone_meter_cache_clear(void) {
    AcquireSRWLockExclusive(&g_meter_lock);
    for (uint32_t i = 0; i < g_meter_cache_count; ++i) {
        if (g_meter_cache[i].meter) {
            IAudioMeterInformation_Release(g_meter_cache[i].meter);
            g_meter_cache[i].meter = NULL;
        }
        g_meter_cache[i].id[0] = '\0';
    }
    g_meter_cache_count = 0;
    ReleaseSRWLockExclusive(&g_meter_lock);
}

static IMMDeviceEnumerator *sone_create_local_enumerator(void) {
    sone_pal_internal_com_ensure();
    IMMDeviceEnumerator *en = NULL;
    HRESULT hr = CoCreateInstance(
        &SONE_CLSID_MMDeviceEnumerator,
        NULL,
        CLSCTX_ALL,
        &SONE_IID_IMMDeviceEnumerator,
        (void **)&en
    );
    if (FAILED(hr) || !en) {
        return NULL;
    }
    return en;
}

static int32_t sone_read_prop_string(IPropertyStore *store, const PROPERTYKEY *key, char *out, size_t cap) {
    if (!store || !key || !out || cap == 0) {
        return -1;
    }
    out[0] = '\0';
    PROPVARIANT pv;
    PropVariantInit(&pv);
    HRESULT hr = IPropertyStore_GetValue(store, key, &pv);
    if (SUCCEEDED(hr) && pv.vt == VT_LPWSTR && pv.pwszVal) {
        sone_pal_internal_wide_to_utf8(pv.pwszVal, out, cap);
        PropVariantClear(&pv);
        return 0;
    }
    PropVariantClear(&pv);
    return -1;
}

static bool sone_is_bt_hfp_endpoint_id(const char *endpoint_id) {
    if (!endpoint_id || endpoint_id[0] == '\0') {
        return false;
    }
    IMMDeviceEnumerator *en = sone_create_local_enumerator();
    if (!en) {
        return false;
    }
    wchar_t wid[SONE_MAX_ID_LEN];
    sone_pal_internal_utf8_to_wide(endpoint_id, wid, SONE_MAX_ID_LEN);
    IMMDevice *dev = NULL;
    bool is_hfp = false;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDevice(en, wid, &dev)) && dev) {
        IPropertyStore *store = NULL;
        if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &store)) && store) {
            char name[SONE_MAX_NAME_LEN];
            char adapter[SONE_MAX_ADAPTER_LEN];
            sone_read_prop_string(store, &SONE_PKEY_Device_FriendlyName, name, sizeof(name));
            sone_read_prop_string(store, &SONE_PKEY_DeviceInterface_FriendlyName, adapter, sizeof(adapter));
            bool bt = sone_pal_internal_is_bt_name(name, adapter, &is_hfp);
            if (!bt) {
                is_hfp = false;
            }
            IPropertyStore_Release(store);
        }
        IMMDevice_Release(dev);
    }
    IMMDeviceEnumerator_Release(en);
    return is_hfp;
}

/* -------------------------------------------------------------------------- */
/* IMMNotificationClient Implementation (Pure C11 COM Object)                 */
/* -------------------------------------------------------------------------- */

typedef struct SoneNotifClient {
    IMMNotificationClient iface;
    LONG ref_count;
} SoneNotifClient;

static HRESULT STDMETHODCALLTYPE sone_notif_qi(IMMNotificationClient *self, REFIID riid, void **ppv) {
    if (!ppv) {
        return E_POINTER;
    }
    if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &SONE_IID_IMMNotificationClient)) {
        *ppv = self;
        IMMNotificationClient_AddRef(self);
        return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE sone_notif_addref(IMMNotificationClient *self) {
    SoneNotifClient *c = (SoneNotifClient *)self;
    return (ULONG)InterlockedIncrement(&c->ref_count);
}

static ULONG STDMETHODCALLTYPE sone_notif_release(IMMNotificationClient *self) {
    SoneNotifClient *c = (SoneNotifClient *)self;
    LONG rc = InterlockedDecrement(&c->ref_count);
    if (rc == 0) {
        free(c);
    }
    return (ULONG)rc;
}

static HRESULT STDMETHODCALLTYPE sone_notif_state_changed(
    IMMNotificationClient *self,
    LPCWSTR pwstrDeviceId,
    DWORD dwNewState
) {
    (void)self;
    char id[SONE_MAX_ID_LEN];
    sone_pal_internal_wide_to_utf8(pwstrDeviceId, id, sizeof(id));
    atomic_fetch_add_explicit(&g_device_gen, 1, memory_order_release);
    sone_meter_cache_clear();
    sone_pal_internal_push_event(SONE_EV_DEVICE_STATE, (int32_t)dwNewState, id);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sone_notif_added(IMMNotificationClient *self, LPCWSTR pwstrDeviceId) {
    (void)self;
    char id[SONE_MAX_ID_LEN];
    sone_pal_internal_wide_to_utf8(pwstrDeviceId, id, sizeof(id));
    atomic_fetch_add_explicit(&g_device_gen, 1, memory_order_release);
    sone_pal_internal_push_event(SONE_EV_DEVICE_ADDED, 0, id);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sone_notif_removed(IMMNotificationClient *self, LPCWSTR pwstrDeviceId) {
    (void)self;
    char id[SONE_MAX_ID_LEN];
    sone_pal_internal_wide_to_utf8(pwstrDeviceId, id, sizeof(id));
    atomic_fetch_add_explicit(&g_device_gen, 1, memory_order_release);
    sone_meter_cache_clear();
    sone_pal_internal_push_event(SONE_EV_DEVICE_REMOVED, 0, id);
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sone_notif_default_changed(
    IMMNotificationClient *self,
    EDataFlow flow,
    ERole role,
    LPCWSTR pwstrDefaultDeviceId
) {
    (void)self;
    char id[SONE_MAX_ID_LEN];
    sone_pal_internal_wide_to_utf8(pwstrDefaultDeviceId, id, sizeof(id));
    atomic_fetch_add_explicit(&g_device_gen, 1, memory_order_release);
    sone_pal_internal_push_event(SONE_EV_DEFAULT_CHANGED, (int32_t)flow, id);

    /* Bluetooth HFP Auto-Protection: keep desk/USB mic locked for eCommunications */
    if (flow == eCapture && role == eCommunications &&
        atomic_load_explicit(&g_hfp_guard_on, memory_order_acquire) &&
        !atomic_exchange_explicit(&g_hfp_restoring, true, memory_order_acq_rel)) {
        char pref[SONE_MAX_ID_LEN];
        AcquireSRWLockShared(&g_state_lock);
        sone_copy_str(pref, sizeof(pref), g_hfp_pref_mic_id);
        ReleaseSRWLockShared(&g_state_lock);

        if (pref[0] != '\0' && strcmp(pref, id) != 0 && sone_is_bt_hfp_endpoint_id(id)) {
            int32_t rc = sone_pal_set_default_endpoint(pref, SONE_ROLE_COMMUNICATIONS);
            if (rc == 0) {
                atomic_fetch_add_explicit(&g_hfp_interventions, 1u, memory_order_relaxed);
                sone_pal_internal_push_event(SONE_EV_HFP_GUARD_TRIP, (int32_t)role, id);
            }
        }
        atomic_store_explicit(&g_hfp_restoring, false, memory_order_release);
    }
    return S_OK;
}

static HRESULT STDMETHODCALLTYPE sone_notif_prop_changed(
    IMMNotificationClient *self,
    LPCWSTR pwstrDeviceId,
    const PROPERTYKEY key
) {
    (void)self;
    (void)key;
    char id[SONE_MAX_ID_LEN];
    sone_pal_internal_wide_to_utf8(pwstrDeviceId, id, sizeof(id));
    atomic_fetch_add_explicit(&g_device_gen, 1, memory_order_release);
    sone_pal_internal_push_event(SONE_EV_PROPERTY_CHANGE, 0, id);
    return S_OK;
}

static const IMMNotificationClientVtbl g_sone_notif_vtbl = {
    sone_notif_qi,
    sone_notif_addref,
    sone_notif_release,
    sone_notif_state_changed,
    sone_notif_added,
    sone_notif_removed,
    sone_notif_default_changed,
    sone_notif_prop_changed
};

/* -------------------------------------------------------------------------- */
/* Lifecycle & Event API                                                      */
/* -------------------------------------------------------------------------- */

int32_t sone_pal_init(uint32_t flags) {
    (void)flags;
    if (atomic_load_explicit(&g_initialized, memory_order_acquire)) {
        return 0;
    }
    sone_pal_internal_com_ensure();

    AcquireSRWLockExclusive(&g_state_lock);
    if (!g_enumerator) {
        HRESULT hr = CoCreateInstance(
            &SONE_CLSID_MMDeviceEnumerator,
            NULL,
            CLSCTX_ALL,
            &SONE_IID_IMMDeviceEnumerator,
            (void **)&g_enumerator
        );
        if (FAILED(hr) || !g_enumerator) {
            ReleaseSRWLockExclusive(&g_state_lock);
            return -1;
        }
    }
    if (!g_notif_client) {
        SoneNotifClient *c = (SoneNotifClient *)calloc(1, sizeof(SoneNotifClient));
        if (c) {
            c->iface.lpVtbl = (IMMNotificationClientVtbl *)&g_sone_notif_vtbl;
            c->ref_count = 1;
            HRESULT hr = IMMDeviceEnumerator_RegisterEndpointNotificationCallback(
                g_enumerator,
                &c->iface
            );
            if (SUCCEEDED(hr)) {
                g_notif_client = &c->iface;
            } else {
                free(c);
            }
        }
    }
    atomic_store_explicit(&g_initialized, true, memory_order_release);
    ReleaseSRWLockExclusive(&g_state_lock);
    return 0;
}

void sone_pal_shutdown(void) {
    sone_pal_sync_stop();
    sone_pal_mic_bus_stop();
    sone_win32_shell_shutdown();
    sone_meter_cache_clear();

    AcquireSRWLockExclusive(&g_state_lock);
    if (g_enumerator && g_notif_client) {
        IMMDeviceEnumerator_UnregisterEndpointNotificationCallback(g_enumerator, g_notif_client);
        IMMNotificationClient_Release(g_notif_client);
        g_notif_client = NULL;
    }
    if (g_enumerator) {
        IMMDeviceEnumerator_Release(g_enumerator);
        g_enumerator = NULL;
    }
    atomic_store_explicit(&g_initialized, false, memory_order_release);
    ReleaseSRWLockExclusive(&g_state_lock);
}

void sone_pal_register_wake_hwnd(uintptr_t hwnd, uint32_t wm_msg) {
    atomic_store_explicit(&g_wake_hwnd, hwnd, memory_order_release);
    atomic_store_explicit(&g_wake_msg, wm_msg, memory_order_release);
}

uint64_t sone_pal_device_generation(void) {
    return atomic_load_explicit(&g_device_gen, memory_order_acquire);
}

uint32_t sone_pal_poll_events(SoneAudioEvent *out_events, uint32_t max_events) {
    if (!out_events || max_events == 0) {
        return 0;
    }
    uint32_t count = 0;
    AcquireSRWLockExclusive(&g_ev_lock);
    while (g_ev_tail != g_ev_head && count < max_events) {
        out_events[count++] = g_ev_ring[g_ev_tail];
        g_ev_tail = (g_ev_tail + 1u) % SONE_EVENT_QUEUE_CAP;
    }
    ReleaseSRWLockExclusive(&g_ev_lock);
    return count;
}

/* -------------------------------------------------------------------------- */
/* Hardware Endpoint Enumeration & Control                                    */
/* -------------------------------------------------------------------------- */

static void sone_get_default_id(IMMDeviceEnumerator *en, EDataFlow flow, ERole role, char *out, size_t cap) {
    out[0] = '\0';
    IMMDevice *dev = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(en, flow, role, &dev)) && dev) {
        LPWSTR wid = NULL;
        if (SUCCEEDED(IMMDevice_GetId(dev, &wid)) && wid) {
            sone_pal_internal_wide_to_utf8(wid, out, cap);
            CoTaskMemFree(wid);
        }
        IMMDevice_Release(dev);
    }
}

int32_t sone_pal_internal_resolve_endpoint_id(const char *endpoint_id, wchar_t *out_w, size_t cap) {
    if (!out_w || cap == 0) {
        return -1;
    }
    out_w[0] = L'\0';
    if (endpoint_id && endpoint_id[0] != '\0') {
        sone_pal_internal_utf8_to_wide(endpoint_id, out_w, cap);
        return 0;
    }
    IMMDeviceEnumerator *en = sone_create_local_enumerator();
    if (!en) {
        return -1;
    }
    char def_id[SONE_MAX_ID_LEN];
    sone_get_default_id(en, eRender, eConsole, def_id, sizeof(def_id));
    IMMDeviceEnumerator_Release(en);
    if (def_id[0] == '\0') {
        return -1;
    }
    sone_pal_internal_utf8_to_wide(def_id, out_w, cap);
    return 0;
}

static void sone_read_device_format(IPropertyStore *store, uint32_t *out_rate, uint16_t *out_ch) {
    *out_rate = 48000u;
    *out_ch = 2u;
    if (!store) {
        return;
    }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(IPropertyStore_GetValue(store, &SONE_PKEY_AudioEngine_DeviceFormat, &pv)) &&
        pv.vt == VT_BLOB && pv.blob.cbSize >= sizeof(WAVEFORMATEX) && pv.blob.pBlobData) {
        const WAVEFORMATEX *wf = (const WAVEFORMATEX *)pv.blob.pBlobData;
        if (wf->nSamplesPerSec > 0) {
            *out_rate = (uint32_t)wf->nSamplesPerSec;
        }
        if (wf->nChannels > 0) {
            *out_ch = (uint16_t)wf->nChannels;
        }
    }
    PropVariantClear(&pv);
}

int32_t sone_pal_enum_endpoints(int32_t flow_filter, SoneEndpointInfo *out_buf, uint32_t cap) {
    if (!out_buf || cap == 0) {
        return 0;
    }
    IMMDeviceEnumerator *en = sone_create_local_enumerator();
    if (!en) {
        return -1;
    }

    char def_r_con[SONE_MAX_ID_LEN], def_r_mm[SONE_MAX_ID_LEN], def_r_com[SONE_MAX_ID_LEN];
    char def_c_con[SONE_MAX_ID_LEN], def_c_mm[SONE_MAX_ID_LEN], def_c_com[SONE_MAX_ID_LEN];
    sone_get_default_id(en, eRender, eConsole, def_r_con, sizeof(def_r_con));
    sone_get_default_id(en, eRender, eMultimedia, def_r_mm, sizeof(def_r_mm));
    sone_get_default_id(en, eRender, eCommunications, def_r_com, sizeof(def_r_com));
    sone_get_default_id(en, eCapture, eConsole, def_c_con, sizeof(def_c_con));
    sone_get_default_id(en, eCapture, eMultimedia, def_c_mm, sizeof(def_c_mm));
    sone_get_default_id(en, eCapture, eCommunications, def_c_com, sizeof(def_c_com));

    EDataFlow flows[2] = { eRender, eCapture };
    int f_start = (flow_filter == SONE_FLOW_CAPTURE) ? 1 : 0;
    int f_end = (flow_filter == SONE_FLOW_RENDER) ? 1 : 2;
    uint32_t written = 0;

    for (int fi = f_start; fi < f_end && written < cap; ++fi) {
        EDataFlow flow = flows[fi];
        IMMDeviceCollection *col = NULL;
        if (FAILED(IMMDeviceEnumerator_EnumAudioEndpoints(en, flow, DEVICE_STATE_ACTIVE, &col)) || !col) {
            continue;
        }
        UINT count = 0;
        IMMDeviceCollection_GetCount(col, &count);
        for (UINT i = 0; i < count && written < cap; ++i) {
            IMMDevice *dev = NULL;
            if (FAILED(IMMDeviceCollection_Item(col, i, &dev)) || !dev) {
                continue;
            }
            SoneEndpointInfo *ep = &out_buf[written];
            memset(ep, 0, sizeof(*ep));
            ep->flow = (flow == eRender) ? SONE_FLOW_RENDER : SONE_FLOW_CAPTURE;
            ep->state = 1;
            ep->volume_scalar = 1.0f;
            ep->sample_rate = 48000u;
            ep->channels = 2u;

            LPWSTR wid = NULL;
            if (SUCCEEDED(IMMDevice_GetId(dev, &wid)) && wid) {
                sone_pal_internal_wide_to_utf8(wid, ep->id, sizeof(ep->id));
                CoTaskMemFree(wid);
            }
            DWORD st = 1;
            if (SUCCEEDED(IMMDevice_GetState(dev, &st))) {
                ep->state = (int32_t)st;
            }

            IPropertyStore *store = NULL;
            if (SUCCEEDED(IMMDevice_OpenPropertyStore(dev, STGM_READ, &store)) && store) {
                sone_read_prop_string(store, &SONE_PKEY_Device_FriendlyName, ep->name, sizeof(ep->name));
                sone_read_prop_string(store, &SONE_PKEY_DeviceInterface_FriendlyName, ep->adapter, sizeof(ep->adapter));
                sone_read_device_format(store, &ep->sample_rate, &ep->channels);
                IPropertyStore_Release(store);
            }
            sone_pal_internal_sanitize_tsv(ep->name);
            sone_pal_internal_sanitize_tsv(ep->adapter);

            bool is_bt = false, is_hfp = false, is_virt = false;
            ep->transport = sone_classify_transport(ep->name, ep->adapter, &is_bt, &is_hfp, &is_virt);
            ep->is_bluetooth = is_bt;
            ep->is_hfp_profile = is_hfp;
            ep->is_virtual_cable = is_virt;

            if (flow == eRender) {
                ep->is_default_console    = (def_r_con[0] != '\0' && strcmp(ep->id, def_r_con) == 0);
                ep->is_default_multimedia = (def_r_mm[0]  != '\0' && strcmp(ep->id, def_r_mm) == 0);
                ep->is_default_comms      = (def_r_com[0] != '\0' && strcmp(ep->id, def_r_com) == 0);
            } else {
                ep->is_default_console    = (def_c_con[0] != '\0' && strcmp(ep->id, def_c_con) == 0);
                ep->is_default_multimedia = (def_c_mm[0]  != '\0' && strcmp(ep->id, def_c_mm) == 0);
                ep->is_default_comms      = (def_c_com[0] != '\0' && strcmp(ep->id, def_c_com) == 0);
            }

            IAudioEndpointVolume *vol = NULL;
            if (SUCCEEDED(IMMDevice_Activate(
                    dev, &SONE_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&vol)) && vol) {
                float scalar = 1.0f;
                BOOL muted = FALSE;
                if (SUCCEEDED(IAudioEndpointVolume_GetMasterVolumeLevelScalar(vol, &scalar))) {
                    ep->volume_scalar = scalar;
                }
                if (SUCCEEDED(IAudioEndpointVolume_GetMute(vol, &muted))) {
                    ep->muted = (muted != FALSE);
                }
                IAudioEndpointVolume_Release(vol);
            }

            IMMDevice_Release(dev);
            written++;
        }
        IMMDeviceCollection_Release(col);
    }

    IMMDeviceEnumerator_Release(en);
    return (int32_t)written;
}

int32_t sone_pal_set_default_endpoint(const char *endpoint_id, int32_t role_mask) {
    if (!endpoint_id || endpoint_id[0] == '\0' || role_mask == 0) {
        return -1;
    }
    sone_pal_internal_com_ensure();
    SoneIPolicyConfig *pc = NULL;
    HRESULT hr = CoCreateInstance(
        &SONE_CLSID_CPolicyConfigClient,
        NULL,
        CLSCTX_ALL,
        &SONE_IID_IPolicyConfig,
        (void **)&pc
    );
    if (FAILED(hr) || !pc) {
        return -1;
    }
    wchar_t wid[SONE_MAX_ID_LEN];
    sone_pal_internal_utf8_to_wide(endpoint_id, wid, SONE_MAX_ID_LEN);

    int32_t rc = 0;
    if ((role_mask & SONE_ROLE_CONSOLE) != 0) {
        if (FAILED(pc->lpVtbl->SetDefaultEndpoint(pc, wid, eConsole))) rc = -2;
    }
    if ((role_mask & SONE_ROLE_MULTIMEDIA) != 0) {
        if (FAILED(pc->lpVtbl->SetDefaultEndpoint(pc, wid, eMultimedia))) rc = -2;
    }
    if ((role_mask & SONE_ROLE_COMMUNICATIONS) != 0) {
        if (FAILED(pc->lpVtbl->SetDefaultEndpoint(pc, wid, eCommunications))) rc = -2;
    }
    pc->lpVtbl->Release(pc);
    if (rc == 0) {
        atomic_fetch_add_explicit(&g_device_gen, 1, memory_order_release);
    }
    return rc;
}

static IAudioEndpointVolume *sone_open_endpoint_volume(const char *endpoint_id) {
    if (!endpoint_id || endpoint_id[0] == '\0') {
        return NULL;
    }
    IMMDeviceEnumerator *en = sone_create_local_enumerator();
    if (!en) {
        return NULL;
    }
    wchar_t wid[SONE_MAX_ID_LEN];
    sone_pal_internal_utf8_to_wide(endpoint_id, wid, SONE_MAX_ID_LEN);
    IMMDevice *dev = NULL;
    IAudioEndpointVolume *vol = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDevice(en, wid, &dev)) && dev) {
        IMMDevice_Activate(dev, &SONE_IID_IAudioEndpointVolume, CLSCTX_ALL, NULL, (void **)&vol);
        IMMDevice_Release(dev);
    }
    IMMDeviceEnumerator_Release(en);
    return vol;
}

int32_t sone_pal_set_endpoint_volume(const char *endpoint_id, float scalar_0_1) {
    if (scalar_0_1 < 0.0f) scalar_0_1 = 0.0f;
    if (scalar_0_1 > 1.0f) scalar_0_1 = 1.0f;
    IAudioEndpointVolume *vol = sone_open_endpoint_volume(endpoint_id);
    if (!vol) {
        return -1;
    }
    HRESULT hr = IAudioEndpointVolume_SetMasterVolumeLevelScalar(vol, scalar_0_1, NULL);
    IAudioEndpointVolume_Release(vol);
    return SUCCEEDED(hr) ? 0 : -1;
}

int32_t sone_pal_set_endpoint_mute(const char *endpoint_id, bool muted) {
    IAudioEndpointVolume *vol = sone_open_endpoint_volume(endpoint_id);
    if (!vol) {
        return -1;
    }
    HRESULT hr = IAudioEndpointVolume_SetMute(vol, muted ? TRUE : FALSE, NULL);
    IAudioEndpointVolume_Release(vol);
    return SUCCEEDED(hr) ? 0 : -1;
}

int32_t sone_pal_get_endpoint_volume_mute(const char *endpoint_id, float *out_vol, bool *out_muted) {
    IAudioEndpointVolume *vol = sone_open_endpoint_volume(endpoint_id);
    if (!vol) {
        return -1;
    }
    float s = 1.0f;
    BOOL m = FALSE;
    HRESULT hr1 = IAudioEndpointVolume_GetMasterVolumeLevelScalar(vol, &s);
    HRESULT hr2 = IAudioEndpointVolume_GetMute(vol, &m);
    IAudioEndpointVolume_Release(vol);
    if (out_vol) *out_vol = s;
    if (out_muted) *out_muted = (m != FALSE);
    return (SUCCEEDED(hr1) && SUCCEEDED(hr2)) ? 0 : -1;
}

/* -------------------------------------------------------------------------- */
/* On-Demand Live dBFS Peak Metering (0% Idle CPU When Disabled)              */
/* -------------------------------------------------------------------------- */

void sone_pal_metering_set_enabled(bool enabled) {
    atomic_store_explicit(&g_metering_enabled, enabled, memory_order_release);
    if (!enabled) {
        sone_meter_cache_clear();
    }
}

bool sone_pal_metering_is_enabled(void) {
    return atomic_load_explicit(&g_metering_enabled, memory_order_acquire);
}

static IAudioMeterInformation *sone_get_cached_meter(const char *endpoint_id) {
    AcquireSRWLockExclusive(&g_meter_lock);
    for (uint32_t i = 0; i < g_meter_cache_count; ++i) {
        if (strcmp(g_meter_cache[i].id, endpoint_id) == 0 && g_meter_cache[i].meter) {
            IAudioMeterInformation_AddRef(g_meter_cache[i].meter);
            ReleaseSRWLockExclusive(&g_meter_lock);
            return g_meter_cache[i].meter;
        }
    }
    ReleaseSRWLockExclusive(&g_meter_lock);

    IMMDeviceEnumerator *en = sone_create_local_enumerator();
    if (!en) {
        return NULL;
    }
    wchar_t wid[SONE_MAX_ID_LEN];
    sone_pal_internal_utf8_to_wide(endpoint_id, wid, SONE_MAX_ID_LEN);
    IMMDevice *dev = NULL;
    IAudioMeterInformation *meter = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_GetDevice(en, wid, &dev)) && dev) {
        IMMDevice_Activate(dev, &SONE_IID_IAudioMeterInformation, CLSCTX_ALL, NULL, (void **)&meter);
        IMMDevice_Release(dev);
    }
    IMMDeviceEnumerator_Release(en);
    if (!meter) {
        return NULL;
    }

    AcquireSRWLockExclusive(&g_meter_lock);
    if (g_meter_cache_count < SONE_MAX_ENDPOINTS) {
        SoneMeterCacheEntry *e = &g_meter_cache[g_meter_cache_count++];
        sone_copy_str(e->id, sizeof(e->id), endpoint_id);
        e->meter = meter;
        IAudioMeterInformation_AddRef(meter);
    }
    ReleaseSRWLockExclusive(&g_meter_lock);
    return meter;
}

int32_t sone_pal_get_endpoint_peak(const char *endpoint_id, float *out_l, float *out_r, float *out_dbfs) {
    if (out_l) *out_l = 0.0f;
    if (out_r) *out_r = 0.0f;
    if (out_dbfs) *out_dbfs = -120.0f;

    if (!endpoint_id || endpoint_id[0] == '\0') {
        return -1;
    }
    if (!atomic_load_explicit(&g_metering_enabled, memory_order_acquire)) {
        return 0; /* O(1) idle fast path: zero COM calls when UI hidden */
    }
    IAudioMeterInformation *meter = sone_get_cached_meter(endpoint_id);
    if (!meter) {
        return -1;
    }

    float pl = 0.0f, pr = 0.0f;
    UINT ch = 0;
    if (SUCCEEDED(IAudioMeterInformation_GetMeteringChannelCount(meter, &ch)) && ch >= 2) {
        float peaks[8] = { 0 };
        UINT read_ch = (ch > 8u) ? 8u : ch;
        if (SUCCEEDED(IAudioMeterInformation_GetChannelsPeakValues(meter, read_ch, peaks))) {
            pl = peaks[0];
            pr = peaks[1];
        }
    } else {
        float mono = 0.0f;
        if (SUCCEEDED(IAudioMeterInformation_GetPeakValue(meter, &mono))) {
            pl = mono;
            pr = mono;
        }
    }
    IAudioMeterInformation_Release(meter);

    float max_p = (pl > pr) ? pl : pr;
    float dbfs = (max_p > 1e-6f) ? (20.0f * log10f(max_p)) : -120.0f;
    if (dbfs < -120.0f) dbfs = -120.0f;
    if (dbfs > 0.0f) dbfs = 0.0f;

    if (out_l) *out_l = pl;
    if (out_r) *out_r = pr;
    if (out_dbfs) *out_dbfs = dbfs;
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Bluetooth HFP Auto-Protection                                              */
/* -------------------------------------------------------------------------- */

int32_t sone_pal_bt_hfp_guard_set(bool enabled, const char *preferred_desk_mic_id) {
    atomic_store_explicit(&g_hfp_guard_on, enabled, memory_order_release);
    AcquireSRWLockExclusive(&g_state_lock);
    sone_copy_str(g_hfp_pref_mic_id, sizeof(g_hfp_pref_mic_id), preferred_desk_mic_id);
    ReleaseSRWLockExclusive(&g_state_lock);

    if (enabled && preferred_desk_mic_id && preferred_desk_mic_id[0] != '\0') {
        IMMDeviceEnumerator *en = sone_create_local_enumerator();
        if (en) {
            char cur_comms[SONE_MAX_ID_LEN];
            sone_get_default_id(en, eCapture, eCommunications, cur_comms, sizeof(cur_comms));
            IMMDeviceEnumerator_Release(en);
            if (cur_comms[0] != '\0' && strcmp(cur_comms, preferred_desk_mic_id) != 0 &&
                sone_is_bt_hfp_endpoint_id(cur_comms)) {
                if (sone_pal_set_default_endpoint(preferred_desk_mic_id, SONE_ROLE_COMMUNICATIONS) == 0) {
                    atomic_fetch_add_explicit(&g_hfp_interventions, 1u, memory_order_relaxed);
                }
            }
        }
    }
    return 0;
}

int32_t sone_pal_bt_hfp_guard_status(SoneBtHfpStatus *out_status) {
    if (!out_status) {
        return -1;
    }
    memset(out_status, 0, sizeof(*out_status));
    out_status->guard_enabled = atomic_load_explicit(&g_hfp_guard_on, memory_order_acquire);
    out_status->interventions = atomic_load_explicit(&g_hfp_interventions, memory_order_relaxed);

    AcquireSRWLockShared(&g_state_lock);
    sone_copy_str(out_status->preferred_mic_id, sizeof(out_status->preferred_mic_id), g_hfp_pref_mic_id);
    ReleaseSRWLockShared(&g_state_lock);

    SoneEndpointInfo eps[SONE_MAX_ENDPOINTS];
    int32_t n = sone_pal_enum_endpoints(SONE_FLOW_ALL, eps, SONE_MAX_ENDPOINTS);
    bool comms_is_hfp = false;
    for (int32_t i = 0; i < n; ++i) {
        if (eps[i].is_bluetooth) {
            if (!eps[i].is_hfp_profile && eps[i].flow == SONE_FLOW_RENDER) {
                out_status->bt_a2dp_active = true;
                if (out_status->bt_device_name[0] == '\0') {
                    sone_copy_str(out_status->bt_device_name, sizeof(out_status->bt_device_name), eps[i].name);
                }
            }
            if (eps[i].is_hfp_profile) {
                out_status->bt_hfp_detected = true;
                if (eps[i].flow == SONE_FLOW_CAPTURE && eps[i].is_default_comms) {
                    comms_is_hfp = true;
                }
            }
        }
    }
    out_status->hfp_protected = out_status->guard_enabled && !comms_is_hfp;
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Per-App Audio Routing (IAudioSessionManager2 + IAudioPolicyConfigFactory)  */
/* -------------------------------------------------------------------------- */

static void sone_query_process_name(uint32_t pid, char *out, size_t cap) {
    out[0] = '\0';
    if (pid == 0) {
        sone_copy_str(out, cap, "System Sounds");
        return;
    }
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) {
        snprintf(out, cap, "pid-%u", pid);
        return;
    }
    wchar_t full[MAX_PATH];
    DWORD sz = MAX_PATH;
    if (QueryFullProcessImageNameW(h, 0, full, &sz)) {
        const wchar_t *base = wcsrchr(full, L'\\');
        base = base ? (base + 1) : full;
        sone_pal_internal_wide_to_utf8(base, out, cap);
    } else {
        snprintf(out, cap, "pid-%u", pid);
    }
    CloseHandle(h);
}

int32_t sone_pal_enum_app_sessions(SoneAudioSessionInfo *out_buf, uint32_t cap) {
    if (!out_buf || cap == 0) {
        return 0;
    }
    IMMDeviceEnumerator *en = sone_create_local_enumerator();
    if (!en) {
        return -1;
    }
    bool meter_on = atomic_load_explicit(&g_metering_enabled, memory_order_acquire);
    uint32_t written = 0;

    IMMDeviceCollection *col = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT dev_count = 0;
        IMMDeviceCollection_GetCount(col, &dev_count);
        for (UINT di = 0; di < dev_count && written < cap; ++di) {
            IMMDevice *dev = NULL;
            if (FAILED(IMMDeviceCollection_Item(col, di, &dev)) || !dev) {
                continue;
            }
            char ep_id[SONE_MAX_ID_LEN];
            ep_id[0] = '\0';
            LPWSTR wid = NULL;
            if (SUCCEEDED(IMMDevice_GetId(dev, &wid)) && wid) {
                sone_pal_internal_wide_to_utf8(wid, ep_id, sizeof(ep_id));
                CoTaskMemFree(wid);
            }

            IAudioSessionManager2 *mgr = NULL;
            if (SUCCEEDED(IMMDevice_Activate(
                    dev, &SONE_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void **)&mgr)) && mgr) {
                IAudioSessionEnumerator *senum = NULL;
                if (SUCCEEDED(IAudioSessionManager2_GetSessionEnumerator(mgr, &senum)) && senum) {
                    int scount = 0;
                    IAudioSessionEnumerator_GetCount(senum, &scount);
                    for (int si = 0; si < scount && written < cap; ++si) {
                        IAudioSessionControl *ctl = NULL;
                        if (FAILED(IAudioSessionEnumerator_GetSession(senum, si, &ctl)) || !ctl) {
                            continue;
                        }
                        IAudioSessionControl2 *ctl2 = NULL;
                        if (SUCCEEDED(IAudioSessionControl_QueryInterface(
                                ctl, &SONE_IID_IAudioSessionControl2, (void **)&ctl2)) && ctl2) {
                            DWORD pid = 0;
                            IAudioSessionControl2_GetProcessId(ctl2, &pid);
                            bool is_sys = (IAudioSessionControl2_IsSystemSoundsSession(ctl2) == S_OK);
                            AudioSessionState st = AudioSessionStateInactive;
                            IAudioSessionControl_GetState(ctl, &st);

                            /* Skip expired sessions and deduplicate by PID */
                            if (st != AudioSessionStateExpired) {
                                int32_t existing = -1;
                                for (uint32_t k = 0; k < written; ++k) {
                                    if (out_buf[k].pid == (uint32_t)pid && out_buf[k].is_system_sounds == is_sys) {
                                        existing = (int32_t)k;
                                        break;
                                    }
                                }
                                if (existing < 0) {
                                    SoneAudioSessionInfo *info = &out_buf[written++];
                                    memset(info, 0, sizeof(*info));
                                    info->pid = (uint32_t)pid;
                                    info->is_system_sounds = is_sys;
                                    info->is_active = (st == AudioSessionStateActive);
                                    info->volume_scalar = 1.0f;
                                    sone_copy_str(info->render_endpoint_id, sizeof(info->render_endpoint_id), ep_id);
                                    sone_query_process_name((uint32_t)pid, info->process_name, sizeof(info->process_name));

                                    LPWSTR dname = NULL;
                                    if (SUCCEEDED(IAudioSessionControl_GetDisplayName(ctl, &dname)) && dname) {
                                        sone_pal_internal_wide_to_utf8(dname, info->display_name, sizeof(info->display_name));
                                        CoTaskMemFree(dname);
                                    }
                                    if (info->display_name[0] == '\0' || info->display_name[0] == '@') {
                                        sone_copy_str(info->display_name, sizeof(info->display_name), info->process_name);
                                    }
                                    sone_pal_internal_sanitize_tsv(info->process_name);
                                    sone_pal_internal_sanitize_tsv(info->display_name);

                                    ISimpleAudioVolume *sav = NULL;
                                    if (SUCCEEDED(IAudioSessionControl_QueryInterface(
                                            ctl, &SONE_IID_ISimpleAudioVolume, (void **)&sav)) && sav) {
                                        float v = 1.0f;
                                        BOOL m = FALSE;
                                        IAudioSessionControl_AddRef(ctl);
                                        IAudioSessionControl_Release(ctl);
                                        if (SUCCEEDED(ISimpleAudioVolume_GetMasterVolume(sav, &v))) {
                                            info->volume_scalar = v;
                                        }
                                        if (SUCCEEDED(ISimpleAudioVolume_GetMute(sav, &m))) {
                                            info->muted = (m != FALSE);
                                        }
                                        ISimpleAudioVolume_Release(sav);
                                    }
                                    if (meter_on) {
                                        IAudioMeterInformation *mi = NULL;
                                        if (SUCCEEDED(IAudioSessionControl_QueryInterface(
                                                ctl, &SONE_IID_IAudioMeterInformation, (void **)&mi)) && mi) {
                                            float pk = 0.0f;
                                            if (SUCCEEDED(IAudioMeterInformation_GetPeakValue(mi, &pk))) {
                                                info->peak_level = pk;
                                            }
                                            IAudioMeterInformation_Release(mi);
                                        }
                                    }
                                }
                            }
                            IAudioSessionControl2_Release(ctl2);
                        }
                        IAudioSessionControl_Release(ctl);
                    }
                    IAudioSessionEnumerator_Release(senum);
                }
                IAudioSessionManager2_Release(mgr);
            }
            IMMDevice_Release(dev);
        }
        IMMDeviceCollection_Release(col);
    }

    IMMDeviceEnumerator_Release(en);
    return (int32_t)written;
}

int32_t sone_pal_set_app_volume(uint32_t pid, float scalar_0_1, bool muted) {
    if (scalar_0_1 < 0.0f) scalar_0_1 = 0.0f;
    if (scalar_0_1 > 1.0f) scalar_0_1 = 1.0f;
    IMMDeviceEnumerator *en = sone_create_local_enumerator();
    if (!en) {
        return -1;
    }
    int32_t updated = 0;
    IMMDeviceCollection *col = NULL;
    if (SUCCEEDED(IMMDeviceEnumerator_EnumAudioEndpoints(en, eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT dev_count = 0;
        IMMDeviceCollection_GetCount(col, &dev_count);
        for (UINT di = 0; di < dev_count; ++di) {
            IMMDevice *dev = NULL;
            if (FAILED(IMMDeviceCollection_Item(col, di, &dev)) || !dev) continue;
            IAudioSessionManager2 *mgr = NULL;
            if (SUCCEEDED(IMMDevice_Activate(
                    dev, &SONE_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void **)&mgr)) && mgr) {
                IAudioSessionEnumerator *senum = NULL;
                if (SUCCEEDED(IAudioSessionManager2_GetSessionEnumerator(mgr, &senum)) && senum) {
                    int scount = 0;
                    IAudioSessionEnumerator_GetCount(senum, &scount);
                    for (int si = 0; si < scount; ++si) {
                        IAudioSessionControl *ctl = NULL;
                        if (FAILED(IAudioSessionEnumerator_GetSession(senum, si, &ctl)) || !ctl) continue;
                        IAudioSessionControl2 *ctl2 = NULL;
                        if (SUCCEEDED(IAudioSessionControl_QueryInterface(
                                ctl, &SONE_IID_IAudioSessionControl2, (void **)&ctl2)) && ctl2) {
                            DWORD spid = 0;
                            IAudioSessionControl2_GetProcessId(ctl2, &spid);
                            if ((uint32_t)spid == pid) {
                                ISimpleAudioVolume *sav = NULL;
                                if (SUCCEEDED(IAudioSessionControl_QueryInterface(
                                        ctl, &SONE_IID_ISimpleAudioVolume, (void **)&sav)) && sav) {
                                    ISimpleAudioVolume_SetMasterVolume(sav, scalar_0_1, NULL);
                                    ISimpleAudioVolume_SetMute(sav, muted ? TRUE : FALSE, NULL);
                                    ISimpleAudioVolume_Release(sav);
                                    updated++;
                                }
                            }
                            IAudioSessionControl2_Release(ctl2);
                        }
                        IAudioSessionControl_Release(ctl);
                    }
                    IAudioSessionEnumerator_Release(senum);
                }
                IAudioSessionManager2_Release(mgr);
            }
            IMMDevice_Release(dev);
        }
        IMMDeviceCollection_Release(col);
    }
    IMMDeviceEnumerator_Release(en);
    return (updated > 0) ? 0 : -1;
}

int32_t sone_pal_set_app_routing(uint32_t pid, int32_t flow, const char *endpoint_id) {
    if (pid == 0) {
        return -1;
    }
    sone_pal_internal_com_ensure();
    HMODULE combase = GetModuleHandleW(L"combase.dll");
    if (!combase) {
        combase = LoadLibraryW(L"combase.dll");
    }
    if (!combase) {
        return -2;
    }
    PFN_RoGetActivationFactory pRoGetFactory =
        (PFN_RoGetActivationFactory)(void *)GetProcAddress(combase, "RoGetActivationFactory");
    PFN_WindowsCreateString pWinCreateStr =
        (PFN_WindowsCreateString)(void *)GetProcAddress(combase, "WindowsCreateString");
    PFN_WindowsDeleteString pWinDeleteStr =
        (PFN_WindowsDeleteString)(void *)GetProcAddress(combase, "WindowsDeleteString");
    if (!pRoGetFactory || !pWinCreateStr || !pWinDeleteStr) {
        return -2;
    }

    static const wchar_t *kClassName = L"Windows.Media.Internal.AudioPolicyConfig";
    SONE_HSTRING h_class = NULL;
    if (FAILED(pWinCreateStr(kClassName, (UINT32)wcslen(kClassName), &h_class))) {
        return -2;
    }

    SoneIAudioPolicyConfigFactory *factory = NULL;
    HRESULT hr = pRoGetFactory(h_class, &SONE_IID_IAudioPolicyConfigFactory_V2, (void **)&factory);
    if (FAILED(hr) || !factory) {
        hr = pRoGetFactory(h_class, &SONE_IID_IAudioPolicyConfigFactory_V1, (void **)&factory);
    }
    pWinDeleteStr(h_class);
    if (FAILED(hr) || !factory) {
        return -2;
    }

    wchar_t wid[SONE_MAX_ID_LEN];
    sone_pal_internal_utf8_to_wide(endpoint_id ? endpoint_id : "", wid, SONE_MAX_ID_LEN);
    SONE_HSTRING h_ep = NULL;
    if (wid[0] != L'\0') {
        if (FAILED(pWinCreateStr(wid, (UINT32)wcslen(wid), &h_ep))) {
            factory->lpVtbl->Release(factory);
            return -1;
        }
    }

    EDataFlow df = (flow == SONE_FLOW_CAPTURE) ? eCapture : eRender;
    HRESULT hr_c = factory->lpVtbl->SetPersistedDefaultAudioEndpoint(factory, pid, df, eConsole, h_ep);
    HRESULT hr_m = factory->lpVtbl->SetPersistedDefaultAudioEndpoint(factory, pid, df, eMultimedia, h_ep);
    if (df == eCapture) {
        factory->lpVtbl->SetPersistedDefaultAudioEndpoint(factory, pid, df, eCommunications, h_ep);
    }

    if (h_ep) {
        pWinDeleteStr(h_ep);
    }
    factory->lpVtbl->Release(factory);
    return (SUCCEEDED(hr_c) && SUCCEEDED(hr_m)) ? 0 : -2;
}

/* -------------------------------------------------------------------------- */
/* 3-Tier Virtual Bus Prober                                                  */
/* -------------------------------------------------------------------------- */

static bool sone_probe_tier2_shm(void) {
    HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, SONE_VAD_SPEAKER_SHM_NAME);
    if (!hMap) {
        return false;
    }
    bool ok = false;
    const SoneVadShmHeader *hdr = (const SoneVadShmHeader *)MapViewOfFile(
        hMap, FILE_MAP_READ, 0, 0, sizeof(SoneVadShmHeader)
    );
    if (hdr) {
        if (hdr->magic == SONE_VAD_SHM_MAGIC && hdr->version == SONE_VAD_SHM_VERSION) {
            ok = true;
        }
        UnmapViewOfFile(hdr);
    }
    CloseHandle(hMap);
    return ok;
}

int32_t sone_pal_bus_probe(SoneBusBackendInfo *out_info) {
    if (!out_info) {
        return -1;
    }
    memset(out_info, 0, sizeof(*out_info));
    out_info->detected_tier = SONE_BUS_TIER0_LOOPBACK;
    out_info->active_tier = atomic_load_explicit(&g_active_bus_tier, memory_order_acquire);
    sone_copy_str(out_info->driver_name, sizeof(out_info->driver_name), "WASAPI Process Loopback");
    sone_copy_str(out_info->status_text, sizeof(out_info->status_text), "Ready (Zero-Driver Loopback)");

    SoneEndpointInfo eps[SONE_MAX_ENDPOINTS];
    int32_t n = sone_pal_enum_endpoints(SONE_FLOW_ALL, eps, SONE_MAX_ENDPOINTS);

    int32_t best_rank = 0;
    char best_spk[SONE_MAX_ID_LEN] = { 0 };
    char best_mic[SONE_MAX_ID_LEN] = { 0 };
    char best_drv[96] = { 0 };

    for (int32_t i = 0; i < n; ++i) {
        if (!eps[i].is_virtual_cable) {
            continue;
        }
        int32_t rank = 0;
        const char *drv = "Virtual Audio Cable";
        if (eps[i].transport == SONE_TRANSPORT_VIRTUAL_SONE) {
            rank = 3;
            drv = "Sone VAD";
        } else if (eps[i].transport == SONE_TRANSPORT_VIRTUAL_SYSVAD) {
            rank = 2;
            drv = "Virtual-Audio-Driver";
        } else if (eps[i].transport == SONE_TRANSPORT_VIRTUAL_VBCABLE) {
            rank = 1;
            drv = "VB-CABLE";
        }
        if (rank > best_rank) {
            best_rank = rank;
            sone_copy_str(best_drv, sizeof(best_drv), drv);
            best_spk[0] = '\0';
            best_mic[0] = '\0';
        }
        if (rank == best_rank) {
            if (eps[i].flow == SONE_FLOW_RENDER && best_spk[0] == '\0') {
                sone_copy_str(best_spk, sizeof(best_spk), eps[i].id);
            } else if (eps[i].flow == SONE_FLOW_CAPTURE && best_mic[0] == '\0') {
                sone_copy_str(best_mic, sizeof(best_mic), eps[i].id);
            }
        }
    }

    if (best_spk[0] != '\0' || best_mic[0] != '\0') {
        out_info->tier1_available = true;
        out_info->detected_tier = SONE_BUS_TIER1_SIGNED_CABLE;
        sone_copy_str(out_info->virtual_speaker_id, sizeof(out_info->virtual_speaker_id), best_spk);
        sone_copy_str(out_info->virtual_mic_id, sizeof(out_info->virtual_mic_id), best_mic);
        sone_copy_str(out_info->driver_name, sizeof(out_info->driver_name), best_drv);
        snprintf(out_info->status_text, sizeof(out_info->status_text), "Detected %s", best_drv);
    }

    if (sone_probe_tier2_shm()) {
        out_info->tier2_available = true;
        out_info->shm_connected = true;
        out_info->detected_tier = SONE_BUS_TIER2_SONE_VAD;
        sone_copy_str(out_info->driver_name, sizeof(out_info->driver_name), "Sone VAD WaveRT SHM");
        sone_copy_str(out_info->status_text, sizeof(out_info->status_text), "Connected (Sone VAD SHM)");
    }

    if (out_info->active_tier == SONE_BUS_TIER2_SONE_VAD && !out_info->tier2_available) {
        out_info->active_tier = out_info->detected_tier;
    } else if (out_info->active_tier == SONE_BUS_TIER1_SIGNED_CABLE && !out_info->tier1_available) {
        out_info->active_tier = SONE_BUS_TIER0_LOOPBACK;
    }
    return 0;
}

int32_t sone_pal_bus_set_tier(int32_t tier) {
    if (tier < SONE_BUS_TIER0_LOOPBACK || tier > SONE_BUS_TIER2_SONE_VAD) {
        return -1;
    }
    atomic_store_explicit(&g_active_bus_tier, tier, memory_order_release);
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Flat UTF-8 TSV / Scaled-Int Kova FFI Bridge                                */
/* -------------------------------------------------------------------------- */

static int32_t sone_f32_to_milli(float v) {
    float s = v * 1000.0f;
    return (int32_t)(s >= 0.0f ? (s + 0.5f) : (s - 0.5f));
}

static int32_t sone_f32_to_tenth(float v) {
    float s = v * 10.0f;
    return (int32_t)(s >= 0.0f ? (s + 0.5f) : (s - 0.5f));
}

static int32_t sone_f32_to_centi(float v) {
    float s = v * 100.0f;
    return (int32_t)(s >= 0.0f ? (s + 0.5f) : (s - 0.5f));
}

char *sone_ffi_enum_endpoints_tsv(int32_t flow_filter, size_t *out_len) {
    SoneStrBuf sb = { 0 };
    SoneEndpointInfo eps[SONE_MAX_ENDPOINTS];
    int32_t n = sone_pal_enum_endpoints(flow_filter, eps, SONE_MAX_ENDPOINTS);
    for (int32_t i = 0; i < n; ++i) {
        const SoneEndpointInfo *e = &eps[i];
        sone_sb_append_clean(&sb, e->id);
        sone_sb_append_str(&sb, "\t");
        sone_sb_append_clean(&sb, e->name);
        sone_sb_append_str(&sb, "\t");
        sone_sb_append_clean(&sb, e->adapter);
        sone_sb_append_fmt(
            &sb,
            "\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%u\t%u\n",
            (int)e->flow,
            (int)e->state,
            (int)e->transport,
            e->is_default_console ? 1 : 0,
            e->is_default_multimedia ? 1 : 0,
            e->is_default_comms ? 1 : 0,
            e->is_bluetooth ? 1 : 0,
            e->is_hfp_profile ? 1 : 0,
            e->is_virtual_cable ? 1 : 0,
            (int)sone_f32_to_milli(e->volume_scalar),
            e->muted ? 1 : 0,
            (unsigned)e->sample_rate,
            (unsigned)e->channels
        );
    }
    return sone_sb_finish(&sb, out_len);
}

char *sone_ffi_enum_sessions_tsv(size_t *out_len) {
    SoneStrBuf sb = { 0 };
    SoneAudioSessionInfo sess[SONE_MAX_SESSIONS];
    int32_t n = sone_pal_enum_app_sessions(sess, SONE_MAX_SESSIONS);
    for (int32_t i = 0; i < n; ++i) {
        const SoneAudioSessionInfo *s = &sess[i];
        sone_sb_append_fmt(&sb, "%u\t", (unsigned)s->pid);
        sone_sb_append_clean(&sb, s->process_name);
        sone_sb_append_str(&sb, "\t");
        sone_sb_append_clean(&sb, s->display_name);
        sone_sb_append_str(&sb, "\t");
        sone_sb_append_clean(&sb, s->render_endpoint_id);
        sone_sb_append_str(&sb, "\t");
        sone_sb_append_clean(&sb, s->capture_endpoint_id);
        sone_sb_append_fmt(
            &sb,
            "\t%d\t%d\t%d\t%d\t%d\n",
            (int)sone_f32_to_milli(s->volume_scalar),
            s->muted ? 1 : 0,
            (int)sone_f32_to_milli(s->peak_level),
            s->is_active ? 1 : 0,
            s->is_system_sounds ? 1 : 0
        );
    }
    return sone_sb_finish(&sb, out_len);
}

char *sone_ffi_bus_probe_tsv(size_t *out_len) {
    SoneStrBuf sb = { 0 };
    SoneBusBackendInfo info;
    if (sone_pal_bus_probe(&info) == 0) {
        sone_sb_append_fmt(&sb, "%d\t%d\t", (int)info.detected_tier, (int)info.active_tier);
        sone_sb_append_clean(&sb, info.driver_name);
        sone_sb_append_str(&sb, "\t");
        sone_sb_append_clean(&sb, info.virtual_speaker_id);
        sone_sb_append_str(&sb, "\t");
        sone_sb_append_clean(&sb, info.virtual_mic_id);
        sone_sb_append_fmt(
            &sb,
            "\t%d\t%d\t%d\t",
            info.tier1_available ? 1 : 0,
            info.tier2_available ? 1 : 0,
            info.shm_connected ? 1 : 0
        );
        sone_sb_append_clean(&sb, info.status_text);
    }
    return sone_sb_finish(&sb, out_len);
}

char *sone_ffi_bt_hfp_status_tsv(size_t *out_len) {
    SoneStrBuf sb = { 0 };
    SoneBtHfpStatus st;
    if (sone_pal_bt_hfp_guard_status(&st) == 0) {
        sone_sb_append_fmt(
            &sb,
            "%d\t%d\t%d\t%d\t",
            st.guard_enabled ? 1 : 0,
            st.bt_a2dp_active ? 1 : 0,
            st.bt_hfp_detected ? 1 : 0,
            st.hfp_protected ? 1 : 0
        );
        sone_sb_append_clean(&sb, st.bt_device_name);
        sone_sb_append_str(&sb, "\t");
        sone_sb_append_clean(&sb, st.preferred_mic_id);
        sone_sb_append_fmt(&sb, "\t%u", (unsigned)st.interventions);
    }
    return sone_sb_finish(&sb, out_len);
}

int32_t sone_ffi_get_endpoint_peak_i32(
    const char *endpoint_id,
    int32_t *out_l_milli,
    int32_t *out_r_milli,
    int32_t *out_dbfs_centi
) {
    float pl = 0.0f, pr = 0.0f, db = -120.0f;
    int32_t rc = sone_pal_get_endpoint_peak(endpoint_id, &pl, &pr, &db);
    if (out_l_milli) *out_l_milli = sone_f32_to_milli(pl);
    if (out_r_milli) *out_r_milli = sone_f32_to_milli(pr);
    if (out_dbfs_centi) *out_dbfs_centi = sone_f32_to_centi(db);
    return rc;
}

static bool sone_next_tsv_field(const char **cursor, const char *line_end, char *out, size_t cap) {
    if (!cursor || !*cursor || *cursor > line_end) {
        return false;
    }
    const char *start = *cursor;
    const char *tab = start;
    while (tab < line_end && *tab != '\t') {
        ++tab;
    }
    size_t n = (size_t)(tab - start);
    if (n >= cap) n = cap - 1;
    memcpy(out, start, n);
    out[n] = '\0';
    *cursor = (tab < line_end) ? (tab + 1) : (line_end + 1);
    return true;
}

int32_t sone_ffi_sync_start_tsv(int32_t tier, const char *source_endpoint_id, const char *targets_tsv) {
    SoneOutputTargetConfig targets[SONE_MAX_SYNC_TARGETS];
    memset(targets, 0, sizeof(targets));
    uint32_t count = 0;

    const char *p = targets_tsv ? targets_tsv : "";
    while (*p != '\0' && count < SONE_MAX_SYNC_TARGETS) {
        const char *eol = p;
        while (*eol != '\0' && *eol != '\n' && *eol != '\r') {
            ++eol;
        }
        if (eol > p) {
            const char *cur = p;
            char f[SONE_MAX_ID_LEN];
            SoneOutputTargetConfig *t = &targets[count];
            t->gain_scalar = 1.0f;
            t->asrc_enabled = true;
            if (sone_next_tsv_field(&cur, eol, f, sizeof(f))) sone_copy_str(t->endpoint_id, sizeof(t->endpoint_id), f);
            if (sone_next_tsv_field(&cur, eol, f, sizeof(f))) t->enabled = (atoi(f) != 0);
            if (sone_next_tsv_field(&cur, eol, f, sizeof(f))) t->gain_scalar = (float)atoi(f) * 0.001f;
            if (sone_next_tsv_field(&cur, eol, f, sizeof(f))) t->muted = (atoi(f) != 0);
            if (sone_next_tsv_field(&cur, eol, f, sizeof(f))) t->delay_ms = (float)atoi(f) * 0.1f;
            if (sone_next_tsv_field(&cur, eol, f, sizeof(f))) t->asrc_enabled = (atoi(f) != 0);
            count++;
        }
        p = (*eol == '\0') ? eol : (eol + 1);
        while (*p == '\r' || *p == '\n') {
            ++p;
        }
    }
    return sone_pal_sync_start(tier, source_endpoint_id, targets, count);
}

int32_t sone_ffi_sync_update_slot(
    uint32_t slot_idx,
    const char *endpoint_id,
    bool enabled,
    int32_t gain_milli,
    bool muted,
    int32_t delay_tenth_ms,
    bool asrc_enabled
) {
    SoneOutputTargetConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    sone_copy_str(cfg.endpoint_id, sizeof(cfg.endpoint_id), endpoint_id);
    cfg.enabled = enabled;
    cfg.gain_scalar = (float)gain_milli * 0.001f;
    cfg.muted = muted;
    cfg.delay_ms = (float)delay_tenth_ms * 0.1f;
    cfg.asrc_enabled = asrc_enabled;
    return sone_pal_sync_update_target(slot_idx, &cfg);
}

char *sone_ffi_sync_stats_tsv(int32_t *out_running, size_t *out_len) {
    SoneStrBuf sb = { 0 };
    SoneOutputTargetStats stats[SONE_MAX_SYNC_TARGETS];
    bool running = false;
    int32_t n = sone_pal_sync_get_stats(stats, SONE_MAX_SYNC_TARGETS, &running);
    if (out_running) {
        *out_running = running ? 1 : 0;
    }
    for (int32_t i = 0; i < n; ++i) {
        const SoneOutputTargetStats *s = &stats[i];
        int32_t asrc_ppm = (int32_t)lround(((double)s->asrc_ratio - 1.0) * 1000000.0);
        sone_sb_append_clean(&sb, s->endpoint_id);
        sone_sb_append_fmt(
            &sb,
            "\t%d\t%d\t%d\t%d\t%d\t%llu\t%llu\t%d\t%u\n",
            s->active ? 1 : 0,
            (int)sone_f32_to_tenth(s->delay_ms),
            (int)sone_f32_to_centi(s->measured_drift_ppm),
            (int)asrc_ppm,
            (int)sone_f32_to_tenth(s->buffer_fill_pct),
            (unsigned long long)s->underruns,
            (unsigned long long)s->overruns,
            (int)sone_f32_to_centi(s->peak_dbfs),
            (unsigned)s->callback_us_p99
        );
    }
    return sone_sb_finish(&sb, out_len);
}

int32_t sone_ffi_mic_bus_apply(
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
) {
    SoneMicDspConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    sone_copy_str(cfg.active_source_id, sizeof(cfg.active_source_id), active_source_id);
    sone_copy_str(cfg.secondary_source_id, sizeof(cfg.secondary_source_id), secondary_source_id);
    cfg.secondary_mix_gain = (float)secondary_mix_milli * 0.001f;
    sone_copy_str(cfg.virtual_mic_sink_id, sizeof(cfg.virtual_mic_sink_id), virtual_mic_sink_id);
    cfg.gain_db = (float)gain_tenth_db * 0.1f;
    cfg.soft_muted = soft_muted;
    cfg.noise_gate_enabled = noise_gate_enabled;
    cfg.gate_threshold_db = (float)gate_threshold_tenth_db * 0.1f;
    cfg.gate_attack_ms = (float)gate_attack_ms;
    cfg.gate_release_ms = (float)gate_release_ms;
    cfg.sidetone_enabled = sidetone_enabled;
    cfg.sidetone_gain = (float)sidetone_gain_milli * 0.001f;
    sone_copy_str(cfg.sidetone_output_id, sizeof(cfg.sidetone_output_id), sidetone_output_id);

    if (start_if_stopped) {
        SoneMicDspStats st;
        if (sone_pal_mic_bus_get_stats(&st) != 0 || !st.running) {
            return sone_pal_mic_bus_start(&cfg);
        }
    }
    return sone_pal_mic_bus_update(&cfg);
}

char *sone_ffi_mic_bus_stats_tsv(size_t *out_len) {
    SoneStrBuf sb = { 0 };
    SoneMicDspStats st;
    if (sone_pal_mic_bus_get_stats(&st) == 0) {
        sone_sb_append_fmt(
            &sb,
            "%d\t%d\t%d\t%d\t%d\t%d\t%u\t%llu",
            st.running ? 1 : 0,
            (int)sone_f32_to_centi(st.input_dbfs),
            (int)sone_f32_to_centi(st.output_dbfs),
            st.gate_open ? 1 : 0,
            (int)sone_f32_to_milli(st.gate_gain_linear),
            (int)sone_f32_to_milli(st.soft_mute_gain),
            (unsigned)st.hot_swap_count,
            (unsigned long long)st.xruns
        );
    }
    return sone_sb_finish(&sb, out_len);
}

char *sone_ffi_poll_events_tsv(size_t *out_len) {
    SoneStrBuf sb = { 0 };
    SoneAudioEvent evs[32];
    uint32_t n = sone_pal_poll_events(evs, 32);
    for (uint32_t i = 0; i < n; ++i) {
        sone_sb_append_fmt(&sb, "%d\t%d\t", (int)evs[i].kind, (int)evs[i].arg_i32);
        sone_sb_append_clean(&sb, evs[i].endpoint_id);
        sone_sb_append_str(&sb, "\n");
    }
    return sone_sb_finish(&sb, out_len);
}
