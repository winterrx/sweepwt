/* Strictly read-only Windows platform scanner helpers for sweepwt.
 *
 * Uses NtQueryDirectoryFile(FileIdFullDirectoryInformation) + relative NtOpenFile
 * (FILE_READ_ATTRIBUTES only) + NtQueryInformationFile(FileStandardInformation):
 *   - NEVER opens file data or hydrates OneDrive/cloud placeholders
 *   - Handles extended-length paths (> 260 chars) AND trailing dot/space/reserved names
 *     (e.g. `x.`, `y `, `nul`) without Win32 GetFullPathNameW mangling
 *   - Never follows NTFS junctions, symlinks, or volume mount points
 *   - Counts WOF (`compact /c /exe:*`, IO_REPARSE_TAG_WOF) and LZNT1 (`compact /c`)
 *     and sparse files with exact compressed/allocated bytes via GetCompressedFileSizeW
 *   - Refreshes stale hard-link sizes and exact NumberOfLinks via FileStandardInformation
 *   - Propagates directory read errors explicitly (never treats errors as normal EOF)
 *   - Low thread I/O priority via THREAD_MODE_BACKGROUND_BEGIN
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#ifndef FILE_ATTRIBUTE_RECALL_ON_OPEN
#define FILE_ATTRIBUTE_RECALL_ON_OPEN 0x00040000U
#endif
#ifndef FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
#define FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS 0x00400000U
#endif
#ifndef IO_REPARSE_TAG_MOUNT_POINT
#define IO_REPARSE_TAG_MOUNT_POINT 0xA0000003U
#endif
#ifndef IO_REPARSE_TAG_SYMLINK
#define IO_REPARSE_TAG_SYMLINK 0xA000000CU
#endif
#ifndef IO_REPARSE_TAG_WOF
#define IO_REPARSE_TAG_WOF 0x80000017U
#endif
#ifndef IO_REPARSE_TAG_DEDUP
#define IO_REPARSE_TAG_DEDUP 0x80000013U
#endif

#define SWEEPWT_CLOUD_MASK (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)

/* Packed entry flags shared with Blood */
#define SWEEPWT_FLAG_DIR             1U
#define SWEEPWT_FLAG_REPARSE_LINK    2U
#define SWEEPWT_FLAG_REPARSE_MOUNT   4U
#define SWEEPWT_FLAG_CLOUD           8U
#define SWEEPWT_FLAG_FILE            16U
#define SWEEPWT_FLAG_NEED_COMPRESSED 32U
#define SWEEPWT_FLAG_IS_DOT_GIT      64U

#define SW_BLOOM_WORDS               262144U /* 2 MB atomic bitset (16,777,216 bits) */

/* Error codes for sweepwt_win_dir_open err_out */
#define SWEEPWT_ERR_OK        0
#define SWEEPWT_ERR_DENIED    1
#define SWEEPWT_ERR_VANISHED  2
#define SWEEPWT_ERR_REPARSE   3
#define SWEEPWT_ERR_OTHER     4

/* Minimal NT definitions */
typedef LONG NTSTATUS;
#define STATUS_SUCCESS              ((NTSTATUS)0x00000000L)
#define STATUS_BUFFER_OVERFLOW      ((NTSTATUS)0x80000005L)
#define STATUS_NO_MORE_FILES        ((NTSTATUS)0x80000006L)
#define STATUS_INVALID_INFO_CLASS   ((NTSTATUS)0xC0000003L)
#define STATUS_INVALID_PARAMETER    ((NTSTATUS)0xC000000DL)
#define STATUS_NO_SUCH_FILE         ((NTSTATUS)0xC000000FL)
#define STATUS_NOT_SUPPORTED        ((NTSTATUS)0xC00000BBL)

#define SW_OBJ_CASE_INSENSITIVE      0x00000040UL
#define SW_FILE_OPEN_FOR_BACKUP      0x00004000UL
#define SW_FILE_OPEN_REPARSE_POINT   0x00200000UL
#define SW_FILE_OPEN_NO_RECALL       0x00400000UL
#define SW_FILE_SYNCHRONOUS_IO_NONALERT 0x00000020UL
#define SW_FileStandardInformation   5U
#define SW_FileStatInformation       68U
#define SW_FileFullDirectoryInformation   2U
#define SW_FileIdFullDirectoryInformation 38U
#define SW_ThreadIoPriority          22U
#define SW_IoPriorityLow             1U
#define SW_IoPriorityNormal          2U
#define SW_RAW_BUF_SIZE              262144U

typedef struct _SW_UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
} SW_UNICODE_STRING;

typedef struct _SW_OBJECT_ATTRIBUTES {
    ULONG Length;
    HANDLE RootDirectory;
    SW_UNICODE_STRING *ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
} SW_OBJECT_ATTRIBUTES;

typedef struct _SW_IO_STATUS_BLOCK {
    union {
        NTSTATUS Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} SW_IO_STATUS_BLOCK;

typedef struct _SW_FILE_STANDARD_INFO {
    LARGE_INTEGER AllocationSize;
    LARGE_INTEGER EndOfFile;
    ULONG NumberOfLinks;
    BOOLEAN DeletePending;
    BOOLEAN Directory;
} SW_FILE_STANDARD_INFO;

typedef struct _SW_FILE_STAT_INFO {
    LARGE_INTEGER FileId;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER AllocationSize;
    LARGE_INTEGER EndOfFile;
    ULONG FileAttributes;
    ULONG ReparseTag;
    ULONG NumberOfLinks;
    ULONG EffectiveAccess;
} SW_FILE_STAT_INFO;

typedef struct _SW_FILE_ID_FULL_DIR_INFO {
    ULONG NextEntryOffset;
    ULONG FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG FileAttributes;
    ULONG FileNameLength;
    ULONG EaSize;
    LARGE_INTEGER FileId;
    WCHAR FileName[1];
} SW_FILE_ID_FULL_DIR_INFO;

typedef struct _SW_FILE_FULL_DIR_INFO {
    ULONG NextEntryOffset;
    ULONG FileIndex;
    LARGE_INTEGER CreationTime;
    LARGE_INTEGER LastAccessTime;
    LARGE_INTEGER LastWriteTime;
    LARGE_INTEGER ChangeTime;
    LARGE_INTEGER EndOfFile;
    LARGE_INTEGER AllocationSize;
    ULONG FileAttributes;
    ULONG FileNameLength;
    ULONG EaSize;
    WCHAR FileName[1];
} SW_FILE_FULL_DIR_INFO;

typedef NTSTATUS (NTAPI *PFN_NtQueryDirectoryFile)(
    HANDLE FileHandle,
    HANDLE Event,
    PVOID ApcRoutine,
    PVOID ApcContext,
    SW_IO_STATUS_BLOCK *IoStatusBlock,
    PVOID FileInformation,
    ULONG Length,
    ULONG FileInformationClass,
    BOOLEAN ReturnSingleEntry,
    PVOID FileName,
    BOOLEAN RestartScan
);

typedef NTSTATUS (NTAPI *PFN_NtOpenFile)(
    PHANDLE FileHandle,
    ACCESS_MASK DesiredAccess,
    SW_OBJECT_ATTRIBUTES *ObjectAttributes,
    SW_IO_STATUS_BLOCK *IoStatusBlock,
    ULONG ShareAccess,
    ULONG OpenOptions
);

typedef NTSTATUS (NTAPI *PFN_NtQueryInformationFile)(
    HANDLE FileHandle,
    SW_IO_STATUS_BLOCK *IoStatusBlock,
    PVOID FileInformation,
    ULONG Length,
    ULONG FileInformationClass
);

typedef NTSTATUS (NTAPI *PFN_NtClose)(HANDLE Handle);

typedef NTSTATUS (NTAPI *PFN_NtQueryInformationByName)(
    SW_OBJECT_ATTRIBUTES *ObjectAttributes,
    SW_IO_STATUS_BLOCK *IoStatusBlock,
    PVOID FileInformation,
    ULONG Length,
    ULONG FileInformationClass
);

typedef NTSTATUS (NTAPI *PFN_NtSetInformationThread)(
    HANDLE ThreadHandle,
    ULONG ThreadInformationClass,
    PVOID ThreadInformation,
    ULONG ThreadInformationLength
);

typedef struct {
    PFN_NtQueryDirectoryFile qdf;
    PFN_NtOpenFile open_file;
    PFN_NtQueryInformationFile qif;
    PFN_NtClose nt_close;
    PFN_NtQueryInformationByName qbn;
    PFN_NtSetInformationThread set_thread;
    int initialized;
} NtApi;

static NtApi g_nt = { NULL, NULL, NULL, NULL, NULL, NULL, 0 };

static const NtApi *get_nt_api(void) {
    if (!g_nt.initialized) {
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll != NULL) {
            g_nt.qdf = (PFN_NtQueryDirectoryFile)(void *)GetProcAddress(ntdll, "NtQueryDirectoryFile");
            g_nt.open_file = (PFN_NtOpenFile)(void *)GetProcAddress(ntdll, "NtOpenFile");
            g_nt.qif = (PFN_NtQueryInformationFile)(void *)GetProcAddress(ntdll, "NtQueryInformationFile");
            g_nt.nt_close = (PFN_NtClose)(void *)GetProcAddress(ntdll, "NtClose");
            g_nt.qbn = (PFN_NtQueryInformationByName)(void *)GetProcAddress(ntdll, "NtQueryInformationByName");
            g_nt.set_thread = (PFN_NtSetInformationThread)(void *)GetProcAddress(ntdll, "NtSetInformationThread");
        }
        g_nt.initialized = 1;
    }
    return &g_nt;
}

