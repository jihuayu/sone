/*
 * Sone Win32 Shell Utilities (Hotkeys, Tray Icon, Synthesized Chimes, Atomic IO)
 *
 * Zero-idle-CPU architecture:
 *   - Dedicated message-only window (HWND_MESSAGE) thread blocked in GetMessageW
 *     handles RegisterHotKey (WM_HOTKEY) and Shell_NotifyIconW tray callbacks.
 *   - Zero polling timers; pushes events into sone_pal_internal_push_event()
 *     which wakes the main UI window via PostMessageW.
 *   - In-memory procedural 32x32 ARGB tray icon and synthesized RIFF/WAVE chimes
 *     (zero external .ico / .wav assets).
 */
#define _CRT_SECURE_NO_WARNINGS

#include "sone_audio_pal.h"

#include <windows.h>
#include <shellapi.h>
#include <mmsystem.h>
#include <bcrypt.h>
#include <shlobj.h>

#pragma comment(lib, "gdi32.lib")

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

extern void sone_pal_internal_push_event(int32_t kind, int32_t arg_i32, const char *endpoint_id);
extern int  sone_pal_internal_utf8_to_wide(const char *utf8, wchar_t *out, size_t cap);
extern int  sone_pal_internal_wide_to_utf8(const wchar_t *w, char *out, size_t cap);

#define WM_SONE_TRAY         (WM_APP + 41)
#define WM_SONE_HK_REG       (WM_APP + 42)
#define WM_SONE_HK_CLEAR     (WM_APP + 43)
#define WM_SONE_TRAY_ADD     (WM_APP + 44)
#define WM_SONE_TRAY_UPDATE  (WM_APP + 45)
#define WM_SONE_TRAY_REMOVE  (WM_APP + 46)
#define SONE_TRAY_UID        0x534F4E45u
#define SONE_MAX_HOTKEYS     16u

typedef struct SoneHotkeyReq {
    int32_t  action_id;
    uint32_t modifiers;
    uint32_t vk;
    int32_t  result;
} SoneHotkeyReq;

typedef struct SoneTrayUpdateReq {
    wchar_t tooltip[128];
    bool    mic_muted;
    bool    sync_active;
    int32_t result;
} SoneTrayUpdateReq;

static SRWLOCK          g_shell_lock       = SRWLOCK_INIT;
static HANDLE           g_shell_thread     = NULL;
static DWORD            g_shell_tid        = 0;
static HWND             g_shell_hwnd       = NULL;
static HANDLE           g_shell_ready_ev   = NULL;
static bool             g_tray_added       = false;
static HICON            g_tray_icon        = NULL;
static bool             g_atexit_reg       = false;

static int32_t          g_hk_ids[SONE_MAX_HOTKEYS];
static uint32_t         g_hk_count         = 0u;

static _Atomic int32_t  g_last_hotkey      = SONE_HK_NONE;
static _Atomic int32_t  g_last_tray_action = SONE_TRAY_NONE;

/* -------------------------------------------------------------------------- */
/* Procedural 32x32 ARGB Tray Icon (Zero External .ico Files)                 */
/* -------------------------------------------------------------------------- */

static HICON sone_create_tray_icon(bool mic_muted, bool sync_active) {
    const int size = 32;
    BITMAPV5HEADER bi;
    memset(&bi, 0, sizeof(bi));
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = size;
    bi.bV5Height = -size; /* top-down */
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask   = 0x00FF0000u;
    bi.bV5GreenMask = 0x0000FF00u;
    bi.bV5BlueMask  = 0x000000FFu;
    bi.bV5AlphaMask = 0xFF000000u;

    void *bits = NULL;
    HDC hdc = GetDC(NULL);
    HBITMAP hbmColor = CreateDIBSection(hdc, (BITMAPINFO *)&bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, hdc);
    if (!hbmColor || !bits) {
        if (hbmColor) DeleteObject(hbmColor);
        return NULL;
    }

    uint32_t *px = (uint32_t *)bits;
    /* Acoustic palette: Emerald when sync active, Rose when muted, Sky default */
    uint32_t accent = mic_muted ? 0xFFF43F5Eu : (sync_active ? 0xFF10B981u : 0xFF38BDF8u);
    uint32_t bg = 0xFF17181Eu;
    const float cx = 15.5f, cy = 15.5f;

    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            float dx = (float)x - cx;
            float dy = (float)y - cy;
            float dist = sqrtf(dx * dx + dy * dy);
            uint32_t c = 0x00000000u;
            if (dist <= 13.8f) {
                c = bg;
                if (dist >= 11.6f) {
                    c = accent;
                } else {
                    /* Minimal acoustic wave bars in center */
                    int bx = x - 10;
                    int ay = abs(y - 15);
                    if ((bx == 1 || bx == 2) && ay <= 3) c = accent;
                    else if ((bx == 5 || bx == 6) && ay <= 6) c = accent;
                    else if ((bx == 9 || bx == 10) && ay <= 4) c = accent;
                }
            }
            px[y * size + x] = c;
        }
    }

    HBITMAP hbmMask = CreateBitmap(size, size, 1, 1, NULL);
    ICONINFO ii;
    memset(&ii, 0, sizeof(ii));
    ii.fIcon = TRUE;
    ii.hbmColor = hbmColor;
    ii.hbmMask = hbmMask;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(hbmColor);
    if (hbmMask) DeleteObject(hbmMask);
    return icon;
}

