#!/usr/bin/env python3
"""Row-level replay of one CHAIN.json file chain on the CI seed pre-image.

PATCH_STABLE17 closed the 0573 downstream 11-row table against the post-staging
`seed-plus` tree (5,233 files).  That left one assumption unproven: the CI seed
is dxb + seed3 + seed3-extra, not seed-plus.  For `bsd/dev/sweet_usb.c` the
assumption can be discharged exactly: `xnu/patches/seed3/xnu/bsd/dev/sweet_usb.c`
hashes to the first declared pre blob, so the whole chain must replay on it.

This gate replays exactly the rows of one file entry from CHAIN.json:

  * the seed file must hash to the first row's declared `pre`;
  * every patch must touch only that file (a multi-file patch cannot be
    replayed in a one-file fixture, so it is reported, not guessed);
  * the patch's `index a..b` for that file must equal the row's pre/post;
  * every forward apply must produce the declared post blob;
  * the final blob must equal the entry's `terminal`;
  * reverse-applying every patch in reverse order must return to the seed blob.

Exit 0 only when every assertion holds; 2 on any defect.  Read-only with
respect to the repository: the replay happens in a temp git repo.

Usage:
  python3 seed_row_gate.py [--manifest CHAIN.json] [--patches DIR]
                           [--seed-root seed3/xnu] [--file bsd/dev/sweet_usb.c]
                           [--workdir DIR] [--keep]
"""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))


def git(args, cwd, binary=False):
    p = subprocess.run(["git"] + args, cwd=cwd, capture_output=True)
    out = p.stdout if binary else p.stdout.decode("utf-8", "replace")
    err = p.stderr.decode("utf-8", "replace")
    return p.returncode, out, err


def touched(patch_path):
    paths = []
    with open(patch_path, "rb") as fh:
        for raw in fh:
            line = raw.decode("utf-8", "replace").rstrip("\n")
            m = re.match(r"diff --git a/(\S+) b/(\S+)", line)
            if m and m.group(2) not in paths:
                paths.append(m.group(2))
    return paths


def index_for(patch_path, target):
    cur, rows = None, []
    with open(patch_path, "rb") as fh:
        for raw in fh:
            line = raw.decode("utf-8", "replace").rstrip("\n")
            m = re.match(r"diff --git a/(\S+) b/(\S+)", line)
            if m:
                cur = m.group(2)
                continue
            m = re.match(r"index ([0-9a-f]+)\.\.([0-9a-f]+)", line)
            if m and cur == target:
                rows.append((m.group(1), m.group(2)))
                cur = None
    return rows


def blob(repo, path, rev="HEAD"):
    rc, out, err = git(["rev-parse", "%s:%s" % (rev, path)], repo)
    if rc != 0:
        return None, err.strip()
    return out.strip(), ""


