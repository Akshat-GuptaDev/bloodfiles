#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Windows native file-engine accelerator mirroring native/fast_copy.c:
 * - Same 6 exported symbols called from native_copy.blood
 * - UTF-8 to UTF-16 conversion with long-path safety
 * - Reparse-point / symlink refusal (FILE_FLAG_OPEN_REPARSE_POINT) -> ELOOP
 * - Self-copy guard via GetFullPathNameW prefix check -> ELOOP
 * - Multi-threaded Win32 worker pool for tree copy & remove
 * - Fast FindFirstFileW unsorted tree search with exact required byte count
 * - Atomic write with CREATE_NEW temp file + FlushFileBuffers + MoveFileExW
 * - UTC ISO-8601 timestamp via GetSystemTime
 */

static int has_embedded_nul(const unsigned char *buf, size_t len) {
    return len > 0 && memchr(buf, '\0', len) != NULL;
}

static int winerr_to_errno(DWORD err) {
    switch (err) {
        case ERROR_SUCCESS: return 0;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_DRIVE: return ENOENT;
        case ERROR_ACCESS_DENIED:
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION: return EACCES;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS: return EEXIST;
        case ERROR_INVALID_PARAMETER:
        case ERROR_INVALID_NAME:
        case ERROR_BAD_PATHNAME: return EINVAL;
        case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY: return ENOMEM;
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL: return ENOSPC;
        case ERROR_DIR_NOT_EMPTY: return ENOTEMPTY;
        case ERROR_DIRECTORY: return ENOTDIR;
        case ERROR_REPARSE_TAG_MISMATCH:
        case ERROR_CANT_ACCESS_FILE: return ELOOP;
        case ERROR_NOT_SAME_DEVICE: return EXDEV;
        default: return EIO;
    }
}

static wchar_t *utf8_to_wide(const unsigned char *src, size_t len, int *out_err) {
    if (!src || len == 0) {
        *out_err = EINVAL;
        return NULL;
    }
    if (has_embedded_nul(src, len)) {
        *out_err = EINVAL;
        return NULL;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, NULL, 0);
    if (wlen <= 0) {
        *out_err = EINVAL;
        return NULL;
    }
    wchar_t *wbuf = (wchar_t *)malloc(((size_t)wlen + 1) * sizeof(wchar_t));
    if (!wbuf) {
        *out_err = ENOMEM;
        return NULL;
    }
    int r = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, wbuf, wlen);
    if (r <= 0) {
        free(wbuf);
        *out_err = EINVAL;
        return NULL;
    }
    wbuf[wlen] = L'\0';
    for (int i = 0; i < wlen; i++) {
        if (wbuf[i] == L'/') wbuf[i] = L'\\';
    }
    /* Trim trailing backslash unless it's a drive root like C:\ */
    while (wlen > 1 && wbuf[wlen - 1] == L'\\' && !(wlen == 3 && wbuf[1] == L':')) {
        wbuf[--wlen] = L'\0';
    }
    *out_err = 0;
    return wbuf;
}

static char *wide_to_utf8(const wchar_t *ws, size_t *out_len) {
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
    if (n <= 0) return NULL;
    char *buf = (char *)malloc((size_t)n);
    if (!buf) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, buf, n, NULL, NULL);
    if (out_len) *out_len = (size_t)(n - 1);
    return buf;
}