static void sone_tray_apply_remove(HWND hwnd) {
    if (g_tray_added) {
        NOTIFYICONDATAW nid;
        memset(&nid, 0, sizeof(nid));
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = SONE_TRAY_UID;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        g_tray_added = false;
    }
    if (g_tray_icon) {
        DestroyIcon(g_tray_icon);
        g_tray_icon = NULL;
    }
}

static LRESULT CALLBACK sone_shell_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_HOTKEY: {
        int32_t action = (int32_t)wp;
        atomic_store_explicit(&g_last_hotkey, action, memory_order_release);
        sone_pal_internal_push_event(SONE_EV_HOTKEY, action, "");
        return 0;
    }
    case WM_SONE_TRAY: {
        UINT ev = (UINT)LOWORD(lp);
        int32_t act = SONE_TRAY_NONE;
        if (ev == WM_LBUTTONUP) act = SONE_TRAY_LEFT_CLICK;
        else if (ev == WM_RBUTTONUP) act = SONE_TRAY_RIGHT_CLICK;
        else if (ev == WM_LBUTTONDBLCLK) act = SONE_TRAY_DOUBLE_CLICK;
        if (act != SONE_TRAY_NONE) {
            atomic_store_explicit(&g_last_tray_action, act, memory_order_release);
            sone_pal_internal_push_event(SONE_EV_TRAY_ACTION, act, "");
        }
        return 0;
    }
    case WM_SONE_HK_REG: {
        SoneHotkeyReq *req = (SoneHotkeyReq *)lp;
        if (req) {
            BOOL ok = RegisterHotKey(hwnd, req->action_id, req->modifiers | MOD_NOREPEAT, req->vk);
            req->result = ok ? 0 : -1;
            if (ok && g_hk_count < SONE_MAX_HOTKEYS) {
                g_hk_ids[g_hk_count++] = req->action_id;
            }
        }
        return 0;
    }
    case WM_SONE_HK_CLEAR: {
        for (uint32_t i = 0u; i < g_hk_count; ++i) {
            UnregisterHotKey(hwnd, g_hk_ids[i]);
        }
        g_hk_count = 0u;
        return 0;
    }
    case WM_SONE_TRAY_ADD:
    case WM_SONE_TRAY_UPDATE: {
        SoneTrayUpdateReq *req = (SoneTrayUpdateReq *)lp;
        if (req) {
            HICON next_icon = sone_create_tray_icon(req->mic_muted, req->sync_active);
            NOTIFYICONDATAW nid;
            memset(&nid, 0, sizeof(nid));
            nid.cbSize = sizeof(nid);
            nid.hWnd = hwnd;
            nid.uID = SONE_TRAY_UID;
            nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
            nid.uCallbackMessage = WM_SONE_TRAY;
            nid.hIcon = next_icon ? next_icon : g_tray_icon;
            wcsncpy(nid.szTip, req->tooltip, 127);
            nid.szTip[127] = L'\0';
            DWORD op = g_tray_added ? NIM_MODIFY : NIM_ADD;
            BOOL ok = Shell_NotifyIconW(op, &nid);
            if (ok) {
                g_tray_added = true;
                if (next_icon) {
                    if (g_tray_icon) DestroyIcon(g_tray_icon);
                    g_tray_icon = next_icon;
                }
            } else if (next_icon) {
                DestroyIcon(next_icon);
            }
            req->result = ok ? 0 : -1;
        }
        return 0;
    }
    case WM_SONE_TRAY_REMOVE:
        sone_tray_apply_remove(hwnd);
        return 0;
    case WM_DESTROY:
        sone_tray_apply_remove(hwnd);
        for (uint32_t i = 0u; i < g_hk_count; ++i) {
            UnregisterHotKey(hwnd, g_hk_ids[i]);
        }
        g_hk_count = 0u;
        PostQuitMessage(0);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static DWORD WINAPI sone_shell_thread_proc(LPVOID arg) {
    (void)arg;
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = sone_shell_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"SoneShellMsgWindow";
    RegisterClassW(&wc);

    HWND hwnd = CreateWindowExW(
        0, wc.lpszClassName, L"Sone", 0,
        0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL
    );
    g_shell_hwnd = hwnd;
    if (g_shell_ready_ev) {
        SetEvent(g_shell_ready_ev);
    }
    if (!hwnd) {
        return 1;
    }

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_shell_hwnd = NULL;
    return 0;
}

