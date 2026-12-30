/* Native Windows Media Foundation (MFPlay) inline video/audio player for bloodfiles Quick Look.
 * Zero external DLLs, hardware-accelerated playback on Windows 10/11 via mfplay.dll.
 * Hosted inside a borderless popup HWND owned by bloodfiles's main window (same pattern as preview_host_win.c).
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <mfplay.h>
#include <propvarutil.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

typedef struct {
    CRITICAL_SECTION cs;
    int started;
    HANDLE thread;
    wchar_t *path;
    int show;
    int x_off_pt;
    int y_off_pt;
    int w_pt;
    int h_pt;
    unsigned long long gen;
    /* Control flags */
    volatile LONG cmd_toggle_play;
    volatile LONG cmd_toggle_mute;
    volatile LONG cmd_seek_delta_ms;
    volatile LONG muted;
    volatile LONG loop_on;
    /* Live state */
    volatile LONG is_playing;
    volatile LONG64 pos_ms;
    volatile LONG64 dur_ms;
} BfVidState;

static BfVidState g_vid;
static LONG g_vid_once = 0;

static void bf_vid_ensure_init(void) {
    if (InterlockedCompareExchange(&g_vid_once, 1, 0) == 0) {
        memset(&g_vid, 0, sizeof(g_vid));
        g_vid.loop_on = 1;
        InitializeCriticalSection(&g_vid.cs);
    }
}

typedef struct {
    DWORD pid;
    HWND found;
} BfVidFindCtx;

static BOOL CALLBACK bf_vid_enum_cb(HWND hwnd, LPARAM lp) {
    BfVidFindCtx *ctx = (BfVidFindCtx *)lp;
    if (!IsWindowVisible(hwnd)) return TRUE;
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid != ctx->pid) return TRUE;
    wchar_t title[128];
    if (GetWindowTextW(hwnd, title, 128) > 0 && wcscmp(title, L"bloodfiles") == 0) {
        ctx->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

static HWND bf_vid_find_owner(void) {
    BfVidFindCtx ctx = { GetCurrentProcessId(), NULL };
    EnumWindows(bf_vid_enum_cb, (LPARAM)&ctx);
    return ctx.found;
}

static wchar_t *bf_vid_utf8_to_wide(const unsigned char *s, size_t len) {
    if (!s || len == 0) return NULL;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, NULL, 0);
    if (wlen <= 0) return NULL;
    wchar_t *buf = (wchar_t *)malloc(((size_t)wlen + 1) * sizeof(wchar_t));
    if (!buf) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, buf, wlen);
    buf[wlen] = L'\0';
    for (int i = 0; i < wlen; i++) if (buf[i] == L'/') buf[i] = L'\\';
    return buf;
}

static LRESULT CALLBACK bf_vid_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) {
        HDC hdc = (HDC)wp;
        RECT rc;
        GetClientRect(hwnd, &rc);
        HBRUSH br = CreateSolidBrush(RGB(0x09, 0x0a, 0x0d));
        FillRect(hdc, &rc, br);
        DeleteObject(br);
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int bf_vid_compute_rect(HWND owner, int w_pt, int h_pt, RECT *out_rc) {
    if (!owner || !IsWindow(owner) || IsIconic(owner) || !IsWindowVisible(owner)) return 0;
    RECT cr;
    if (!GetClientRect(owner, &cr)) return 0;
    int cw = cr.right - cr.left;
    int ch = cr.bottom - cr.top;
    UINT dpi = 96;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef UINT (WINAPI *PFN_Dpi)(HWND);
        PFN_Dpi pDpi = (PFN_Dpi)GetProcAddress(u32, "GetDpiForWindow");
        if (pDpi) { UINT d = pDpi(owner); if (d >= 72 && d <= 384) dpi = d; }
    }
    double scale = (double)dpi / 96.0;
    int wp = (int)(w_pt * scale + 0.5);
    int hp = (int)(h_pt * scale + 0.5);
    if (wp > cw - 40) wp = cw - 40;
    if (hp > ch - 120) hp = ch - 120;
    if (wp < 200 || hp < 140) return 0;

    int cx = (cw - wp) / 2;
    int cy = (ch - hp) / 2 + (int)(18.0 * scale);
    POINT tl = { cx, cy };
    POINT br = { cx + wp, cy + hp };
    ClientToScreen(owner, &tl);
    ClientToScreen(owner, &br);
    out_rc->left = tl.x; out_rc->top = tl.y;
    out_rc->right = br.x; out_rc->bottom = br.y;
    return 1;
}

