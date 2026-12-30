/* Native Windows CF_HDROP clipboard copy/paste for bloodfiles.
 * Allows seamless Ctrl+C / Ctrl+V of files and folders between bloodfiles and Windows Explorer.
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <stdlib.h>
#include <string.h>

extern int bf_copy_tree_mt(
    const unsigned char *src, size_t src_len,
    const unsigned char *dst, size_t dst_len,
    int threads,
    unsigned long long *out_files,
    unsigned long long *out_dirs,
    unsigned long long *out_bytes
);

static wchar_t *cb_utf8_to_wide(const unsigned char *s, size_t len) {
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

static char *cb_wide_to_utf8(const wchar_t *ws, size_t *out_len) {
    int ulen = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
    if (ulen <= 1) return NULL;
    char *buf = (char *)malloc((size_t)ulen);
    if (!buf) return NULL;
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, buf, ulen, NULL, NULL);
    if (out_len) *out_len = (size_t)(ulen - 1);
    return buf;
}

int bf_clipboard_copy_file(const unsigned char *path, size_t path_len) {
    wchar_t *wp = cb_utf8_to_wide(path, path_len);
    if (!wp) return -1;
    size_t wlen = wcslen(wp);
    size_t bytes = sizeof(DROPFILES) + (wlen + 2) * sizeof(wchar_t);
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!hmem) { free(wp); return -1; }
    DROPFILES *df = (DROPFILES *)GlobalLock(hmem);
    if (!df) { GlobalFree(hmem); free(wp); return -1; }
    df->pFiles = sizeof(DROPFILES);
    df->fWide = TRUE;
    memcpy((unsigned char *)df + sizeof(DROPFILES), wp, wlen * sizeof(wchar_t));
    GlobalUnlock(hmem);
    free(wp);

    if (!OpenClipboard(NULL)) { GlobalFree(hmem); return -1; }
    EmptyClipboard();
    if (!SetClipboardData(CF_HDROP, hmem)) {
        CloseClipboard();
        GlobalFree(hmem);
        return -1;
    }
    CloseClipboard();
    return 0;
}

int bf_clipboard_paste_files(const unsigned char *dst_dir, size_t dst_len, unsigned int *out_count) {
    if (out_count) *out_count = 0;
    if (!dst_dir || dst_len == 0) return -1;
    if (!IsClipboardFormatAvailable(CF_HDROP) || !OpenClipboard(NULL)) return 0;

    HDROP hdrop = (HDROP)GetClipboardData(CF_HDROP);
    if (!hdrop) { CloseClipboard(); return 0; }

    UINT count = DragQueryFileW(hdrop, 0xFFFFFFFF, NULL, 0);
    unsigned int copied = 0;
    for (UINT i = 0; i < count; i++) {
        UINT flen = DragQueryFileW(hdrop, i, NULL, 0);
        if (flen == 0) continue;
        wchar_t *src_w = (wchar_t *)malloc(((size_t)flen + 1) * sizeof(wchar_t));
        if (!src_w) continue;
        DragQueryFileW(hdrop, i, src_w, flen + 1);

        const wchar_t *base = wcsrchr(src_w, L'\\');
        base = base ? base + 1 : src_w;
        size_t s_ulen = 0, b_ulen = 0;
        char *src_u = cb_wide_to_utf8(src_w, &s_ulen);
        char *base_u = cb_wide_to_utf8(base, &b_ulen);
        free(src_w);
        if (src_u && base_u && b_ulen > 0) {
            size_t dcap = dst_len + 1 + b_ulen + 1;
            char *dst_u = (char *)malloc(dcap);
            if (dst_u) {
                memcpy(dst_u, dst_dir, dst_len);
                size_t p = dst_len;
                if (p > 0 && dst_u[p - 1] != '/' && dst_u[p - 1] != '\\') dst_u[p++] = '/';
                memcpy(dst_u + p, base_u, b_ulen);
                p += b_ulen;
                dst_u[p] = '\0';
                unsigned long long of = 0, od = 0, ob = 0;
                if (bf_copy_tree_mt((const unsigned char *)src_u, s_ulen, (const unsigned char *)dst_u, p, 4, &of, &od, &ob) == 0) {
                    copied++;
                }
                free(dst_u);
            }
        }
        if (src_u) free(src_u);
        if (base_u) free(base_u);
    }

    CloseClipboard();
    if (out_count) *out_count = copied;
    return 0;
}

#endif