static int is_reparse_point(const wchar_t *path) {
    DWORD attr = GetFileAttributesW(path);
    if (attr == INVALID_FILE_ATTRIBUTES) return 0;
    return (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
}

static int is_path_inside_w(const wchar_t *child, const wchar_t *parent) {
    size_t plen = wcslen(parent);
    if (plen == 0) return 0;
    if (_wcsicmp(child, parent) == 0) return 1;
    if (_wcsnicmp(child, parent, plen) != 0) return 0;
    if (parent[plen - 1] == L'\\') return 1;
    return child[plen] == L'\\';
}

static int check_no_self_copy_w(const wchar_t *src, const wchar_t *dst) {
    wchar_t src_full[32768];
    wchar_t dst_full[32768];
    DWORD sl = GetFullPathNameW(src, 32768, src_full, NULL);
    DWORD dl = GetFullPathNameW(dst, 32768, dst_full, NULL);
    if (sl == 0 || sl >= 32768 || dl == 0 || dl >= 32768) {
        return 0;
    }
    if (is_path_inside_w(dst_full, src_full)) {
        return ELOOP;
    }
    return 0;
}

static int mkdir_p_w(const wchar_t *path) {
    DWORD attr = GetFileAttributesW(path);
    if (attr != INVALID_FILE_ATTRIBUTES) {
        return (attr & FILE_ATTRIBUTE_DIRECTORY) ? 0 : ENOTDIR;
    }
    size_t len = wcslen(path);
    wchar_t *tmp = (wchar_t *)malloc((len + 1) * sizeof(wchar_t));
    if (!tmp) return ENOMEM;
    memcpy(tmp, path, (len + 1) * sizeof(wchar_t));

    size_t start = 0;
    if (len >= 3 && tmp[1] == L':' && tmp[2] == L'\\') {
        start = 3;
    } else if (len >= 2 && tmp[0] == L'\\' && tmp[1] == L'\\') {
        /* Skip \\server\share prefix */
        int slashes = 0;
        for (size_t i = 2; i < len; i++) {
            if (tmp[i] == L'\\') {
                slashes++;
                if (slashes == 2) { start = i + 1; break; }
            }
        }
        if (slashes < 2) {
            free(tmp);
            return 0;
        }
    }

    for (size_t i = start; i <= len; i++) {
        if (tmp[i] == L'\\' || tmp[i] == L'\0') {
            wchar_t saved = tmp[i];
            if (i > start) {
                tmp[i] = L'\0';
                if (!CreateDirectoryW(tmp, NULL)) {
                    DWORD e = GetLastError();
                    if (e != ERROR_ALREADY_EXISTS) {
                        free(tmp);
                        return winerr_to_errno(e);
                    }
                }
            }
            tmp[i] = saved;
        }
    }
    free(tmp);
    return 0;
}

static wchar_t *join_w(const wchar_t *dir, const wchar_t *name) {
    size_t dlen = wcslen(dir);
    size_t nlen = wcslen(name);
    int need_sep = (dlen > 0 && dir[dlen - 1] != L'\\');
    wchar_t *out = (wchar_t *)malloc((dlen + (size_t)need_sep + nlen + 1) * sizeof(wchar_t));
    if (!out) return NULL;
    memcpy(out, dir, dlen * sizeof(wchar_t));
    size_t pos = dlen;
    if (need_sep) out[pos++] = L'\\';
    memcpy(out + pos, name, nlen * sizeof(wchar_t));
    out[pos + nlen] = L'\0';
    return out;
}

static int copy_one_file_w(const wchar_t *src, const wchar_t *dst, unsigned char *buf, size_t buf_sz, unsigned long long *copied) {
    if (is_reparse_point(src)) return ELOOP;
    if (is_reparse_point(dst)) return ELOOP;

    HANDLE in_h = CreateFileW(
        src, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, NULL
    );
    if (in_h == INVALID_HANDLE_VALUE) {
        return winerr_to_errno(GetLastError());
    }

    BY_HANDLE_FILE_INFORMATION info;
    if (!GetFileInformationByHandle(in_h, &info)) {
        int e = winerr_to_errno(GetLastError());
        CloseHandle(in_h);
        return e;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        CloseHandle(in_h);
        return ELOOP;
    }
    if (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        CloseHandle(in_h);
        return EISDIR;
    }

    size_t dlen = wcslen(dst);
    wchar_t *tmp_dst = (wchar_t *)malloc((dlen + 16) * sizeof(wchar_t));
    if (!tmp_dst) {
        CloseHandle(in_h);
        return ENOMEM;
    }
    swprintf(tmp_dst, dlen + 16, L"%ls.bf_tmp", dst);

    HANDLE out_h = CreateFileW(
        tmp_dst, GENERIC_WRITE, 0,
        NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL
    );
    if (out_h == INVALID_HANDLE_VALUE) {
        int e = winerr_to_errno(GetLastError());
        free(tmp_dst);
        CloseHandle(in_h);
        return e;
    }

    unsigned long long total = 0;
    int rc = 0;
    for (;;) {
        DWORD nread = 0;
        if (!ReadFile(in_h, buf, (DWORD)buf_sz, &nread, NULL)) {
            rc = winerr_to_errno(GetLastError());
            break;
        }
        if (nread == 0) break;
        DWORD off = 0;
        while (off < nread) {
            DWORD nwritten = 0;
            if (!WriteFile(out_h, buf + off, nread - off, &nwritten, NULL)) {
                rc = winerr_to_errno(GetLastError());
                break;
            }
            off += nwritten;
        }
        if (rc != 0) break;
        total += (unsigned long long)nread;
    }

    if (rc == 0) {
        (void)SetFileTime(out_h, NULL, &info.ftLastAccessTime, &info.ftLastWriteTime);
    }
    CloseHandle(in_h);
    CloseHandle(out_h);
    if (rc == 0) {
        if (!MoveFileExW(tmp_dst, dst, MOVEFILE_REPLACE_EXISTING)) {
            rc = winerr_to_errno(GetLastError());
            DeleteFileW(tmp_dst);
        }
    } else {
        DeleteFileW(tmp_dst);
    }
    free(tmp_dst);
    if (rc == 0 && copied) {
        *copied = total;
    }
    return rc;
}

typedef struct {
    wchar_t *src;
    wchar_t *dst;
} FileTaskW;

typedef struct {
    FileTaskW *tasks;
    size_t count;
    volatile LONG next_idx;
    volatile LONGLONG bytes_copied;
    volatile LONGLONG files_copied;
    volatile LONG first_errno;
} CopyQueueW;

static DWORD WINAPI copy_worker_w(LPVOID arg) {
    CopyQueueW *q = (CopyQueueW *)arg;
    const size_t buf_sz = 262144;
    unsigned char *buf = (unsigned char *)malloc(buf_sz);
    if (!buf) {
        InterlockedCompareExchange(&q->first_errno, ENOMEM, 0);
        return 0;
    }
    unsigned long long local_bytes = 0;
    unsigned long long local_files = 0;
    for (;;) {
        LONG start = InterlockedExchangeAdd(&q->next_idx, 16);
        if (start < 0 || (size_t)start >= q->count) break;
        size_t end = (size_t)start + 16;
        if (end > q->count) end = q->count;
        for (size_t i = (size_t)start; i < end; i++) {
            unsigned long long n = 0;
            int e = copy_one_file_w(q->tasks[i].src, q->tasks[i].dst, buf, buf_sz, &n);
            if (e != 0) {
                InterlockedCompareExchange(&q->first_errno, e, 0);
            } else {
                local_bytes += n;
                local_files += 1;
            }
        }
    }
    free(buf);
    InterlockedExchangeAdd64(&q->bytes_copied, (LONGLONG)local_bytes);
    InterlockedExchangeAdd64(&q->files_copied, (LONGLONG)local_files);
    return 0;
}

typedef struct {
    wchar_t **items;
    size_t len;
    size_t cap;
} WStrList;

static int wstrlist_push(WStrList *l, wchar_t *owned) {
    if (l->len == l->cap) {
        size_t ncap = (l->cap == 0) ? 256 : (l->cap * 2);
        wchar_t **next = (wchar_t **)realloc(l->items, ncap * sizeof(wchar_t *));
        if (!next) return ENOMEM;
        l->items = next;
        l->cap = ncap;
    }
    l->items[l->len++] = owned;
    return 0;
}

static void wstrlist_free(WStrList *l) {
    for (size_t i = 0; i < l->len; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->len = 0;
    l->cap = 0;
}

static int push_task_w(FileTaskW **arr, size_t *len, size_t *cap, wchar_t *src, wchar_t *dst) {
    if (*len == *cap) {
        size_t ncap = (*cap == 0) ? 512 : (*cap * 2);
        FileTaskW *next = (FileTaskW *)realloc(*arr, ncap * sizeof(FileTaskW));
        if (!next) return ENOMEM;
        *arr = next;
        *cap = ncap;
    }
    (*arr)[*len].src = src;
    (*arr)[*len].dst = dst;
    *len += 1;
    return 0;
}

int bf_copy_file_cfr(
    const unsigned char *src, size_t src_len,
    const unsigned char *dst, size_t dst_len,
    unsigned long long *out_bytes
) {
    int err = 0;
    wchar_t *ws = utf8_to_wide(src, src_len, &err);
    if (!ws) return -err;
    wchar_t *wd = utf8_to_wide(dst, dst_len, &err);
    if (!wd) { free(ws); return -err; }

    unsigned char *buf = (unsigned char *)malloc(262144);
    unsigned long long copied = 0;
    int rc = buf ? copy_one_file_w(ws, wd, buf, 262144, &copied) : ENOMEM;
    free(buf);
    free(ws);
    free(wd);
    if (rc != 0) return -rc;
    if (out_bytes) *out_bytes = copied;
    return 0;
}

int bf_copy_tree_mt(
    const unsigned char *src, size_t src_len,
    const unsigned char *dst, size_t dst_len,
    int threads,
    unsigned long long *out_files,
    unsigned long long *out_dirs,
    unsigned long long *out_bytes
) {
    int err = 0;
    wchar_t *ws = utf8_to_wide(src, src_len, &err);
    if (!ws) return -err;
    wchar_t *wd = utf8_to_wide(dst, dst_len, &err);
    if (!wd) { free(ws); return -err; }

    int self_rc = check_no_self_copy_w(ws, wd);
    if (self_rc != 0) {
        free(ws);
        free(wd);
        return -self_rc;
    }

    DWORD attr = GetFileAttributesW(ws);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        int e = winerr_to_errno(GetLastError());
        free(ws);
        free(wd);
        return -e;
    }
    if (attr & FILE_ATTRIBUTE_REPARSE_POINT) {
        free(ws);
        free(wd);
        return -ELOOP;
    }
    if (!(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        unsigned char *buf = (unsigned char *)malloc(262144);
        unsigned long long copied = 0;
        int rc = buf ? copy_one_file_w(ws, wd, buf, 262144, &copied) : ENOMEM;
        free(buf);
        free(ws);
        free(wd);
        if (rc != 0) return -rc;
        if (out_files) *out_files = 1;
        if (out_dirs) *out_dirs = 0;
        if (out_bytes) *out_bytes = copied;
        return 0;
    }

    int rc = mkdir_p_w(wd);
    if (rc != 0) {
        free(ws);
        free(wd);
        return -rc;
    }
    unsigned long long dirs_created = 1;

    WStrList s_stack = {0}, d_stack = {0};
    FileTaskW *tasks = NULL;
    size_t tlen = 0, tcap = 0;
    wstrlist_push(&s_stack, ws);
    wstrlist_push(&d_stack, wd);

    while (s_stack.len > 0) {
        wchar_t *cur_s = s_stack.items[--s_stack.len];
        wchar_t *cur_d = d_stack.items[--d_stack.len];
        wchar_t *pat = join_w(cur_s, L"*");
        if (!pat) { free(cur_s); free(cur_d); rc = ENOMEM; break; }

        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(pat, &fd);
        free(pat);
        if (fh == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            free(cur_s);
            free(cur_d);
            if (e != ERROR_FILE_NOT_FOUND) { rc = winerr_to_errno(e); break; }
            continue;
        }
        do {
            const wchar_t *name = fd.cFileName;
            if (name[0] == L'.' && (name[1] == L'\0' || (name[1] == L'.' && name[2] == L'\0'))) continue;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
            wchar_t *sp = join_w(cur_s, name);
            wchar_t *dp = join_w(cur_d, name);
            if (!sp || !dp) { free(sp); free(dp); rc = ENOMEM; break; }
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                int mr = mkdir_p_w(dp);
                if (mr != 0) { free(sp); free(dp); rc = mr; break; }
                dirs_created++;
                wstrlist_push(&s_stack, sp);
                wstrlist_push(&d_stack, dp);
            } else {
                int pr = push_task_w(&tasks, &tlen, &tcap, sp, dp);
                if (pr != 0) { free(sp); free(dp); rc = pr; break; }
            }
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
        free(cur_s);
        free(cur_d);
        if (rc != 0) break;
    }
    wstrlist_free(&s_stack);
    wstrlist_free(&d_stack);

    if (rc == 0 && tlen > 0) {
        if (threads < 1) threads = 4;
        if (threads > 8) threads = 8;
        if (tlen < 2) threads = 1;
        CopyQueueW q;
        q.tasks = tasks;
        q.count = tlen;
        q.next_idx = 0;
        q.bytes_copied = 0;
        q.files_copied = 0;
        q.first_errno = 0;
        if (threads == 1) {
            copy_worker_w(&q);
        } else {
            HANDLE th[8];
            int started = 0;
            for (int i = 0; i < threads; i++) {
                HANDLE h = CreateThread(NULL, 0, copy_worker_w, &q, 0, NULL);
                if (h) th[started++] = h;
            }
            if (started == 0) {
                copy_worker_w(&q);
            } else {
                WaitForMultipleObjects((DWORD)started, th, TRUE, INFINITE);
                for (int i = 0; i < started; i++) CloseHandle(th[i]);
            }
        }
        rc = (int)q.first_errno;
        if (out_files) *out_files = (unsigned long long)q.files_copied;
        if (out_bytes) *out_bytes = (unsigned long long)q.bytes_copied;
    } else if (rc == 0) {
        if (out_files) *out_files = 0;
        if (out_bytes) *out_bytes = 0;
    }
    if (rc == 0 && out_dirs) *out_dirs = dirs_created;

    for (size_t i = 0; i < tlen; i++) { free(tasks[i].src); free(tasks[i].dst); }
    free(tasks);
    return -rc;
}

typedef struct {
    WStrList *files;
    volatile LONG next_idx;
    volatile LONG first_errno;
} RmQueueW;

static DWORD WINAPI rm_worker_w(LPVOID arg) {
    RmQueueW *q = (RmQueueW *)arg;
    for (;;) {
        LONG start = InterlockedExchangeAdd(&q->next_idx, 32);
        if (start < 0 || (size_t)start >= q->files->len) break;
        size_t end = (size_t)start + 32;
        if (end > q->files->len) end = q->files->len;
        for (size_t i = (size_t)start; i < end; i++) {
            wchar_t *p = q->files->items[i];
            if (!DeleteFileW(p)) {
                DWORD e = GetLastError();
                if (e == ERROR_ACCESS_DENIED) {
                    SetFileAttributesW(p, FILE_ATTRIBUTE_NORMAL);
                    if (!DeleteFileW(p)) e = GetLastError(); else e = ERROR_SUCCESS;
                }
                if (e != ERROR_SUCCESS && e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) {
                    InterlockedCompareExchange(&q->first_errno, winerr_to_errno(e), 0);
                }
            }
        }
    }
    return 0;
}

int bf_remove_tree_mt(const unsigned char *path, size_t path_len, int threads) {
    int err = 0;
    wchar_t *root = utf8_to_wide(path, path_len, &err);
    if (!root) return -err;

    DWORD attr = GetFileAttributesW(root);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        DWORD e = GetLastError();
        free(root);
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return 0;
        return -winerr_to_errno(e);
    }
    if ((attr & FILE_ATTRIBUTE_REPARSE_POINT) || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        BOOL ok = (attr & FILE_ATTRIBUTE_DIRECTORY) ? RemoveDirectoryW(root) : DeleteFileW(root);
        int rc = ok ? 0 : winerr_to_errno(GetLastError());
        free(root);
        return -rc;
    }

    WStrList files = {0}, dirs = {0}, stack = {0};
    wstrlist_push(&stack, root);
    int rc = 0;
    while (stack.len > 0) {
        wchar_t *cur = stack.items[--stack.len];
        size_t clen = wcslen(cur);
        wchar_t *dcopy = (wchar_t *)malloc((clen + 1) * sizeof(wchar_t));
        if (!dcopy) { free(cur); rc = ENOMEM; break; }
        memcpy(dcopy, cur, (clen + 1) * sizeof(wchar_t));
        wstrlist_push(&dirs, dcopy);

        wchar_t *pat = join_w(cur, L"*");
        if (!pat) { free(cur); rc = ENOMEM; break; }
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(pat, &fd);
        free(pat);
        if (fh == INVALID_HANDLE_VALUE) { free(cur); continue; }
        do {
            const wchar_t *name = fd.cFileName;
            if (name[0] == L'.' && (name[1] == L'\0' || (name[1] == L'.' && name[2] == L'\0'))) continue;
            wchar_t *full = join_w(cur, name);
            if (!full) { rc = ENOMEM; break; }
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                wstrlist_push(&stack, full);
            } else {
                wstrlist_push(&files, full);
            }
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
        free(cur);
        if (rc != 0) break;
    }

    if (rc == 0 && files.len > 0) {
        if (threads < 1) threads = 4;
        if (threads > 8) threads = 8;
        if (files.len < 64) threads = 1;
        RmQueueW q;
        q.files = &files;
        q.next_idx = 0;
        q.first_errno = 0;
        if (threads == 1) {
            rm_worker_w(&q);
        } else {
            HANDLE th[8];
            int started = 0;
            for (int i = 0; i < threads; i++) {
                HANDLE h = CreateThread(NULL, 0, rm_worker_w, &q, 0, NULL);
                if (h) th[started++] = h;
            }
            if (started == 0) rm_worker_w(&q);
            else {
                WaitForMultipleObjects((DWORD)started, th, TRUE, INFINITE);
                for (int i = 0; i < started; i++) CloseHandle(th[i]);
            }
        }
        rc = (int)q.first_errno;
    }

    if (rc == 0) {
        for (size_t i = dirs.len; i > 0; i--) {
            if (!RemoveDirectoryW(dirs.items[i - 1])) {
                DWORD e = GetLastError();
                if (e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND) {
                    rc = winerr_to_errno(e);
                    break;
                }
            }
        }
    }
    wstrlist_free(&files);
    wstrlist_free(&dirs);
    wstrlist_free(&stack);
    return -rc;
}

int bf_search_tree_fast(
    const unsigned char *root_ptr, size_t root_len,
    const unsigned char *query_ptr, size_t query_len,
    unsigned long long limit,
    unsigned char *out_buf, size_t out_cap,
    unsigned long long *out_hits,
    unsigned long long *out_written
) {
    int err = 0;
    wchar_t *root = utf8_to_wide(root_ptr, root_len, &err);
    if (!root) return -err;
    char *query = (char *)malloc(query_len + 1);
    if (!query) { free(root); return -ENOMEM; }
    if (query_len > 0) {
        if (has_embedded_nul(query_ptr, query_len)) { free(root); free(query); return -EINVAL; }
        memcpy(query, query_ptr, query_len);
    }
    query[query_len] = '\0';

    WStrList stack = {0};
    wstrlist_push(&stack, root);
    unsigned long long hits = 0;
    size_t written = 0;

    while (stack.len > 0) {
        if (limit > 0 && hits >= limit) break;
        wchar_t *cur = stack.items[--stack.len];
        wchar_t *pat = join_w(cur, L"*");
        if (!pat) { free(cur); break; }
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW(pat, &fd);
        free(pat);
        if (fh == INVALID_HANDLE_VALUE) { free(cur); continue; }
        do {
            const wchar_t *wname = fd.cFileName;
            if (wname[0] == L'.' && (wname[1] == L'\0' || (wname[1] == L'.' && wname[2] == L'\0'))) continue;
            int is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
            size_t nlen = 0;
            char *uname = wide_to_utf8(wname, &nlen);
            int is_match = (query_len == 0) || (uname && strstr(uname, query) != NULL);
            free(uname);
            if (!is_dir && !is_match) continue;
            wchar_t *wfull = join_w(cur, wname);
            if (!wfull) break;
            if (is_match) {
                size_t flen = 0;
                char *ufull = wide_to_utf8(wfull, &flen);
                if (ufull) {
                    for (size_t k = 0; k < flen; k++) if (ufull[k] == '\\') ufull[k] = '/';
                    hits++;
                    if (out_buf && written + flen + 1 <= out_cap) {
                        memcpy(out_buf + written, ufull, flen);
                        out_buf[written + flen] = '\n';
                    }
                    written += flen + 1;
                    free(ufull);
                    if (limit > 0 && hits >= limit) {
                        if (!is_dir) free(wfull);
                        else wstrlist_push(&stack, wfull);
                        break;
                    }
                }
            }
            if (is_dir) wstrlist_push(&stack, wfull);
            else free(wfull);
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
        free(cur);
    }

    free(query);
    wstrlist_free(&stack);
    if (out_hits) *out_hits = hits;
    if (out_written) *out_written = (unsigned long long)written;
    return 0;
}

static volatile LONGLONG g_tmp_seq = 0;

int bf_atomic_write_nofollow(
    const unsigned char *path_ptr, size_t path_len,
    const unsigned char *data_ptr, size_t data_len
) {
    int err = 0;
    wchar_t *target = utf8_to_wide(path_ptr, path_len, &err);
    if (!target) return -err;

    if (is_reparse_point(target)) {
        free(target);
        return -ELOOP;
    }

    size_t tlen = wcslen(target);
    wchar_t *tmp = (wchar_t *)malloc((tlen + 64) * sizeof(wchar_t));
    if (!tmp) { free(target); return -ENOMEM; }

    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD pid = GetCurrentProcessId();
    for (int attempt = 0; attempt < 16; attempt++) {
        LONGLONG seq = InterlockedIncrement64(&g_tmp_seq);
        unsigned long long nonce = ((unsigned long long)GetTickCount64() << 16) ^ ((unsigned long long)seq * 0x9e3779b97f4a7c15ULL);
        swprintf(tmp, tlen + 64, L"%ls.bf-%lu-%llx.tmp", target, (unsigned long)pid, nonce);
        h = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
        if (h != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_FILE_EXISTS) {
            int e = winerr_to_errno(GetLastError());
            free(tmp);
            free(target);
            return -e;
        }
    }
    if (h == INVALID_HANDLE_VALUE) {
        free(tmp);
        free(target);
        return -EEXIST;
    }

    int rc = 0;
    size_t off = 0;
    while (off < data_len) {
        DWORD chunk = (data_len - off > 1048576) ? 1048576 : (DWORD)(data_len - off);
        DWORD written = 0;
        if (!WriteFile(h, data_ptr + off, chunk, &written, NULL)) {
            rc = winerr_to_errno(GetLastError());
            break;
        }
        off += (size_t)written;
    }
    if (rc == 0) (void)FlushFileBuffers(h);
    CloseHandle(h);
    if (rc != 0) {
        DeleteFileW(tmp);
        free(tmp);
        free(target);
        return -rc;
    }
    if (!MoveFileExW(tmp, target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        rc = winerr_to_errno(GetLastError());
        DeleteFileW(tmp);
    }
    free(tmp);
    free(target);
    return -rc;
}

int bf_now_iso8601(unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    if (!out_buf || out_cap < 20) return -EINVAL;
    SYSTEMTIME st;
    GetSystemTime(&st);
    int n = snprintf(
        (char *)out_buf, out_cap,
        "%04u-%02u-%02uT%02u:%02u:%02u",
        (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
        (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond
    );
    if (n <= 0) return -EINVAL;
    if (out_len) *out_len = (unsigned long long)n;
    return 0;
}

int bf_reveal_file(const unsigned char *path_ptr, size_t path_len) {
    int err = 0;
    wchar_t *wp = utf8_to_wide(path_ptr, path_len, &err);
    if (!wp) return -err;
    DWORD attr = GetFileAttributesW(wp);
    int rc = 0;
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        HINSTANCE r = ShellExecuteW(NULL, L"open", wp, NULL, NULL, SW_SHOWNORMAL);
        if ((INT_PTR)r <= 32) rc = EIO;
    } else {
        size_t plen = wcslen(wp);
        wchar_t *args = (wchar_t *)malloc((plen + 16) * sizeof(wchar_t));
        if (!args) { free(wp); return -ENOMEM; }
        swprintf(args, plen + 16, L"/select,\"%ls\"", wp);
        HINSTANCE r = ShellExecuteW(NULL, L"open", L"explorer.exe", args, NULL, SW_SHOWNORMAL);
        free(args);
        if ((INT_PTR)r <= 32) rc = EIO;
    }
    free(wp);
    return -rc;
}

int bf_open_file(const unsigned char *path_ptr, size_t path_len) {
    int err = 0;
    wchar_t *wp = utf8_to_wide(path_ptr, path_len, &err);
    if (!wp) return -err;
    /* Open with the registered Windows default application (PDF, DOCX, PNG, MP4, etc.). */
    HINSTANCE r = ShellExecuteW(NULL, L"open", wp, NULL, NULL, SW_SHOWNORMAL);
    free(wp);
    if ((INT_PTR)r <= 32) return -EIO;
    return 0;
}

int bf_open_terminal(const unsigned char *dir_ptr, size_t dir_len) {
    int err = 0;
    wchar_t *wd = utf8_to_wide(dir_ptr, dir_len, &err);
    if (!wd) return -err;
    /* Pass working directory via lpDirectory (zero shell string interpolation -> immune to injection). */
    HINSTANCE r = ShellExecuteW(NULL, L"open", L"powershell.exe", L"-NoExit", wd, SW_SHOWNORMAL);
    free(wd);
    if ((INT_PTR)r <= 32) return -EIO;
    return 0;
}

int bf_copy_text(const unsigned char *text_ptr, size_t text_len) {
    if (!text_ptr || text_len == 0) return -EINVAL;
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text_ptr, (int)text_len, NULL, 0);
    if (wlen <= 0) return -EINVAL;
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, ((size_t)wlen + 1) * sizeof(wchar_t));
    if (!hmem) return -ENOMEM;
    wchar_t *dst = (wchar_t *)GlobalLock(hmem);
    if (!dst) { GlobalFree(hmem); return -ENOMEM; }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)text_ptr, (int)text_len, dst, wlen);
    dst[wlen] = L'\0';
    GlobalUnlock(hmem);
    if (!OpenClipboard(NULL)) { GlobalFree(hmem); return -EACCES; }
    EmptyClipboard();
    if (!SetClipboardData(CF_UNICODETEXT, hmem)) {
        CloseClipboard();
        GlobalFree(hmem);
        return -EIO;
    }
    CloseClipboard();
    return 0;
}

