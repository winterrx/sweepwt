# sweepwt

Fast, strictly read-only disk and git worktree scanner written in Blood 0.0.23 for Windows x86-64 and Linux x86-64.

Version 1 has **no delete, move, or clean operation** (not even behind a flag). It only reads metadata and reports.

## What it does

- **`sweepwt scan <root>...`**: Parallel directory walker that finds marker-proven reclaimable build and cache folders (`node_modules`, `target`, `.next`, `dist`, `build`, `.turbo`, `.venv`/`venv` with `pyvenv.cfg`, `.blood`, `.nuxt`/`.svelte-kit`/`.astro`/`.vite`/`.parcel-cache`, `__pycache__`/`.pytest_cache`/`.mypy_cache`/`.ruff_cache`, `.gradle`, `.zig-cache`/`zig-out`).
  - Reports logical size, allocated size, and **`last_written`** (`last_written_s`: newest file write time inside the artifact on both Windows and Linux, never access time, so scans and antivirus tools do not alter results).
  - Excludes build folders that contain a git repository (`.git`) or any git-tracked file (`git ls-files`).
  - Separates exclusive reclaimable bytes from shared hard-linked bytes (when a hard link exists outside the artifact, its size is never called reclaimable and is reported separately).
  - Deduplicates identical input roots and produces deterministic artifact totals across parallel runs.
  - Exits with code **`3`** on partial results (timeout, access-denied directories, directory read errors, or depth limit) and marks each partial artifact row (`partial: true` / `PARTIAL`).
- **`sweepwt worktrees <root>...`**: Discovers git repositories and worktrees (including nested repos inside ignored folders such as `.claude/worktrees`, without following symlinks, NTFS junctions, or mount points) and audits each via the `git` CLI in a bounded worker pool.
  - Lists **top-level worktrees by default** and audits submodules and nested repositories in summary form (use `--all-nested` to list nested repos as separate rows). A clean submodule at the parent's recorded commit contained in a remote-tracking ref does not cause `unknown`. Caches stash and rev-list checks per common git dir.
  - Classifies each entry as **`nothing-unsaved-found`**, **`has unsaved work`**, or **`unknown`**.
  - Blocks repository code execution and network access by default: resolves `git` from absolute `PATH` directories only (no Windows CWD `git.exe` hijack), strips all inherited `GIT_*` env vars, sets `GIT_NO_LAZY_FETCH=1`, `GIT_TERMINAL_PROMPT=0`, `protocol.allow=never`, disables `fsmonitor`, `hooksPath`, `gpg.program`, `log.showSignature`, pagers, and external diff, and reads `git config --list --show-scope --null` first (blocking any local/worktree/non-LFS `filter.*.clean` or `filter.*.process` before running `status`).
  - Optional **`--check-remote`** (off by default): only for entries that passed all local safety and cleanliness checks (`nothing-unsaved-found`), runs one read-only `git ls-remote --heads` per repository with the user's normal transport (never fetches, never runs on repos whose config failed the safety check) and reports `remote branch exists at the same commit`, `remote branch exists (ahead)`, or `remote branch gone` (downgrading the class to `unknown`).
  - Checks repository top-level match, stashes, all local branches/tags/reflog vs `--remotes`, non-remote upstreams, ignored non-build files (`.env`, `.sqlite`, `info/exclude`), `assume-unchanged`, `skip-worktree`, sparse checkout files outside patterns, submodules (ignoring `submodule.*.ignore=all`), nested repos/worktrees, merge/rebase/cherry-pick/bisect/locked state, active linked worktrees on main repos, and last file activity (write time only, noting edits within 24 hours).

## Safety guarantees

- Never follows symbolic links, Windows NTFS junctions, or filesystem mount points in either `scan` or `worktrees`.
- Never opens regular file data during `scan` and never hydrates OneDrive / cloud placeholders (`FILE_ATTRIBUTE_OFFLINE`, `RECALL_ON_OPEN`, `RECALL_ON_DATA_ACCESS` -> counted as cloud placeholders with `allocated_bytes = 0`).
- On Windows, handles long paths (> 260 chars), trailing dots/spaces and reserved names (`x.`, `y `, `nul`), NTFS LZNT1 (`compact /c`), WOF (`compact /c /exe:*`), sparse files, and stale hard-link sizes via `NtQueryDirectoryFile` + hard-link `FileId` fast-path dedup + single-syscall `NtQueryInformationByName(FileStatInformation)` (with `NtOpenFile` fallback) + `GetCompressedFileSizeW`.
- Directory read errors are counted and reported as partial (exit 3), never silently treated as EOF.
- Low priority by default: lower CPU priority on Windows (`THREAD_PRIORITY_BELOW_NORMAL`, normal disk priority), idle disk priority on Linux (`IOPRIO_CLASS_IDLE`/`BE`). Default 4 threads. `--no-low-prio` turns it off.

## How to build

Blood is a young language, so the exact compiler version matters: https://github.com/anomalyco/blood/releases/tag/v0.0.23.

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
sweepwt scan /path/to/worktrees
sweepwt scan --json --threads 2 --timeout-s 60 --top 50 D:\worktrees
sweepwt worktrees --threads 3 /path/to/worktrees
sweepwt worktrees --json --check-remote /path/to/worktrees
```

### Exit codes

- `0`: Complete scan/audit with no partial errors.
- `1`: Fatal I/O error.
- `2`: Invalid CLI arguments or unreadable/missing root.
- `3`: Partial result (`timed_out`, access-denied directories, directory read errors, or max depth hit).

## Limits

- Maximum 64 roots per invocation; maximum directory recursion depth 256.
- Offline by default: `worktrees` never contacts remotes (`protocol.allow=never`) unless `--check-remote` is explicitly passed. Without `--check-remote`, a remote branch deleted after the last `git fetch -p` cannot be detected offline (hence the conservative class name `nothing-unsaved-found`).
- Uses small read-only C FFI files (`native/platform_win.c`, `native/platform_linux.c`) for Windows `NtQueryDirectoryFile` / `NtQueryInformationByName` / `NtOpenFile` / `GetCompressedFileSizeW` / `SetThreadPriority` and Linux `SYS_ioprio_set`.
