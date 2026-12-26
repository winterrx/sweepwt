/* Strictly read-only Windows platform scanner helpers for sweepwt.
 *
 * Uses NtQueryDirectoryFile(FileIdFullDirectoryInformation) so regular files are
 * NEVER opened during `scan`. Handles:
 *   - extended-length paths (> 260 chars via \\?\ / \\?\UNC\)
 *   - NTFS junctions, symlinks, and volume mount points (never followed)
 *   - OneDrive / cloud placeholders (never hydrated or opened; allocated=0)
 *   - sparse and compressed files (exact allocated bytes via GetCompressedFileSizeW)
 *   - hardlink identity via (VolumeSerialNumber, FileId)
 *   - low thread I/O priority via THREAD_MODE_BACKGROUND_BEGIN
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

#define SWEEPWT_CLOUD_MASK (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)

/* Packed entry flags shared with Blood */
#define SWEEPWT_FLAG_DIR           1U
#define SWEEPWT_FLAG_REPARSE_LINK  2U
#define SWEEPWT_FLAG_REPARSE_MOUNT 4U
#define SWEEPWT_FLAG_CLOUD         8U
#define SWEEPWT_FLAG_FILE          16U

/* Error codes for sweepwt_win_dir_open err_out */
#define SWEEPWT_ERR_OK        0
#define SWEEPWT_ERR_DENIED    1
#define SWEEPWT_ERR_VANISHED  2
#define SWEEPWT_ERR_REPARSE   3
#define SWEEPWT_ERR_OTHER     4

/* Minimal NT structures for NtQueryDirectoryFile */
typedef LONG NTSTATUS;
#define STATUS_SUCCESS              ((NTSTATUS)0x00000000L)
#define STATUS_NO_MORE_FILES        ((NTSTATUS)0x80000006L)
#define STATUS_INVALID_INFO_CLASS   ((NTSTATUS)0xC0000003L)
#define STATUS_INVALID_PARAMETER    ((NTSTATUS)0xC000000DL)
#define STATUS_NOT_SUPPORTED        ((NTSTATUS)0xC00000BBL)
#define STATUS_NO_SUCH_FILE         ((NTSTATUS)0xC000000FL)

typedef struct _SW_IO_STATUS_BLOCK {
    union {
        NTSTATUS Status;
        PVOID Pointer;
    };
    ULONG_PTR Information;
} SW_IO_STATUS_BLOCK;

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

#define SW_FileFullDirectoryInformation   2U
#define SW_FileIdFullDirectoryInformation 38U
#define SW_RAW_BUF_SIZE                   65536U

static PFN_NtQueryDirectoryFile get_nt_query_dir_file(void) {
    static volatile PFN_NtQueryDirectoryFile cached = NULL;
    PFN_NtQueryDirectoryFile fn = cached;
    if (fn != NULL) {
        return fn;
    }
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (ntdll != NULL) {
        fn = (PFN_NtQueryDirectoryFile)(void *)GetProcAddress(ntdll, "NtQueryDirectoryFile");
        cached = fn;
    }
    return fn;
}

static int64_t filetime_to_unix_s(LARGE_INTEGER ft) {
    /* Windows epoch 1601-01-01 to Unix epoch 1970-01-01 in 100ns ticks. */
    const int64_t EPOCH_DIFF = 116444736000000000LL;
    if (ft.QuadPart <= EPOCH_DIFF) {
        return 0;
    }
    return (ft.QuadPart - EPOCH_DIFF) / 10000000LL;
}

static int is_cloud_reparse_tag(ULONG tag) {
    return ((tag & 0xFFFF0FFFU) == 0x9000001AU);
}

/* Converts UTF-8 path to a heap-allocated extended-length UTF-16 path (\\?\...). */
static wchar_t *utf8_to_long_wide(const uint8_t *utf8, size_t len, size_t *out_wchars) {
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

    /* Normalize forward slashes to backslashes. */
    for (int i = 0; i < wlen; i++) {
        if (raw[i] == L'/') {
            raw[i] = L'\\';
        }
    }

    /* Already has verbatim prefix \\?\ */
    if (wlen >= 4 && raw[0] == L'\\' && raw[1] == L'\\' && raw[2] == L'?' && raw[3] == L'\\') {
        if (out_wchars) *out_wchars = (size_t)wlen;
        return raw;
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

    /* Prepend \\?\ or \\?\UNC\ */
    wchar_t *prefixed = NULL;
    size_t final_len = 0;
    if (full_len >= 2 && full[0] == L'\\' && full[1] == L'\\') {
        /* UNC path \\server\share -> \\?\UNC\server\share */
        final_len = 8 + (size_t)(full_len - 2);
        prefixed = (wchar_t *)malloc((final_len + 1) * sizeof(wchar_t));
        if (!prefixed) {
            free(full);
            return NULL;
        }
        memcpy(prefixed, L"\\\\?\\UNC\\", 8 * sizeof(wchar_t));
        memcpy(prefixed + 8, full + 2, (size_t)(full_len - 2) * sizeof(wchar_t));
        prefixed[final_len] = L'\0';
    } else {
        final_len = 4 + (size_t)full_len;
        prefixed = (wchar_t *)malloc((final_len + 1) * sizeof(wchar_t));
        if (!prefixed) {
            free(full);
            return NULL;
        }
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

int32_t sweepwt_set_low_io_prio(void) {
    if (SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN)) {
        return 0;
    }
    return -1;
}

int32_t sweepwt_clear_low_io_prio(void) {
    if (SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END)) {
        return 0;
    }
    return -1;
}

/* Returns 0 if root exists and is a directory, 1 if denied, 2 if missing, 3 if not a dir. */
int32_t sweepwt_win_stat_root(const uint8_t *path_utf8, size_t len, uint64_t *vol_out) {
    if (vol_out) *vol_out = 0;
    size_t wlen = 0;
    wchar_t *wpath = utf8_to_long_wide(path_utf8, len, &wlen);
    if (!wpath) {
        return 2;
    }
    DWORD attrs = GetFileAttributesW(wpath);
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD err = GetLastError();
        free(wpath);
        if (err == ERROR_ACCESS_DENIED) return 1;
        return 2;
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
    free(wpath);
    if (h == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED) return 1;
        return 2;
    }
    BY_HANDLE_FILE_INFORMATION bhfi;
    if (GetFileInformationByHandle(h, &bhfi) && vol_out) {
        *vol_out = (uint64_t)bhfi.dwVolumeSerialNumber;
    }
    CloseHandle(h);
    return 0;
}