int bf_drive_info(
    const unsigned char *root_ptr, size_t root_len,
    unsigned char *label_buf, size_t label_cap,
    unsigned long long *out_label_len,
    unsigned long long *out_free_bytes,
    unsigned long long *out_total_bytes
) {
    int err = 0;
    wchar_t *wr = utf8_to_wide(root_ptr, root_len, &err);
    if (!wr) return -err;
    size_t wlen = wcslen(wr);
    wchar_t *root = (wchar_t *)malloc((wlen + 4) * sizeof(wchar_t));
    if (!root) { free(wr); return -ENOMEM; }
    memcpy(root, wr, (wlen + 1) * sizeof(wchar_t));
    free(wr);
    if (wlen == 2 && root[1] == L':') {
        root[2] = L'\\';
        root[3] = L'\0';
    }

    wchar_t vol[MAX_PATH + 1];
    vol[0] = L'\0';
    DWORD serial = 0, max_comp = 0, flags = 0;
    if (GetVolumeInformationW(root, vol, MAX_PATH, &serial, &max_comp, &flags, NULL, 0) && vol[0] != L'\0') {
        size_t ulen = 0;
        char *uv = wide_to_utf8(vol, &ulen);
        if (uv) {
            size_t n = (ulen < label_cap) ? ulen : label_cap;
            if (label_buf && n > 0) memcpy(label_buf, uv, n);
            if (out_label_len) *out_label_len = (unsigned long long)n;
            free(uv);
        }
    } else if (out_label_len) {
        *out_label_len = 0;
    }

    ULARGE_INTEGER avail, total, free_all;
    avail.QuadPart = 0; total.QuadPart = 0; free_all.QuadPart = 0;
    if (GetDiskFreeSpaceExW(root, &avail, &total, &free_all)) {
        if (out_free_bytes) *out_free_bytes = (unsigned long long)avail.QuadPart;
        if (out_total_bytes) *out_total_bytes = (unsigned long long)total.QuadPart;
    } else {
        if (out_free_bytes) *out_free_bytes = 0;
        if (out_total_bytes) *out_total_bytes = 0;
    }
    free(root);
    return 0;
}

