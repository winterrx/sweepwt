# DESIGN.md — `sweepwt`

## 1. Purpose and Scope

`sweepwt` is a fast, strictly read-only disk and git-worktree scanner written in Blood 0.0.23 for Windows x86-64 and Linux x86-64.

Its purpose is to answer two operational questions without modifying any file on disk:
1. **`sweepwt scan <root>...`**: Which build/cache directories (`node_modules`, `target`, `.next`, `dist`, `build`, `.turbo`, `.venv`, `.blood`, and related caches) exist under `<root>...`, proven by an accompanying project marker file, and how much logical and allocated disk space can they reclaim?
2. **`sweepwt worktrees <root>...`**: Which git worktrees exist under `<root>...`, what is their branch, last commit time, last file activity, uncommitted/untracked/ignored-non-build files, unpushed commits, submodules/nested repos, and which ones are `nothing-unsaved-found`, `has unsaved work`, or `unknown`?

## 2. Hard Non-Goals (Version 1)

- **No deletion, moving, trashing, or cleaning** — not even behind a flag or hidden command. Version 1 is 100% read-only.
- **No custom git implementation.** Worktree inspection shells out to the installed `git` CLI in a bounded worker pool with read-only flags (`--no-optional-locks -c core.fsmonitor=false -c gc.auto=0`).
- **No network, TLS, crypto, auth, or telemetry.**
- **No opening file contents during `scan`**, except marker files when filename presence alone is insufficient (in practice, all v1 artifact rules prove type via sibling/inner marker presence, and `worktrees` reads only `.git` pointer files if needed to verify worktree layout).
- **No cloud hydration.** OneDrive / cloud placeholder files (`FILE_ATTRIBUTE_OFFLINE`, `FILE_ATTRIBUTE_RECALL_ON_OPEN`, `FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS`) are never opened; they are counted and reported from directory metadata alone.

## 3. CLI Interface and Input Limits

### `sweepwt scan [OPTIONS] <root>...`
- `<root>...`: 1..64 root directory paths (required; missing or non-existent root returns exit code 2 with a clear error on stderr).
- `--json`: emit machine-readable JSON to stdout.
- `--top N`: limit the reported artifact list to the top `N` entries sorted by allocated bytes descending, logical bytes descending, path ascending (default: `20` in text mode, `0` = all in JSON mode).
- `--threads N` / `-j N`: parallel worker limit (`1..=64`, default `4`).
- `--timeout-s N`: optional soft wall-clock time budget in seconds (`0` = unlimited). When reached, workers stop claiming new directories and emit partial results with `"timed_out": true`.
- `--no-low-prio`: opt out of low I/O priority (low I/O priority is ON by default).

### `sweepwt worktrees [OPTIONS] <root>...`
- `<root>...`: 1..64 root directory paths to search for git worktrees.
- `--json`: emit machine-readable JSON to stdout.
- `--threads N` / `-j N`: concurrent `git` subprocess limit (`1..=16`, default `4`).
- `--timeout-s N`: optional total budget in seconds (`0` = unlimited). Individual `git` commands have a 10-second timeout so a locked or broken repository never hangs.