static int64_t filetime_to_unix_s(LARGE_INTEGER ft) {
    const int64_t EPOCH_DIFF = 116444736000000000LL;
    if (ft.QuadPart <= EPOCH_DIFF) {
        return 0;
    }
    return (ft.QuadPart - EPOCH_DIFF) / 10000000LL;
}

static int is_cloud_reparse_tag(ULONG tag) {
    return ((tag & 0xFFFF0FFFU) == 0x9000001AU);
}

static int is_drive_abs_wide(const wchar_t *p, size_t n) {
    if (n < 3) return 0;
    wchar_t c0 = p[0];
    int is_alpha = ((c0 >= L'A' && c0 <= L'Z') || (c0 >= L'a' && c0 <= L'z'));
    return is_alpha && p[1] == L':' && p[2] == L'\\';
}

/* Converts UTF-8 path to an extended-length UTF-16 path (\\?\...).
 * When `verbatim_abs` is non-zero and the path is already drive-absolute or UNC,
 * prepends \\?\ DIRECTLY without calling GetFullPathNameW so trailing dots,
 * trailing spaces, and reserved names (`x.`, `y `, `nul`) are preserved verbatim.
 */
static wchar_t *utf8_to_long_wide(const uint8_t *utf8, size_t len, int verbatim_abs, size_t *out_wchars) {
    if (utf8 == NULL || len == 0 || len > 32768) {
        return NULL;
    }
    int wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)len, NULL, 0);
    if (wlen <= 0) {
        return NULL;
    }
    wchar_t *raw = (wchar_t *)malloc(((size_t)wlen + 1) * sizeof(wchar_t));
    if (!raw) {
        return NULL;
    }
    MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8, (int)len, raw, wlen);
    raw[wlen] = L'\0';

    for (int i = 0; i < wlen; i++) {
        if (raw[i] == L'/') {
            raw[i] = L'\\';
        }
    }

    /* Already verbatim \\?\ */
    if (wlen >= 4 && raw[0] == L'\\' && raw[1] == L'\\' && raw[2] == L'?' && raw[3] == L'\\') {
        if (out_wchars) *out_wchars = (size_t)wlen;
        return raw;
    }

    if (verbatim_abs) {
        if (is_drive_abs_wide(raw, (size_t)wlen)) {
            size_t final_len = 4 + (size_t)wlen;
            wchar_t *prefixed = (wchar_t *)malloc((final_len + 1) * sizeof(wchar_t));
            if (!prefixed) { free(raw); return NULL; }
            memcpy(prefixed, L"\\\\?\\", 4 * sizeof(wchar_t));
            memcpy(prefixed + 4, raw, (size_t)wlen * sizeof(wchar_t));
            prefixed[final_len] = L'\0';
            free(raw);
            if (out_wchars) *out_wchars = final_len;
            return prefixed;
        }
        if (wlen >= 2 && raw[0] == L'\\' && raw[1] == L'\\') {
            size_t final_len = 8 + (size_t)(wlen - 2);
            wchar_t *prefixed = (wchar_t *)malloc((final_len + 1) * sizeof(wchar_t));
            if (!prefixed) { free(raw); return NULL; }
            memcpy(prefixed, L"\\\\?\\UNC\\", 8 * sizeof(wchar_t));
            memcpy(prefixed + 8, raw + 2, (size_t)(wlen - 2) * sizeof(wchar_t));
            prefixed[final_len] = L'\0';
            free(raw);
            if (out_wchars) *out_wchars = final_len;
            return prefixed;
        }
    }

    DWORD full_need = GetFullPathNameW(raw, 0, NULL, NULL);
    if (full_need == 0) {
        free(raw);
        return NULL;
    }
    wchar_t *full = (wchar_t *)malloc(((size_t)full_need + 16) * sizeof(wchar_t));
    if (!full) {
        free(raw);
        return NULL;
    }
    DWORD full_len = GetFullPathNameW(raw, full_need + 1, full, NULL);
    free(raw);
    if (full_len == 0) {
        free(full);
        return NULL;
    }

    wchar_t *prefixed = NULL;
    size_t final_len = 0;
    if (full_len >= 2 && full[0] == L'\\' && full[1] == L'\\') {
        final_len = 8 + (size_t)(full_len - 2);
        prefixed = (wchar_t *)malloc((final_len + 1) * sizeof(wchar_t));
        if (!prefixed) { free(full); return NULL; }
        memcpy(prefixed, L"\\\\?\\UNC\\", 8 * sizeof(wchar_t));
        memcpy(prefixed + 8, full + 2, (size_t)(full_len - 2) * sizeof(wchar_t));
        prefixed[final_len] = L'\0';
    } else {
        final_len = 4 + (size_t)full_len;
        prefixed = (wchar_t *)malloc((final_len + 1) * sizeof(wchar_t));
        if (!prefixed) { free(full); return NULL; }
        memcpy(prefixed, L"\\\\?\\", 4 * sizeof(wchar_t));
        memcpy(prefixed + 4, full, (size_t)full_len * sizeof(wchar_t));
        prefixed[final_len] = L'\0';
    }
    free(full);
    if (out_wchars) *out_wchars = final_len;
    return prefixed;
}

