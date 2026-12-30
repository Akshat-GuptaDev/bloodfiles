/* Native Windows IPreviewHandler host for bloodfiles (Office PPTX/DOCX/XLSX/PPT/DOC/XLS).
 * Mirrors rustyfiles's crates/rf-win/src/preview_host.rs architecture:
 * - Dedicated STA worker thread owning a borderless popup host HWND
 * - Out-of-process CLSCTX_LOCAL_SERVER (prevhost.exe) preferred over CLSCTX_INPROC_SERVER
 * - Initialized via IInitializeWithStream (shared read/write) -> IInitializeWithItem -> IInitializeWithFile
 * - Attached to bloodfiles's main HWND via GWLP_HWNDPARENT over the Inspector preview rect
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <propsys.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static const IID BF_IID_IPreviewHandler = {
    0x8895b1c6, 0xb41f, 0x4c1c, { 0xa5, 0x62, 0x0d, 0x56, 0x42, 0x50, 0x83, 0x6f }
};
static const IID BF_IID_IInitializeWithStream = {
    0xb824b49d, 0x22ac, 0x4161, { 0xac, 0x8a, 0x99, 0x16, 0xe8, 0xfa, 0x3f, 0x7f }
};
static const IID BF_IID_IInitializeWithItem = {
    0x7f73be3f, 0xfb79, 0x493c, { 0xa6, 0xc7, 0xa5, 0x14, 0x82, 0x4c, 0x75, 0x2c }
};
static const IID BF_IID_IInitializeWithFile = {
    0xb7d14566, 0x0509, 0x4cce, { 0xa7, 0x1f, 0x0a, 0x55, 0x42, 0x33, 0xbd, 0x9b }
};
static const IID BF_IID_IShellItem = {
    0x43826d1e, 0xe718, 0x42ee, { 0xbc, 0x55, 0xa1, 0xe2, 0x61, 0xc3, 0x7b, 0xfe }
};

typedef struct {
    CRITICAL_SECTION cs;
    int started;
    DWORD thread_id;
    HANDLE thread;
    wchar_t *path;
    int show;
    int top_pt;
    int right_inset_pt;
    int width_pt;
    int bottom_pt;
    unsigned long long gen;
    HWND owner_hwnd;
} BfPreviewReq;

static BfPreviewReq g_req;
static LONG g_init_once = 0;

static void bf_req_ensure_init(void) {
    if (InterlockedCompareExchange(&g_init_once, 1, 0) == 0) {
        memset(&g_req, 0, sizeof(g_req));
        InitializeCriticalSection(&g_req.cs);
    }
}

typedef struct {
    DWORD pid;
    HWND found;
} BfFindCtx;

static BOOL CALLBACK bf_enum_owner_cb(HWND hwnd, LPARAM lparam) {
    BfFindCtx *ctx = (BfFindCtx *)lparam;
    if (!IsWindowVisible(hwnd)) return TRUE;
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid != ctx->pid) return TRUE;
    wchar_t title[128];
    int n = GetWindowTextW(hwnd, title, 128);
    if (n > 0 && wcscmp(title, L"bloodfiles") == 0) {
        ctx->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

static HWND bf_find_main_hwnd(void) {
    BfFindCtx ctx;
    ctx.pid = GetCurrentProcessId();
    ctx.found = NULL;
    EnumWindows(bf_enum_owner_cb, (LPARAM)&ctx);
    return ctx.found;
}

static wchar_t *bf_utf8_to_wide_pv(const unsigned char *s, size_t len) {
    if (!s || len == 0) return NULL;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, NULL, 0);
    if (wlen <= 0) return NULL;
    wchar_t *buf = (wchar_t *)malloc(((size_t)wlen + 1) * sizeof(wchar_t));
    if (!buf) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, buf, wlen);
    buf[wlen] = L'\0';
    for (int i = 0; i < wlen; i++) {
        if (buf[i] == L'/') buf[i] = L'\\';
    }
    return buf;
}

static int bf_lookup_handler_clsid(const wchar_t *path, CLSID *out_clsid) {
    const wchar_t *dot = wcsrchr(path, L'.');
    if (!dot || dot[1] == L'\0') return 0;
    wchar_t buf[128];
    DWORD len = 128;
    HRESULT hr = AssocQueryStringW(
        ASSOCF_INIT_DEFAULTTOSTAR,
        ASSOCSTR_SHELLEXTENSION,
        dot,
        L"{8895b1c6-b41f-4c1c-a562-0d564250836f}",
        buf,
        &len
    );
    if (FAILED(hr) || buf[0] != L'{') return 0;
    return SUCCEEDED(CLSIDFromString(buf, out_clsid));
}

static LRESULT CALLBACK bf_host_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ERASEBKGND) {
        HDC hdc = (HDC)wp;
        RECT rc;
        GetClientRect(hwnd, &rc);
        HBRUSH br = CreateSolidBrush(RGB(0x11, 0x12, 0x16));
        FillRect(hdc, &rc, br);
        DeleteObject(br);
        return 1;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int bf_compute_rect(HWND owner, int top_pt, int right_inset_pt, int width_pt, int bottom_pt, RECT *out_rc) {
    if (!owner || !IsWindow(owner) || IsIconic(owner) || !IsWindowVisible(owner)) return 0;
    RECT cr;
    if (!GetClientRect(owner, &cr)) return 0;
    int cw = cr.right - cr.left;
    int ch = cr.bottom - cr.top;
    if (cw < 400 || ch < 260) return 0;

    UINT dpi = 96;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        typedef UINT (WINAPI *PFN_GetDpiForWindow)(HWND);
        PFN_GetDpiForWindow pDpi = (PFN_GetDpiForWindow)GetProcAddress(u32, "GetDpiForWindow");
        if (pDpi) {
            UINT d = pDpi(owner);
            if (d >= 72 && d <= 384) dpi = d;
        }
    }
    double scale = (double)dpi / 96.0;
    int top_px = (int)(top_pt * scale + 0.5);
    int right_px = (int)(right_inset_pt * scale + 0.5);
    int w_px = (int)(width_pt * scale + 0.5);
    int bot_px = (int)(bottom_pt * scale + 0.5);

    int left_client = cw - right_px - w_px;
    int top_client = top_px;
    int right_client = cw - right_px;
    int bottom_client = ch - bot_px;
    if (right_client - left_client < 120 || bottom_client - top_client < 100) return 0;

    POINT tl = { left_client, top_client };
    POINT br = { right_client, bottom_client };
    ClientToScreen(owner, &tl);
    ClientToScreen(owner, &br);
    out_rc->left = tl.x;
    out_rc->top = tl.y;
    out_rc->right = br.x;
    out_rc->bottom = br.y;
    return 1;
}

static void bf_detach_hide(HWND host) {
    if (!host) return;
    SetWindowPos(host, NULL, 0, 0, 0, 0,
        SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
    SetWindowLongPtrW(host, GWLP_HWNDPARENT, 0);
}

static void bf_unload_handler(IPreviewHandler **pph) {
    if (pph && *pph) {
        (*pph)->lpVtbl->Unload(*pph);
        (*pph)->lpVtbl->Release(*pph);
        *pph = NULL;
    }
}

static IPreviewHandler *bf_load_handler(HWND host, const wchar_t *path, const RECT *screen_rc) {
    CLSID clsid;
    if (!bf_lookup_handler_clsid(path, &clsid)) return NULL;

    IPreviewHandler *ph = NULL;
    /* Out-of-process prevhost.exe first (matches rustyfiles preview_host.rs) */
    HRESULT hr = CoCreateInstance(&clsid, NULL, CLSCTX_LOCAL_SERVER, &BF_IID_IPreviewHandler, (void **)&ph);
    if (FAILED(hr) || !ph) {
        hr = CoCreateInstance(&clsid, NULL, CLSCTX_INPROC_SERVER, &BF_IID_IPreviewHandler, (void **)&ph);
    }
    if (FAILED(hr) || !ph) return NULL;

    int ok = 0;
    /* 1. Try IInitializeWithStream (shared read/write so file isn't locked) */
    IInitializeWithStream *init_s = NULL;
    if (SUCCEEDED(ph->lpVtbl->QueryInterface(ph, &BF_IID_IInitializeWithStream, (void **)&init_s)) && init_s) {
        IStream *stm = NULL;
        if (SUCCEEDED(SHCreateStreamOnFileEx(path, STGM_READ | STGM_SHARE_DENY_NONE, 0, FALSE, NULL, &stm)) && stm) {
            if (SUCCEEDED(init_s->lpVtbl->Initialize(init_s, stm, STGM_READ))) ok = 1;
            stm->lpVtbl->Release(stm);
        }
        init_s->lpVtbl->Release(init_s);
    }
    /* 2. Fallback: IInitializeWithItem */
    if (!ok) {
        IInitializeWithItem *init_i = NULL;
        if (SUCCEEDED(ph->lpVtbl->QueryInterface(ph, &BF_IID_IInitializeWithItem, (void **)&init_i)) && init_i) {
            IShellItem *item = NULL;
            if (SUCCEEDED(SHCreateItemFromParsingName(path, NULL, &BF_IID_IShellItem, (void **)&item)) && item) {
                if (SUCCEEDED(init_i->lpVtbl->Initialize(init_i, item, STGM_READ))) ok = 1;
                item->lpVtbl->Release(item);
            }
            init_i->lpVtbl->Release(init_i);
        }
    }
    /* 3. Fallback: IInitializeWithFile */
    if (!ok) {
        IInitializeWithFile *init_f = NULL;
        if (SUCCEEDED(ph->lpVtbl->QueryInterface(ph, &BF_IID_IInitializeWithFile, (void **)&init_f)) && init_f) {
            if (SUCCEEDED(init_f->lpVtbl->Initialize(init_f, path, STGM_READ))) ok = 1;
            init_f->lpVtbl->Release(init_f);
        }
    }
    if (!ok) {
        ph->lpVtbl->Release(ph);
        return NULL;
    }

    RECT cli = { 0, 0, screen_rc->right - screen_rc->left, screen_rc->bottom - screen_rc->top };
    if (cli.right < 1) cli.right = 1;
    if (cli.bottom < 1) cli.bottom = 1;
    ph->lpVtbl->SetWindow(ph, host, &cli);
    ph->lpVtbl->SetRect(ph, &cli);
    hr = ph->lpVtbl->DoPreview(ph);
    if (FAILED(hr)) {
        ph->lpVtbl->Unload(ph);
        ph->lpVtbl->Release(ph);
        return NULL;
    }
    return ph;
}

