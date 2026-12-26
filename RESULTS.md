# RESULTS.md — `sweepwt`

- **Blood toolchain**: `blood 0.0.23` (Windows x86-64 `#5451f8f8`; Linux x86-64 `#304e45c1`, Ubuntu clang 18.1.3)
- **Optimization branch (`opt`)**: `before = 2577f87`, `after = a8d24f0`, structured benchmark data in [`bench/opt.json`](bench/opt.json).

## 0. Optimization Round Summary (`2577f87` -> `a8d24f0`)

| Task | Machine | Threads | `old` (median) | `before` (median) | `after` (median) | Speedup vs `before` | Equal Output |
|---|---|---:|---:|---:|---:|---:|:---:|
| Full worktrees scan (11.36M entries) | desktop-win11-x64 | 4 | — | `>=600,000 ms` (partial) | **`228,440 ms`** (complete) | `>2.63x` (completes!) | n/a (`before` partial) |
| Real subfolder scan (149k entries, warm) | desktop-win11-x64 | 4 | `875.4 ms` (`os.scandir`, no `nlink`) | `1,049.9 ms` | **`967.3 ms`** | `1.09x` | Yes |
| Synthetic hard-link scan (27k, warm) | desktop-win11-x64 | 4 | `1,206.5 ms` (`ref_scan.py`) | `120.7 ms` | `135.8 ms` | `0.89x` (Bloom alloc overhead) | Yes |
| Full worktrees `--check-remote` (164 wts) | desktop-win11-x64 | 4 | — | `68,060 ms` (`56.3–79.8 s`) | **`30,465 ms`** (`28.45–32.48 s`) | **`2.23x`** (`28.45 s` warm) | Yes (`0/164` diffs) |
| Real worktrees group (32 wts, 880 sub) | desktop-win11-x64 | 4 | `30,888.1 ms` (seq git) | `15,490.3 ms` | **`5,443.6 ms`** | **`2.85x`** (`5.67x` vs `old`) | Yes |
| Linux scan warm (128k entries) | sandbox-ubuntu24-4vcpu | 4 | `79.1 ms` (`gdu 6.0.0`; `dust 1.1.1`: `118.2 ms`) | `51.5 ms` | `51.4 ms` | `1.00x` (within noise) | Yes |
| Linux worktrees (40 wts, 120 sub) | sandbox-ubuntu24-4vcpu | 4 | `557.5 ms` (seq git) | `179.5 ms` | **`114.6 ms`** | **`1.57x`** (`4.86x` vs `old`) | Yes |

### Profiling Root Causes & What Worked
- **Windows cold `scan` bottleneck**: Profiling on cold real worktrees showed that Windows `THREAD_MODE_BACKGROUND_BEGIN` (`IoPriorityVeryLow = 0` + `MEMORY_PRIORITY_VERY_LOW`) throttled cold NTFS MFT reads to ~2,167 files/s (~20x slower), and even `NtSetInformationThread(ThreadIoPriority, IoPriorityLow = 1)` still throttled cold MFT reads by 5.5–11.6x under Storport. Switching Windows low-priority mode to `THREAD_PRIORITY_BELOW_NORMAL` (CPU priority only), moving `NtQueryInformationByName(FileStatInformation)` inline inside C `sweepwt_win_dir_read_chunk_ex` backed by a 2 MB atomic hard-link Bloom filter (avoiding per-file FFI, UTF-8 round-trips, and `HardlinkTable` mutex locks on `nlink == 1` files), and bumping directory buffers to 256 KB enabled the full **11,364,385-entry** (`4,282,911` unique + `7,081,474` deduped hard links, `1,362,505` dirs, `4,061` artifacts, `18.87 GB` reclaimable + `17.55 GB` shared hard links) scan of `D:/worktrees` to **complete in `225.5 s` (`rc=0`, `timed_out=false`)**.
- **Windows & Linux `worktrees` bottleneck**: Profiling showed single-threaded `discover_worktrees` took `~25–40 s` walking 383,878 dirs / 2.48M files, parent `git status --ignore-submodules=none` spawned child git processes inside all 880 submodules of one repo group (`492 ms/wt` vs `66.7 ms/wt` with `--ignore-submodules=dirty`), unpushed no-upstream linked worktrees ran `git rev-list` twice per worktree, and `git log -1` ran 164 separate times. Parallelizing discovery with native UTF-16 `sweepwt_win_dir_read_wt`, switching parent status to `--ignore-submodules=dirty` (Step 11 audits every submodule after RCE config checks whenever a parent is not already unsaved), preloading `refs/stash` + branch commit timestamps + remote tips once per `common_dir` via `git for-each-ref`, caching exact OID unpushed counts, scheduling main repos first, and zero-alloc `parse_ls_files_v_stage` cut full 164-worktree `--check-remote` time to **`28.45 s` warm (`30.47 s` 2-run interleaved median vs `68.06 s` before)** with `0/164` classification differences.
- **What did not help**:
  - `NtSetInformationThread(ThreadIoPriority = 22, IoPriorityLow = 1)` still starved cold NTFS MFT reads by 5.5–11.6x (removed).
  - MFT-order `FileId` sorting before `NtQueryInformationByName` on cold worktrees gave no consistent gain (`20.3k/s` vs `20–40k/s` unsorted; not added).
  - The 2 MB Bloom filter + 256 KB buffer adds ~15 ms startup page-fault cost on tiny warm synthetic trees (`120.7 ms` -> `135.8 ms` on 27k entries) while delivering a massive win on multi-million-file trees.
  - Linux warm `scan` (`51.5 ms` -> `51.4 ms`) is `statx`-bound and unchanged within noise.