### Input Limits & Safety Bounds
- Maximum directory recursion depth: `256` (guards against cyclic bind mounts or pathological nesting; excess depth is counted as skipped and reported).
- Maximum single-directory entry batch: bounded streaming chunks (never loads unbounded buffers; untrusted map keys use `std.SecureMap`).
- Long Windows paths (`> 260` characters): handled via extended-length `\\?\` / `\\?\UNC\` UTF-16 paths in the Windows directory walker.
- Invalid CLI flags, missing roots, negative/zero/huge numeric flags, or unreadable roots fail cleanly with exit code 2 and a concise message on stderr (never trap/crash).

## 4. Artifact Detection Rules (Marker-Proven Only)

A directory is reported as a reclaimable artifact **only** when a marker proves its project type. When a directory matches, its entire subtree is summed into that artifact and nested build folders inside it are not double-counted. Directories inside `.git` are never reported as build artifacts.

| Directory Name | Artifact Type | Required Proof (Sibling in Parent, or Inner File) |
|---|---|---|
| `node_modules` | `node_modules` | Sibling `package.json`, `pnpm-lock.yaml`, `package-lock.json`, `yarn.lock`, `bun.lock`, `bun.lockb`, or `pnpm-workspace.yaml` |
| `target` | `rust_target` | Sibling `Cargo.toml` |
| `.next` | `next_cache` | Sibling `package.json`, `next.config.js`, `next.config.mjs`, `next.config.ts`, or `next.config.cjs` |
| `dist` | `dist` | Sibling `package.json`, `tsconfig.json`, `pyproject.toml`, `setup.py`, `vite.config.ts`, `vite.config.js`, or `vite.config.mjs` |
| `build` | `build` | Sibling `package.json`, `CMakeLists.txt`, `build.gradle`, `build.gradle.kts`, `pyproject.toml`, `Makefile`, or `meson.build` |
| `.turbo` | `turbo_cache` | Sibling `package.json` or `turbo.json` |
| `.venv`, `venv` | `python_venv` | Inner `pyvenv.cfg` |
| `.blood` | `blood_cache` | Sibling `package.blood` or `workspace.blood` |
| `.nuxt`, `.svelte-kit`, `.astro`, `.vite`, `.parcel-cache` | `js_cache` | Sibling `package.json` |
| `__pycache__`, `.pytest_cache`, `.mypy_cache`, `.ruff_cache` | `python_cache` | Sibling `pyproject.toml`, `setup.py`, `setup.cfg`, `pytest.ini`, or any `.py` sibling |
| `.gradle` | `gradle_cache` | Sibling `build.gradle`, `build.gradle.kts`, `settings.gradle`, or `settings.gradle.kts` |
| `.zig-cache`, `zig-out` | `zig_cache` | Sibling `build.zig` |

## 5. Filesystem Care Points & Correctness Rules

1. **Symlinks, junctions, and mount points**: Never followed.
   - Linux: open directories with `O_NOFOLLOW`, stat with `AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT`, skip entries where `d_type == DT_LNK` or `S_ISLNK(mode)` or `stx.dev() != root_dev` or `STATX_ATTR_MOUNT_ROOT`.
   - Windows: skip any entry with `FILE_ATTRIBUTE_REPARSE_POINT` (covers file/dir symlinks, NTFS directory junctions such as pnpm links, and volume mount points). Count skipped links and mount points in output.
2. **Hard link deduplication**: Count each unique file identity `(dev, inode_hi, inode_lo)` **once** globally across the scan for both logical and allocated totals (matching `du` behavior, critical for pnpm stores).
   - Linux: deduplicate whenever `nlink > 1` using `(dev, ino)` in a keyed `std.SecureMap` (sharded or mutex-protected).
   - Windows: deduplicate using `(volume_serial, file_id_lo, file_id_hi)` from `FileIdFullDirectoryInformation` / `GetFileInformationByHandleEx` (only tracking files with `file_id != 0` — wait: when `nlink` is unavailable from directory enumeration, track file IDs in a compact keyed hash table or per-volume dedup set so every hard link is counted strictly once without opening file handles).
3. **Logical vs allocated size**:
   - Logical size: exact byte length (`st_size` / `EndOfFile`).
   - Allocated size: actual bytes on disk (`st_blocks * 512` on Linux; `AllocationSize` from `FileIdFullDirectoryInformation` on Windows, refined via `GetCompressedFileSizeW` when `FILE_ATTRIBUTE_SPARSE_FILE` or `FILE_ATTRIBUTE_COMPRESSED` is set and the file is NOT a cloud placeholder; `0` allocated bytes for unhydrated cloud placeholders).
4. **Last use timestamp**:
   - Maximum of `mtime` (and valid `atime` where not zero) across regular files in each artifact (falling back to the directory's own `mtime` if empty), reported as Unix epoch seconds.
5. **Disappearing files (`ENOENT` / `ERROR_FILE_NOT_FOUND` / `ERROR_PATH_NOT_FOUND`)**:
   - Counted in `vanished_count`; scan continues without failing.
6. **Access-denied directories (`EACCES` / `EPERM` / `ERROR_ACCESS_DENIED`)**:
   - Counted in `access_denied_count` AND recorded in `access_denied_paths` (shown explicitly in text and JSON output, never silently dropped).
7. **Low I/O priority & bounded concurrency**:
   - Default 4 threads (`--threads N`).
   - Windows worker threads use `THREAD_PRIORITY_BELOW_NORMAL` (CPU priority only). `THREAD_MODE_BACKGROUND_BEGIN` made cold scans about 20 times slower.
   - Linux process/workers request `IOPRIO_CLASS_IDLE` (fallback `IOPRIO_CLASS_BE`, level 7) via `SYS_ioprio_set`.

## 6. Worktree Classification Rules

For each directory containing a `.git` file or directory (including nested repos and ignored folders, never following symlinks/junctions/mount points):
1. Resolve `git` from absolute `PATH` directories only (no CWD search), strip all inherited `GIT_*` env vars, and enforce `GIT_NO_LAZY_FETCH=1`, `GIT_TERMINAL_PROMPT=0`, `protocol.allow=never`, `core.fsmonitor=false`, `core.hooksPath=NUL|/dev/null`, `log.showSignature=false`, `gpg.program=false`, `core.pager=cat`, `diff.external=`.
2. Run `git config --list --show-scope --null` first; block any local/worktree/non-LFS `filter.*.clean` or `filter.*.process` (`unknown`, without running `status`).
3. Verify `git rev-parse --path-format=absolute --show-toplevel --git-dir --git-common-dir` matches the inspected directory; reject `core.trustctime=false`, bare repos, or top-level mismatches (`unknown`).
4. Check in-progress state (`MERGE_HEAD`, `rebase-merge`/`rebase-apply`/`REBASE_HEAD`, `CHERRY_PICK_HEAD`, `REVERT_HEAD`, `BISECT_LOG`/`BISECT_START`, `sequencer`, `locked`, and active linked worktrees on main repos).
5. Run `git status --porcelain=v2 --branch --untracked-files=all --ignored=matching --ignore-submodules=none -c core.trustctime=true`, filtering ignored paths against proven build folders.
6. Run `git ls-files -v` for `assume-unchanged`, `skip-worktree`, and sparse checkout files outside patterns.
7. Verify `@{u}` resolves to `refs/remotes/...` (local branch upstream does not count as pushed); check `rev-list --count --branches --tags --reflog --not --remotes` on main repos (`HEAD --not --remotes` on linked worktrees) and `refs/stash` (note on linked worktrees, unsaved on main repos).
8. Inspect submodules via `git ls-files --stage` (mode `160000`, ignoring `submodule.*.ignore=all`) and propagate nested repo/worktree issues upward.
9. Record `last_file_activity_s` and add a note when files changed within the last 24 hours.

Classification (strict conservative precedence):
- **`unknown`**: any git error, timeout, blocked filter, top-level mismatch, unusual config (`core.trustctime=false`, `sparse.expectFilesOutsideOfPatterns`), detached HEAD (non-submodule), unborn branch, local-only or pruned upstream, or unknown submodule/nested repo.
- **`has unsaved work`**: uncommitted/untracked files, unpushed commits (including other local branches/tags/reflog on main repos), stash (main repo), ignored non-build files, `assume-unchanged`/`skip-worktree`/sparse-outside files, merge/rebase/bisect/cherry-pick/locked state, main repo owning linked worktrees, or unsaved submodule/nested repo.
- **`nothing-unsaved-found`**: ONLY when every check above succeeds with a positive clean result. (Offline no-network policy cannot detect a remote branch deleted after the last `git fetch -p`.)

## 7. How Correctness Is Decided

1. **Blood unit tests** (`blood test`): parser tests for CLI flags, marker matching (positive and negative cases), git porcelain v2 parsing (normal, detached, initial, dirty, untracked, CRLF, Unicode paths, malformed/truncated), JSON encoding, hardlink dedup accounting, and worktree classification truth table.
2. **Differential tests on generated trees**:
   - **Linux (sandbox)**: compare `sweepwt scan --json` total scanned logical bytes, allocated bytes, file count, and artifact breakdown against GNU `du -sb` / `du -s --block-size=1` and a Python `os.lstat` reference on generated trees containing symlinks, symlink cycles, hard links, sparse files, deep paths, Unicode names, `chmod 000` access-denied dirs, and unmarked decoy `target`/`build`/`dist`/`node_modules` dirs.
   - **Windows (desktop)**: compare `sweepwt scan --json` against a Python Win32 reference script on generated trees containing NTFS junctions (`mklink /J`), hard links (`mklink /H`), sparse files (`fsutil sparse setflag` / `setrange`), paths > 260 chars, Unicode names, and unmarked decoys.
   - **Worktree differential tests**: create real git repos + linked worktrees in every state (clean+synced, dirty staged, dirty unstaged, untracked, unpushed, no-upstream, detached HEAD, broken `.git` pointer) and verify `sweepwt worktrees --json` matches expected classification 100%.
3. **FFI justification**: Measure pure `std.sys.Fs` v1 first to prove both functional gaps (allocated size, Windows reparse/cloud attributes, low I/O priority) and speed gap before introducing the minimal platform fast paths (`std.os.DirFd`/`StatxBuf` on Linux + a small read-only C shim on Windows/Linux).