static void bf_vid_hide(HWND host) {
    if (!host) return;
    SetWindowPos(host, NULL, 0, 0, 0, 0,
        SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
    SetWindowLongPtrW(host, GWLP_HWNDPARENT, 0);
}

static void bf_vid_close_player(IMFPMediaPlayer **pp) {
    if (pp && *pp) {
        (*pp)->lpVtbl->Stop(*pp);
        (*pp)->lpVtbl->Shutdown(*pp);
        (*pp)->lpVtbl->Release(*pp);
        *pp = NULL;
    }
    InterlockedExchange(&g_vid.is_playing, 0);
    InterlockedExchange64(&g_vid.pos_ms, 0);
    InterlockedExchange64(&g_vid.dur_ms, 0);
}

static DWORD WINAPI bf_vid_thread(LPVOID arg) {
    (void)arg;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    HINSTANCE hinst = GetModuleHandleW(NULL);
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = bf_vid_wndproc;
    wc.hInstance = hinst;
    wc.lpszClassName = L"BloodfilesVideoHost";
    RegisterClassW(&wc);

    HWND host = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        L"BloodfilesVideoHost",
        L"",
        WS_POPUP | WS_CLIPCHILDREN,
        -32000, -32000, 640, 360,
        NULL, NULL, hinst, NULL
    );

    IMFPMediaPlayer *player = NULL;
    wchar_t *cur_path = NULL;
    unsigned long long cur_gen = 0;
    RECT last_rc = { 0, 0, 0, 0 };
    HWND last_owner = NULL;

    for (;;) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        EnterCriticalSection(&g_vid.cs);
        int want_show = g_vid.show;
        unsigned long long want_gen = g_vid.gen;
        int w_pt = g_vid.w_pt > 0 ? g_vid.w_pt : 840;
        int h_pt = g_vid.h_pt > 0 ? g_vid.h_pt : 490;
        wchar_t *want_path = g_vid.path ? _wcsdup(g_vid.path) : NULL;
        LeaveCriticalSection(&g_vid.cs);

        HWND owner = bf_vid_find_owner();
        if (!owner || !want_show || !want_path || want_path[0] == L'\0') {
            if (player) { bf_vid_hide(host); bf_vid_close_player(&player); }
            if (cur_path) { free(cur_path); cur_path = NULL; }
            last_owner = NULL;
            memset(&last_rc, 0, sizeof(last_rc));
            cur_gen = want_gen;
            if (want_path) free(want_path);
            Sleep(30);
            continue;
        }

        RECT rc;
        if (!bf_vid_compute_rect(owner, w_pt, h_pt, &rc)) {
            bf_vid_hide(host);
            if (want_path) free(want_path);
            Sleep(40);
            continue;
        }

        if (!cur_path || _wcsicmp(cur_path, want_path) != 0 || cur_gen != want_gen) {
            bf_vid_hide(host);
            bf_vid_close_player(&player);
            if (cur_path) { free(cur_path); cur_path = NULL; }

            HRESULT hr = MFPCreateMediaPlayer(want_path, TRUE /* startPlayback */, 0, NULL, host, &player);
            if (SUCCEEDED(hr) && player) {
                player->lpVtbl->SetMute(player, g_vid.muted ? TRUE : FALSE);
                player->lpVtbl->UpdateVideo(player);
                cur_path = _wcsdup(want_path);
                cur_gen = want_gen;
                last_owner = NULL;
                memset(&last_rc, 0, sizeof(last_rc));
            } else {
                player = NULL;
                cur_path = _wcsdup(want_path);
                cur_gen = want_gen;
            }
        }

        if (player) {
            if (owner != last_owner || rc.left != last_rc.left || rc.top != last_rc.top ||
                rc.right != last_rc.right || rc.bottom != last_rc.bottom || !IsWindowVisible(host)) {
                SetWindowLongPtrW(host, GWLP_HWNDPARENT, (LONG_PTR)owner);
                SetWindowPos(host, HWND_TOP, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                    SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
                player->lpVtbl->UpdateVideo(player);
                last_rc = rc;
                last_owner = owner;
            }

            /* Handle control commands */
            if (InterlockedExchange(&g_vid.cmd_toggle_play, 0)) {
                MFP_MEDIAPLAYER_STATE st = MFP_MEDIAPLAYER_STATE_EMPTY;
                if (SUCCEEDED(player->lpVtbl->GetState(player, &st))) {
                    if (st == MFP_MEDIAPLAYER_STATE_PLAYING) player->lpVtbl->Pause(player);
                    else player->lpVtbl->Play(player);
                }
            }
            if (InterlockedExchange(&g_vid.cmd_toggle_mute, 0)) {
                LONG m = !g_vid.muted;
                InterlockedExchange(&g_vid.muted, m);
                player->lpVtbl->SetMute(player, m ? TRUE : FALSE);
            }
            LONG sdelta = InterlockedExchange(&g_vid.cmd_seek_delta_ms, 0);
            if (sdelta != 0) {
                PROPVARIANT posv;
                PropVariantInit(&posv);
                if (SUCCEEDED(player->lpVtbl->GetPosition(player, &MFP_POSITIONTYPE_100NS, &posv))) {
                    LONGLONG cur_100ns = posv.uhVal.QuadPart;
                    LONGLONG nxt = cur_100ns + ((LONGLONG)sdelta * 10000LL);
                    if (nxt < 0) nxt = 0;
                    posv.vt = VT_I8;
                    posv.hVal.QuadPart = nxt;
                    player->lpVtbl->SetPosition(player, &MFP_POSITIONTYPE_100NS, &posv);
                }
                PropVariantClear(&posv);
            }

            /* Poll live state & auto-loop */
            MFP_MEDIAPLAYER_STATE st = MFP_MEDIAPLAYER_STATE_EMPTY;
            if (SUCCEEDED(player->lpVtbl->GetState(player, &st))) {
                InterlockedExchange(&g_vid.is_playing, st == MFP_MEDIAPLAYER_STATE_PLAYING ? 1 : 0);
            }
            PROPVARIANT pv, dv;
            PropVariantInit(&pv); PropVariantInit(&dv);
            LONGLONG p_ms = 0, d_ms = 0;
            if (SUCCEEDED(player->lpVtbl->GetPosition(player, &MFP_POSITIONTYPE_100NS, &pv))) {
                p_ms = pv.hVal.QuadPart / 10000LL;
                InterlockedExchange64(&g_vid.pos_ms, p_ms);
            }
            if (SUCCEEDED(player->lpVtbl->GetDuration(player, &MFP_POSITIONTYPE_100NS, &dv))) {
                d_ms = dv.hVal.QuadPart / 10000LL;
                InterlockedExchange64(&g_vid.dur_ms, d_ms);
            }
            if (g_vid.loop_on && d_ms > 200 && p_ms >= d_ms - 80 && st != MFP_MEDIAPLAYER_STATE_PAUSED) {
                PROPVARIANT zero; PropVariantInit(&zero); zero.vt = VT_I8; zero.hVal.QuadPart = 0;
                player->lpVtbl->SetPosition(player, &MFP_POSITIONTYPE_100NS, &zero);
                player->lpVtbl->Play(player);
            }
            PropVariantClear(&pv); PropVariantClear(&dv);
        }

        free(want_path);
        Sleep(35);
    }
    return 0;
}