## 1. Prior Windows x86-64 Scan Optimization (`hl_prof` Hard-Link Profile)

Generated pnpm-style hard-link corpus: **27,010 file entries** (`12,010` unique files + `15,000` hard links across shared store + artifacts). Warm cache, 5 runs each:

| Build | Threads | Median (ms) | Range (ms) | Speedup vs `a7b0326` | Notes |
|---|---:|---:|---:|---:|---|
| Baseline (`a7b0326`, unconditional `NtOpenFile` per file) | 2 | 448.4 | 436.2..474.7 | 1.00x | Exact `files=12010`, `hl_dedup=15000` |
| Baseline (`a7b0326`, unconditional `NtOpenFile` per file) | 4 | 275.9 | 268.2..300.6 | 1.00x | Exact `reclaim=2,560,000`, `shared_hl=8,192,000` |
| Pass 1 (`try_record_existing` dedup before `NtOpenFile` + skip `.git`) | 2 | 234.0 | 228.5..245.1 | 1.92x | Skips `NtOpenFile` on all duplicate hard links |
| Pass 1 (`try_record_existing` dedup before `NtOpenFile` + skip `.git`) | 4 | 175.9 | 168.4..190.2 | 1.57x | Same exact byte & hard-link counts |
| **Final (`try_record_existing` + `NtQueryInformationByName(FileStatInformation)` + fast ASCII widen)** | 2 | **114.1** | 107.1..172.3 | **3.93x** | Single-syscall stat (no handle open/close); `scan.py` 13/13 exact |
| **Final (`try_record_existing` + `NtQueryInformationByName(FileStatInformation)` + fast ASCII widen)** | 4 | **94.8** | 90.6..120.8 | **2.91x** | Same exact counts (`reclaim=2,560,000`, `shared_hl=8,192,000`) |

Microbenchmark of Windows per-file stat APIs on the same 27,010 entries (1 thread):
- `NtQueryDirectoryFile` only (no `nlink` / no stale hard-link refresh): `11.6 ms`
- `NtOpenFile(FILE_READ_ATTRIBUTES)` + `NtQueryInformationFile(FileStandardInformation)` + `NtClose`: `424.1 ms`
- `NtQueryInformationByName(FileStatInformation)`: `188.0 ms` (**2.26x faster** per stat, identical `nlink_sum=158958` and `eof_sum=22528140`).

## 2. Windows x86-64 `worktrees` Synthetic Scale Benchmark

Synthetic tree matching real `worktrees` composition: **40 top-level worktrees + 120 submodules** (1 main repo + 39 linked worktrees, 3 clean detached submodules each; 6 clean / 34 dirty = 85% dirty):