void sone_win32_shell_shutdown(void);

static void sone_shell_atexit_cleanup(void) {
    sone_win32_shell_shutdown();
}

static HWND sone_ensure_shell_hwnd(void) {
    AcquireSRWLockExclusive(&g_shell_lock);
    if (!g_shell_thread) {
        g_shell_ready_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        g_shell_thread = CreateThread(NULL, 0, sone_shell_thread_proc, NULL, 0, &g_shell_tid);
        if (g_shell_ready_ev && g_shell_thread) {
            WaitForSingleObject(g_shell_ready_ev, 2000);
        }
        if (g_shell_ready_ev) {
            CloseHandle(g_shell_ready_ev);
            g_shell_ready_ev = NULL;
        }
        if (!g_atexit_reg) {
            atexit(sone_shell_atexit_cleanup);
            g_atexit_reg = true;
        }
    }
    HWND hwnd = g_shell_hwnd;
    ReleaseSRWLockExclusive(&g_shell_lock);
    return hwnd;
}

void sone_win32_shell_shutdown(void) {
    HANDLE t = NULL;
    HWND hwnd = NULL;
    AcquireSRWLockExclusive(&g_shell_lock);
    t = g_shell_thread;
    hwnd = g_shell_hwnd;
    g_shell_thread = NULL;
    ReleaseSRWLockExclusive(&g_shell_lock);

    if (hwnd) {
        PostMessageW(hwnd, WM_CLOSE, 0, 0);
    }
    if (t) {
        WaitForSingleObject(t, 2000);
        CloseHandle(t);
    }
}

/* -------------------------------------------------------------------------- */
/* Global Hotkeys                                                             */
/* -------------------------------------------------------------------------- */

int32_t sone_pal_hotkey_register(int32_t action_id, uint32_t modifiers, uint32_t vk) {
    HWND hwnd = sone_ensure_shell_hwnd();
    if (!hwnd) return -1;
    SoneHotkeyReq req;
    req.action_id = action_id;
    req.modifiers = modifiers;
    req.vk = vk;
    req.result = -1;
    SendMessageW(hwnd, WM_SONE_HK_REG, 0, (LPARAM)&req);
    return req.result;
}

void sone_pal_hotkey_unregister_all(void) {
    if (!g_shell_hwnd) return;
    SendMessageW(g_shell_hwnd, WM_SONE_HK_CLEAR, 0, 0);
}

int32_t sone_pal_hotkey_poll(void) {
    return atomic_exchange_explicit(&g_last_hotkey, SONE_HK_NONE, memory_order_acq_rel);
}

/* -------------------------------------------------------------------------- */
/* Synthesized In-Memory Chimes (0 External Audio Assets)                     */
/* -------------------------------------------------------------------------- */

static uint8_t g_chime_wav[44 + 48000 / 4 * 2]; /* Up to 250ms 16-bit mono @ 48 kHz */