def replay(manifest_path, patches_dir, seed_root, target, workdir, keep):
    manifest = json.load(open(manifest_path, encoding="utf-8"))
    entry = next((e for e in manifest["files"] if e["file"] == target), None)
    if entry is None:
        return {"result": "FAIL", "failures": ["file %s not in manifest" % target]}

    src = os.path.join(seed_root, *target.split("/"))
    if not os.path.isfile(src):
        return {"result": "FAIL", "failures": ["seed file missing: %s" % src]}

    repo = workdir or tempfile.mkdtemp(prefix="seed-row-gate-")
    os.makedirs(os.path.join(repo, os.path.dirname(target)), exist_ok=True)
    shutil.copy2(src, os.path.join(repo, *target.split("/")))
    for cmd in (["init", "-q"], ["config", "user.email", "gate@local"],
                ["config", "user.name", "seed-row-gate"],
                ["config", "core.autocrlf", "false"],
                ["add", "-A"], ["commit", "-q", "-m", "seed"]):
        rc, _, err = git(cmd, repo)
        if rc != 0 and cmd[0] == "init":
            return {"result": "FAIL", "failures": ["git init: " + err.strip()]}

    rows, failures = [], []
    seed_hex, err = blob(repo, target)
    declared_pre = entry["steps"][0]["pre"]
    rows.append({"patch": "(seed)", "pre": seed_hex, "post": declared_pre,
                 "ok": seed_hex == declared_pre})
    if seed_hex != declared_pre:
        failures.append({"seed": "%s != %s" % (seed_hex, declared_pre)})

    for step in entry["steps"]:
        name = step["patch"]
        patch = os.path.join(patches_dir, name)
        if not os.path.isfile(patch):
            failures.append({"patch": name, "error": "missing patch file"})
            continue
        files = touched(patch)
        if files != [target]:
            failures.append({"patch": name, "error": "touches %s, fixture is one file" % files})
            continue
        idx = index_for(patch, target)
        if len(idx) != 1 or not (step["pre"].startswith(idx[0][0]) and step["post"].startswith(idx[0][1])):
            failures.append({"patch": name, "error": "index %s != manifest %s..%s"
                             % (idx, step["pre"][:7], step["post"][:7])})
            continue
        pre_hex, _ = blob(repo, target)
        rc, out, err = git(["apply", "--check", patch], repo)
        if rc == 0:
            rc, out, err = git(["apply", patch], repo)
        if rc != 0:
            failures.append({"patch": name, "error": (out + err).strip()[-400:]})
            continue
        git(["add", "-A"], repo)
        git(["commit", "-q", "-m", "f-" + name], repo)
        post_hex, _ = blob(repo, target)
        ok = pre_hex == step["pre"] and post_hex == step["post"]
        rows.append({"patch": name, "pre": pre_hex[:7], "post": post_hex[:7],
                     "declared": step["pre"][:7] + ".." + step["post"][:7], "ok": ok})
        if not ok:
            failures.append({"patch": name, "actual": "%s..%s" % (pre_hex[:7], post_hex[:7])})

    term_hex, _ = blob(repo, target)
    terminal_ok = term_hex == entry["terminal"]
    if not terminal_ok:
        failures.append({"terminal": "%s != %s" % (term_hex, entry["terminal"])})

    rev_ok = True
    for step in reversed(entry["steps"]):
        patch = os.path.join(patches_dir, step["patch"])
        rc, out, err = git(["apply", "-R", patch], repo)
        if rc == 0:
            git(["add", "-A"], repo)
            git(["commit", "-q", "-m", "r-" + step["patch"]], repo)
        else:
            rev_ok = False
            failures.append({"patch": step["patch"], "reverse_error": (out + err).strip()[-300:]})
    back_hex, _ = blob(repo, target)
    if back_hex != seed_hex:
        rev_ok = False
        failures.append({"reverse": "%s did not return to seed %s" % (back_hex, seed_hex)})

    result = {
        "mode": "seed-row-replay",
        "file": target,
        "seed": src,
        "seed_blob": seed_hex,
        "rows": len(entry["steps"]),
        "rows_ok": len([r for r in rows[1:] if r.get("ok")]),
        "terminal": term_hex,
        "terminal_declared": entry["terminal"],
        "terminal_ok": terminal_ok,
        "reverse_ok": rev_ok,
        "workdir": repo,
        "failures": failures,
        "result": "PASS" if not failures and terminal_ok and rev_ok else "FAIL",
    }
    if not keep and not workdir:
        shutil.rmtree(repo, ignore_errors=True)
        result.pop("workdir", None)
    return result


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--manifest", default=os.path.join(HERE, "CHAIN.json"))
    ap.add_argument("--patches", default=HERE)
    ap.add_argument("--seed-root", default=os.path.join(HERE, "seed3", "xnu"))
    ap.add_argument("--file", default="bsd/dev/sweet_usb.c")
    ap.add_argument("--workdir", default=None)
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    # `git apply` runs with cwd=replay tree, so a relative --patches path would
    # be resolved against the fixture instead of the caller's tree.  Pin every
    # path argument to the caller's cwd before any replay work starts.
    args.manifest = os.path.abspath(args.manifest)
    args.patches = os.path.abspath(args.patches)
    args.seed_root = os.path.abspath(args.seed_root)
    if args.workdir:
        args.workdir = os.path.abspath(args.workdir)
    out = replay(args.manifest, args.patches, args.seed_root, args.file,
                 args.workdir, args.keep)
    print(json.dumps(out, indent=1))
    return 0 if out["result"] == "PASS" else 2


if __name__ == "__main__":
    sys.exit(main())