static void put_u64_le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (i * 8)) & 0xFFU);
    }
}

static void put_u32_le(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) {
        p[i] = (uint8_t)((v >> (i * 8)) & 0xFFU);
    }
}

/* Sets below-normal CPU priority so interactive desktop work stays responsive.
 * Note: Windows ThreadIoPriority < Normal (both IoPriorityVeryLow=0 from
 * THREAD_MODE_BACKGROUND_BEGIN and IoPriorityLow=1) causes Storport to starve
 * cold NTFS MFT reads by 6x-20x whenever any normal-priority app is active.
 */
int32_t sweepwt_set_low_io_prio(void) {
    return SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL) ? 0 : -1;
}

int32_t sweepwt_clear_low_io_prio(void) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL);
    return 0;
}

static inline void bloom_hashes(uint64_t fid, uint32_t *b1, uint32_t *b2) {
    uint64_t x = fid * 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    x = x ^ (x >> 31);
    *b1 = (uint32_t)(x & 0xFFFFFFU);
    *b2 = (uint32_t)((x >> 24) & 0xFFFFFFU);
}

uint64_t sweepwt_bloom_new(void) {
    uint64_t *mem = (uint64_t *)calloc(SW_BLOOM_WORDS, sizeof(uint64_t));
    return (uint64_t)(uintptr_t)mem;
}

void sweepwt_bloom_free(uint64_t handle) {
    if (handle != 0) {
        free((void *)(uintptr_t)handle);
    }
}

void sweepwt_bloom_set(uint64_t handle, uint64_t fid) {
    if (handle == 0 || fid == 0) return;
    volatile LONG64 *words = (volatile LONG64 *)(uintptr_t)handle;
    uint32_t b1, b2;
    bloom_hashes(fid, &b1, &b2);
    InterlockedOr64(&words[b1 >> 6], (LONG64)(1ULL << (b1 & 63U)));
    InterlockedOr64(&words[b2 >> 6], (LONG64)(1ULL << (b2 & 63U)));
}

static inline int bloom_test(uint64_t handle, uint64_t fid) {
    if (handle == 0 || fid == 0) return 0;
    const uint64_t *words = (const uint64_t *)(uintptr_t)handle;
    uint32_t b1, b2;
    bloom_hashes(fid, &b1, &b2);
    return (((words[b1 >> 6] >> (b1 & 63U)) & 1ULL) != 0) &&
           (((words[b2 >> 6] >> (b2 & 63U)) & 1ULL) != 0);
}

static inline int wname_eq_ci(const wchar_t *a, size_t n, const wchar_t *lit, size_t lit_len) {
    if (n != lit_len) return 0;
    for (size_t i = 0; i < n; i++) {
        wchar_t c = a[i];
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c + 32);
        if (c != lit[i]) return 0;
    }
    return 1;
}

static inline int wname_is_dot_git(const wchar_t *a, size_t n) {
    return wname_eq_ci(a, n, L".git", 4);
}

static inline int wname_skip_wt_build_dir(const wchar_t *a, size_t n) {
    switch (n) {
        case 4: return wname_eq_ci(a, n, L".git", 4) || wname_eq_ci(a, n, L"venv", 4);
        case 5: return wname_eq_ci(a, n, L".next", 5) || wname_eq_ci(a, n, L".venv", 5);
        case 6: return wname_eq_ci(a, n, L"target", 6) || wname_eq_ci(a, n, L".turbo", 6) || wname_eq_ci(a, n, L".blood", 6);
        case 11: return wname_eq_ci(a, n, L"__pycache__", 11);
        case 12: return wname_eq_ci(a, n, L"node_modules", 12);
        default: return 0;
    }
}

/* Resolves root path to a canonical display path (without \\?\ prefix unless needed),
 * validates it is a directory, and outputs its (VolumeSerialNumber, FileId) for root dedup.
 * Returns: 0=ok, 1=denied, 2=not found, 3=not a dir.
 */
int32_t sweepwt_win_resolve_root(
    const uint8_t *path_utf8,
    size_t len,
    uint8_t *out_utf8,
    size_t out_cap,
    uint64_t *written_out,
    uint64_t *vol_out,
    uint64_t *fid_out
) {
    if (written_out) *written_out = 0;
    if (vol_out) *vol_out = 0;
    if (fid_out) *fid_out = 0;

    size_t wlen = 0;
    wchar_t *wpath = utf8_to_long_wide(path_utf8, len, 0, &wlen);
    if (!wpath) {
        return 2;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(wpath);
        return (err == ERROR_ACCESS_DENIED) ? 1 : 2;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        free(wpath);
        return 3;
    }
    HANDLE h = CreateFileW(
        wpath,
        FILE_LIST_DIRECTORY | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,
        NULL
    );
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        free(wpath);
        return (err == ERROR_ACCESS_DENIED) ? 1 : 2;
    }
    BY_HANDLE_FILE_INFORMATION bhfi;
    if (GetFileInformationByHandle(h, &bhfi)) {
        if (vol_out) *vol_out = (uint64_t)bhfi.dwVolumeSerialNumber;
        if (fid_out) *fid_out = ((uint64_t)bhfi.nFileIndexHigh << 32) | (uint64_t)bhfi.nFileIndexLow;
    }

    /* Try to get canonical final path (follows root junction/subst/8.3 once for dedup). */
    wchar_t final_buf[1024];
    DWORD flen = GetFinalPathNameByHandleW(h, final_buf, 1024, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    const wchar_t *disp_w = wpath;
    size_t disp_wlen = wlen;
    if (flen > 0 && flen < 1024) {
        disp_w = final_buf;
        disp_wlen = (size_t)flen;
    }
    /* Strip leading \\?\ if drive-letter path, or \\?\UNC\ -> \\ for clean display path */
    wchar_t unc_tmp[1024];
    if (disp_wlen >= 8 && memcmp(disp_w, L"\\\\?\\UNC\\", 8 * sizeof(wchar_t)) == 0 && (disp_wlen - 6) < 1024) {
        unc_tmp[0] = L'\\';
        unc_tmp[1] = L'\\';
        memcpy(unc_tmp + 2, disp_w + 8, (disp_wlen - 8) * sizeof(wchar_t));
        disp_w = unc_tmp;
        disp_wlen = disp_wlen - 6;
    } else if (disp_wlen >= 7 && memcmp(disp_w, L"\\\\?\\", 4 * sizeof(wchar_t)) == 0 && is_drive_abs_wide(disp_w + 4, disp_wlen - 4)) {
        disp_w += 4;
        disp_wlen -= 4;
    }
    /* Strip trailing backslash unless drive root like C:\ */
    while (disp_wlen > 3 && disp_w[disp_wlen - 1] == L'\\') {
        disp_wlen--;
    }

    if (out_utf8 && out_cap > 0) {
        int u8 = WideCharToMultiByte(CP_UTF8, 0, disp_w, (int)disp_wlen, (char *)out_utf8, (int)out_cap, NULL, NULL);
        if (u8 > 0 && written_out) {
            *written_out = (uint64_t)u8;
        }
    }

    CloseHandle(h);
    free(wpath);
    return 0;
}