static DWORD WINAPI bf_preview_sta_thread(LPVOID arg) {
    (void)arg;
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

    HINSTANCE hinst = GetModuleHandleW(NULL);
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = bf_host_wndproc;
    wc.hInstance = hinst;
    wc.lpszClassName = L"BloodfilesPreviewHost";
    RegisterClassW(&wc);

    HWND host = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        L"BloodfilesPreviewHost",
        L"",
        WS_POPUP | WS_CLIPCHILDREN,
        -32000, -32000, 280, 320,
        NULL, NULL, hinst, NULL
    );

    IPreviewHandler *cur_ph = NULL;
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

        wchar_t *want_path = NULL;
        int want_show = 0;
        int top_pt = 180, right_pt = 13, width_pt = 282, bot_pt = 39;
        unsigned long long want_gen = 0;

        EnterCriticalSection(&g_req.cs);
        want_show = g_req.show;
        want_gen = g_req.gen;
        top_pt = g_req.top_pt;
        right_pt = g_req.right_inset_pt;
        width_pt = g_req.width_pt;
        bot_pt = g_req.bottom_pt;
        if (g_req.path) want_path = _wcsdup(g_req.path);
        LeaveCriticalSection(&g_req.cs);

        HWND owner = bf_find_main_hwnd();
        if (!owner || !want_show || !want_path || want_path[0] == L'\0') {
            if (cur_ph) {
                bf_detach_hide(host);
                bf_unload_handler(&cur_ph);
            }
            if (cur_path) { free(cur_path); cur_path = NULL; }
            last_owner = NULL;
            memset(&last_rc, 0, sizeof(last_rc));
            cur_gen = want_gen;
            if (want_path) free(want_path);
            Sleep(35);
            continue;
        }

        RECT rc;
        if (!bf_compute_rect(owner, top_pt, right_pt, width_pt, bot_pt, &rc)) {
            bf_detach_hide(host);
            if (want_path) free(want_path);
            Sleep(45);
            continue;
        }

        int path_changed = (!cur_path || _wcsicmp(cur_path, want_path) != 0 || want_gen != cur_gen);
        if (path_changed) {
            bf_detach_hide(host);
            bf_unload_handler(&cur_ph);
            if (cur_path) { free(cur_path); cur_path = NULL; }
            SetWindowPos(host, NULL, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
                SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER);
            cur_ph = bf_load_handler(host, want_path, &rc);
            cur_path = _wcsdup(want_path);
            cur_gen = want_gen;
            memset(&last_rc, 0, sizeof(last_rc));
            last_owner = NULL;
        }

        if (cur_ph) {
            int rect_changed = (owner != last_owner ||
                rc.left != last_rc.left || rc.top != last_rc.top ||
                rc.right != last_rc.right || rc.bottom != last_rc.bottom);
            if (rect_changed || !IsWindowVisible(host)) {
                SetWindowLongPtrW(host, GWLP_HWNDPARENT, (LONG_PTR)owner);
                SetWindowPos(host, HWND_TOP, rc.left, rc.top,
                    rc.right - rc.left, rc.bottom - rc.top,
                    SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW | SWP_ASYNCWINDOWPOS);
                RECT cli = { 0, 0, rc.right - rc.left, rc.bottom - rc.top };
                cur_ph->lpVtbl->SetRect(cur_ph, &cli);
                last_rc = rc;
                last_owner = owner;
            }
        }

        free(want_path);
        Sleep(35);
    }
    return 0;
}

