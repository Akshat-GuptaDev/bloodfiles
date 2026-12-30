/* Native Windows media & file metadata extractor + Recycle Bin helper for bloodfiles.
 * Uses SHGetPropertyStoreFromParsingName (same properties Windows Explorer & rustyfiles display)
 * and SHFileOperationW with FOF_ALLOWUNDO for reversible deletion to the Recycle Bin.
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <propsys.h>
#include <propkey.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static wchar_t *meta_utf8_to_wide(const unsigned char *s, size_t len) {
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

static void fmt_prop_u32(IPropertyStore *ps, const PROPERTYKEY *pk, const char *label, const char *unit, char *out, size_t cap, size_t *pos) {
    PROPVARIANT pv;
    PropVariantInit(&pv);
    if (SUCCEEDED(ps->lpVtbl->GetValue(ps, pk, &pv)) && (pv.vt == VT_UI4 || pv.vt == VT_I4)) {
        int n = snprintf(out + *pos, cap - *pos, "%-14s %u %s\n", label, (unsigned)pv.ulVal, unit);
        if (n > 0 && *pos + (size_t)n < cap) *pos += (size_t)n;
    }
    PropVariantClear(&pv);
}

int bf_media_metadata(const unsigned char *path, size_t path_len, unsigned char *out_buf, size_t out_cap, unsigned long long *out_len) {
    if (out_len) *out_len = 0;
    if (!path || path_len == 0 || !out_buf || out_cap < 32) return -1;
    wchar_t *wp = meta_utf8_to_wide(path, path_len);
    if (!wp) return -1;

    HRESULT hr_co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int need_uninit = SUCCEEDED(hr_co);

    char *out = (char *)out_buf;
    size_t pos = 0;
    IPropertyStore *ps = NULL;
    if (SUCCEEDED(SHGetPropertyStoreFromParsingName(wp, NULL, GPS_DEFAULT, &IID_IPropertyStore, (void **)&ps)) && ps) {
        /* Duration (100ns units) */
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(ps->lpVtbl->GetValue(ps, &PKEY_Media_Duration, &pv)) && pv.vt == VT_UI8 && pv.uhVal.QuadPart > 0) {
            unsigned long long secs = pv.uhVal.QuadPart / 10000000ULL;
            unsigned long long hh = secs / 3600ULL;
            unsigned long long mm = (secs % 3600ULL) / 60ULL;
            unsigned long long ss = secs % 60ULL;
            int n = hh > 0
                ? snprintf(out + pos, out_cap - pos, "%-14s %02llu:%02llu:%02llu\n", "Duration:", hh, mm, ss)
                : snprintf(out + pos, out_cap - pos, "%-14s %02llu:%02llu\n", "Duration:", mm, ss);
            if (n > 0 && pos + (size_t)n < out_cap) pos += (size_t)n;
        }
        PropVariantClear(&pv);

        /* Resolution */
        PROPVARIANT pw, ph;
        PropVariantInit(&pw); PropVariantInit(&ph);
        if (SUCCEEDED(ps->lpVtbl->GetValue(ps, &PKEY_Video_FrameWidth, &pw)) &&
            SUCCEEDED(ps->lpVtbl->GetValue(ps, &PKEY_Video_FrameHeight, &ph)) &&
            pw.vt == VT_UI4 && ph.vt == VT_UI4 && pw.ulVal > 0 && ph.ulVal > 0) {
            int n = snprintf(out + pos, out_cap - pos, "%-14s %u x %u\n", "Resolution:", (unsigned)pw.ulVal, (unsigned)ph.ulVal);
            if (n > 0 && pos + (size_t)n < out_cap) pos += (size_t)n;
        }
        PropVariantClear(&pw); PropVariantClear(&ph);

        /* Frame rate (milliframes/sec) */
        PropVariantInit(&pv);
        if (SUCCEEDED(ps->lpVtbl->GetValue(ps, &PKEY_Video_FrameRate, &pv)) && pv.vt == VT_UI4 && pv.ulVal > 0) {
            int n = snprintf(out + pos, out_cap - pos, "%-14s %.2f fps\n", "Frame rate:", (double)pv.ulVal / 1000.0);
            if (n > 0 && pos + (size_t)n < out_cap) pos += (size_t)n;
        }
        PropVariantClear(&pv);

        /* Bitrates & Audio info */
        PropVariantInit(&pv);
        if (SUCCEEDED(ps->lpVtbl->GetValue(ps, &PKEY_Video_EncodingBitrate, &pv)) && pv.vt == VT_UI4 && pv.ulVal > 0) {
            int n = snprintf(out + pos, out_cap - pos, "%-14s %u kbps\n", "Video bitrate:", (unsigned)(pv.ulVal / 1000U));
            if (n > 0 && pos + (size_t)n < out_cap) pos += (size_t)n;
        }
        PropVariantClear(&pv);

        PropVariantInit(&pv);
        if (SUCCEEDED(ps->lpVtbl->GetValue(ps, &PKEY_Audio_EncodingBitrate, &pv)) && pv.vt == VT_UI4 && pv.ulVal > 0) {
            int n = snprintf(out + pos, out_cap - pos, "%-14s %u kbps\n", "Audio bitrate:", (unsigned)(pv.ulVal / 1000U));
            if (n > 0 && pos + (size_t)n < out_cap) pos += (size_t)n;
        }
        PropVariantClear(&pv);

        fmt_prop_u32(ps, &PKEY_Audio_SampleRate, "Sample rate:", "Hz", out, out_cap, &pos);
        fmt_prop_u32(ps, &PKEY_Audio_ChannelCount, "Channels:", "", out, out_cap, &pos);

        ps->lpVtbl->Release(ps);
    }

    free(wp);
    if (need_uninit) CoUninitialize();
    if (out_len) *out_len = (unsigned long long)pos;
    return 0;
}

/* Reversible delete to Windows Recycle Bin (SHFileOperationW + FOF_ALLOWUNDO) */
int bf_trash_to_recycle_bin(const unsigned char *path, size_t path_len) {
    if (!path || path_len == 0) return -1;
    wchar_t *wp = meta_utf8_to_wide(path, path_len);
    if (!wp) return -1;
    size_t n = wcslen(wp);
    wchar_t *dnull = (wchar_t *)calloc(n + 2, sizeof(wchar_t));
    if (!dnull) { free(wp); return -1; }
    memcpy(dnull, wp, n * sizeof(wchar_t));
    free(wp);

    SHFILEOPSTRUCTW op;
    memset(&op, 0, sizeof(op));
    op.wFunc = FO_DELETE;
    op.pFrom = dnull;
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
    int rc = SHFileOperationW(&op);
    free(dnull);
    return (rc == 0 && !op.fAnyOperationsAborted) ? 0 : -1;
}

#endif