int32_t sweepwt_win_exists(const uint8_t *path_utf8, size_t len) {
    size_t wlen = 0;
    wchar_t *wpath = utf8_to_long_wide(path_utf8, len, 1, &wlen);
    if (!wpath) {
        return 0;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    free(wpath);
    return (attrs != INVALID_FILE_ATTRIBUTES) ? 1 : 0;
}

typedef struct {
    HANDLE dir_handle;
    wchar_t *dir_wpath;
    size_t dir_wlen;
    uint8_t *raw_buf;
    int owns_raw_buf;
    size_t raw_offset;
    int raw_has_data;
    int eof;
    int had_error;
    int first_query;
    int use_id_info;
} WinDirCursor;

static __declspec(thread) uint8_t tls_raw_buf[SW_RAW_BUF_SIZE];
static __declspec(thread) int tls_raw_buf_busy = 0;

uint64_t sweepwt_win_dir_open(const uint8_t *path_utf8, size_t len, uint64_t *vol_out, int32_t *err_out) {
    if (vol_out) *vol_out = 0;
    if (err_out) *err_out = SWEEPWT_ERR_OTHER;

    const NtApi *nt = get_nt_api();
    if (!nt->qdf) {
        return 0;
    }
    size_t wlen = 0;
    wchar_t *wpath = utf8_to_long_wide(path_utf8, len, 1, &wlen);
    if (!wpath) {
        if (err_out) *err_out = SWEEPWT_ERR_VANISHED;
        return 0;
    }

    HANDLE h = CreateFileW(
        wpath,
        FILE_LIST_DIRECTORY | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        NULL,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
        NULL
    );
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        free(wpath);
        if (err_out) {
            if (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION) {
                *err_out = SWEEPWT_ERR_DENIED;
            } else if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND || err == ERROR_DIRECTORY) {
                *err_out = SWEEPWT_ERR_VANISHED;
            } else {
                *err_out = SWEEPWT_ERR_OTHER;
            }
        }
        return 0;
    }

    BY_HANDLE_FILE_INFORMATION bhfi;
    if (GetFileInformationByHandle(h, &bhfi)) {
        if ((bhfi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
            CloseHandle(h);
            free(wpath);
            if (err_out) *err_out = SWEEPWT_ERR_REPARSE;
            return 0;
        }
        if ((bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            CloseHandle(h);
            free(wpath);
            if (err_out) *err_out = SWEEPWT_ERR_VANISHED;
            return 0;
        }
        if (vol_out) {
            *vol_out = (uint64_t)bhfi.dwVolumeSerialNumber;
        }
    }

    WinDirCursor *cur = (WinDirCursor *)calloc(1, sizeof(WinDirCursor));
    if (!cur) {
        CloseHandle(h);
        free(wpath);
        return 0;
    }
    if (!tls_raw_buf_busy) {
        tls_raw_buf_busy = 1;
        cur->raw_buf = tls_raw_buf;
        cur->owns_raw_buf = 0;
    } else {
        cur->raw_buf = (uint8_t *)malloc(SW_RAW_BUF_SIZE);
        cur->owns_raw_buf = 1;
        if (!cur->raw_buf) {
            CloseHandle(h);
            free(wpath);
            free(cur);
            return 0;
        }
    }
    cur->dir_handle = h;
    cur->dir_wpath = wpath;
    cur->dir_wlen = wlen;
    cur->first_query = 1;
    cur->use_id_info = 1;
    if (err_out) *err_out = SWEEPWT_ERR_OK;
    return (uint64_t)(uintptr_t)cur;
}

static uint64_t query_compressed_alloc(const WinDirCursor *cur, const wchar_t *name, size_t name_wchars, uint64_t fallback) {
    int need_sep = (cur->dir_wlen > 0 && cur->dir_wpath[cur->dir_wlen - 1] != L'\\') ? 1 : 0;
    size_t total = cur->dir_wlen + (size_t)need_sep + name_wchars;
    wchar_t stack_buf[512];
    wchar_t *buf = (total < 512) ? stack_buf : (wchar_t *)malloc((total + 1) * sizeof(wchar_t));
    if (!buf) {
        return fallback;
    }
    memcpy(buf, cur->dir_wpath, cur->dir_wlen * sizeof(wchar_t));
    size_t pos = cur->dir_wlen;
    if (need_sep) {
        buf[pos++] = L'\\';
    }
    memcpy(buf + pos, name, name_wchars * sizeof(wchar_t));
    buf[total] = L'\0';

    DWORD hi = 0;
    SetLastError(0);
    DWORD lo = GetCompressedFileSizeW(buf, &hi);
    DWORD err = GetLastError();
    if (buf != stack_buf) {
        free(buf);
    }
    if (lo == INVALID_FILE_SIZE && err != NO_ERROR) {
        return fallback;
    }
    return ((uint64_t)hi << 32) | (uint64_t)lo;
}

/* Queries fresh EndOfFile, AllocationSize, and exact NumberOfLinks relative to the open
 * directory handle. Prefers single-syscall NtQueryInformationByName(FileStatInformation)
 * (Windows 10 1709+, ~2.3x faster than NtOpenFile+NtQueryInformationFile+NtClose) with
 * fallback to relative NtOpenFile(FILE_READ_ATTRIBUTES) + FileStandardInformation.
 * Never reads file data, works on trailing dot/space/reserved names, and refreshes stale
 * hard-link sizes.
 */
static void query_file_standard_rel(
    const NtApi *nt,
    HANDLE dir_handle,
    const wchar_t *wname,
    ULONG name_bytes,
    uint64_t *logical_io,
    uint64_t *alloc_io,
    uint64_t *nlink_out
) {
    *nlink_out = 1;
    if (name_bytes == 0 || name_bytes > 65534) {
        return;
    }
    SW_UNICODE_STRING uname;
    uname.Length = (USHORT)name_bytes;
    uname.MaximumLength = (USHORT)name_bytes;
    uname.Buffer = (PWSTR)wname;

    SW_OBJECT_ATTRIBUTES oa;
    memset(&oa, 0, sizeof(oa));
    oa.Length = (ULONG)sizeof(oa);
    oa.RootDirectory = dir_handle;
    oa.ObjectName = &uname;
    oa.Attributes = SW_OBJ_CASE_INSENSITIVE;

    SW_IO_STATUS_BLOCK iosb;
    if (nt->qbn) {
        SW_FILE_STAT_INFO stinfo;
        memset(&iosb, 0, sizeof(iosb));
        NTSTATUS st = nt->qbn(&oa, &iosb, &stinfo, (ULONG)sizeof(stinfo), SW_FileStatInformation);
        if (st == STATUS_SUCCESS) {
            if (stinfo.EndOfFile.QuadPart >= 0) {
                *logical_io = (uint64_t)stinfo.EndOfFile.QuadPart;
            }
            if (stinfo.AllocationSize.QuadPart >= 0) {
                *alloc_io = (uint64_t)stinfo.AllocationSize.QuadPart;
            }
            *nlink_out = (stinfo.NumberOfLinks > 0) ? (uint64_t)stinfo.NumberOfLinks : 1ULL;
            return;
        }
        if (st != STATUS_INVALID_INFO_CLASS && st != STATUS_NOT_SUPPORTED && st != STATUS_INVALID_PARAMETER) {
            return;
        }
    }

    if (!nt->open_file || !nt->qif || !nt->nt_close) {
        return;
    }
    HANDLE fh = NULL;
    memset(&iosb, 0, sizeof(iosb));
    NTSTATUS st = nt->open_file(
        &fh,
        FILE_READ_ATTRIBUTES,
        &oa,
        &iosb,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        SW_FILE_OPEN_REPARSE_POINT | SW_FILE_OPEN_FOR_BACKUP | SW_FILE_OPEN_NO_RECALL
    );
    if (st != STATUS_SUCCESS || fh == NULL) {
        return;
    }
    SW_FILE_STANDARD_INFO fsi;
    memset(&fsi, 0, sizeof(fsi));
    memset(&iosb, 0, sizeof(iosb));
    st = nt->qif(fh, &iosb, &fsi, (ULONG)sizeof(fsi), SW_FileStandardInformation);
    nt->nt_close(fh);
    if (st == STATUS_SUCCESS) {
        if (fsi.EndOfFile.QuadPart >= 0) {
            *logical_io = (uint64_t)fsi.EndOfFile.QuadPart;
        }
        if (fsi.AllocationSize.QuadPart >= 0) {
            *alloc_io = (uint64_t)fsi.AllocationSize.QuadPart;
        }
        *nlink_out = (fsi.NumberOfLinks > 0) ? (uint64_t)fsi.NumberOfLinks : 1ULL;
    }
}

/* Queries fresh EndOfFile, AllocationSize, NumberOfLinks (and optional compressed size)
 * for one child of an open WinDirCursor. Called selectively from Blood only when `file_id`
 * was not already seen as a hard link, cutting syscalls dramatically on pnpm trees.
 */
int32_t sweepwt_win_stat_child(
    uint64_t handle_val,
    const uint8_t *name_utf8,
    size_t name_len,
    uint32_t need_compressed,
    uint64_t *logical_io,
    uint64_t *alloc_io,
    uint64_t *nlink_out
) {
    if (nlink_out) *nlink_out = 1;
    if (handle_val == 0 || name_utf8 == NULL || name_len == 0) {
        return -1;
    }
    const WinDirCursor *cur = (const WinDirCursor *)(uintptr_t)handle_val;
    const NtApi *nt = get_nt_api();

    wchar_t wstack[512];
    wchar_t *wheap = NULL;
    const wchar_t *wname = wstack;
    int wlen = 0;

    if (name_len <= 512) {
        int all_ascii = 1;
        for (size_t i = 0; i < name_len; i++) {
            uint8_t b = name_utf8[i];
            if (b >= 0x80U) {
                all_ascii = 0;
                break;
            }
            wstack[i] = (wchar_t)b;
        }
        if (all_ascii) {
            wlen = (int)name_len;
        }
    }
    if (wlen == 0) {
        wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)name_utf8, (int)name_len, wstack, 512);
        if (wlen <= 0) {
            int need = MultiByteToWideChar(CP_UTF8, 0, (const char *)name_utf8, (int)name_len, NULL, 0);
            if (need <= 0 || need > 32767) return -1;
            wheap = (wchar_t *)malloc((size_t)need * sizeof(wchar_t));
            if (!wheap) return -1;
            wlen = MultiByteToWideChar(CP_UTF8, 0, (const char *)name_utf8, (int)name_len, wheap, need);
            wname = wheap;
        }
    }
    if (wlen > 0) {
        uint64_t log_v = logical_io ? *logical_io : 0;
        uint64_t alloc_v = alloc_io ? *alloc_io : 0;
        uint64_t nl = 1;
        query_file_standard_rel(nt, cur->dir_handle, wname, (ULONG)((size_t)wlen * sizeof(wchar_t)), &log_v, &alloc_v, &nl);
        if (need_compressed) {
            alloc_v = query_compressed_alloc(cur, wname, (size_t)wlen, alloc_v);
        }
        if (logical_io) *logical_io = log_v;
        if (alloc_io) *alloc_io = alloc_v;
        if (nlink_out) *nlink_out = nl;
    }
    if (wheap) free(wheap);
    return 0;
}

