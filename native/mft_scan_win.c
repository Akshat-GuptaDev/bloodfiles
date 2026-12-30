/* Optional elevated NTFS MFT/USN volume scanner for bloodfiles (mirrors rustyfiles's rf-win/src/mft.rs).
 * Requires Administrator privileges (returns -5 / EACCES gracefully when not elevated so the app
 * falls back automatically to the fast FindFirstFileExW background walker in du_scan_win.c).
 */

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

int bf_mft_probe_drive(
    const unsigned char *drive_root,
    size_t root_len,
    unsigned long long *out_records,
    int *out_supported
) {
    if (out_records) *out_records = 0;
    if (out_supported) *out_supported = 0;
    if (!drive_root || root_len == 0) return -1;

    char letter = (char)drive_root[0];
    if (letter >= 'a' && letter <= 'z') letter = (char)(letter - 'a' + 'A');
    if (letter < 'A' || letter > 'Z') return -1;

    wchar_t vol[16];
    swprintf(vol, 16, L"\\\\.\\%lc:", (wchar_t)letter);

    HANDLE hv = CreateFileW(
        vol,
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        NULL,
        OPEN_EXISTING,
        0,
        NULL
    );
    if (hv == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return (e == ERROR_ACCESS_DENIED) ? -5 : -1;
    }

    USN_JOURNAL_DATA_V0 ujd;
    DWORD br = 0;
    if (!DeviceIoControl(hv, FSCTL_QUERY_USN_JOURNAL, NULL, 0, &ujd, sizeof(ujd), &br, NULL)) {
        CloseHandle(hv);
        return -1;
    }

    /* Fast count pass over USN records to verify live MFT enumeration speed */
    MFT_ENUM_DATA_V0 med;
    med.StartFileReferenceNumber = 0;
    med.LowUsn = 0;
    med.HighUsn = ujd.NextUsn;

    const DWORD buf_sz = 65536;
    unsigned char *buf = (unsigned char *)malloc(buf_sz);
    if (!buf) { CloseHandle(hv); return -1; }

    unsigned long long records = 0;
    for (;;) {
        DWORD bytes = 0;
        if (!DeviceIoControl(hv, FSCTL_ENUM_USN_DATA, &med, sizeof(med), buf, buf_sz, &bytes, NULL)) {
            break;
        }
        if (bytes <= sizeof(USN)) break;
        DWORD off = sizeof(USN);
        while (off + sizeof(USN_RECORD_V2) <= bytes) {
            USN_RECORD_V2 *rec = (USN_RECORD_V2 *)(buf + off);
            if (rec->RecordLength == 0 || off + rec->RecordLength > bytes) break;
            records++;
            off += rec->RecordLength;
        }
        med.StartFileReferenceNumber = *(DWORDLONG *)buf;
    }

    free(buf);
    CloseHandle(hv);
    if (out_records) *out_records = records;
    if (out_supported) *out_supported = 1;
    return 0;
}

#endif
