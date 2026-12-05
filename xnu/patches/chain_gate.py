#!/usr/bin/env python3
"""CHAIN gate for xnu/patches (S3, PATCH_AUDIT22).

Two modes, both exit non-zero on a real chain defect:

  replay : rebuild a throw-away tree from the packaging seed, apply every
           top-level *.patch in lexicographic order (same order as dxb-build.sh),
           and assert per-step `index a..b` pre/post blobs plus the terminal blob
           of every file in CHAIN.json. Any skipped/failed patch is a hard fail.
  check-log : scan a CI job log for `Applying patch: <path>` / `Skipping patch ...`
           and assert the applied set equals the manifest exactly. Skipping a
           top-level patch outside the explicit allowlist is a hard fail.

The replay never runs in the workspace: it extracts `git archive` of the seed
commit into a temp dir and builds there. The seed is the packaging baseline
(before any top-level patch); for CI that is the xnu checkout, for host audits
it is a local baseline repo.

Usage:
  python chain_gate.py replay --seed PATH [--seed-commit REF] [--reverse]
  python chain_gate.py check-log LOGFILE
  python chain_gate.py write-manifest --seed PATH [--seed-commit REF]

Options: --manifest PATH (default <script dir>/CHAIN.json),
         --patches DIR (default <script dir>),
         --workdir DIR (default tempfile.mkdtemp()),
         --allow-skip NAME (repeatable).
"""
import argparse
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))


def git(args, cwd, binary=False):
    p = subprocess.run(["git"] + args, cwd=cwd, capture_output=True)
    out = p.stdout if binary else p.stdout.decode("utf-8", "replace")
    err = p.stderr.decode("utf-8", "replace")
    return p.returncode, out, err


def blob(treeish, path, cwd):
    rc, out, _ = git(["rev-parse", "%s:%s" % (treeish, path)], cwd)
    return out.strip() if rc == 0 else ""


def parse_indexes(patch_path):
    """Return ordered [(file, a, b)] for every diff section carrying an index line."""
    rows, cur = [], None
    with open(patch_path, "rb") as fh:
        for raw in fh:
            line = raw.decode("utf-8", "replace").rstrip("\n")
            m = re.match(r"diff --git a/(\S+) b/(\S+)", line)
            if m:
                cur = m.group(2)
                continue
            m = re.match(r"index ([0-9a-f]+)\.\.([0-9a-f]+)", line)
            if m and cur:
                rows.append((cur, m.group(1), m.group(2)))
                cur = None
    return rows


def parse_touched(patch_path):
    out = []
    with open(patch_path, "rb") as fh:
        for raw in fh:
            m = re.match(r"diff --git a/(\S+) b/(\S+)",
                         raw.decode("utf-8", "replace").rstrip("\n"))
            if m and m.group(2) not in out:
                out.append(m.group(2))
    return out


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_manifest(path):
    if not os.path.exists(path):
        sys.exit("GATE FAIL: manifest missing: %s (run write-manifest)" % path)
    with open(path, encoding="utf-8") as fh:
        return json.load(fh)


def patch_list(patches_dir):
    return sorted(f for f in os.listdir(patches_dir) if f.endswith(".patch"))


def seed_repo(seed, commit, workdir):
    if not os.path.isdir(os.path.join(seed, ".git")):
        sys.exit("GATE FAIL: --seed is not a git repo: %s" % seed)
    ref = commit or "HEAD"
    rc, out, err = git(["rev-parse", ref + "^{tree}"], seed)
    if rc != 0:
        sys.exit("GATE FAIL: bad seed ref %s: %s" % (ref, err.strip()))
    seed_tree = out.strip()
    os.makedirs(workdir, exist_ok=True)
    rc, data, err = git(["archive", "--format=tar", ref], seed, binary=True)
    if rc != 0:
        sys.exit("GATE FAIL: seed archive failed: %s" % err.strip())
    with tarfile.open(fileobj=io.BytesIO(data)) as tf:
        tf.extractall(workdir)
    for cmd in (["init", "-q"], ["config", "core.autocrlf", "false"],
                ["config", "user.email", "gate@local"],
                ["config", "user.name", "chain-gate"],
                ["add", "-A"], ["commit", "-q", "-m", "seed"]):
        rc, _, err = git(cmd, workdir)
        if rc != 0 and cmd[0] != "commit":
            sys.exit("GATE FAIL: git %s: %s" % (cmd[0], err.strip()))
    return seed_tree