/* Record layout (40-byte header + UTF-8 name; NO per-file NtOpenFile inside read_chunk!):
 *   0..8   u64 file_id
 *   8..16  u64 logical_size
 *  16..24  u64 alloc_size
 *  24..32  i64 last_written_s  (LastWriteTime ONLY — never LastAccessTime)
 *  32..36  u32 flags
 *  36..40  u32 name_len
 *  40..    u8[name_len] name_utf8
 * Returns: 1 = wrote records, 0 = clean EOF, -1 = read error (not clean EOF!).
 */
int32_t sweepwt_win_dir_read_chunk(uint64_t handle_val, uint8_t *out, size_t cap, uint64_t *written_out) {
    if (written_out) *written_out = 0;
    if (handle_val == 0 || out == NULL || cap < 512) {
        return -1;
    }
    WinDirCursor *cur = (WinDirCursor *)(uintptr_t)handle_val;
    const NtApi *nt = get_nt_api();
    if (!nt->qdf) {
        return -1;
    }

    size_t out_pos = 0;
    for (;;) {
        if (!cur->raw_has_data) {
            if (cur->eof) {
                break;
            }
            SW_IO_STATUS_BLOCK iosb;
            memset(&iosb, 0, sizeof(iosb));
            ULONG info_class = cur->use_id_info ? SW_FileIdFullDirectoryInformation : SW_FileFullDirectoryInformation;
            NTSTATUS st = nt->qdf(
                cur->dir_handle,
                NULL,
                NULL,
                NULL,
                &iosb,
                cur->raw_buf,
                SW_RAW_BUF_SIZE,
                info_class,
                FALSE,
                NULL,
                cur->first_query ? TRUE : FALSE
            );
            if (cur->first_query && cur->use_id_info &&
                (st == STATUS_INVALID_INFO_CLASS || st == STATUS_NOT_SUPPORTED || st == STATUS_INVALID_PARAMETER)) {
                cur->use_id_info = 0;
                memset(&iosb, 0, sizeof(iosb));
                st = nt->qdf(
                    cur->dir_handle,
                    NULL,
                    NULL,
                    NULL,
                    &iosb,
                    cur->raw_buf,
                    SW_RAW_BUF_SIZE,
                    SW_FileFullDirectoryInformation,
                    FALSE,
                    NULL,
                    TRUE
                );
            }
            cur->first_query = 0;
            if (st == STATUS_NO_MORE_FILES || st == STATUS_NO_SUCH_FILE) {
                cur->eof = 1;
                break;
            }
            if (st != STATUS_SUCCESS && st != STATUS_BUFFER_OVERFLOW) {
                /* Directory read error: record error rather than treating as clean EOF. */
                cur->had_error = 1;
                cur->eof = 1;
                break;
            }
            if (iosb.Information == 0) {
                cur->eof = 1;
                break;
            }
            cur->raw_offset = 0;
            cur->raw_has_data = 1;
        }

        const uint8_t *rec_ptr = cur->raw_buf + cur->raw_offset;
        ULONG next_off = 0;
        LARGE_INTEGER last_write, last_access, eof_size, alloc_size;
        ULONG attrs = 0;
        ULONG name_bytes = 0;
        ULONG ea_size = 0;
        uint64_t file_id = 0;
        const wchar_t *wname = NULL;

        if (cur->use_id_info) {
            const SW_FILE_ID_FULL_DIR_INFO *info = (const SW_FILE_ID_FULL_DIR_INFO *)rec_ptr;
            next_off = info->NextEntryOffset;
            last_access = info->LastAccessTime;
            last_write = info->LastWriteTime;
            eof_size = info->EndOfFile;
            alloc_size = info->AllocationSize;
            attrs = info->FileAttributes;
            name_bytes = info->FileNameLength;
            ea_size = info->EaSize;
            file_id = (uint64_t)info->FileId.QuadPart;
            wname = info->FileName;
        } else {
            const SW_FILE_FULL_DIR_INFO *info = (const SW_FILE_FULL_DIR_INFO *)rec_ptr;
            next_off = info->NextEntryOffset;
            last_access = info->LastAccessTime;
            last_write = info->LastWriteTime;
            eof_size = info->EndOfFile;
            alloc_size = info->AllocationSize;
            attrs = info->FileAttributes;
            name_bytes = info->FileNameLength;
            ea_size = info->EaSize;
            file_id = 0;
            wname = info->FileName;
        }

        size_t name_wchars = (size_t)(name_bytes / 2U);
        int is_dot = (name_wchars == 1 && wname[0] == L'.') ||
                     (name_wchars == 2 && wname[0] == L'.' && wname[1] == L'.');
        if (!is_dot && name_wchars > 0) {
            char utf8_stack[1024];
            char *u8_heap = NULL;
            const char *u8_src = utf8_stack;
            int u8_len = 0;
            if (name_wchars <= sizeof(utf8_stack)) {
                int all_ascii = 1;
                for (size_t i = 0; i < name_wchars; i++) {
                    wchar_t wc = wname[i];
                    if (wc >= 0x80U) {
                        all_ascii = 0;
                        break;
                    }
                    utf8_stack[i] = (char)wc;
                }
                if (all_ascii) {
                    u8_len = (int)name_wchars;
                }
            }
            if (u8_len == 0) {
                u8_len = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, utf8_stack, (int)sizeof(utf8_stack), NULL, NULL);
            }
            if (u8_len <= 0) {
                int need = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, NULL, 0, NULL, NULL);
                if (need > 0 && need < 65536) {
                    u8_heap = (char *)malloc((size_t)need);
                    if (u8_heap) {
                        u8_len = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, u8_heap, need, NULL, NULL);
                        u8_src = u8_heap;
                    }
                }
            }
            if (u8_len > 0) {
                size_t rec_size = 40U + (size_t)u8_len;
                if (out_pos + rec_size > cap) {
                    if (u8_heap) free(u8_heap);
                    if (out_pos == 0) {
                        cur->had_error = 1;
                    } else {
                        break;
                    }
                } else {
                    uint32_t flags = 0;
                    uint64_t logical = (eof_size.QuadPart > 0) ? (uint64_t)eof_size.QuadPart : 0ULL;
                    uint64_t alloc = (alloc_size.QuadPart > 0) ? (uint64_t)alloc_size.QuadPart : 0ULL;
                    /* Use LastWriteTime ONLY — never LastAccessTime (which scanners/AV update). */
                    int64_t last_written = filetime_to_unix_s(last_write);
                    (void)last_access;

                    int is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    int is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                    int is_cloud = (attrs & SWEEPWT_CLOUD_MASK) != 0;
                    int cloud_tag = is_reparse && is_cloud_reparse_tag(ea_size);
                    int wof_or_dedup = is_reparse && (ea_size == IO_REPARSE_TAG_WOF || ea_size == IO_REPARSE_TAG_DEDUP);

                    if (is_dir) {
                        if (is_cloud) {
                            flags = SWEEPWT_FLAG_CLOUD;
                            alloc = 0;
                        } else if (is_reparse) {
                            if (ea_size == IO_REPARSE_TAG_MOUNT_POINT) {
                                flags = SWEEPWT_FLAG_REPARSE_MOUNT;
                            } else {
                                flags = SWEEPWT_FLAG_REPARSE_LINK;
                            }
                        } else {
                            flags = SWEEPWT_FLAG_DIR;
                        }
                    } else {
                        if (is_reparse && !cloud_tag && !wof_or_dedup) {
                            flags = SWEEPWT_FLAG_REPARSE_LINK;
                        } else if (is_cloud) {
                            flags = SWEEPWT_FLAG_FILE | SWEEPWT_FLAG_CLOUD;
                            alloc = 0;
                        } else {
                            flags = SWEEPWT_FLAG_FILE;
                            if ((attrs & (FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED)) != 0 || wof_or_dedup) {
                                flags |= SWEEPWT_FLAG_NEED_COMPRESSED;
                            }
                        }
                    }

                    uint8_t *dst = out + out_pos;
                    put_u64_le(dst + 0, file_id);
                    put_u64_le(dst + 8, logical);
                    put_u64_le(dst + 16, alloc);
                    put_u64_le(dst + 24, (uint64_t)last_written);
                    put_u32_le(dst + 32, flags);
                    put_u32_le(dst + 36, (uint32_t)u8_len);
                    memcpy(dst + 40, u8_src, (size_t)u8_len);
                    out_pos += rec_size;
                }
            } else {
                cur->had_error = 1;
            }
            if (u8_heap) free(u8_heap);
        }

        if (next_off == 0) {
            cur->raw_has_data = 0;
            cur->raw_offset = 0;
        } else {
            cur->raw_offset += (size_t)next_off;
        }
    }

    if (written_out) *written_out = (uint64_t)out_pos;
    if (out_pos > 0) {
        return 1;
    }
    return cur->had_error ? -1 : 0;
}