| Threads | Wall time (40 top-level / 120 submodules) | Linear extrapolation (164 top-level) | Classifications |
|---:|---:|---:|---|
| 2 | `9.67 s` (`rc=0`) | `~39.7 s` | `clean=6`, `has unsaved work=34`, `unknown=0` |
| 3 | `6.97 s` (`rc=0`) | `~28.6 s` | `clean=6`, `has unsaved work=34`, `unknown=0` |

## 3. Real Desktop Read-Only Runs (`D:/worktrees`, 1 run each allowed, 2 threads, 180 s max)

No private file paths are reported. Both real runs executed on Pass 1 (before adding the dirty-parent submodule short-circuit in `worktrees` and `NtQueryInformationByName` in `scan`; not re-run to stay strictly within the one-run-each limit).

### `sweepwt worktrees --json --threads 2 --timeout-s 180 D:/worktrees` (Pass 1)
- Result: `rc=3`, `wall=187.15 s` (`elapsed_ms=187,104`, `timed_out=true`).
- Top-level worktrees discovered: `164` (`nothing-unsaved-found=9`, `has unsaved work=122`, `unknown=33` including `22` that hit the 180 s budget; `555` nested submodules inspected across the 142 finished parents).
- Finding from this run: 122 of 142 completed top-level worktrees already had local `unsaved_reasons` before auditing their submodules. Short-circuiting deep submodule `git` calls on already-unsaved parents (while still reporting `nested_count` and still auditing all submodules for locally clean/unknown parents) dropped the 40-worktree/120-submodule benchmark to `6.97 s` at 3 threads (`~28.6 s` projected for 164 top-level worktrees).

### `sweepwt scan --json --threads 2 --timeout-s 180 D:/worktrees` (Pass 1)
- Result: `rc=3`, `wall=182.31 s` (`elapsed_ms=180,022`, `timed_out=true`).
- Totals scanned: `706,000` unique files, `94,703` hard links deduped (`800,703` entries, ~2.1x higher throughput than prior 1.26 M in >10 min; `NtQueryInformationByName` subsequently added another ~2.05x on `hl_prof`), `128,889` dirs, `14,663` skipped junctions/symlinks, `0` access denied, `0` read errors.
- Bytes: `22.01 GiB` logical, `23.25 GiB` allocated; `2.45 GiB` (`2,630,138,176` B) exclusively reclaimable across `429` artifacts (`5` git-tracked artifacts excluded); `5.51 GiB` (`5,918,306,472` B) shared hard-linked bytes outside/across artifacts.
- Reclaimable totals by type: `rust_target` (7, `1.08 GiB`), `node_modules` (282, `1.04 GiB` exclusive + `9.22 GiB` shared hard links), `dist` (45, `262.8 MiB`), `next_cache` (4, `57.1 MiB`), `js_cache` (1, `10.9 MiB`), `turbo_cache` (68, `4.4 MiB`), `python_cache` (22, `4.2 MiB`).
- `last_written_s` date distribution (top 10 dates, UTC): `2026-12-18` (125), `2026-12-15` (98), `2026-12-16` (78), `2026-12-19` (43), `2026-12-20` (40), `2026-12-17` (12), `2026-12-25` (7), `2026-12-14` (5), `2026-12-23` (5), `2026-12-24` (4) — zero bogus "today (`2026-12-26`)" access-time stamps.

## 4. Linux x86-64 Benchmarks (from commit `4b9d452`, sandbox: 4 vCPU, 8 GiB RAM, Ubuntu 24.04)

Tool versions: `du` 9.4, `dust` 1.1.1, `gdu` 6.0.0, `git` 2.43.0.
Corpus: 80 projects, 128,520 file entries (100,520 unique + 28,000 hard links, 3,212 dirs, 320 artifacts). 5 runs each via `/usr/bin/time -v`:

### Warm cache

