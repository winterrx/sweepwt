#!/usr/bin/env python3
"""Generate deterministic synthetic benchmark and correctness trees for sweepwt.

Supports two modes:
  --mode correctness : small tree with every edge case (symlinks, symlink cycle,
                       Windows NTFS junction, hard links, sparse file, long >260
                       char path, Unicode names, unmarked decoy dirs, real git
                       worktrees in all states).
  --mode bench       : larger realistic multi-worktree corpus (~60k files) for
                       timing and memory benchmarks against du / gdu / dust.
"""

import argparse
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

IS_WIN = platform.system() == "Windows"


def write_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def make_sparse_file(path: Path, logical_size: int, tail_data: bytes = b"END!") -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if IS_WIN:
        with open(path, "wb") as f:
            f.write(b"HEAD")
        subprocess.run(
            ["fsutil", "sparse", "setflag", str(path)],
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        with open(path, "r+b") as f:
            f.seek(logical_size - len(tail_data))
            f.write(tail_data)
        subprocess.run(
            ["fsutil", "sparse", "setrange", str(path), "4096", str(max(0, logical_size - 8192))],
            check=False,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    else:
        with open(path, "wb") as f:
            f.write(b"HEAD")
            f.seek(logical_size - len(tail_data))
            f.write(tail_data)


def make_junction_or_symlink(link_path: Path, target_path: Path) -> None:
    if IS_WIN:
        subprocess.run(
            ["cmd", "/c", "mklink", "/J", str(link_path), str(target_path)],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
    else:
        os.symlink(str(target_path), str(link_path), target_is_directory=True)


def run_git(cwd: Path, args: list[str]) -> None:
    env = os.environ.copy()
    env["GIT_AUTHOR_NAME"] = "bench"
    env["GIT_AUTHOR_EMAIL"] = "bench@example.invalid"
    env["GIT_COMMITTER_NAME"] = "bench"
    env["GIT_COMMITTER_EMAIL"] = "bench@example.invalid"
    subprocess.run(
        ["git", "-C", str(cwd), *args],
        check=True,
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )


def _on_rm_err(func, path, _exc_info):
    try:
        os.chmod(path, 0o700)
        func(path)
    except OSError:
        pass


def force_rmtree(root: Path) -> None:
    if not root.exists():
        return
    for dirpath, _, _ in os.walk(root):
        try:
            os.chmod(dirpath, 0o755)
        except OSError:
            pass
    shutil.rmtree(root, onerror=_on_rm_err)


def gen_correctness(root: Path) -> None:
    force_rmtree(root)
    root.mkdir(parents=True)

    # 1. Node/pnpm project with hard links and junction/symlink loop
    node_proj = root / "app-node"
    write_bytes(node_proj / "package.json", b'{"name":"app-node"}\n')
    nm = node_proj / "node_modules"
    pkg_a = nm / "pkg-a"
    write_bytes(pkg_a / "index.js", b"a" * 8192)
    write_bytes(pkg_a / "util.js", b"b" * 4096)
    # Hard link simulating pnpm store reuse
    pkg_b = nm / "pkg-b"
    pkg_b.mkdir(parents=True, exist_ok=True)
    os.link(pkg_a / "index.js", pkg_b / "index-hardlink.js")
    # Another hard link outside node_modules inside root (global dedup check)
    store = root / "pnpm-backing"
    store.mkdir(parents=True, exist_ok=True)
    os.link(pkg_a / "util.js", store / "util-store.js")
    # Directory junction / symlink pointing back to node_proj (cycle!)
    make_junction_or_symlink(nm / "self-cycle-link", node_proj)
    # Next.js cache + turbo cache
    write_bytes(node_proj / ".next" / "build-manifest.json", b"{}" * 2000)
    write_bytes(node_proj / ".turbo" / "cache.bin", b"t" * 5000)

    # 2. Rust project with Cargo.toml + target + sparse file + Unicode names
    rust_proj = root / "app-rust"
    write_bytes(rust_proj / "Cargo.toml", b'[package]\nname = "app-rust"\nversion = "0.1.0"\n')
    tgt = rust_proj / "target" / "debug"
    write_bytes(tgt / "app.bin", b"r" * 16384)
    # Sparse file: 1 MiB logical, tiny allocated
    make_sparse_file(tgt / "sparse.dat", 1024 * 1024)
    # Unicode filenames (accented, CJK, emoji, spaces, quotes)
    write_bytes(tgt / "caf\u00e9-\u65e5\u672c\u8a9e.txt", b"u" * 1234)
    write_bytes(tgt / "space name 'single'.log", b"s" * 777)

    # 3. Python venv with pyvenv.cfg
    py_proj = root / "app-py"
    write_bytes(py_proj / "pyproject.toml", b'[project]\nname = "app-py"\n')
    write_bytes(py_proj / ".venv" / "pyvenv.cfg", b"home = /usr/bin\n")
    write_bytes(py_proj / ".venv" / "lib" / "site.py", b"p" * 6000)

    # 4. Blood project with package.blood + .blood cache
    bl_proj = root / "app-blood"
    write_bytes(bl_proj / "package.blood", b'Package { name: "app-blood" }\n')
    write_bytes(bl_proj / ".blood" / "store" / "index.bin", b"k" * 9000)

    # 5. Unmarked DECOY directories (MUST NOT be reported as artifacts!)
    decoy = root / "not-a-project"
    write_bytes(decoy / "target" / "data.txt", b"d" * 2048)
    write_bytes(decoy / "node_modules" / "notes.txt", b"n" * 2048)
    write_bytes(decoy / "dist" / "keep.txt", b"x" * 2048)
    write_bytes(decoy / "build" / "keep.txt", b"y" * 2048)
    write_bytes(decoy / ".blood" / "keep.txt", b"z" * 2048)
    write_bytes(decoy / ".venv" / "not-a-venv.txt", b"v" * 2048)

    # 6. Long path (> 280 chars on Windows using \\?\ prefix)
    long_base = rust_proj / "target" / "long"
    seg = "segment_0123456789abcdef_"
    parts = [f"{seg}{i:02d}" for i in range(12)]  # ~324 chars relative!
    if IS_WIN:
        abs_long = "\\\\?\\" + str(long_base.resolve()) + "\\" + "\\".join(parts)
        os.makedirs(abs_long, exist_ok=True)
        with open(abs_long + "\\deep_file.bin", "wb") as f:
            f.write(b"L" * 4096)
    else:
        p = long_base
        for part in parts:
            p = p / part
        p.mkdir(parents=True, exist_ok=True)
        write_bytes(p / "deep_file.bin", b"L" * 4096)

    # 7. Access-denied directory on Linux (skipped on Windows where ACLs need icacls)
    if not IS_WIN:
        denied = root / "no-access"
        denied.mkdir(parents=True, exist_ok=True)
        write_bytes(denied / "secret.txt", b"hidden")
        os.chmod(denied, 0o000)

    # 8. Symlink to a file (POSIX; on Windows symlink may need dev mode, so try gracefully)
    try:
        os.symlink(str(pkg_a / "index.js"), str(root / "file-symlink.js"))
    except OSError:
        pass


def gen_worktrees(root: Path) -> None:
    force_rmtree(root)
    root.mkdir(parents=True)

    # Bare "remote" repository
    remote = root / "_bare_remote.git"
    remote.mkdir()
    run_git(remote, ["init", "--bare"])

    # Main repo
    main_repo = root / "wt-main-clean"
    main_repo.mkdir()
    run_git(main_repo, ["init", "-b", "main"])
    run_git(main_repo, ["remote", "add", "origin", str(remote.resolve())])
    write_bytes(main_repo / "README.md", b"hello\n")
    run_git(main_repo, ["add", "README.md"])
    run_git(main_repo, ["commit", "-m", "initial"])
    run_git(main_repo, ["push", "-u", "origin", "main"])

    # Linked worktree 1: clean & synced -> safe-looking
    wt_clean = (root / "wt-clean-synced").resolve()
    run_git(main_repo, ["branch", "feat-clean", "main"])
    run_git(main_repo, ["push", "-u", "origin", "feat-clean"])
    run_git(main_repo, ["worktree", "add", str(wt_clean), "feat-clean"])
    run_git(wt_clean, ["branch", "--set-upstream-to=origin/feat-clean", "feat-clean"])

    # Linked worktree 2: uncommitted modification -> has unsaved work
    wt_dirty = (root / "wt-dirty-mod").resolve()
    run_git(main_repo, ["branch", "feat-dirty", "main"])
    run_git(main_repo, ["push", "-u", "origin", "feat-dirty"])
    run_git(main_repo, ["worktree", "add", str(wt_dirty), "feat-dirty"])
    run_git(wt_dirty, ["branch", "--set-upstream-to=origin/feat-dirty", "feat-dirty"])
    write_bytes(wt_dirty / "README.md", b"modified\n")

    # Linked worktree 3: untracked file -> has unsaved work
    wt_untracked = (root / "wt-untracked").resolve()
    run_git(main_repo, ["branch", "feat-untracked", "main"])
    run_git(main_repo, ["push", "-u", "origin", "feat-untracked"])
    run_git(main_repo, ["worktree", "add", str(wt_untracked), "feat-untracked"])
    run_git(wt_untracked, ["branch", "--set-upstream-to=origin/feat-untracked", "feat-untracked"])
    write_bytes(wt_untracked / "new_file.txt", b"untracked\n")

    # Linked worktree 4: unpushed commit -> has unsaved work
    wt_unpushed = (root / "wt-unpushed").resolve()
    run_git(main_repo, ["branch", "feat-unpushed", "main"])
    run_git(main_repo, ["push", "-u", "origin", "feat-unpushed"])
    run_git(main_repo, ["worktree", "add", str(wt_unpushed), "feat-unpushed"])
    run_git(wt_unpushed, ["branch", "--set-upstream-to=origin/feat-unpushed", "feat-unpushed"])
    write_bytes(wt_unpushed / "commit2.txt", b"ahead\n")
    run_git(wt_unpushed, ["add", "commit2.txt"])
    run_git(wt_unpushed, ["commit", "-m", "unpushed work"])

    # Linked worktree 5: detached HEAD (clean) -> unknown
    wt_detached = (root / "wt-detached").resolve()
    run_git(main_repo, ["worktree", "add", "--detach", str(wt_detached), "HEAD"])

    # Linked worktree 6: local branch with no upstream, no extra commits -> unknown
    wt_no_up = (root / "wt-no-upstream").resolve()
    run_git(main_repo, ["worktree", "add", "-b", "local-only", str(wt_no_up), "main"])

    # Broken worktree: .git file points to missing gitdir -> unknown
    wt_broken = root / "wt-broken"
    wt_broken.mkdir()
    write_bytes(wt_broken / ".git", b"gitdir: /nonexistent/path/nowhere\n")


def gen_bench(root: Path, projects: int, files_per_nm: int) -> None:
    force_rmtree(root)
    root.mkdir(parents=True)

    # Create a backing pnpm-like store for hard links
    store = root / ".pnpm-backing-store"
    store.mkdir(parents=True)
    store_files = []
    payload = b"x" * 2048
    for i in range(200):
        p = store / f"s{i // 20:02d}" / f"blob_{i:04d}.js"
        write_bytes(p, payload)
        store_files.append(p)

    file_count = 200
    for proj_idx in range(projects):
        proj = root / f"worktree-{proj_idx:03d}"
        write_bytes(proj / "package.json", b'{"name":"wt"}\n')
        write_bytes(proj / "Cargo.toml", b'[package]\nname="wt"\n')
        write_bytes(proj / "package.blood", b'Package { name: "wt" }\n')
        file_count += 3

        # node_modules: mix of unique files + hard links + symlinks
        nm = proj / "node_modules"
        pkgs = 25
        per_pkg = max(1, files_per_nm // pkgs)
        for p_idx in range(pkgs):
            pdir = nm / f"@scope-{p_idx % 5}" / f"pkg-{p_idx:03d}"
            pdir.mkdir(parents=True, exist_ok=True)
            for f_idx in range(per_pkg):
                fpath = pdir / f"mod_{f_idx:04d}.js"
                if (f_idx % 4) == 0:
                    os.link(store_files[(proj_idx * 7 + p_idx * 3 + f_idx) % len(store_files)], fpath)
                else:
                    with open(fpath, "wb") as f:
                        f.write(b"j" * (512 + ((f_idx * 131) % 4096)))
                file_count += 1
        # Add a symlink inside node_modules (pnpm-style)
        try:
            make_junction_or_symlink(nm / "link-to-proj", proj)
        except OSError:
            pass

        # target/debug: Rust artifacts + 1 sparse file
        tdir = proj / "target" / "debug" / "deps"
        tdir.mkdir(parents=True, exist_ok=True)
        for r_idx in range(120):
            with open(tdir / f"crate_{r_idx:04d}.rlib", "wb") as f:
                f.write(b"r" * (1024 + ((r_idx * 257) % 8192)))
            file_count += 1
        make_sparse_file(proj / "target" / "debug" / "sparse.bin", 512 * 1024)
        file_count += 1

        # .next cache
        ndir = proj / ".next" / "static" / "chunks"
        ndir.mkdir(parents=True, exist_ok=True)
        for c_idx in range(60):
            with open(ndir / f"chunk_{c_idx:03d}.js", "wb") as f:
                f.write(b"n" * 2048)
            file_count += 1

        # .blood cache
        bdir = proj / ".blood" / "store"
        bdir.mkdir(parents=True, exist_ok=True)
        for b_idx in range(20):
            with open(bdir / f"obj_{b_idx:03d}.k2", "wb") as f:
                f.write(b"b" * 4096)
            file_count += 1

    print(f"Generated bench tree at {root}: {projects} projects, ~{file_count} files")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=["correctness", "worktrees", "bench"], required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--projects", type=int, default=40)
    ap.add_argument("--files-per-nm", type=int, default=1200)
    args = ap.parse_args()
    out = Path(args.out)
    if args.mode == "correctness":
        gen_correctness(out)
    elif args.mode == "worktrees":
        gen_worktrees(out)
    else:
        gen_bench(out, args.projects, args.files_per_nm)


if __name__ == "__main__":
    main()