int bf_read_head_bytes(
    const unsigned char *path_ptr, size_t path_len,
    unsigned long long max_bytes,
    unsigned char *out_buf, size_t out_cap,
    unsigned long long *out_len
) {
    int err = 0;
    wchar_t *wp = utf8_to_wide(path_ptr, path_len, &err);
    if (!wp) return -err;
    HANDLE h = CreateFileW(
        wp, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, NULL
    );
    free(wp);
    if (h == INVALID_HANDLE_VALUE) return -winerr_to_errno(GetLastError());
    size_t want = (size_t)((max_bytes < out_cap) ? max_bytes : out_cap);
    DWORD total = 0;
    while (total < want) {
        DWORD chunk = (DWORD)(want - total);
        DWORD got = 0;
        if (!ReadFile(h, out_buf + total, chunk, &got, NULL) || got == 0) break;
        total += got;
    }
    CloseHandle(h);
    if (out_len) *out_len = (unsigned long long)total;
    return 0;
}

int bf_wsl_distros(unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    /* Enumerate installed WSL distros from HKCU\Software\Microsoft\Windows\CurrentVersion\Lxss. */
    if (!out_buf || out_cap == 0) return -EINVAL;
    HKEY hkey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        if (out_len) *out_len = 0;
        return 0;
    }
    size_t pos = 0;
    for (DWORD i = 0; i < 32; i++) {
        wchar_t sub[256];
        DWORD sub_len = 256;
        if (RegEnumKeyExW(hkey, i, sub, &sub_len, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) break;
        HKEY sk = NULL;
        if (RegOpenKeyExW(hkey, sub, 0, KEY_READ, &sk) == ERROR_SUCCESS) {
            wchar_t name[256];
            DWORD name_sz = sizeof(name);
            DWORD type = 0;
            if (RegQueryValueExW(sk, L"DistributionName", NULL, &type, (LPBYTE)name, &name_sz) == ERROR_SUCCESS && type == REG_SZ) {
                size_t ulen = 0;
                char *un = wide_to_utf8(name, &ulen);
                if (un && ulen > 0 && pos + ulen + 1 <= out_cap) {
                    memcpy(out_buf + pos, un, ulen);
                    out_buf[pos + ulen] = '\n';
                    pos += ulen + 1;
                }
                free(un);
            }
            RegCloseKey(sk);
        }
    }
    RegCloseKey(hkey);
    if (out_len) *out_len = (unsigned long long)pos;
    return 0;
}