int bf_video_host_sync(const unsigned char *path, size_t path_len, int show, int w_pt, int h_pt) {
    bf_vid_ensure_init();
    wchar_t *wp = (show && path && path_len > 0) ? bf_vid_utf8_to_wide(path, path_len) : NULL;

    EnterCriticalSection(&g_vid.cs);
    int changed = (g_vid.show != show) || (wp && (!g_vid.path || _wcsicmp(wp, g_vid.path) != 0)) || (!wp && g_vid.path);
    if (changed) {
        if (g_vid.path) free(g_vid.path);
        g_vid.path = wp;
        g_vid.gen += 1;
    } else if (wp) {
        free(wp);
    }
    g_vid.show = show;
    g_vid.w_pt = w_pt;
    g_vid.h_pt = h_pt;
    if (!g_vid.started) {
        g_vid.started = 1;
        g_vid.thread = CreateThread(NULL, 0, bf_vid_thread, NULL, 0, NULL);
    }
    LeaveCriticalSection(&g_vid.cs);
    return 0;
}

int bf_video_control(int cmd) {
    bf_vid_ensure_init();
    if (cmd == 1) InterlockedExchange(&g_vid.cmd_toggle_play, 1);
    else if (cmd == 2) InterlockedExchange(&g_vid.cmd_toggle_mute, 1);
    else if (cmd == 3) InterlockedExchange(&g_vid.loop_on, !g_vid.loop_on);
    else if (cmd == 4) InterlockedExchange(&g_vid.cmd_seek_delta_ms, -5000);
    else if (cmd == 5) InterlockedExchange(&g_vid.cmd_seek_delta_ms, 5000);
    return 0;
}

int bf_video_poll(int *out_playing, int *out_muted, int *out_loop, long long *out_pos_ms, long long *out_dur_ms) {
    bf_vid_ensure_init();
    if (out_playing) *out_playing = (int)InterlockedCompareExchange(&g_vid.is_playing, 0, 0);
    if (out_muted) *out_muted = (int)InterlockedCompareExchange(&g_vid.muted, 0, 0);
    if (out_loop) *out_loop = (int)InterlockedCompareExchange(&g_vid.loop_on, 0, 0);
    if (out_pos_ms) *out_pos_ms = (long long)InterlockedCompareExchange64(&g_vid.pos_ms, 0, 0);
    if (out_dur_ms) *out_dur_ms = (long long)InterlockedCompareExchange64(&g_vid.dur_ms, 0, 0);
    return 0;
}

#endif