def replay(args):
    manifest = load_manifest(args.manifest)
    patches_dir = args.patches
    on_disk = patch_list(patches_dir)
    expected = manifest["patches"]
    if on_disk != expected:
        return fail("top-level set differs from CHAIN.json: added=%s removed=%s"
                    % (sorted(set(on_disk) - set(expected)), sorted(set(expected) - set(on_disk))))
    # G1: byte identity and index coverage are gate constants, not observations.
    declared = manifest.get("sha256") or {}
    if len(declared) != len(expected):
        return fail("manifest sha256 covers %d/%d patches (run write-manifest)"
                    % (len(declared), len(expected)))
    for name in expected:
        got = sha256_file(os.path.join(patches_dir, name))
        if got != declared.get(name):
            return fail("patch bytes differ from manifest: %s (%s != %s)"
                        % (name, got[:12], (declared.get(name) or "missing")[:12]))
    actual_no_index = [n for n in expected if not parse_indexes(os.path.join(patches_dir, n))]
    if actual_no_index != (manifest.get("no_index") or []):
        return fail("no_index set differs from manifest: added=%s removed=%s"
                    % (sorted(set(actual_no_index) - set(manifest.get("no_index") or [])),
                       sorted(set(manifest.get("no_index") or []) - set(actual_no_index))))
    workdir = args.workdir or tempfile.mkdtemp(prefix="chain-gate-")
    fresh = os.path.isdir(os.path.join(workdir, ".git"))
    if fresh:
        print("reusing replay tree", workdir)
    else:
        tree = seed_repo(args.seed, args.seed_commit, workdir)
        want = manifest.get("seed", {}).get("tree")
        if want and want != tree:
            return fail("seed tree %s != manifest %s" % (tree, want))
    rows, bad = [], []
    for name in expected:
        patch = os.path.join(patches_dir, name)
        pre = git(["rev-parse", "HEAD"], workdir)[1].strip()
        rc, out, err = git(["apply", "--verbose", patch], workdir)
        if rc != 0:
            bad.append({"patch": name, "error": (out + err).strip()[-400:]})
            continue
        git(["add", "-A"], workdir)
        git(["commit", "-q", "-m", "f-" + name], workdir)
        post = git(["rev-parse", "HEAD"], workdir)[1].strip()
        for path, a, b in parse_indexes(patch):
            pa, pb = blob(pre, path, workdir), blob(post, path, workdir)
            ok = pa.startswith(a) and pb.startswith(b)
            rows.append({"patch": name, "file": path, "declared": a + ".." + b,
                         "actual": pa[:7] + ".." + pb[:7], "ok": ok})
            if not ok:
                bad.append({"patch": name, "file": path, "declared": a + ".." + b,
                            "actual": pa[:7] + ".." + pb[:7]})
    want_steps = manifest.get("index_steps")
    want_ok = manifest.get("index_ok")
    if want_steps is not None and len(rows) != want_steps:
        bad.append({"index_steps_declared": want_steps, "index_steps_actual": len(rows)})
    actual_ok = len([r for r in rows if r["ok"]])
    if want_ok is not None and actual_ok != want_ok:
        bad.append({"index_ok_declared": want_ok, "index_ok_actual": actual_ok})
    head = git(["rev-parse", "HEAD"], workdir)[1].strip()
    terms = {}
    for entry in manifest["files"]:
        got = blob(head, entry["file"], workdir)[:7]
        terms[entry["file"]] = got
        if entry.get("terminal") and not got.startswith(entry["terminal"][:7]):
            bad.append({"file": entry["file"], "terminal_declared": entry["terminal"],
                        "terminal_actual": got})
    if args.reverse:
        for name in reversed(expected):
            rc, out, err = git(["apply", "-R", os.path.join(patches_dir, name)], workdir)
            if rc != 0:
                bad.append({"patch": name, "reverse_error": (out + err).strip()[-300:]})
            else:
                git(["add", "-A"], workdir)
                git(["commit", "-q", "-m", "r-" + name], workdir)
        if git(["rev-parse", "HEAD^{tree}"], workdir)[1].strip() != manifest["seed"]["tree"] \
                and manifest["seed"].get("tree"):
            bad.append({"reverse": "did not return to seed tree"})
    print(json.dumps({"mode": "replay", "patches": len(expected), "index_steps": len(rows),
                      "index_ok": len(rows) - len([r for r in rows if not r["ok"]]),
                      "terminals": terms, "failures": bad}, indent=1))
    return 0 if not bad else 2