int bf_pick_folder(unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    if (!out_buf || out_cap < 4) return -EINVAL;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    int need_uninit = SUCCEEDED(hr);
    wchar_t picked[MAX_PATH];
    picked[0] = L'\0';
    BROWSEINFOW bi;
    memset(&bi, 0, sizeof(bi));
    bi.lpszTitle = L"Select folder to open in bloodfiles";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    int ok = 0;
    if (pidl) {
        if (SHGetPathFromIDListW(pidl, picked)) {
            ok = 1;
        }
        CoTaskMemFree(pidl);
    }
    if (need_uninit) CoUninitialize();
    if (!ok) {
        if (out_len) *out_len = 0;
        return 0;
    }
    size_t ulen = 0;
    char *u = wide_to_utf8(picked, &ulen);
    if (!u) return -ENOMEM;
    for (size_t i = 0; i < ulen; i++) if (u[i] == '\\') u[i] = '/';
    size_t n = (ulen < out_cap) ? ulen : out_cap;
    memcpy(out_buf, u, n);
    free(u);
    if (out_len) *out_len = (unsigned long long)n;
    return 0;
}

/* Format Unix epoch nanoseconds into local "YYYY-MM-DD HH:MM" */
int bf_format_mtime(
    long long mtime_ns,
    unsigned char *out_buf,
    size_t out_cap,
    unsigned long long *out_len
) {
    if (!out_buf || out_cap < 18) return -EINVAL;
    if (mtime_ns <= 0) {
        if (out_len) *out_len = 0;
        return 0;
    }
    /* Windows FILETIME is 100ns intervals since 1601-01-01; Unix epoch offset is 11644473600s */
    unsigned long long ft_val = (unsigned long long)(mtime_ns / 100) + 116444736000000000ULL;
    FILETIME ft, lft;
    ft.dwLowDateTime = (DWORD)(ft_val & 0xFFFFFFFFULL);
    ft.dwHighDateTime = (DWORD)(ft_val >> 32);
    SYSTEMTIME st;
    if (!FileTimeToLocalFileTime(&ft, &lft) || !FileTimeToSystemTime(&lft, &st)) {
        if (out_len) *out_len = 0;
        return 0;
    }
    int n = snprintf((char *)out_buf, out_cap, "%04u-%02u-%02u %02u:%02u",
        (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
        (unsigned)st.wHour, (unsigned)st.wMinute);
    if (n < 0) n = 0;
    if ((size_t)n > out_cap) n = (int)out_cap;
    if (out_len) *out_len = (unsigned long long)n;
    return 0;
}

/* Decode real Windows Shell thumbnail (PDF page 1, images, videos, DOCX, etc.) to straight-alpha RGBA.
 * Uses IShellItemImageFactory::GetImage (same Windows API rustyfiles uses in rf-win/src/thumbs.rs).
 * Returns 0 on success with *out_w > 0 && *out_h > 0, or 0 with *out_w == 0 if no thumbnail is available. */
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <shobjidl.h>
#include <roapi.h>
#include <winstring.h>
#include <windows.storage.streams.h>
#include <windows.data.pdf.h>
#include <wincodec.h>

static const IID BF_IID_IShellItemImageFactory = {
    0xbcc18b79, 0xba16, 0x442f, { 0x80, 0xc4, 0x8a, 0x59, 0xc3, 0x0c, 0x46, 0x3b }
};
static const IID BF_IID_IRandomAccessStream = {
    0x905a0fe1, 0xbc53, 0x11df, { 0x8c, 0x49, 0x00, 0x1e, 0x4f, 0xc6, 0x86, 0xda }
};
static const IID BF_IID_IPdfDocumentStatics = {
    0x433a0b5f, 0xc007, 0x4788, { 0x90, 0xf2, 0x08, 0x14, 0x3d, 0x92, 0x25, 0x99 }
};
static const IID BF_IID_IPdfPageRenderOptions = {
    0x3c98056f, 0xb7cf, 0x4c29, { 0x9a, 0x04, 0x52, 0xd9, 0x02, 0x67, 0xf4, 0x25 }
};

typedef HRESULT (WINAPI *BF_PFN_CreateRASOnFile)(PCWSTR filePath, DWORD accessMode, REFIID riid, void **ppv);
typedef HRESULT (WINAPI *BF_PFN_CreateStreamOverRAS)(IUnknown *ras, REFIID riid, void **ppv);

static HRESULT bf_wait_async(IInspectable *op) {
    IAsyncInfo *info = NULL;
    HRESULT hr = IInspectable_QueryInterface(op, &IID_IAsyncInfo, (void **)&info);
    if (FAILED(hr) || !info) return hr;
    AsyncStatus st = Started;
    for (int i = 0; i < 400; i++) {
        hr = IAsyncInfo_get_Status(info, &st);
        if (FAILED(hr) || st != Started) break;
        Sleep(10);
    }
    HRESULT err = S_OK;
    if (st == Error) IAsyncInfo_get_ErrorCode(info, &err);
    IAsyncInfo_Release(info);
    if (st == Completed) return S_OK;
    if (st == Canceled) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    return FAILED(err) ? err : E_FAIL;
}

static int bf_has_pdf_ext_w(const wchar_t *p) {
    if (!p) return 0;
    size_t n = wcslen(p);
    if (n < 4) return 0;
    const wchar_t *e = p + (n - 4);
    return e[0] == L'.' &&
        (e[1] == L'p' || e[1] == L'P') &&
        (e[2] == L'd' || e[2] == L'D') &&
        (e[3] == L'f' || e[3] == L'F');
}

/* Render any PDF page (0-indexed) via Windows' built-in Windows.Data.Pdf engine. */
static int bf_render_pdf_page_rgba(
    const wchar_t *wpath,
    unsigned int page_ix,
    unsigned int max_px,
    unsigned char *out_rgba,
    size_t out_cap,
    unsigned int *out_w,
    unsigned int *out_h,
    unsigned int *out_pages
) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_pages) *out_pages = 0;
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (!shcore) return 0;
    BF_PFN_CreateRASOnFile pCreateRAS = (BF_PFN_CreateRASOnFile)GetProcAddress(shcore, "CreateRandomAccessStreamOnFile");
    BF_PFN_CreateStreamOverRAS pOver = (BF_PFN_CreateStreamOverRAS)GetProcAddress(shcore, "CreateStreamOverRandomAccessStream");
    if (!pCreateRAS || !pOver) { FreeLibrary(shcore); return 0; }

    (void)RoInitialize(RO_INIT_MULTITHREADED);

    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream *file_stream = NULL;
    HRESULT hr = pCreateRAS(wpath, 0, &BF_IID_IRandomAccessStream, (void **)&file_stream);
    if (FAILED(hr) || !file_stream) { FreeLibrary(shcore); return 0; }

    HSTRING hclass = NULL;
    const wchar_t *cname = L"Windows.Data.Pdf.PdfDocument";
    WindowsCreateString(cname, (UINT32)wcslen(cname), &hclass);
    __x_ABI_CWindows_CData_CPdf_CIPdfDocumentStatics *statics = NULL;
    hr = RoGetActivationFactory(hclass, &BF_IID_IPdfDocumentStatics, (void **)&statics);
    WindowsDeleteString(hclass);
    if (FAILED(hr) || !statics) {
        __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream_Release(file_stream);
        FreeLibrary(shcore);
        return 0;
    }

    __FIAsyncOperation_1_Windows__CData__CPdf__CPdfDocument *load_op = NULL;
    hr = __x_ABI_CWindows_CData_CPdf_CIPdfDocumentStatics_LoadFromStreamAsync(statics, file_stream, &load_op);
    __x_ABI_CWindows_CData_CPdf_CIPdfDocumentStatics_Release(statics);
    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream_Release(file_stream);
    if (FAILED(hr) || !load_op) { FreeLibrary(shcore); return 0; }

    hr = bf_wait_async((IInspectable *)load_op);
    __x_ABI_CWindows_CData_CPdf_CIPdfDocument *doc = NULL;
    if (SUCCEEDED(hr)) hr = __FIAsyncOperation_1_Windows__CData__CPdf__CPdfDocument_GetResults(load_op, &doc);
    __FIAsyncOperation_1_Windows__CData__CPdf__CPdfDocument_Release(load_op);
    if (FAILED(hr) || !doc) { FreeLibrary(shcore); return 0; }

    UINT32 pages = 0;
    __x_ABI_CWindows_CData_CPdf_CIPdfDocument_get_PageCount(doc, &pages);
    if (out_pages) *out_pages = (unsigned int)pages;
    if (pages == 0) {
        __x_ABI_CWindows_CData_CPdf_CIPdfDocument_Release(doc);
        FreeLibrary(shcore);
        return 0;
    }
    if (page_ix >= pages) page_ix = pages - 1;

    __x_ABI_CWindows_CData_CPdf_CIPdfPage *page = NULL;
    hr = __x_ABI_CWindows_CData_CPdf_CIPdfDocument_GetPage(doc, page_ix, &page);
    __x_ABI_CWindows_CData_CPdf_CIPdfDocument_Release(doc);
    if (FAILED(hr) || !page) { FreeLibrary(shcore); return 0; }

    __x_ABI_CWindows_CFoundation_CSize psz = { 0, 0 };
    __x_ABI_CWindows_CData_CPdf_CIPdfPage_get_Size(page, &psz);

    HSTRING hmem = NULL;
    const wchar_t *mname = L"Windows.Storage.Streams.InMemoryRandomAccessStream";
    WindowsCreateString(mname, (UINT32)wcslen(mname), &hmem);
    IInspectable *mem_insp = NULL;
    hr = RoActivateInstance(hmem, &mem_insp);
    WindowsDeleteString(hmem);
    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream *mem_stream = NULL;
    if (SUCCEEDED(hr) && mem_insp) {
        hr = IInspectable_QueryInterface(mem_insp, &BF_IID_IRandomAccessStream, (void **)&mem_stream);
        IInspectable_Release(mem_insp);
    }
    if (FAILED(hr) || !mem_stream) {
        __x_ABI_CWindows_CData_CPdf_CIPdfPage_Release(page);
        FreeLibrary(shcore);
        return 0;
    }

    HSTRING hopt = NULL;
    const wchar_t *oname = L"Windows.Data.Pdf.PdfPageRenderOptions";
    WindowsCreateString(oname, (UINT32)wcslen(oname), &hopt);
    IInspectable *opt_insp = NULL;
    hr = RoActivateInstance(hopt, &opt_insp);
    WindowsDeleteString(hopt);
    __x_ABI_CWindows_CData_CPdf_CIPdfPageRenderOptions *opts = NULL;
    if (SUCCEEDED(hr) && opt_insp) {
        hr = IInspectable_QueryInterface(opt_insp, &BF_IID_IPdfPageRenderOptions, (void **)&opts);
        IInspectable_Release(opt_insp);
    }
    if (FAILED(hr) || !opts) {
        __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream_Release(mem_stream);
        __x_ABI_CWindows_CData_CPdf_CIPdfPage_Release(page);
        FreeLibrary(shcore);
        return 0;
    }

    /* Render PDF page 0 at crisp high resolution (capped to max_px by downscaler below) */
    unsigned int ask = max_px;
    if (ask < 256) ask = 256;
    if (psz.Width >= psz.Height) {
        __x_ABI_CWindows_CData_CPdf_CIPdfPageRenderOptions_put_DestinationWidth(opts, ask);
    } else {
        __x_ABI_CWindows_CData_CPdf_CIPdfPageRenderOptions_put_DestinationHeight(opts, ask);
    }

    __x_ABI_CWindows_CFoundation_CIAsyncAction *ren_op = NULL;
    hr = __x_ABI_CWindows_CData_CPdf_CIPdfPage_RenderWithOptionsToStreamAsync(page, mem_stream, opts, &ren_op);
    __x_ABI_CWindows_CData_CPdf_CIPdfPageRenderOptions_Release(opts);
    __x_ABI_CWindows_CData_CPdf_CIPdfPage_Release(page);
    if (FAILED(hr) || !ren_op) {
        __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream_Release(mem_stream);
        FreeLibrary(shcore);
        return 0;
    }

    hr = bf_wait_async((IInspectable *)ren_op);
    __x_ABI_CWindows_CFoundation_CIAsyncAction_Release(ren_op);
    if (FAILED(hr)) {
        __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream_Release(mem_stream);
        FreeLibrary(shcore);
        return 0;
    }

    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream_Seek(mem_stream, 0);
    IStream *istm = NULL;
    hr = pOver((IUnknown *)mem_stream, &IID_IStream, (void **)&istm);
    __x_ABI_CWindows_CStorage_CStreams_CIRandomAccessStream_Release(mem_stream);
    FreeLibrary(shcore);
    if (FAILED(hr) || !istm) return 0;

    IWICImagingFactory *wic = NULL;
    hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory, (void **)&wic);
    if (FAILED(hr) || !wic) { istm->lpVtbl->Release(istm); return 0; }

    IWICBitmapDecoder *dec = NULL;
    hr = IWICImagingFactory_CreateDecoderFromStream(wic, istm, NULL, WICDecodeMetadataCacheOnDemand, &dec);
    istm->lpVtbl->Release(istm);
    if (FAILED(hr) || !dec) { IWICImagingFactory_Release(wic); return 0; }

    IWICBitmapFrameDecode *frame = NULL;
    hr = IWICBitmapDecoder_GetFrame(dec, 0, &frame);
    if (FAILED(hr) || !frame) {
        IWICBitmapDecoder_Release(dec);
        IWICImagingFactory_Release(wic);
        return 0;
    }

    UINT sw = 0, sh = 0;
    IWICBitmapFrameDecode_GetSize(frame, &sw, &sh);
    if (sw == 0 || sh == 0) {
        IWICBitmapFrameDecode_Release(frame);
        IWICBitmapDecoder_Release(dec);
        IWICImagingFactory_Release(wic);
        return 0;
    }

    IWICFormatConverter *conv = NULL;
    hr = IWICImagingFactory_CreateFormatConverter(wic, &conv);
    if (SUCCEEDED(hr) && conv) {
        hr = IWICFormatConverter_Initialize(conv, (IWICBitmapSource *)frame, &GUID_WICPixelFormat32bppRGBA,
            WICBitmapDitherTypeNone, NULL, 0.0, WICBitmapPaletteTypeCustom);
    }
    if (FAILED(hr) || !conv) {
        if (conv) IWICFormatConverter_Release(conv);
        IWICBitmapFrameDecode_Release(frame);
        IWICBitmapDecoder_Release(dec);
        IWICImagingFactory_Release(wic);
        return 0;
    }

    unsigned char *src_buf = (unsigned char *)malloc((size_t)sw * (size_t)sh * 4);
    if (!src_buf) {
        IWICFormatConverter_Release(conv);
        IWICBitmapFrameDecode_Release(frame);
        IWICBitmapDecoder_Release(dec);
        IWICImagingFactory_Release(wic);
        return 0;
    }
    hr = IWICFormatConverter_CopyPixels(conv, NULL, sw * 4, sw * sh * 4, src_buf);
    IWICFormatConverter_Release(conv);
    IWICBitmapFrameDecode_Release(frame);
    IWICBitmapDecoder_Release(dec);
    IWICImagingFactory_Release(wic);
    if (FAILED(hr)) { free(src_buf); return 0; }

    unsigned int dw = sw, dh = sh;
    if (dw > max_px || dh > max_px) {
        if (dw >= dh) {
            dh = (unsigned int)(((unsigned long long)sh * (unsigned long long)max_px) / (unsigned long long)sw);
            dw = max_px;
        } else {
            dw = (unsigned int)(((unsigned long long)sw * (unsigned long long)max_px) / (unsigned long long)sh);
            dh = max_px;
        }
        if (dw == 0) dw = 1;
        if (dh == 0) dh = 1;
    }
    if ((size_t)dw * (size_t)dh * 4 > out_cap) { free(src_buf); return -ENOSPC; }

    for (unsigned int y = 0; y < dh; y++) {
        unsigned int sy0 = (unsigned int)(((unsigned long long)y * sh) / dh);
        unsigned int sy1 = (unsigned int)(((unsigned long long)(y + 1) * sh) / dh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > sh) sy1 = sh;
        for (unsigned int x = 0; x < dw; x++) {
            unsigned int sx0 = (unsigned int)(((unsigned long long)x * sw) / dw);
            unsigned int sx1 = (unsigned int)(((unsigned long long)(x + 1) * sw) / dw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > sw) sx1 = sw;
            unsigned long sr = 0, sg = 0, sb = 0, cnt = 0;
            for (unsigned int sy = sy0; sy < sy1; sy++) {
                const unsigned char *row = src_buf + (size_t)sy * sw * 4;
                for (unsigned int sx = sx0; sx < sx1; sx++) {
                    const unsigned char *px = row + (size_t)sx * 4;
                    sr += px[0]; sg += px[1]; sb += px[2]; cnt++;
                }
            }
            unsigned char *dst = out_rgba + ((size_t)y * dw + x) * 4;
            dst[0] = (unsigned char)(sr / cnt);
            dst[1] = (unsigned char)(sg / cnt);
            dst[2] = (unsigned char)(sb / cnt);
            dst[3] = 255;
        }
    }
    free(src_buf);
    if (out_w) *out_w = dw;
    if (out_h) *out_h = dh;
    return 0;
}