void sweepwt_win_dir_close(uint64_t handle_val) {
    if (handle_val == 0) {
        return;
    }
    WinDirCursor *cur = (WinDirCursor *)(uintptr_t)handle_val;
    if (cur->dir_handle != INVALID_HANDLE_VALUE && cur->dir_handle != NULL) {
        CloseHandle(cur->dir_handle);
    }
    free(cur->dir_wpath);
    if (cur->owns_raw_buf) {
        free(cur->raw_buf);
    } else {
        tls_raw_buf_busy = 0;
    }
    free(cur);
}

/* High-speed chunk reader with inline NtQueryInformationByName + 2 MB lock-free Bloom filter
 * for hard-link dedup. Record layout (48-byte header + optional UTF-8 name):
 *   0..8   u64 file_id
 *   8..16  u64 logical
 *  16..24  u64 alloc
 *  24..32  i64 last_written_s
 *  32..40  u64 nlink   (0 = Bloom hit -> verify in HardlinkTable; >=1 = exact nlink from C)
 *  40..44  u32 flags
 *  44..48  u32 name_len (0 when skip_file_names=1 and file was already statted in C)
 *  48..    u8[name_len] name_utf8
 */
int32_t sweepwt_win_dir_read_chunk_ex(
    uint64_t handle_val,
    uint8_t *out,
    size_t cap,
    uint64_t *written_out,
    uint64_t bloom_handle,
    uint32_t stat_files,
    uint32_t skip_file_names
) {
    if (written_out) *written_out = 0;
    if (handle_val == 0 || out == NULL || cap < 512) {
        return -1;
    }
    WinDirCursor *cur = (WinDirCursor *)(uintptr_t)handle_val;
    const NtApi *nt = get_nt_api();
    if (!nt->qdf) {
        return -1;
    }

    size_t out_pos = 0;
    for (;;) {
        if (!cur->raw_has_data) {
            if (cur->eof) {
                break;
            }
            SW_IO_STATUS_BLOCK iosb;
            memset(&iosb, 0, sizeof(iosb));
            ULONG info_class = cur->use_id_info ? SW_FileIdFullDirectoryInformation : SW_FileFullDirectoryInformation;
            NTSTATUS st = nt->qdf(
                cur->dir_handle, NULL, NULL, NULL, &iosb,
                cur->raw_buf, SW_RAW_BUF_SIZE, info_class,
                FALSE, NULL, cur->first_query ? TRUE : FALSE
            );
            if (cur->first_query && cur->use_id_info &&
                (st == STATUS_INVALID_INFO_CLASS || st == STATUS_NOT_SUPPORTED || st == STATUS_INVALID_PARAMETER)) {
                cur->use_id_info = 0;
                memset(&iosb, 0, sizeof(iosb));
                st = nt->qdf(
                    cur->dir_handle, NULL, NULL, NULL, &iosb,
                    cur->raw_buf, SW_RAW_BUF_SIZE, SW_FileFullDirectoryInformation,
                    FALSE, NULL, TRUE
                );
            }
            cur->first_query = 0;
            if (st == STATUS_NO_MORE_FILES || st == STATUS_NO_SUCH_FILE) {
                cur->eof = 1;
                break;
            }
            if (st != STATUS_SUCCESS && st != STATUS_BUFFER_OVERFLOW) {
                cur->had_error = 1;
                cur->eof = 1;
                break;
            }
            if (iosb.Information == 0) {
                cur->eof = 1;
                break;
            }
            cur->raw_has_data = 1;
            cur->raw_offset = 0;
        }

        const uint8_t *rec_ptr = cur->raw_buf + cur->raw_offset;
        ULONG next_off = 0;
        LARGE_INTEGER last_write;
        LARGE_INTEGER eof_size;
        LARGE_INTEGER alloc_size;
        ULONG attrs = 0;
        ULONG name_bytes = 0;
        ULONG ea_size = 0;
        uint64_t file_id = 0;
        const wchar_t *wname = NULL;

        if (cur->use_id_info) {
            const SW_FILE_ID_FULL_DIR_INFO *info = (const SW_FILE_ID_FULL_DIR_INFO *)rec_ptr;
            next_off = info->NextEntryOffset;
            last_write = info->LastWriteTime;
            eof_size = info->EndOfFile;
            alloc_size = info->AllocationSize;
            attrs = info->FileAttributes;
            name_bytes = info->FileNameLength;
            ea_size = info->EaSize;
            file_id = (uint64_t)info->FileId.QuadPart;
            wname = info->FileName;
        } else {
            const SW_FILE_FULL_DIR_INFO *info = (const SW_FILE_FULL_DIR_INFO *)rec_ptr;
            next_off = info->NextEntryOffset;
            last_write = info->LastWriteTime;
            eof_size = info->EndOfFile;
            alloc_size = info->AllocationSize;
            attrs = info->FileAttributes;
            name_bytes = info->FileNameLength;
            ea_size = info->EaSize;
            file_id = 0;
            wname = info->FileName;
        }

        size_t name_wchars = (size_t)(name_bytes / 2U);
        int is_dot = (name_wchars == 1 && wname[0] == L'.') ||
                     (name_wchars == 2 && wname[0] == L'.' && wname[1] == L'.');
        if (!is_dot && name_wchars > 0) {
            uint32_t flags = 0;
            uint64_t logical = (eof_size.QuadPart > 0) ? (uint64_t)eof_size.QuadPart : 0ULL;
            uint64_t alloc = (alloc_size.QuadPart > 0) ? (uint64_t)alloc_size.QuadPart : 0ULL;
            int64_t last_written = filetime_to_unix_s(last_write);
            uint64_t nlink = 1;

            int is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            int is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            int is_cloud = (attrs & SWEEPWT_CLOUD_MASK) != 0;
            int cloud_tag = is_reparse && is_cloud_reparse_tag(ea_size);
            int wof_or_dedup = is_reparse && (ea_size == IO_REPARSE_TAG_WOF || ea_size == IO_REPARSE_TAG_DEDUP);
            int need_comp = 0;

            if (wname_is_dot_git(wname, name_wchars)) {
                flags |= SWEEPWT_FLAG_IS_DOT_GIT;
            }

            if (is_dir) {
                if (is_cloud) {
                    flags |= SWEEPWT_FLAG_CLOUD;
                    alloc = 0;
                } else if (is_reparse) {
                    flags |= (ea_size == IO_REPARSE_TAG_MOUNT_POINT) ? SWEEPWT_FLAG_REPARSE_MOUNT : SWEEPWT_FLAG_REPARSE_LINK;
                } else {
                    flags |= SWEEPWT_FLAG_DIR;
                }
            } else {
                if (is_reparse && !cloud_tag && !wof_or_dedup) {
                    flags |= SWEEPWT_FLAG_REPARSE_LINK;
                } else if (is_cloud) {
                    flags |= SWEEPWT_FLAG_FILE | SWEEPWT_FLAG_CLOUD;
                    alloc = 0;
                } else {
                    flags |= SWEEPWT_FLAG_FILE;
                    if ((attrs & (FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED)) != 0 || wof_or_dedup) {
                        flags |= SWEEPWT_FLAG_NEED_COMPRESSED;
                        need_comp = 1;
                    }
                    int valid_fid = (file_id != 0 && file_id != 0xFFFFFFFFFFFFFFFFULL);
                    if (valid_fid && bloom_test(bloom_handle, file_id)) {
                        /* Likely already a known hard link: let Blood check HardlinkTable first! */
                        nlink = 0;
                    } else if (stat_files || need_comp) {
                        query_file_standard_rel(nt, cur->dir_handle, wname, name_bytes, &logical, &alloc, &nlink);
                        if (need_comp) {
                            alloc = query_compressed_alloc(cur, wname, name_wchars, alloc);
                        }
                    }
                }
            }

            int emit_name = is_dir || !skip_file_names || (nlink == 0);
            char utf8_stack[1024];
            char *u8_heap = NULL;
            const char *u8_src = utf8_stack;
            int u8_len = 0;

            if (emit_name) {
                if (name_wchars <= sizeof(utf8_stack)) {
                    int all_ascii = 1;
                    for (size_t i = 0; i < name_wchars; i++) {
                        wchar_t wc = wname[i];
                        if (wc >= 0x80U) { all_ascii = 0; break; }
                        utf8_stack[i] = (char)wc;
                    }
                    if (all_ascii) u8_len = (int)name_wchars;
                }
                if (u8_len == 0) {
                    u8_len = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, utf8_stack, (int)sizeof(utf8_stack), NULL, NULL);
                    if (u8_len <= 0) {
                        int need = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, NULL, 0, NULL, NULL);
                        if (need > 0 && need < 65536) {
                            u8_heap = (char *)malloc((size_t)need);
                            if (u8_heap) {
                                u8_len = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, u8_heap, need, NULL, NULL);
                                u8_src = u8_heap;
                            }
                        }
                    }
                }
                if (u8_len <= 0) {
                    cur->had_error = 1;
                    if (u8_heap) free(u8_heap);
                    if (next_off == 0) { cur->raw_has_data = 0; cur->raw_offset = 0; }
                    else { cur->raw_offset += (size_t)next_off; }
                    continue;
                }
            }

            size_t rec_size = 48U + (size_t)u8_len;
            if (out_pos + rec_size > cap) {
                if (u8_heap) free(u8_heap);
                if (out_pos == 0) {
                    cur->had_error = 1;
                } else {
                    break;
                }
            } else {
                uint8_t *dst = out + out_pos;
                put_u64_le(dst + 0, file_id);
                put_u64_le(dst + 8, logical);
                put_u64_le(dst + 16, alloc);
                put_u64_le(dst + 24, (uint64_t)last_written);
                put_u64_le(dst + 32, nlink);
                put_u32_le(dst + 40, flags);
                put_u32_le(dst + 44, (uint32_t)u8_len);
                if (u8_len > 0) {
                    memcpy(dst + 48, u8_src, (size_t)u8_len);
                }
                out_pos += rec_size;
                if (u8_heap) free(u8_heap);
            }
        }

        if (next_off == 0) {
            cur->raw_has_data = 0;
            cur->raw_offset = 0;
        } else {
            cur->raw_offset += (size_t)next_off;
        }
    }

    if (written_out) *written_out = (uint64_t)out_pos;
    if (out_pos > 0) return 1;
    return cur->had_error ? -1 : 0;
}

