#!/usr/bin/env python3
"""Failing-first verification tests for items 1, 2, 3, 4.

Usage: python -I tests/new_checks.py OUTDIR path/to/sweepwt[.exe]
"""
import json
import os
import pathlib
import shutil
import subprocess
import sys
import time

out = pathlib.Path(sys.argv[1]).resolve()
exe = str(pathlib.Path(sys.argv[2]).resolve())
out.mkdir(parents=True, exist_ok=False)

env = dict(
    os.environ,
    GIT_CONFIG_NOSYSTEM="1",
    GIT_CONFIG_GLOBAL=str(out / "gitconfig"),
)
(out / "gitconfig").write_text(
    '[user]\nname=t\nemail=t@example.invalid\n'
    '[init]\ndefaultBranch=main\n'
    '[protocol "file"]\nallow=always\n'
    '[core]\nautocrlf=false\n'
)


def g(d, *a, ok=True):
    r = subprocess.run(["git", "-C", str(d), *a], env=env, capture_output=True, text=True)
    if ok and r.returncode:
        raise RuntimeError(f"git {a} failed: {r.stderr}")
    return r.stdout.strip()


def wr(p, s):
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(s, newline="\n")


failures = []


def check(name, cond, detail=""):
    if cond:
        print(f"PASS: {name}")
    else:
        print(f"FAIL: {name} -- {detail}")
        failures.append((name, detail))


# --- Test 1: last_written uses mtime ONLY and is invariant across repeated scans ---
t1 = out / "t1_last_written"
wr(t1 / "package.json", "{}")
f1 = t1 / "node_modules" / "pkg" / "index.js"
wr(f1, "console.log(1);\n")
old_mtime = 1766016000  # 2025-12-18T00:00:00Z
new_atime = int(time.time())
os.utime(f1, (new_atime, old_mtime))
os.utime(t1 / "node_modules" / "pkg", (new_atime, old_mtime))
os.utime(t1 / "node_modules", (new_atime, old_mtime))

p1 = subprocess.run([exe, "scan", "--json", str(t1)], capture_output=True, text=True)
j1 = json.loads(p1.stdout) if p1.returncode == 0 else {}
art1 = j1.get("artifacts", [{}])[0] if j1.get("artifacts") else {}
has_lw = "last_written_s" in art1
lw1 = art1.get("last_written_s", -1)
check("1a. artifact reports last_written_s == old mtime (ignores atime)", has_lw and lw1 == old_mtime, f"art={art1}")

# Run a second scan and verify last_written_s did not change
p2 = subprocess.run([exe, "scan", "--json", str(t1)], capture_output=True, text=True)
j2 = json.loads(p2.stdout) if p2.returncode == 0 else {}
art2 = j2.get("artifacts", [{}])[0] if j2.get("artifacts") else {}
lw2 = art2.get("last_written_s", -2)
check("1b. second scan keeps identical last_written_s", lw1 == lw2 and lw2 == old_mtime, f"lw1={lw1} lw2={lw2}")


# --- Test 2: top-level worktrees by default + clean detached submodule is NOT unknown ---
t2 = out / "t2_sub_clean"
rem = out / "_rem"
rem.mkdir()
sb = rem / "sub.git"
subprocess.run(["git", "init", "-q", "--bare", str(sb)], env=env, check=True)
sd = out / "_sub_src"
sd.mkdir()
g(sd, "init", "-q", "-b", "main")
g(sd, "remote", "add", "origin", sb.as_posix())
wr(sd / "lib.txt", "v1\n")
g(sd, "add", ".")
g(sd, "commit", "-qm", "sub init")
g(sd, "push", "-qu", "origin", "main")

mb = rem / "main.git"
subprocess.run(["git", "init", "-q", "--bare", str(mb)], env=env, check=True)
md = t2 / "proj-with-clean-sub"
md.mkdir(parents=True)
g(md, "init", "-q", "-b", "main")
g(md, "remote", "add", "origin", mb.as_posix())
wr(md / "a.txt", "1\n")
g(md, "submodule", "add", "-q", sb.as_posix(), "sub")
g(md, "add", ".")
g(md, "commit", "-qm", "add sub")
g(md, "push", "-qu", "origin", "main")