| Tool & Version | Threads | Median (ms) | Range (ms) | Peak RSS (KB) |
|---|---:|---:|---:|---:|
| `du` 9.4 (`du -s -x --block-size=1`) | 1 | 187.6 | 184.8..196.9 | 2,468 |
| `dust` 1.1.1 (`dust -j -d 1 -x -T 4`) | 4 | 175.5 | 159.8..198.4 | 40,468 |
| `gdu` 6.0.0 (`gdu -n -p -c -x -s -m 4`) | 4 | 167.4 | 96.4..216.8 | 25,480 |
| `sweepwt` (`linux-statx`, default low-prio) | 4 | **83.9** | 61.8..95.1 | **4,348** |
| `sweepwt` (`linux-statx`, `--no-low-prio`) | 4 | **59.9** | 51.3..67.7 | **4,256** |
| `sweepwt` (`linux-statx`, 1 thread) | 1 | 185.8 | 171.3..196.1 | 3,544 |

### Cold cache (`drop_caches=3` before every run, 5 runs)

| Tool & Version | Threads | Median (ms) | Range (ms) | Peak RSS (KB) |
|---|---:|---:|---:|---:|
| `du` 9.4 | 1 | 1,331.7 | 1,096.4..2,025.1 | 2,340 |
| `dust` 1.1.1 | 4 | 1,101.8 | 960.5..1,174.1 | 40,528 |
| `gdu` 6.0.0 | 4 | 913.8 | 876.0..1,055.3 | 22,348 |
| `sweepwt` (`linux-statx`, default `IOPRIO_CLASS_IDLE`) | 4 | 792.3 | 647.8..899.6 | 4,200 |
| `sweepwt` (`linux-statx`, `--no-low-prio`) | 4 | 767.3 | 644.9..964.6 | 4,184 |

Cold-cache timing is storage-I/O-bound and varies across hosts/series (an independent review series measured `sweepwt` at 653 ms vs `dust` 522 ms and `gdu` 497 ms); stable advantages are warm-cache throughput (2.0x–3.1x) and peak RSS (~4.2 MB vs ~22–25 MB for `gdu` 6.0.0 and ~40.5 MB for `dust` 1.1.1).

## 5. Verification Evidence (Windows x86-64, latest commit)

- **Blood checks**: `blood check --all-errors`, `blood lint` (`0` findings), `blood test` (`12/12` passed).
- **`tests/new_checks.py`** (failed 5/8 on `a7b0326`; **8/8 PASS** now):
  - `1a/1b`: `last_written_s` uses old file write time (ignores newer access time) and is unchanged across repeated scans.
  - `2a/2b`: default `worktrees` lists top-level worktrees only (`1`, not `2`); parent with clean detached submodule at recorded pushed commit classifies as `nothing-unsaved-found`.
  - `4a/4b/4c/4d`: `--check-remote` reports `same commit` (`nothing-unsaved-found`), `gone` (`unknown`), `ahead` (`nothing-unsaved-found`), and blocks unsafe local filter with `0` marker files.
- **`tests/wt.py` (unchanged)**: **PASS** (`rc=0, n=31` top-level entries, `29.09 s` total including repo setup; all adversarial states and inherited `GIT_DIR` match).
- **`tests/rce.py` (default AND `--check-remote`)**: **`0` marker files created** across all 6 attack vectors.
- **`tests/scan.py`**: **13/13 PASS** (git-tracked exclusions, `.git` inside `target`, external pnpm hard links, duplicate roots, trailing dot/space/`nul`, NTFS LZNT1, WOF, 50 MB sparse, stale hard link `whole` & `only b`, junctions & junction loops).

## 6. What Was Not Verified

- Re-running the real desktop `D:/worktrees` folder AFTER the Pass 2 optimizations (dirty-parent submodule short-circuit in `worktrees` and `NtQueryInformationByName` in `scan`), because only one read-only run of each command on the real folder was permitted.
- Linux x86-64 build and test suite after this pass (Linux changes were limited to `scan_linux.blood` removing `STATX_ATIME`, `native/platform_linux.c` stub, and shared `worktrees.blood`/`git_safe.blood`; compiled cleanly on Windows with `0` lint findings).
- `--check-remote` over live HTTPS/SSH remotes (verified against local `file://` bare remotes and RCE test harness).
- Live OneDrive cloud-placeholder hydration.
