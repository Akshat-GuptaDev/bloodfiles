/* Single-instance Windows named-pipe IPC for bloodfiles.
 * When a user double-clicks a folder while bloodfiles is already running,
 * the second process sends the path over \\.\pipe\bloodfiles_v2 and exits immediately;
 * the running window opens that folder in a new tab and focuses itself.
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>

#define BF_PIPE_NAME L"\\\\.\\pipe\\bloodfiles_v2"

typedef struct {
    CRITICAL_SECTION cs;
    int started;
    wchar_t *pending_utf16;
    char *pending_utf8;
} BfIpcState;

static BfIpcState g_ipc;
static LONG g_ipc_once = 0;

static void bf_ipc_init(void) {
    if (InterlockedCompareExchange(&g_ipc_once, 1, 0) == 0) {
        memset(&g_ipc, 0, sizeof(g_ipc));
        InitializeCriticalSection(&g_ipc.cs);
    }
}

typedef struct {
    DWORD pid;
    HWND found;
} BfIpcFindCtx;

static BOOL CALLBACK bf_ipc_enum_cb(HWND hwnd, LPARAM lp) {
    BfIpcFindCtx *ctx = (BfIpcFindCtx *)lp;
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

static void bf_ipc_focus_self(void) {
    BfIpcFindCtx ctx = { GetCurrentProcessId(), NULL };
    EnumWindows(bf_ipc_enum_cb, (LPARAM)&ctx);
    if (ctx.found) {
        if (IsIconic(ctx.found)) ShowWindow(ctx.found, SW_RESTORE);
        SetForegroundWindow(ctx.found);
    }
}

static DWORD WINAPI bf_ipc_server_thread(LPVOID arg) {
    (void)arg;
    for (;;) {
        HANDLE hp = CreateNamedPipeW(
            BF_PIPE_NAME,
            PIPE_ACCESS_INBOUND,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
            4, 4096, 4096, 0, NULL
        );
        if (hp == INVALID_HANDLE_VALUE) {
            Sleep(500);
            continue;
        }
        BOOL connected = ConnectNamedPipe(hp, NULL) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
        if (connected) {
            char buf[4096];
            DWORD got = 0;
            if (ReadFile(hp, buf, sizeof(buf) - 1, &got, NULL) && got > 0) {
                buf[got] = '\0';
                for (DWORD i = 0; i < got; i++) if (buf[i] == '\\') buf[i] = '/';
                EnterCriticalSection(&g_ipc.cs);
                if (g_ipc.pending_utf8) free(g_ipc.pending_utf8);
                g_ipc.pending_utf8 = _strdup(buf);
                LeaveCriticalSection(&g_ipc.cs);
                bf_ipc_focus_self();
            }
        }
        DisconnectNamedPipe(hp);
        CloseHandle(hp);
    }
    return 0;
}

/* Returns 1 if forwarded to an already-running instance (caller should exit), 0 otherwise. */
int bf_ipc_try_forward_or_host(const unsigned char *path, size_t path_len) {
    bf_ipc_init();
    HANDLE hp = CreateFileW(BF_PIPE_NAME, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (hp != INVALID_HANDLE_VALUE) {
        if (path && path_len > 0) {
            DWORD written = 0;
            WriteFile(hp, path, (DWORD)path_len, &written, NULL);
        } else {
            const char *ping = "\x01";
            DWORD written = 0;
            WriteFile(hp, ping, 1, &written, NULL);
        }
        CloseHandle(hp);
        return 1;
    }
    EnterCriticalSection(&g_ipc.cs);
    if (!g_ipc.started) {
        g_ipc.started = 1;
        HANDLE th = CreateThread(NULL, 0, bf_ipc_server_thread, NULL, 0, NULL);
        if (th) CloseHandle(th);
    }
    LeaveCriticalSection(&g_ipc.cs);
    return 0;
}

/* Non-blocking poll for a folder path sent by another instance. */
int bf_ipc_poll_open(unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    bf_ipc_init();
    if (out_len) *out_len = 0;
    if (!out_buf || out_cap == 0) return 0;
    EnterCriticalSection(&g_ipc.cs);
    if (g_ipc.pending_utf8) {
        size_t n = strlen(g_ipc.pending_utf8);
        if (n > out_cap) n = out_cap;
        memcpy(out_buf, g_ipc.pending_utf8, n);
        free(g_ipc.pending_utf8);
        g_ipc.pending_utf8 = NULL;
        if (out_len) *out_len = (unsigned long long)n;
    }
    LeaveCriticalSection(&g_ipc.cs);
    return 0;
}

#endif
