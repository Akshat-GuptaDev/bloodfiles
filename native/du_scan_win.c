/* Multi-slot non-blocking background Win32 Disk Usage scanner for bloodfiles.
 * Supports up to 8 independent concurrent scans (one per Disk Usage tab), so
 * scanning C:\ and E:\ at the same time never overwrites or cancels each other.
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define BF_DU_MAX_SLOTS 8

typedef struct {
    wchar_t *name;
    char *utf8_name;
    unsigned long long bytes;
    unsigned long long files;
    int is_dir;
} BfDuChild;

typedef struct {
    CRITICAL_SECTION cs;
    volatile LONG cancel;
    volatile LONG running;
    volatile LONG64 total_files;
    volatile LONG64 total_dirs;
    volatile LONG64 total_bytes;
    unsigned long long gen;
    wchar_t *root;
    BfDuChild *children;
    size_t child_count;
} BfDuSlot;

static BfDuSlot g_slots[BF_DU_MAX_SLOTS];
static LONG g_du_once = 0;

static void bf_du_ensure_init(void) {
    if (InterlockedCompareExchange(&g_du_once, 1, 0) == 0) {
        memset(g_slots, 0, sizeof(g_slots));
        for (int i = 0; i < BF_DU_MAX_SLOTS; i++) {
            InitializeCriticalSection(&g_slots[i].cs);
        }
    }
}

static BfDuSlot *bf_du_slot(int slot_id) {
    bf_du_ensure_init();
    if (slot_id < 0) slot_id = 0;
    if (slot_id >= BF_DU_MAX_SLOTS) slot_id = slot_id % BF_DU_MAX_SLOTS;
    return &g_slots[slot_id];
}

static wchar_t *du_utf8_to_wide(const unsigned char *s, size_t len) {
    if (!s || len == 0) return NULL;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, NULL, 0);
    if (wlen <= 0) return NULL;
    wchar_t *buf = (wchar_t *)malloc(((size_t)wlen + 1) * sizeof(wchar_t));
    if (!buf) return NULL;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)s, (int)len, buf, wlen);
    buf[wlen] = L'\0';
    for (int i = 0; i < wlen; i++) if (buf[i] == L'/') buf[i] = L'\\';
    while (wlen > 3 && buf[wlen - 1] == L'\\') { buf[--wlen] = L'\0'; }
    return buf;
}

static char *du_wide_to_utf8(const wchar_t *ws) {
    if (!ws) return NULL;
    int ulen = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
    if (ulen <= 0) return _strdup("");
    char *buf = (char *)malloc((size_t)ulen);
    if (!buf) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, buf, ulen, NULL, NULL);
    return buf;
}

static wchar_t *du_join(const wchar_t *dir, const wchar_t *name) {
    size_t dl = wcslen(dir);
    size_t nl = wcslen(name);
    int need_sep = (dl > 0 && dir[dl - 1] != L'\\');
    wchar_t *out = (wchar_t *)malloc((dl + (size_t)need_sep + nl + 1) * sizeof(wchar_t));
    if (!out) return NULL;
    memcpy(out, dir, dl * sizeof(wchar_t));
    size_t p = dl;
    if (need_sep) out[p++] = L'\\';
    memcpy(out + p, name, nl * sizeof(wchar_t));
    out[p + nl] = L'\0';
    return out;
}

typedef struct {
    wchar_t **items;
    size_t len;
    size_t cap;
} DuStack;

static void du_stack_push(DuStack *st, wchar_t *p) {
    if (st->len == st->cap) {
        size_t nc = st->cap == 0 ? 1024 : st->cap * 2;
        wchar_t **nx = (wchar_t **)realloc(st->items, nc * sizeof(wchar_t *));
        if (!nx) { free(p); return; }
        st->items = nx;
        st->cap = nc;
    }
    st->items[st->len++] = p;
}

static void du_walk_subtree(
    BfDuSlot *sl,
    const wchar_t *start_dir,
    unsigned long long *child_bytes,
    unsigned long long *child_files,
    unsigned long long my_gen
) {
    DuStack st = {0};
    du_stack_push(&st, _wcsdup(start_dir));
    unsigned long long local_b = 0;
    unsigned long long local_f = 0;
    unsigned long long local_d = 0;
    unsigned long long ticks = 0;

    while (st.len > 0) {
        if (sl->cancel || sl->gen != my_gen) break;
        wchar_t *dir = st.items[--st.len];
        wchar_t *pat = du_join(dir, L"*");
        free(dir);
        if (!pat) continue;

        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
        if (h == INVALID_HANDLE_VALUE) { free(pat); continue; }

        size_t pl = wcslen(pat);
        if (pl > 1) pat[pl - 1] = L'\0';

        do {
            const wchar_t *nm = fd.cFileName;
            if (nm[0] == L'.' && (nm[1] == L'\0' || (nm[1] == L'.' && nm[2] == L'\0'))) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;

            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                local_d++;
                wchar_t *sub = du_join(pat, nm);
                if (sub) du_stack_push(&st, sub);
            } else {
                unsigned long long sz = (((unsigned long long)fd.nFileSizeHigh) << 32) | (unsigned long long)fd.nFileSizeLow;
                local_b += sz;
                local_f++;
            }

            if ((++ticks & 1023ULL) == 0ULL) {
                if (sl->cancel || sl->gen != my_gen) break;
                InterlockedExchangeAdd64(&sl->total_files, (LONGLONG)local_f);
                InterlockedExchangeAdd64(&sl->total_dirs, (LONGLONG)local_d);
                InterlockedExchangeAdd64(&sl->total_bytes, (LONGLONG)local_b);
                *child_bytes += local_b;
                *child_files += local_f;
                local_b = 0; local_f = 0; local_d = 0;
            }
        } while (FindNextFileW(h, &fd));

        FindClose(h);
        free(pat);
    }

    for (size_t i = 0; i < st.len; i++) free(st.items[i]);
    free(st.items);

    if ((local_b || local_f || local_d) && !sl->cancel && sl->gen == my_gen) {
        InterlockedExchangeAdd64(&sl->total_files, (LONGLONG)local_f);
        InterlockedExchangeAdd64(&sl->total_dirs, (LONGLONG)local_d);
        InterlockedExchangeAdd64(&sl->total_bytes, (LONGLONG)local_b);
        *child_bytes += local_b;
        *child_files += local_f;
    }
}

typedef struct {
    BfDuSlot *sl;
    wchar_t *root;
    unsigned long long gen;
} BfDuJob;

static DWORD WINAPI bf_du_worker(LPVOID arg) {
    BfDuJob *job = (BfDuJob *)arg;
    BfDuSlot *sl = job->sl;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    wchar_t *pat = du_join(job->root, L"*");
    if (!pat) {
        EnterCriticalSection(&sl->cs);
        if (sl->gen == job->gen) InterlockedExchange(&sl->running, 0);
        LeaveCriticalSection(&sl->cs);
        free(job->root); free(job);
        return 0;
    }

    BfDuChild *arr = NULL;
    size_t len = 0, cap = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(pat, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    free(pat);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const wchar_t *nm = fd.cFileName;
            if (nm[0] == L'.' && (nm[1] == L'\0' || (nm[1] == L'.' && nm[2] == L'\0'))) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            if (len == cap) {
                size_t nc = cap == 0 ? 64 : cap * 2;
                BfDuChild *nx = (BfDuChild *)realloc(arr, nc * sizeof(BfDuChild));
                if (!nx) break;
                arr = nx; cap = nc;
            }
            arr[len].name = _wcsdup(nm);
            arr[len].utf8_name = du_wide_to_utf8(nm);
            arr[len].is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
            if (arr[len].is_dir) {
                arr[len].bytes = 0;
                arr[len].files = 0;
            } else {
                unsigned long long sz = (((unsigned long long)fd.nFileSizeHigh) << 32) | (unsigned long long)fd.nFileSizeLow;
                arr[len].bytes = sz;
                arr[len].files = 1;
                InterlockedExchangeAdd64(&sl->total_files, 1);
                InterlockedExchangeAdd64(&sl->total_bytes, (LONGLONG)sz);
            }
            len++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    EnterCriticalSection(&sl->cs);
    if (sl->gen == job->gen) {
        if (sl->children) {
            for (size_t i = 0; i < sl->child_count; i++) {
                free(sl->children[i].name);
                free(sl->children[i].utf8_name);
            }
            free(sl->children);
        }
        sl->children = arr;
        sl->child_count = len;
    } else {
        for (size_t i = 0; i < len; i++) { free(arr[i].name); free(arr[i].utf8_name); }
        free(arr);
        free(job->root); free(job);
        LeaveCriticalSection(&sl->cs);
        return 0;
    }
    LeaveCriticalSection(&sl->cs);

    for (size_t i = 0; i < len; i++) {
        if (sl->cancel || sl->gen != job->gen) break;
        if (arr[i].is_dir) {
            InterlockedExchangeAdd64(&sl->total_dirs, 1);
            wchar_t *sub = du_join(job->root, arr[i].name);
            if (sub) {
                unsigned long long cb = 0, cf = 0;
                du_walk_subtree(sl, sub, &cb, &cf, job->gen);
                free(sub);
                EnterCriticalSection(&sl->cs);
                if (sl->gen == job->gen && i < sl->child_count) {
                    sl->children[i].bytes = cb;
                    sl->children[i].files = cf;
                }
                LeaveCriticalSection(&sl->cs);
            }
        }
    }

    EnterCriticalSection(&sl->cs);
    if (sl->gen == job->gen) {
        InterlockedExchange(&sl->running, 0);
    }
    LeaveCriticalSection(&sl->cs);

    free(job->root);
    free(job);
    return 0;
}

int bf_du_start_slot(int slot_id, const unsigned char *root, size_t root_len) {
    BfDuSlot *sl = bf_du_slot(slot_id);
    wchar_t *wroot = du_utf8_to_wide(root, root_len);
    if (!wroot) return -1;

    EnterCriticalSection(&sl->cs);
    InterlockedExchange(&sl->cancel, 1);
    sl->gen += 1;
    unsigned long long my_gen = sl->gen;
    if (sl->root) free(sl->root);
    sl->root = _wcsdup(wroot);
    if (sl->children) {
        for (size_t i = 0; i < sl->child_count; i++) {
            free(sl->children[i].name);
            free(sl->children[i].utf8_name);
        }
        free(sl->children);
        sl->children = NULL;
        sl->child_count = 0;
    }
    InterlockedExchange(&sl->cancel, 0);
    InterlockedExchange(&sl->running, 1);
    InterlockedExchange64(&sl->total_files, 0);
    InterlockedExchange64(&sl->total_dirs, 0);
    InterlockedExchange64(&sl->total_bytes, 0);
    LeaveCriticalSection(&sl->cs);

    BfDuJob *job = (BfDuJob *)malloc(sizeof(BfDuJob));
    if (!job) {
        free(wroot);
        InterlockedExchange(&sl->running, 0);
        return -1;
    }
    job->sl = sl;
    job->root = wroot;
    job->gen = my_gen;

    HANDLE th = CreateThread(NULL, 0, bf_du_worker, job, 0, NULL);
    if (!th) {
        free(wroot);
        free(job);
        InterlockedExchange(&sl->running, 0);
        return -1;
    }
    CloseHandle(th);
    return 0;
}

int bf_du_cancel_slot(int slot_id) {
    BfDuSlot *sl = bf_du_slot(slot_id);
    InterlockedExchange(&sl->cancel, 1);
    InterlockedExchange(&sl->running, 0);
    return 0;
}

typedef struct {
    unsigned long long bytes;
    unsigned long long files;
    int is_dir;
    const char *utf8_name;
} DuSnap;

static int cmp_du_snap(const void *a, const void *b) {
    const DuSnap *x = (const DuSnap *)a;
    const DuSnap *y = (const DuSnap *)b;
    if (y->bytes > x->bytes) return 1;
    if (y->bytes < x->bytes) return -1;
    return 0;
}

int bf_du_poll_slot(
    int slot_id,
    int *out_running,
    unsigned long long *out_files,
    unsigned long long *out_dirs,
    unsigned long long *out_bytes,
    unsigned char *out_buf,
    size_t out_cap,
    unsigned long long *out_written
) {
    BfDuSlot *sl = bf_du_slot(slot_id);
    if (out_running) *out_running = (int)InterlockedCompareExchange(&sl->running, 0, 0);
    if (out_files) *out_files = (unsigned long long)InterlockedCompareExchange64(&sl->total_files, 0, 0);
    if (out_dirs) *out_dirs = (unsigned long long)InterlockedCompareExchange64(&sl->total_dirs, 0, 0);
    if (out_bytes) *out_bytes = (unsigned long long)InterlockedCompareExchange64(&sl->total_bytes, 0, 0);
    if (out_written) *out_written = 0;
    if (!out_buf || out_cap == 0) return 0;

    EnterCriticalSection(&sl->cs);
    size_t n = sl->child_count;
    if (n > 0) {
        DuSnap *sn = (DuSnap *)malloc(n * sizeof(DuSnap));
        if (sn) {
            for (size_t i = 0; i < n; i++) {
                sn[i].bytes = sl->children[i].bytes;
                sn[i].files = sl->children[i].files;
                sn[i].is_dir = sl->children[i].is_dir;
                sn[i].utf8_name = sl->children[i].utf8_name ? sl->children[i].utf8_name : "";
            }
            qsort(sn, n, sizeof(DuSnap), cmp_du_snap);
            size_t show = n > 24 ? 24 : n;
            size_t pos = 0;
            for (size_t i = 0; i < show; i++) {
                int w = snprintf((char *)out_buf + pos, out_cap - pos, "%llu\t%llu\t%d\t%s\n",
                    sn[i].bytes, sn[i].files, sn[i].is_dir, sn[i].utf8_name);
                if (w <= 0 || pos + (size_t)w >= out_cap) break;
                pos += (size_t)w;
            }
            if (out_written) *out_written = (unsigned long long)pos;
            free(sn);
        }
    }
    LeaveCriticalSection(&sl->cs);
    return 0;
}

/* Backwards-compatible slot-0 wrappers */
int bf_du_start(const unsigned char *root, size_t root_len) { return bf_du_start_slot(0, root, root_len); }
int bf_du_cancel(void) { return bf_du_cancel_slot(0); }
int bf_du_poll(int *r, unsigned long long *f, unsigned long long *d, unsigned long long *b, unsigned char *buf, size_t cap, unsigned long long *w) {
    return bf_du_poll_slot(0, r, f, d, b, buf, cap, w);
}

#endif
