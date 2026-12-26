#!/usr/bin/env python3
"""Slow reference disk scanner for differential correctness verification.

Rules match sweepwt DESIGN.md:
- Never follow symlinks, Windows junctions, or mount points (same-dev on POSIX;
  skip FILE_ATTRIBUTE_REPARSE_POINT on Windows).
- Deduplicate hard links globally by (dev/volume_serial, file_id).
- Report logical bytes (size) and allocated bytes (st_blocks * 512 on POSIX;
  GetCompressedFileSizeW on Windows).
- Never open cloud placeholders (FILE_ATTRIBUTE_OFFLINE | RECALL_ON_OPEN |
  RECALL_ON_DATA_ACCESS).
- Count access-denied dirs and vanished entries.
"""

import argparse
import ctypes
import json
import os
import platform
import stat
import sys
from pathlib import Path

IS_WIN = platform.system() == "Windows"

if IS_WIN:
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)

    FILE_ATTRIBUTE_DIRECTORY = 0x10
    FILE_ATTRIBUTE_REPARSE_POINT = 0x400
    FILE_ATTRIBUTE_COMPRESSED = 0x800
    FILE_ATTRIBUTE_OFFLINE = 0x1000
    FILE_ATTRIBUTE_SPARSE_FILE = 0x200
    FILE_ATTRIBUTE_RECALL_ON_OPEN = 0x40000
    FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS = 0x400000
    CLOUD_MASK = (
        FILE_ATTRIBUTE_OFFLINE
        | FILE_ATTRIBUTE_RECALL_ON_OPEN
        | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS
    )

    INVALID_FILE_SIZE = 0xFFFFFFFF
    FILE_FLAG_BACKUP_SEMANTICS = 0x02000000
    FILE_FLAG_OPEN_REPARSE_POINT = 0x00200000
    OPEN_EXISTING = 3
    FILE_SHARE_READ = 1
    FILE_SHARE_WRITE = 2
    FILE_SHARE_DELETE = 4
    INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value

    class BY_HANDLE_FILE_INFORMATION(ctypes.Structure):
        _fields_ = [
            ("dwFileAttributes", wintypes.DWORD),
            ("ftCreationTime", wintypes.FILETIME),
            ("ftLastAccessTime", wintypes.FILETIME),
            ("ftLastWriteTime", wintypes.FILETIME),
            ("dwVolumeSerialNumber", wintypes.DWORD),
            ("nFileSizeHigh", wintypes.DWORD),
            ("nFileSizeLow", wintypes.DWORD),
            ("nNumberOfLinks", wintypes.DWORD),
            ("nFileIndexHigh", wintypes.DWORD),
            ("nFileIndexLow", wintypes.DWORD),
        ]

    class FILE_STANDARD_INFO(ctypes.Structure):
        _fields_ = [
            ("AllocationSize", ctypes.c_longlong),
            ("EndOfFile", ctypes.c_longlong),
            ("NumberOfLinks", wintypes.DWORD),
            ("DeletePending", wintypes.BOOLEAN),
            ("Directory", wintypes.BOOLEAN),
        ]

    kernel32.GetFileAttributesW.argtypes = [wintypes.LPCWSTR]
    kernel32.GetFileAttributesW.restype = wintypes.DWORD
    kernel32.GetCompressedFileSizeW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(wintypes.DWORD)]
    kernel32.GetCompressedFileSizeW.restype = wintypes.DWORD
    kernel32.CreateFileW.argtypes = [
        wintypes.LPCWSTR,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.LPVOID,
        wintypes.DWORD,
        wintypes.DWORD,
        wintypes.HANDLE,
    ]
    kernel32.CreateFileW.restype = wintypes.HANDLE
    kernel32.GetFileInformationByHandle.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(BY_HANDLE_FILE_INFORMATION),
    ]
    kernel32.GetFileInformationByHandle.restype = wintypes.BOOL
    kernel32.GetFileInformationByHandleEx.argtypes = [
        wintypes.HANDLE,
        wintypes.DWORD,
        wintypes.LPVOID,
        wintypes.DWORD,
    ]
    kernel32.GetFileInformationByHandleEx.restype = wintypes.BOOL
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.CloseHandle.restype = wintypes.BOOL

    def to_long_win_path(p: str) -> str:
        if p.startswith("\\\\?\\"):
            return p
        abs_p = os.path.abspath(p)
        if abs_p.startswith("\\\\"):
            return "\\\\?\\UNC\\" + abs_p[2:]
        return "\\\\?\\" + abs_p

    def win_file_info(lp: str) -> tuple[int, int, int, int, int]:
        """Return (attrs, logical, allocated, vol_serial, file_id)."""
        attrs = kernel32.GetFileAttributesW(lp)
        if attrs == 0xFFFFFFFF:
            raise OSError(ctypes.get_last_error(), "GetFileAttributesW failed", lp)
        if attrs & CLOUD_MASK:
            # Never open cloud placeholder!
            st = os.lstat(lp)
            return (attrs, st.st_size, 0, st.st_dev, st.st_ino)
        h = kernel32.CreateFileW(
            lp,
            0,  # metadata only, no data read
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            None,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
            None,
        )
        if h == INVALID_HANDLE_VALUE:
            raise OSError(ctypes.get_last_error(), "CreateFileW failed", lp)
        try:
            bhfi = BY_HANDLE_FILE_INFORMATION()
            if not kernel32.GetFileInformationByHandle(h, ctypes.byref(bhfi)):
                raise OSError(ctypes.get_last_error(), "GetFileInformationByHandle failed", lp)
            logical = (bhfi.nFileSizeHigh << 32) | bhfi.nFileSizeLow
            fid = (bhfi.nFileIndexHigh << 32) | bhfi.nFileIndexLow
            vol = bhfi.dwVolumeSerialNumber
            std_info = FILE_STANDARD_INFO()
            # FileStandardInfo = 1
            if kernel32.GetFileInformationByHandleEx(h, 1, ctypes.byref(std_info), ctypes.sizeof(std_info)):
                alloc = max(0, std_info.AllocationSize)
            else:
                alloc = logical
            if attrs & (FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED):
                hi = wintypes.DWORD(0)
                lo = kernel32.GetCompressedFileSizeW(lp, ctypes.byref(hi))
                if lo != INVALID_FILE_SIZE or ctypes.get_last_error() == 0:
                    alloc = (hi.value << 32) | lo
            return (bhfi.dwFileAttributes, logical, alloc, vol, fid)
        finally:
            kernel32.CloseHandle(h)