int bf_file_thumbnail_rgba(
    const unsigned char *path,
    size_t path_len,
    unsigned int max_px,
    unsigned char *out_rgba,
    size_t out_cap,
    unsigned int *out_w,
    unsigned int *out_h
) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (!path || path_len == 0 || !out_rgba || out_cap < 16 || max_px == 0) return -EINVAL;

    int err = 0;
    wchar_t *wpath = utf8_to_wide(path, path_len, &err);
    if (!wpath) return -err;
    /* Shell expects backslashes */
    for (wchar_t *p = wpath; *p; p++) {
        if (*p == L'/') *p = L'\\';
    }

    /* For PDFs, render page 0 directly with Windows.Data.Pdf (same engine rustyfiles uses) */
    if (bf_has_pdf_ext_w(wpath)) {
        unsigned int dummy_pages = 0;
        int prc = bf_render_pdf_page_rgba(wpath, 0, max_px, out_rgba, out_cap, out_w, out_h, &dummy_pages);
        if (prc == 0 && out_w && *out_w > 0) {
            free(wpath);
            return 0;
        }
    }

    HRESULT hr_co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    int need_uninit = SUCCEEDED(hr_co);

    IShellItemImageFactory *factory = NULL;
    HRESULT hr = SHCreateItemFromParsingName(wpath, NULL, &BF_IID_IShellItemImageFactory, (void **)&factory);
    free(wpath);
    if (FAILED(hr) || !factory) {
        if (need_uninit) CoUninitialize();
        return 0;
    }

    SIZE sz;
    sz.cx = (LONG)max_px;
    sz.cy = (LONG)max_px;
    HBITMAP hbmp = NULL;
    /* Request thumbnail fitted to max_px (omit BIGGERSIZEOK so shell doesn't return 768x768) */
    hr = factory->lpVtbl->GetImage(factory, sz, SIIGBF_THUMBNAILONLY | SIIGBF_RESIZETOFIT, &hbmp);
    factory->lpVtbl->Release(factory);
    if (FAILED(hr) || !hbmp) {
        if (need_uninit) CoUninitialize();
        return 0;
    }

    BITMAP bm;
    memset(&bm, 0, sizeof(bm));
    if (GetObjectW(hbmp, sizeof(bm), &bm) == 0 || bm.bmWidth <= 0 || bm.bmHeight <= 0) {
        DeleteObject(hbmp);
        if (need_uninit) CoUninitialize();
        return 0;
    }

    unsigned int sw = (unsigned int)bm.bmWidth;
    unsigned int sh = (unsigned int)bm.bmHeight;
    size_t src_bytes = (size_t)sw * (size_t)sh * 4;
    unsigned char *src_buf = (unsigned char *)malloc(src_bytes);
    if (!src_buf) {
        DeleteObject(hbmp);
        if (need_uninit) CoUninitialize();
        return -ENOMEM;
    }

    BITMAPINFO bi;
    memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = (LONG)sw;
    bi.bmiHeader.biHeight = -(LONG)sh; /* top-down */
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    HDC hdc = GetDC(NULL);
    int rows = GetDIBits(hdc, hbmp, 0, sh, src_buf, &bi, DIB_RGB_COLORS);
    ReleaseDC(NULL, hdc);
    DeleteObject(hbmp);
    if (need_uninit) CoUninitialize();

    if (rows <= 0) {
        free(src_buf);
        return 0;
    }

    /* Downscale proportionally if shell still returned a bitmap larger than max_px */
    unsigned int dw = sw;
    unsigned int dh = sh;
    if (dw > max_px || dh > max_px) {
        if (dw >= dh) {
            dh = (unsigned int)(((unsigned long long)sh * (unsigned long long)max_px) / (unsigned long long)sw);
            dw = max_px;
        } else {
            dw = (unsigned int)(((unsigned long long)sw * (unsigned long long)max_px) / (unsigned long long)sh);
            dh = max_px;
        }
        if (dw == 0) dw = 1;
        if (dh == 0) dh = 1;
    }

    size_t need = (size_t)dw * (size_t)dh * 4;
    if (need > out_cap) {
        free(src_buf);
        return -ENOSPC;
    }

    /* Convert BGRA -> RGBA (with bilinear-ish area averaging when downscaling) */
    int any_alpha = 0;
    for (unsigned int y = 0; y < dh; y++) {
        unsigned int sy0 = (unsigned int)(((unsigned long long)y * sh) / dh);
        unsigned int sy1 = (unsigned int)(((unsigned long long)(y + 1) * sh) / dh);
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > sh) sy1 = sh;
        for (unsigned int x = 0; x < dw; x++) {
            unsigned int sx0 = (unsigned int)(((unsigned long long)x * sw) / dw);
            unsigned int sx1 = (unsigned int)(((unsigned long long)(x + 1) * sw) / dw);
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > sw) sx1 = sw;
            unsigned long sr = 0, sg = 0, sb = 0, sa = 0, cnt = 0;
            for (unsigned int sy = sy0; sy < sy1; sy++) {
                const unsigned char *row = src_buf + (size_t)sy * sw * 4;
                for (unsigned int sx = sx0; sx < sx1; sx++) {
                    const unsigned char *px = row + (size_t)sx * 4;
                    sb += px[0];
                    sg += px[1];
                    sr += px[2];
                    sa += px[3];
                    cnt++;
                }
            }
            unsigned char *dst = out_rgba + ((size_t)y * dw + x) * 4;
            dst[0] = (unsigned char)(sr / cnt);
            dst[1] = (unsigned char)(sg / cnt);
            dst[2] = (unsigned char)(sb / cnt);
            dst[3] = (unsigned char)(sa / cnt);
            if (dst[3] != 0) any_alpha = 1;
        }
    }
    free(src_buf);

    if (!any_alpha) {
        size_t pixels = (size_t)dw * (size_t)dh;
        for (size_t i = 0; i < pixels; i++) {
            out_rgba[i * 4 + 3] = 255;
        }
    }

    if (out_w) *out_w = dw;
    if (out_h) *out_h = dh;
    return 0;
}