p_wt = subprocess.run([exe, "worktrees", "--json", str(t2)], env=env, capture_output=True, text=True)
j_wt = json.loads(p_wt.stdout) if p_wt.returncode == 0 else {}
check("2a. default worktrees lists only top-level (1, not 2)", j_wt.get("total_worktrees") == 1, f"got={j_wt.get('total_worktrees')}")
w0 = j_wt.get("worktrees", [{}])[0] if j_wt.get("worktrees") else {}
check("2b. parent with clean detached submodule is nothing-unsaved-found", w0.get("classification") == "nothing-unsaved-found", f"w0={w0}")


# --- Test 4: --check-remote (same / ahead / gone + rce.py 0 markers) ---
t4 = out / "t4_remote"
t4.mkdir()


def mk_repo(name):
    b = rem / f"{name}.git"
    subprocess.run(["git", "init", "-q", "--bare", str(b)], env=env, check=True)
    d = t4 / name
    d.mkdir()
    g(d, "init", "-q", "-b", "main")
    g(d, "remote", "add", "origin", b.as_posix())
    wr(d / "a.txt", "1\n")
    g(d, "add", ".")
    g(d, "commit", "-qm", "init")
    g(d, "push", "-qu", "origin", "main")
    return d, b


# 4a: same commit
d_same, _ = mk_repo("r-same")
# 4b: remote gone (not pruned locally)
d_gone, b_gone = mk_repo("r-gone")
g(d_gone, "switch", "-qc", "feat")
wr(d_gone / "f.txt", "f\n")
g(d_gone, "add", ".")
g(d_gone, "commit", "-qm", "feat")
g(d_gone, "push", "-qu", "origin", "feat")
g(b_gone, "branch", "-D", "feat")
# 4c: remote ahead (another clone pushed a commit to origin/main)
d_ahead, b_ahead = mk_repo("r-ahead")
d_other = out / "_other_clone"
subprocess.run(["git", "clone", "-q", b_ahead.as_posix(), str(d_other)], env=env, check=True)
wr(d_other / "remote_new.txt", "r\n")
g(d_other, "add", ".")
g(d_other, "commit", "-qm", "remote ahead")
g(d_other, "push", "-q", "origin", "main")

p_rem = subprocess.run([exe, "worktrees", "--json", "--check-remote", str(t4)], env=env, capture_output=True, text=True)
if p_rem.returncode != 0:
    check("4. --check-remote flag accepted", False, f"rc={p_rem.returncode} err={p_rem.stderr}")
else:
    j_rem = json.loads(p_rem.stdout)
    by_n = {pathlib.Path(w["path"]).name: w for w in j_rem.get("worktrees", [])}
    check("4a. r-same stays nothing-unsaved-found with same remote status",
          by_n.get("r-same", {}).get("classification") == "nothing-unsaved-found"
          and "same commit" in by_n.get("r-same", {}).get("remote_status", ""),
          f"r-same={by_n.get('r-same')}")
    check("4b. r-gone becomes unknown with gone remote status",
          by_n.get("r-gone", {}).get("classification") == "unknown"
          and "gone" in by_n.get("r-gone", {}).get("remote_status", ""),
          f"r-gone={by_n.get('r-gone')}")
    check("4c. r-ahead reports ahead remote status",
          by_n.get("r-ahead", {}).get("classification") == "nothing-unsaved-found"
          and "ahead" in by_n.get("r-ahead", {}).get("remote_status", ""),
          f"r-ahead={by_n.get('r-ahead')}")

# 4d: --check-remote with unsafe local filter must NOT run ls-remote or filter
d_rce, _ = mk_repo("r-rce-filter")
mark = out / "rce_remote.MARK"
wr(d_rce / ".gitattributes", "a.txt filter=x\n")
g(d_rce, "add", ".gitattributes")
g(d_rce, "commit", "-qm", "attr")
g(d_rce, "push", "-q", "origin", "main")
g(d_rce, "config", "filter.x.clean", f"echo ran > '{mark.as_posix()}'; cat")
p_rce = subprocess.run([exe, "worktrees", "--json", "--check-remote", str(d_rce)], env=env, capture_output=True, text=True)
check("4d. --check-remote blocks unsafe filter with 0 markers",
      p_rce.returncode == 0 and not mark.exists()
      and json.loads(p_rce.stdout)["worktrees"][0]["classification"] == "unknown",
      f"rc={p_rce.returncode} mark={mark.exists()} out={p_rce.stdout[:200]}")

if failures:
    print(f"\nFAILED {len(failures)} check(s)")
    sys.exit(1)
print("\nALL NEW CHECKS PASSED")