def check_log(args):
    manifest = load_manifest(args.manifest)
    expected = set(manifest["patches"])
    allow = set(manifest.get("allow_skip", [])) | set(args.allow_skip or [])
    applied, skipped, missing_lines = set(), [], 0
    applied_re = re.compile(r"Applying patch:\s*(\S+)")
    skip_re = re.compile(r"Skipping patch\s+(\S+)")
    with open(args.check_log, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            m = applied_re.search(line)
            if m:
                applied.add(os.path.basename(m.group(1)))
                continue
            m = skip_re.search(line)
            if m:
                skipped.append(os.path.basename(m.group(1)))
    bad = []
    missing = sorted(expected - applied)
    if missing:
        bad.append({"missing_applied": missing})
    # A CI log also carries other patch families (the 0559 log has 539 applied
    # lines from every lane). Only our own names can fail the gate by default;
    # --strict-extra is for a patch dir that is known to hold xnu/patches only.
    extra = sorted(applied - expected - allow)
    if extra and args.strict_extra:
        bad.append({"unexpected_applied": extra})
    # Skipping one of ours is always a defect (it is how 0566/0624 were lost).
    bad_skips = [s for s in skipped if s in expected and s not in allow]
    if bad_skips:
        bad.append({"unsupported_skip": bad_skips})
    other_skips = [s for s in skipped if s not in expected]
    print(json.dumps({"mode": "check-log", "expected": len(expected),
                      "applied": len(applied), "skipped": len(skipped),
                      "allow_skip": sorted(allow),
                      "other_family_applied": len(extra),
                      "other_family_skipped": other_skips,
                      "failures": bad}, indent=1))
    return 0 if not bad else 2


def write_manifest(args):
    manifest = load_manifest(args.manifest) if os.path.exists(args.manifest) else {}
    workdir = args.workdir or tempfile.mkdtemp(prefix="chain-manifest-")
    tree = seed_repo(args.seed, args.seed_commit, workdir)
    names = patch_list(args.patches)
    files, steps = {}, []
    for name in names:
        patch = os.path.join(args.patches, name)
        pre = git(["rev-parse", "HEAD"], workdir)[1].strip()
        rc, out, err = git(["apply", patch], workdir)
        if rc != 0:
            sys.exit("MANIFEST FAIL: %s: %s" % (name, (out + err).strip()[-300:]))
        git(["add", "-A"], workdir)
        git(["commit", "-q", "-m", "f-" + name], workdir)
        post = git(["rev-parse", "HEAD"], workdir)[1].strip()
        idx = {p: (a, b) for p, a, b in parse_indexes(patch)}
        for path in parse_touched(patch):
            pa, pb = blob(pre, path, workdir), blob(post, path, workdir)
            entry = {"patch": name, "pre": pa, "post": pb}
            if path in idx:
                a, b = idx[path]
                entry["declared"] = a + ".." + b
                entry["ok"] = pa.startswith(a) and pb.startswith(b)
                steps.append(entry)
            files.setdefault(path, []).append(entry)
    head = git(["rev-parse", "HEAD"], workdir)[1].strip()
    file_rows = []
    for path, entries in sorted(files.items()):
        file_rows.append({"file": path, "terminal": blob(head, path, workdir),
                          "steps": entries})
    no_index = [n for n in names if not parse_indexes(os.path.join(args.patches, n))]
    doc = {
        "schema": 1,
        "generated": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
        "generator": "xnu/patches/chain_gate.py write-manifest",
        "seed": {"tree": tree, "commit": args.seed_commit or "HEAD",
                 "repo": os.path.abspath(args.seed)},
        "patch_count": len(names),
        "patches": names,
        "no_index": no_index,
        "files": file_rows,
        "index_steps": len(steps),
        "index_ok": len([s for s in steps if s.get("ok")]),
        "allow_skip": manifest.get("allow_skip", []),
        "promotions": manifest.get("promotions", []),
        "pending": manifest.get("pending", []),
        "sha256": {n: sha256_file(os.path.join(args.patches, n)) for n in names},
    }
    old_steps = manifest.get("index_steps")
    old_no_index = manifest.get("no_index")
    regressions = []
    if old_steps is not None and len(steps) < old_steps:
        regressions.append("index_steps %d -> %d" % (old_steps, len(steps)))
    if old_no_index is not None and sorted(no_index) != sorted(old_no_index):
        regressions.append("no_index %d -> %d" % (len(old_no_index), len(no_index)))
    if regressions and not args.accept_index_regression:
        sys.exit("MANIFEST FAIL: index coverage regressed: %s "
                 "(pass --accept-index-regression to override; manifest not written)"
                 % "; ".join(regressions))
    if doc["index_steps"] != doc["index_ok"]:
        sys.exit("MANIFEST FAIL: index_steps %d != index_ok %d; manifest not written"
                 % (doc["index_steps"], doc["index_ok"]))
    tmp = args.manifest + ".tmp"
    with open(tmp, "w", encoding="utf-8") as fh:
        json.dump(doc, fh, indent=1, ensure_ascii=False)
        fh.write("\n")
    os.replace(tmp, args.manifest)
    print(json.dumps({"mode": "write-manifest", "manifest": args.manifest,
                      "patches": len(names), "index_steps": len(steps),
                      "index_ok": doc["index_ok"], "seed_tree": tree,
                      "no_index": no_index}, indent=1))
    return 0


def fail(msg):
    print("GATE FAIL: " + msg)
    return 2


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["replay", "check-log", "write-manifest"])
    ap.add_argument("--manifest", default=os.path.join(HERE, "CHAIN.json"))
    ap.add_argument("--patches", default=HERE)
    ap.add_argument("--seed", help="git repo holding the pre-patch packaging baseline")
    ap.add_argument("--seed-commit", default=None)
    ap.add_argument("--workdir", default=None)
    ap.add_argument("--reverse", action="store_true")
    ap.add_argument("--allow-skip", action="append", default=None)
    ap.add_argument("--strict-extra", action="store_true",
                    help="fail when applied names outside the manifest appear")
    ap.add_argument("--accept-index-regression", action="store_true",
                    help="write-manifest may reduce index_steps or change no_index")
    ap.add_argument("logfile", nargs="?")
    args = ap.parse_args()
    # `git apply` runs with cwd=replay worktree, so relative path arguments
    # would be resolved against the fixture.  Pin them to the caller's cwd.
    for name in ("manifest", "patches", "seed"):
        value = getattr(args, name)
        if value:
            setattr(args, name, os.path.abspath(value))
    if args.workdir:
        args.workdir = os.path.abspath(args.workdir)
    if args.mode == "check-log":
        if not args.logfile:
            ap.error("check-log needs a log file")
        args.check_log = args.logfile
        return check_log(args)
    if not args.seed:
        ap.error("%s needs --seed" % args.mode)
    if args.mode == "replay":
        return replay(args)
    return write_manifest(args)


if __name__ == "__main__":
    sys.exit(main())