def scan_reference(roots: list[str]) -> dict:
    seen_inodes: set[tuple[int, int]] = set()
    total_logical = 0
    total_allocated = 0
    total_files = 0
    total_dirs = 0
    hardlink_deduped = 0
    skipped_links = 0
    skipped_mounts = 0
    access_denied = 0
    vanished = 0
    cloud_placeholders = 0

    for raw_root in roots:
        root_str = to_long_win_path(raw_root) if IS_WIN else raw_root
        try:
            root_st = os.lstat(root_str)
        except PermissionError:
            access_denied += 1
            continue
        except FileNotFoundError:
            vanished += 1
            continue
        root_dev = root_st.st_dev
        stack = [root_str]
        while stack:
            cur = stack.pop()
            total_dirs += 1
            try:
                it = os.scandir(cur)
            except PermissionError:
                access_denied += 1
                continue
            except FileNotFoundError:
                vanished += 1
                continue
            with it:
                for entry in it:
                    epath = entry.path
                    if IS_WIN:
                        try:
                            attrs = kernel32.GetFileAttributesW(epath)
                            if attrs == 0xFFFFFFFF:
                                err = ctypes.get_last_error()
                                if err in (2, 3):
                                    vanished += 1
                                elif err == 5:
                                    access_denied += 1
                                continue
                            if attrs & FILE_ATTRIBUTE_REPARSE_POINT:
                                skipped_links += 1
                                continue
                            if attrs & FILE_ATTRIBUTE_DIRECTORY:
                                stack.append(epath)
                                continue
                            _, logical, alloc, vol, fid = win_file_info(epath)
                            if attrs & CLOUD_MASK:
                                cloud_placeholders += 1
                            if fid != 0:
                                key = (vol, fid)
                                if key in seen_inodes:
                                    hardlink_deduped += 1
                                    continue
                                seen_inodes.add(key)
                            total_files += 1
                            total_logical += logical
                            total_allocated += alloc
                        except PermissionError:
                            access_denied += 1
                        except FileNotFoundError:
                            vanished += 1
                        except OSError:
                            vanished += 1
                    else:
                        try:
                            st = os.lstat(epath)
                        except PermissionError:
                            access_denied += 1
                            continue
                        except FileNotFoundError:
                            vanished += 1
                            continue
                        mode = st.st_mode
                        if stat.S_ISLNK(mode):
                            skipped_links += 1
                            continue
                        if stat.S_ISDIR(mode):
                            if st.st_dev != root_dev:
                                skipped_mounts += 1
                                continue
                            stack.append(epath)
                            continue
                        if stat.S_ISREG(mode):
                            if st.st_nlink > 1:
                                key = (st.st_dev, st.st_ino)
                                if key in seen_inodes:
                                    hardlink_deduped += 1
                                    continue
                                seen_inodes.add(key)
                            total_files += 1
                            total_logical += st.st_size
                            total_allocated += st.st_blocks * 512

    return {
        "scanned_logical_bytes": total_logical,
        "scanned_allocated_bytes": total_allocated,
        "scanned_files": total_files,
        "scanned_dirs": total_dirs,
        "hardlink_deduped_count": hardlink_deduped,
        "skipped_links_count": skipped_links,
        "skipped_mounts_count": skipped_mounts,
        "access_denied_count": access_denied,
        "vanished_count": vanished,
        "cloud_placeholder_count": cloud_placeholders,
    }


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("roots", nargs="+")
    args = ap.parse_args()
    print(json.dumps(scan_reference(args.roots), indent=2))


if __name__ == "__main__":
    main()