int32_t sweepwt_win_exists(const uint8_t *path_utf8, size_t len) {
    size_t wlen = 0;
    wchar_t *wpath = utf8_to_long_wide(path_utf8, len, &wlen);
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
    int first_query;
    int use_id_info;
} WinDirCursor;

static __declspec(thread) uint8_t tls_raw_buf[SW_RAW_BUF_SIZE];
static __declspec(thread) int tls_raw_buf_busy = 0;

uint64_t sweepwt_win_dir_open(const uint8_t *path_utf8, size_t len, uint64_t *vol_out, int32_t *err_out) {
    if (vol_out) *vol_out = 0;
    if (err_out) *err_out = SWEEPWT_ERR_OTHER;

    if (get_nt_query_dir_file() == NULL) {
        return 0;
    }
    size_t wlen = 0;
    wchar_t *wpath = utf8_to_long_wide(path_utf8, len, &wlen);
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
        /* Guard against TOCTOU swap to junction/symlink/mount point. */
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

static uint64_t query_sparse_compressed_alloc(const WinDirCursor *cur, const wchar_t *name, size_t name_wchars, uint64_t fallback) {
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

/* Returns: 1 = wrote records, 0 = EOF (no more records), -1 = error. */
int32_t sweepwt_win_dir_read_chunk(uint64_t handle_val, uint8_t *out, size_t cap, uint64_t *written_out) {
    if (written_out) *written_out = 0;
    if (handle_val == 0 || out == NULL || cap < 512) {
        return -1;
    }
    WinDirCursor *cur = (WinDirCursor *)(uintptr_t)handle_val;
    PFN_NtQueryDirectoryFile nt_qdf = get_nt_query_dir_file();
    if (!nt_qdf) {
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
            NTSTATUS st = nt_qdf(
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
                st = nt_qdf(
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
            if (st == STATUS_NO_MORE_FILES || st == STATUS_NO_SUCH_FILE || iosb.Information == 0) {
                cur->eof = 1;
                break;
            }
            if (st != STATUS_SUCCESS) {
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
            int u8_len = WideCharToMultiByte(CP_UTF8, 0, wname, (int)name_wchars, utf8_stack, (int)sizeof(utf8_stack), NULL, NULL);
            char *u8_heap = NULL;
            const char *u8_src = utf8_stack;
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
                        /* Single entry larger than caller buffer; skip safely. */
                    } else {
                        /* Leave cur->raw_offset here for next read_chunk call. */
                        break;
                    }
                } else {
                    uint32_t flags = 0;
                    uint64_t logical = (eof_size.QuadPart > 0) ? (uint64_t)eof_size.QuadPart : 0ULL;
                    uint64_t alloc = (alloc_size.QuadPart > 0) ? (uint64_t)alloc_size.QuadPart : 0ULL;
                    int64_t mt = filetime_to_unix_s(last_write);
                    int64_t at = filetime_to_unix_s(last_access);
                    int64_t last_used = (at > mt) ? at : mt;

                    int is_dir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    int is_reparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
                    int is_cloud = (attrs & SWEEPWT_CLOUD_MASK) != 0;
                    int cloud_tag = is_reparse && is_cloud_reparse_tag(ea_size);

                    if (is_dir) {
                        if (is_cloud) {
                            /* Unhydrated cloud directory: never enter or hydrate! */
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
                        if (is_reparse && !cloud_tag) {
                            flags = SWEEPWT_FLAG_REPARSE_LINK;
                        } else if (is_cloud) {
                            flags = SWEEPWT_FLAG_FILE | SWEEPWT_FLAG_CLOUD;
                            alloc = 0;
                        } else {
                            flags = SWEEPWT_FLAG_FILE;
                            if ((attrs & (FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED)) != 0) {
                                alloc = query_sparse_compressed_alloc(cur, wname, name_wchars, alloc);
                            }
                        }
                    }

                    uint8_t *dst = out + out_pos;
                    put_u64_le(dst + 0, file_id);
                    put_u64_le(dst + 8, logical);
                    put_u64_le(dst + 16, alloc);
                    put_u64_le(dst + 24, (uint64_t)last_used);
                    put_u32_le(dst + 32, flags);
                    put_u32_le(dst + 36, (uint32_t)u8_len);
                    memcpy(dst + 40, u8_src, (size_t)u8_len);
                    out_pos += rec_size;
                }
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
    return (out_pos > 0) ? 1 : 0;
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