/* Public multi-page PDF renderer for Quick Look (Space) */
int bf_pdf_render_page_rgba(
    const unsigned char *path,
    size_t path_len,
    unsigned int page_ix,
    unsigned int max_px,
    unsigned char *out_rgba,
    size_t out_cap,
    unsigned int *out_w,
    unsigned int *out_h,
    unsigned int *out_pages
) {
    if (out_w) *out_w = 0;
    if (out_h) *out_h = 0;
    if (out_pages) *out_pages = 0;
    if (!path || path_len == 0 || !out_rgba || out_cap < 16 || max_px == 0) return -EINVAL;
    int err = 0;
    wchar_t *wpath = utf8_to_wide(path, path_len, &err);
    if (!wpath) return -err;
    for (wchar_t *p = wpath; *p; p++) if (*p == L'/') *p = L'\\';
    int rc = bf_render_pdf_page_rgba(wpath, page_ix, max_px, out_rgba, out_cap, out_w, out_h, out_pages);
    free(wpath);
    return rc;
}

/* Safe, reversible HKCU Windows integration helpers (never touches HKLM or replaces Explorer) */
int bf_win_reg_flags(int *out_startup, int *out_ctxmenu) {
    if (out_startup) *out_startup = 0;
    if (out_ctxmenu) *out_ctxmenu = 0;
    HKEY hk = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD ty = 0, sz = 0;
        if (RegQueryValueExW(hk, L"bloodfiles", NULL, &ty, NULL, &sz) == ERROR_SUCCESS && sz > 0) {
            if (out_startup) *out_startup = 1;
        }
        RegCloseKey(hk);
    }
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\Directory\\shell\\bloodfiles", 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        if (out_ctxmenu) *out_ctxmenu = 1;
        RegCloseKey(hk);
    }
    return 0;
}