/* Ultra-fast directory reader for `sweepwt worktrees` discovery on Windows:
 * processes all files and build-dir skips directly on UTF-16 in C, updating
 * `has_git_io` (0=none, 1=.git file, 2=.git dir) and `max_written_io`, and
 * emits ONLY non-skipped subdirectory UTF-8 names (`u32 len + u8[len]`).
 */
int32_t sweepwt_win_dir_read_wt(
    uint64_t handle_val,
    uint8_t *out,
    size_t cap,
    uint64_t *written_out,
    uint32_t *has_git_io,
    int64_t *max_written_io
) {
    if (written_out) *written_out = 0;
    if (handle_val == 0 || out == NULL || cap < 512) return -1;
    WinDirCursor *cur = (WinDirCursor *)(uintptr_t)handle_val;
    const NtApi *nt = get_nt_api();
    if (!nt->qdf) return -1;

    uint32_t has_git = has_git_io ? *has_git_io : 0;
    int64_t max_w = max_written_io ? *max_written_io : 0;
    size_t out_pos = 0;

    for (;;) {
        if (!cur->raw_has_data) {
            if (cur->eof) break;
            SW_IO_STATUS_BLOCK iosb;
            memset(&iosb, 0, sizeof(iosb));
            ULONG info_class = cur->use_id_info ? SW_FileIdFullDirectoryInformation : SW_FileFullDirectoryInformation;
            NTSTATUS st = nt->qdf(
                cur->dir_handle, NULL, NULL, NULL, &iosb,
                cur->raw_buf, SW_RAW_BUF_SIZE, info_class,
                FALSE, NULL, cur->first_query ? TRUE : FALSE
            );
            if (cur->first_query && cur->use_id_info &&
                (st == STATUS_INVALID_INFO_CLASS || st == STATUS_NOT_SUPPORTED || st == STATUS_INVALID_PARAMETER)) {
                cur->use_id_info = 0;
                memset(&iosb, 0, sizeof(iosb));
                st = nt->qdf(
                    cur->dir_handle, NULL, NULL, NULL, &iosb,
                    cur->raw_buf, SW_RAW_BUF_SIZE, SW_FileFullDirectoryInformation,
                    FALSE, NULL, TRUE
                );
            }
            cur->first_query = 0;
            if (st == STATUS_NO_MORE_FILES || st == STATUS_NO_SUCH_FILE) { cur->eof = 1; break; }
            if (st != STATUS_SUCCESS && st != STATUS_BUFFER_OVERFLOW) { cur->had_error = 1; cur->eof = 1; break; }
            if (iosb.Information == 0) { cur->eof = 1; break; }
            cur->raw_has_data = 1;
            cur->raw_offset = 0;
        }

        const uint8_t *rec_ptr = cur->raw_buf + cur->raw_offset;
        ULONG next_off = 0;
        LARGE_INTEGER last_write;
        ULONG attrs = 0;
        ULONG name_bytes = 0;
        const wchar_t *wname = NULL;

        if (cur->use_id_info) {
            const SW_FILE_ID_FULL_DIR_INFO *info = (const SW_FILE_ID_FULL_DIR_INFO *)rec_ptr;
            next_off = info->NextEntryOffset;
            last_write = info->LastWriteTime;
            attrs = info->FileAttributes;
            name_bytes = info->FileNameLength;
            wname = info->FileName;
        } else {
            const SW_FILE_FULL_DIR_INFO *info = (const SW_FILE_FULL_DIR_INFO *)rec_ptr;
            next_off = info->NextEntryOffset;
            last_write = info->LastWriteTime;
            attrs = info->FileAttributes;
            name_bytes = info->FileNameLength;
            wname = info->FileName;
        }

        size_t name_wchars = (size_t)(name_bytes / 2U);
        int is_dot = (name_wchars == 1 && wname[0] == L'.') ||
                     (name_wchars == 2 && wname[0] == L'.' && wname[1] == L'.');
        if (!is_dot && name_wchars > 0) {
            int is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
            int is_cloud = (attrs & SWEEPWT_CLOUD_MASK) != 0;
            if (!is_reparse && !is_cloud) {
                int is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                if (wname_is_dot_git(wname, name_wchars)) {
                    has_git = is_dir ? 2U : 1U;
                } else {
                    int64_t ws = filetime_to_unix_s(last_write);
                    if (ws > max_w) max_w = ws;
                    if (is_dir && !wname_skip_wt_build_dir(wname, name_wchars)) {
                        char utf8_stack[1024];
                        char *u8_heap = NULL;
                        const char *u8_src = utf8_stack;
                        int u8_len = 0;
                        if (name_wchars <= sizeof(utf8_stack)) {
                            int all_ascii = 1;
                            for (size_t i = 0; i < name_wchars; i++) {
                                wchar_t wc = wname[i];
                                if (wc >= 0x80U) { all_ascii = 0; break; }
                                utf8_stack[i] = (char)wc;
                            }
                            if (all_ascii) u8_len = (int)name_wchars;
                        }
                        if (u8_len == 0) {
                            u8_len = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, utf8_stack, (int)sizeof(utf8_stack), NULL, NULL);
                            if (u8_len <= 0) {
                                int need = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, NULL, 0, NULL, NULL);
                                if (need > 0 && need < 65536) {
                                    u8_heap = (char *)malloc((size_t)need);
                                    if (u8_heap) {
                                        u8_len = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, u8_heap, need, NULL, NULL);
                                        u8_src = u8_heap;
                                    }
                                }
                            }
                        }
                        if (u8_len > 0) {
                            size_t rec_size = 4U + (size_t)u8_len;
                            if (out_pos + rec_size > cap) {
                                if (u8_heap) free(u8_heap);
                                if (out_pos > 0) break;
                                cur->had_error = 1;
                            } else {
                                put_u32_le(out + out_pos, (uint32_t)u8_len);
                                memcpy(out + out_pos + 4, u8_src, (size_t)u8_len);
                                out_pos += rec_size;
                                if (u8_heap) free(u8_heap);
                            }
                        } else if (u8_heap) {
                            free(u8_heap);
                        }
                    }
                }
            }
        }

        if (next_off == 0) { cur->raw_has_data = 0; cur->raw_offset = 0; }
        else { cur->raw_offset += (size_t)next_off; }
    }

    if (has_git_io) *has_git_io = has_git;
    if (max_written_io) *max_written_io = max_w;
    if (written_out) *written_out = (uint64_t)out_pos;
    if (out_pos > 0) return 1;
    return cur->had_error ? -1 : 0;
}
