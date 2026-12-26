# sweepwt

Fast, strictly read-only disk and git worktree scanner written in Blood 0.0.23 for Windows x86-64 and Linux x86-64.

Version 1 has **no delete, move, or clean operation** (not even behind a flag). It only reads metadata and reports.

## What it does

- **`sweepwt scan <root>...`**: Parallel directory walker that finds marker-proven reclaimable build and cache directories (`node_modules` with `package.json`/lockfile, `target` with `Cargo.toml`, `.next`, `dist`, `build`, `.turbo`, `.venv`/`venv` with inner `pyvenv.cfg`, `.blood` with `package.blood`/`workspace.blood`, `.nuxt`/`.svelte-kit`/`.astro`/`.vite`/`.parcel-cache`, `__pycache__`/`.pytest_cache`/`.mypy_cache`/`.ruff_cache`, `.gradle`, `.zig-cache`/`zig-out`). Reports logical bytes, allocated bytes on disk, last-use timestamp, totals by type, and top entries (`--top N`, `--json`).
- **`sweepwt worktrees <root>...`**: Finds git worktrees and inspects each via the `git` CLI (`--no-optional-locks -c core.fsmonitor=false -c gc.auto=0`) in a bounded worker pool. Reports branch, last commit time, uncommitted/untracked/unpushed counts, and a conservative class: `safe-looking`, `has unsaved work`, or `unknown` (never `safe-looking` when git data is unclear).

## Safety guarantees

- Never follows symbolic links, Windows NTFS junctions, or filesystem mount points.
- Deduplicates hard links once globally across the scan using a keyed `std.SecureMap` (critical for pnpm stores).
- Handles long Windows paths (> 260 chars via extended-length `\\?\` / `\\?\UNC\` paths).
- Never opens regular file contents during `scan` and never hydrates OneDrive / cloud placeholder files (`FILE_ATTRIBUTE_OFFLINE`, `RECALL_ON_OPEN`, `RECALL_ON_DATA_ACCESS` -> counted as cloud placeholders with `allocated_bytes = 0`).
- Counts and reports vanished files and access-denied directories (never silently hidden).
- Uses low I/O priority by default (`THREAD_MODE_BACKGROUND_BEGIN` on Windows, `IOPRIO_CLASS_IDLE`/`BE` on Linux) and defaults to 4 threads.

## How to build

Requires Blood 0.0.23 and Clang 16+ (plus MSVC Build Tools / Windows SDK on Windows).

```sh
blood check
blood lint
blood test
blood build -o sweepwt        # Linux x86-64
blood build -o sweepwt.exe    # Windows x86-64
```

## Usage

```sh
# Scan one or more roots (human-readable table, top 20 artifacts, 4 threads)
sweepwt scan /path/to/worktrees

# JSON output, 2 threads, 60-second soft time limit, top 50 artifacts
sweepwt scan --json --threads 2 --timeout-s 60 --top 50 D:/worktrees

# Scan git worktrees with max 4 concurrent git processes
sweepwt worktrees --threads 4 /path/to/worktrees
sweepwt worktrees --json /path/to/worktrees
```

### Flags

- `scan`: `--json`, `--top N` (default 20 text / 0=all JSON), `--threads N` / `-j N` (`1..64`, default 4), `--timeout-s N` (0 = unlimited), `--no-low-prio`.
- `worktrees`: `--json`, `--threads N` / `-j N` (`1..16`, default 4), `--timeout-s N` (0 = unlimited).

## Limits

- Maximum 64 roots per invocation; maximum directory recursion depth 256.
- `worktrees` relies on `git` on `PATH` with a 10-second per-command timeout.
- `scan` measures regular file sizes and allocations (excluding directory inode metadata blocks, unlike GNU `du`).
- Per-artifact hard-link attribution goes to whichever path visits a shared inode first; global scanned totals are invariant.
- Uses a small read-only C FFI layer (`native/platform_win.c` for `NtQueryDirectoryFile` / `GetCompressedFileSizeW` / `SetThreadPriority`; `native/platform_linux.c` for `SYS_ioprio_set`) because Blood's `std.sys.Stat` does not expose allocated disk blocks, Windows reparse/cloud attributes, or I/O priority.