int bf_win_set_default_fm(int enable) {
    const wchar_t *keys[2] = {
        L"Software\\Classes\\Directory\\shell",
        L"Software\\Classes\\Folder\\shell"
    };
    const wchar_t *subkeys[2] = {
        L"Software\\Classes\\Directory\\shell\\bloodfiles",
        L"Software\\Classes\\Folder\\shell\\bloodfiles"
    };
    const wchar_t *cmdkeys[2] = {
        L"Software\\Classes\\Directory\\shell\\bloodfiles\\command",
        L"Software\\Classes\\Folder\\shell\\bloodfiles\\command"
    };
    if (enable) {
        wchar_t exe[MAX_PATH];
        if (GetModuleFileNameW(NULL, exe, MAX_PATH) == 0) return -EINVAL;
        const wchar_t *label = L"Open in bloodfiles";
        const wchar_t *def = L"bloodfiles";
        wchar_t val[MAX_PATH + 16];
        swprintf(val, MAX_PATH + 16, L"\"%s\" \"%%1\"", exe);
        for (int i = 0; i < 2; i++) {
            HKEY hk = NULL, cmd = NULL;
            if (RegCreateKeyExW(HKEY_CURRENT_USER, subkeys[i], 0, NULL, 0, KEY_SET_VALUE, NULL, &hk, NULL) == ERROR_SUCCESS) {
                RegSetValueExW(hk, NULL, 0, REG_SZ, (const BYTE *)label, (DWORD)((wcslen(label) + 1) * sizeof(wchar_t)));
                RegSetValueExW(hk, L"Icon", 0, REG_SZ, (const BYTE *)exe, (DWORD)((wcslen(exe) + 1) * sizeof(wchar_t)));
                if (RegCreateKeyExW(hk, L"command", 0, NULL, 0, KEY_SET_VALUE, NULL, &cmd, NULL) == ERROR_SUCCESS) {
                    RegSetValueExW(cmd, NULL, 0, REG_SZ, (const BYTE *)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
                    RegCloseKey(cmd);
                }
                RegCloseKey(hk);
            }
            if (RegCreateKeyExW(HKEY_CURRENT_USER, keys[i], 0, NULL, 0, KEY_SET_VALUE, NULL, &hk, NULL) == ERROR_SUCCESS) {
                RegSetValueExW(hk, NULL, 0, REG_SZ, (const BYTE *)def, (DWORD)((wcslen(def) + 1) * sizeof(wchar_t)));
                RegCloseKey(hk);
            }
        }
    } else {
        for (int i = 0; i < 2; i++) {
            HKEY hk = NULL;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, keys[i], 0, KEY_SET_VALUE, &hk) == ERROR_SUCCESS) {
                RegDeleteValueW(hk, NULL);
                RegCloseKey(hk);
            }
            RegDeleteKeyW(HKEY_CURRENT_USER, cmdkeys[i]);
            RegDeleteKeyW(HKEY_CURRENT_USER, subkeys[i]);
        }
    }
    return 0;
}

/* Return argv[1] as UTF-8 so launching `bloodfiles.exe "C:\Some Folder"` opens that folder directly. */
int bf_startup_arg(unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    if (out_len) *out_len = 0;
    if (!out_buf || out_cap == 0) return -EINVAL;
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv || argc < 2 || !argv[1] || argv[1][0] == L'\0') {
        if (argv) LocalFree(argv);
        return 0;
    }
    size_t ulen = 0;
    char *u = wide_to_utf8(argv[1], &ulen);
    LocalFree(argv);
    if (!u || ulen == 0) { if (u) free(u); return 0; }
    for (size_t i = 0; i < ulen; i++) if (u[i] == '\\') u[i] = '/';
    size_t n = ulen < out_cap ? ulen : out_cap;
    memcpy(out_buf, u, n);
    free(u);
    if (out_len) *out_len = (unsigned long long)n;
    return 0;
}

int bf_win_set_startup(int enable) {
    HKEY hk = NULL;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, NULL, 0, KEY_SET_VALUE, NULL, &hk, NULL) != ERROR_SUCCESS) {
        return -EACCES;
    }
    if (enable) {
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
        if (n > 0) {
            wchar_t quoted[MAX_PATH + 4];
            swprintf(quoted, MAX_PATH + 4, L"\"%s\"", exe);
            RegSetValueExW(hk, L"bloodfiles", 0, REG_SZ, (const BYTE *)quoted, (DWORD)((wcslen(quoted) + 1) * sizeof(wchar_t)));
        }
    } else {
        RegDeleteValueW(hk, L"bloodfiles");
    }
    RegCloseKey(hk);
    return 0;
}

int bf_win_set_ctxmenu(int enable) {
    if (enable) {
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
        if (n == 0) return -EINVAL;
        HKEY hk = NULL, cmd = NULL;
        if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Classes\\Directory\\shell\\bloodfiles", 0, NULL, 0, KEY_SET_VALUE, NULL, &hk, NULL) != ERROR_SUCCESS) {
            return -EACCES;
        }
        const wchar_t *label = L"Open in bloodfiles";
        RegSetValueExW(hk, NULL, 0, REG_SZ, (const BYTE *)label, (DWORD)((wcslen(label) + 1) * sizeof(wchar_t)));
        RegSetValueExW(hk, L"Icon", 0, REG_SZ, (const BYTE *)exe, (DWORD)((wcslen(exe) + 1) * sizeof(wchar_t)));
        if (RegCreateKeyExW(hk, L"command", 0, NULL, 0, KEY_SET_VALUE, NULL, &cmd, NULL) == ERROR_SUCCESS) {
            wchar_t val[MAX_PATH + 16];
            swprintf(val, MAX_PATH + 16, L"\"%s\" \"%%1\"", exe);
            RegSetValueExW(cmd, NULL, 0, REG_SZ, (const BYTE *)val, (DWORD)((wcslen(val) + 1) * sizeof(wchar_t)));
            RegCloseKey(cmd);
        }
        RegCloseKey(hk);
    } else {
        RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\Classes\\Directory\\shell\\bloodfiles\\command");
        RegDeleteKeyW(HKEY_CURRENT_USER, L"Software\\Classes\\Directory\\shell\\bloodfiles");
    }
    return 0;
}