void sone_pal_play_chime(int32_t kind) {
    const uint32_t sr = 48000u;
    uint32_t samples = sr / 8u; /* 125 ms */
    double f0 = 660.0, f1 = 660.0;
    switch (kind) {
    case SONE_CHIME_MUTE_ON:  f0 = 520.0; f1 = 360.0; break;
    case SONE_CHIME_MUTE_OFF: f0 = 440.0; f1 = 660.0; break;
    case SONE_CHIME_MIC_SWAP: f0 = 587.0; f1 = 880.0; break;
    default:                  f0 = 784.0; f1 = 1046.5; break;
    }

    uint32_t data_bytes = samples * 2u;
    uint32_t riff_size = 36u + data_bytes;
    uint8_t *w = g_chime_wav;
    memcpy(w + 0, "RIFF", 4);
    memcpy(w + 4, &riff_size, 4);
    memcpy(w + 8, "WAVEfmt ", 8);
    uint32_t fmt_sz = 16u;
    uint16_t audio_fmt = 1u, ch = 1u, align = 2u, bps = 16u;
    uint32_t byte_rate = sr * 2u;
    memcpy(w + 16, &fmt_sz, 4);
    memcpy(w + 20, &audio_fmt, 2);
    memcpy(w + 22, &ch, 2);
    memcpy(w + 24, &sr, 4);
    memcpy(w + 28, &byte_rate, 4);
    memcpy(w + 32, &align, 2);
    memcpy(w + 34, &bps, 2);
    memcpy(w + 36, "data", 4);
    memcpy(w + 40, &data_bytes, 4);

    int16_t *pcm = (int16_t *)(w + 44);
    double phase = 0.0;
    for (uint32_t i = 0u; i < samples; ++i) {
        double u = (double)i / (double)samples;
        double freq = f0 + (f1 - f0) * u;
        phase += (2.0 * M_PI * freq) / (double)sr;
        double env = sin(M_PI * u) * exp(-3.5 * u);
        double s = (0.75 * sin(phase) + 0.25 * sin(phase * 2.0)) * env * 0.22;
        pcm[i] = (int16_t)(s * 32767.0);
    }
    PlaySoundW((LPCWSTR)(const void *)g_chime_wav, NULL, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

/* -------------------------------------------------------------------------- */
/* System Tray Icon                                                           */
/* -------------------------------------------------------------------------- */

int32_t sone_pal_tray_init(uintptr_t hwnd, const char *tooltip_utf8) {
    (void)hwnd;
    HWND shell_hwnd = sone_ensure_shell_hwnd();
    if (!shell_hwnd) return -1;
    SoneTrayUpdateReq req;
    memset(&req, 0, sizeof(req));
    sone_pal_internal_utf8_to_wide(tooltip_utf8 ? tooltip_utf8 : "Sone", req.tooltip, 128);
    req.mic_muted = false;
    req.sync_active = false;
    req.result = -1;
    SendMessageW(shell_hwnd, WM_SONE_TRAY_ADD, 0, (LPARAM)&req);
    return req.result;
}

void sone_pal_tray_update(const char *tooltip_utf8, bool mic_muted, bool sync_active) {
    if (!g_shell_hwnd) return;
    SoneTrayUpdateReq req;
    memset(&req, 0, sizeof(req));
    sone_pal_internal_utf8_to_wide(tooltip_utf8 ? tooltip_utf8 : "Sone", req.tooltip, 128);
    req.mic_muted = mic_muted;
    req.sync_active = sync_active;
    req.result = -1;
    SendMessageW(g_shell_hwnd, WM_SONE_TRAY_UPDATE, 0, (LPARAM)&req);
}

void sone_pal_tray_remove(void) {
    if (!g_shell_hwnd) return;
    SendMessageW(g_shell_hwnd, WM_SONE_TRAY_REMOVE, 0, 0);
}

int32_t sone_pal_tray_poll_action(void) {
    return atomic_exchange_explicit(&g_last_tray_action, SONE_TRAY_NONE, memory_order_acq_rel);
}

/* -------------------------------------------------------------------------- */
/* Locale, Filesystem, Clock & CSPRNG Utilities                               */
/* -------------------------------------------------------------------------- */

char *sone_pal_os_locale(size_t *out_len) {
    wchar_t wloc[96];
    wloc[0] = L'\0';
    int n = GetUserDefaultLocaleName(wloc, 96);
    if (n <= 1) {
        if (out_len) *out_len = 0u;
        return NULL;
    }
    char utf8[192];
    int ulen = sone_pal_internal_wide_to_utf8(wloc, utf8, sizeof(utf8));
    if (ulen <= 0) {
        if (out_len) *out_len = 0u;
        return NULL;
    }
    char *ret = (char *)malloc((size_t)ulen + 1u);
    if (ret) {
        memcpy(ret, utf8, (size_t)ulen);
        ret[ulen] = '\0';
    }
    if (out_len) *out_len = ret ? (size_t)ulen : 0u;
    return ret;
}

char *sone_pal_app_data_dir(size_t *out_len) {
    wchar_t base[MAX_PATH];
    base[0] = L'\0';
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 16) {
        sone_pal_internal_utf8_to_wide(".", base, MAX_PATH);
    }
    wchar_t dir[MAX_PATH];
    _snwprintf(dir, MAX_PATH, L"%s\\Sone", base);
    dir[MAX_PATH - 1] = L'\0';
    CreateDirectoryW(dir, NULL);

    char utf8[MAX_PATH * 3];
    int ulen = sone_pal_internal_wide_to_utf8(dir, utf8, sizeof(utf8));
    char *ret = (char *)malloc((size_t)ulen + 1u);
    if (ret) {
        memcpy(ret, utf8, (size_t)ulen);
        ret[ulen] = '\0';
    }
    if (out_len) *out_len = ret ? (size_t)ulen : 0u;
    return ret;
}

char *sone_pal_file_read(const char *path_utf8, size_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!path_utf8 || path_utf8[0] == '\0') return NULL;
    wchar_t wpath[MAX_PATH * 2];
    sone_pal_internal_utf8_to_wide(path_utf8, wpath, sizeof(wpath) / sizeof(wpath[0]));

    HANDLE h = CreateFileW(
        wpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL
    );
    if (h == INVALID_HANDLE_VALUE) return NULL;

    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 0 || sz.QuadPart > (64LL * 1024LL * 1024LL)) {
        CloseHandle(h);
        return NULL;
    }
    size_t len = (size_t)sz.QuadPart;
    char *buf = (char *)malloc(len + 1u);
    if (!buf) {
        CloseHandle(h);
        return NULL;
    }
    size_t total = 0u;
    while (total < len) {
        DWORD chunk = (len - total > 1048576u) ? 1048576u : (DWORD)(len - total);
        DWORD got = 0;
        if (!ReadFile(h, buf + total, chunk, &got, NULL) || got == 0) {
            break;
        }
        total += got;
    }
    CloseHandle(h);
    buf[total] = '\0';
    if (out_len) *out_len = total;
    return buf;
}