int bf_preview_host_sync(
    const unsigned char *path,
    size_t path_len,
    int show,
    int top_pt,
    int right_inset_pt,
    int width_pt,
    int bottom_pt
) {
    bf_req_ensure_init();
    wchar_t *wp = (show && path && path_len > 0) ? bf_utf8_to_wide_pv(path, path_len) : NULL;

    EnterCriticalSection(&g_req.cs);
    int changed = 0;
    if (g_req.show != show) changed = 1;
    if (wp && (!g_req.path || _wcsicmp(wp, g_req.path) != 0)) changed = 1;
    if (!wp && g_req.path) changed = 1;
    if (changed) {
        if (g_req.path) free(g_req.path);
        g_req.path = wp;
        g_req.gen += 1;
    } else if (wp) {
        free(wp);
    }
    g_req.show = show;
    g_req.top_pt = top_pt;
    g_req.right_inset_pt = right_inset_pt;
    g_req.width_pt = width_pt;
    g_req.bottom_pt = bottom_pt;
    if (!g_req.started) {
        g_req.started = 1;
        g_req.thread = CreateThread(NULL, 0, bf_preview_sta_thread, NULL, 0, &g_req.thread_id);
    }
    LeaveCriticalSection(&g_req.cs);
    return 0;
}

#endif