bool sone_pal_file_write_atomic(const char *path_utf8, const char *data, size_t n) {
    if (!path_utf8 || path_utf8[0] == '\0') return false;
    wchar_t wpath[MAX_PATH * 2];
    wchar_t wtmp[MAX_PATH * 2];
    sone_pal_internal_utf8_to_wide(path_utf8, wpath, sizeof(wpath) / sizeof(wpath[0]));
    _snwprintf(wtmp, sizeof(wtmp) / sizeof(wtmp[0]), L"%s.tmp.%lu.%lu",
               wpath, (unsigned long)GetCurrentProcessId(), (unsigned long)GetCurrentThreadId());
    wtmp[(sizeof(wtmp) / sizeof(wtmp[0])) - 1] = L'\0';

    HANDLE h = CreateFileW(
        wtmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL
    );
    if (h == INVALID_HANDLE_VALUE) return false;

    bool ok = true;
    size_t written = 0u;
    while (written < n) {
        DWORD chunk = (n - written > 1048576u) ? 1048576u : (DWORD)(n - written);
        DWORD put = 0;
        if (!WriteFile(h, data + written, chunk, &put, NULL) || put != chunk) {
            ok = false;
            break;
        }
        written += put;
    }
    if (ok) FlushFileBuffers(h);
    CloseHandle(h);

    if (!ok) {
        DeleteFileW(wtmp);
        return false;
    }
    if (!MoveFileExW(wtmp, wpath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(wtmp);
        return false;
    }
    return true;
}

bool sone_pal_file_exists(const char *path_utf8) {
    if (!path_utf8 || path_utf8[0] == '\0') return false;
    wchar_t wpath[MAX_PATH * 2];
    sone_pal_internal_utf8_to_wide(path_utf8, wpath, sizeof(wpath) / sizeof(wpath[0]));
    DWORD attr = GetFileAttributesW(wpath);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

uint64_t sone_pal_monotonic_ns(void) {
    static LARGE_INTEGER s_freq = { 0 };
    if (s_freq.QuadPart == 0) {
        QueryPerformanceFrequency(&s_freq);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    uint64_t q = (uint64_t)now.QuadPart;
    uint64_t f = (uint64_t)(s_freq.QuadPart ? s_freq.QuadPart : 1LL);
    uint64_t sec = q / f;
    uint64_t rem = q % f;
    return sec * 1000000000ULL + (rem * 1000000000ULL) / f;
}

int64_t sone_pal_unix_now_s(void) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER ui;
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    const uint64_t epoch_diff = 116444736000000000ULL;
    if (ui.QuadPart < epoch_diff) return 0;
    return (int64_t)((ui.QuadPart - epoch_diff) / 10000000ULL);
}

bool sone_pal_random_bytes(uint8_t *out, size_t n) {
    if (!out && n > 0u) return false;
    if (n == 0u) return true;
    NTSTATUS st = BCryptGenRandom(NULL, out, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    return st == 0;
}

void sone_pal_free(void *p) {
    free(p);
}
