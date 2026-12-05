#!/usr/bin/env python3
"""SPINE gate for xnu/patches (LANE_PATCH19).

The 64-patch chain is not a flat list: 15 patches that edit bsd/dev/pandora_bt.c
form one atomic unit. Measured skip-one replay on the packaging seed shows
0593 -> 0595 -> 0601 -> 0602 -> 0620 -> 0622 -> 0624 -> 0625 -> 0626 -> 0627
with fan-out 14/13/12/11/10/9/8/7/6/5, plus 0628/0629/0632/0677/0679 which can
only apply after all of the above. Skipping any one of them leaves a tree where
every later member fails; `git apply -3`, fuzz and reordering all fail the same
way (3-way probe: identical 15/14 victim counts), because the context lines are
text that the predecessor introduced.

dxb-build.sh treats any failed patch as `Skipping patch ...` and keeps going, so
that cascade is silent until the kernel misbehaves. This gate turns it into one
fail-fast verdict with root attribution, before the build starts.

Modes
  replay  host: clone the packaging seed into a scratch worktree, apply the chain
          in CHAIN.json order, fail the moment a spine member fails to apply.
          Exit 0 PASS, 2 chain/manifest defect, 3 spine broken, 4 unreadable.
  log     CI: parse a build job log; any skipped spine member is exit 3 with the
          root and blocked suffix, instead of N unrelated "skipping patch" lines.
  check   pre-build, seed-free: CHAIN.json/SPINE.json/patches consistency only.

Usage
  python spine_gate.py replay --seed <seed repo> [--seed-commit seed]
  python spine_gate.py log <job.log> [--allow-skip NAME ...]
  python spine_gate.py check
Options: --manifest PATH --spine PATH --patches DIR --json --keep
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
EXIT_PASS, EXIT_CHAIN, EXIT_SPINE, EXIT_UNREADABLE = 0, 2, 3, 4

APPLIED_RE = re.compile(r"Applying patch:\s*(\S+)")
SKIP_RE = re.compile(r"Skipping patch\s+(\S+)")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def load_json(path, what):
    try:
        with open(path, encoding="utf-8") as fh:
            return json.load(fh)
    except Exception as exc:  # noqa: BLE001
        print("SPINE FAIL: %s unreadable: %s" % (what, exc))
        raise SystemExit(EXIT_UNREADABLE)


def git(args, cwd):
    return subprocess.run(["git"] + args, cwd=cwd, capture_output=True, text=True)


def fail(code, msg, payload=None):
    print("SPINE FAIL: " + msg)
    if payload is not None:
        print(json.dumps(payload, indent=1, ensure_ascii=False))
    return code


def verify_set(args):
    """Shared, seed-free checks: patch set, chain pin, spine declaration."""
    manifest = load_json(args.manifest, "manifest")
    spine = load_json(args.spine, "spine map")
    if args.pin:
        got = sha256_file(args.manifest)
        want = spine.get("chain_sha256")
        if want and got != want:
            return fail(EXIT_CHAIN, "SPINE.json pins CHAIN.json %s, on disk %s"
                        % (want[:12], got[:12]))
    if spine.get("chain_patch_count") not in (None, len(manifest["patches"])):
        return fail(EXIT_CHAIN, "SPINE.json declares %s chain patches, manifest has %d"
                    % (spine.get("chain_patch_count"), len(manifest["patches"])))
    on_disk = sorted(f for f in os.listdir(args.patches) if f.endswith(".patch"))
    if on_disk != manifest["patches"]:
        return fail(EXIT_CHAIN, "patch set differs from CHAIN.json: added=%s removed=%s"
                    % (sorted(set(on_disk) - set(manifest["patches"])),
                       sorted(set(manifest["patches"]) - set(on_disk))))
    declared = manifest.get("sha256") or {}
    for name in manifest["patches"]:
        got = sha256_file(os.path.join(args.patches, name))
        if got != declared.get(name):
            return fail(EXIT_CHAIN, "patch bytes differ from manifest: %s (%s != %s)"
                        % (name, got[:12], (declared.get(name) or "missing")[:12]))
    chain = manifest["patches"]
    pos = {n: i for i, n in enumerate(chain)}
    groups = spine.get("groups") or []
    if not groups:
        return fail(EXIT_CHAIN, "SPINE.json declares no groups")
    seen = set()
    for g in groups:
        members = g.get("members") or []
        if not members:
            return fail(EXIT_CHAIN, "group %s has no members" % g.get("id"))
        missing = [m for m in members if m not in pos]
        if missing:
            return fail(EXIT_CHAIN, "group %s members not in chain: %s" % (g.get("id"), missing))
        if g.get("root") and g["root"] != members[0]:
            return fail(EXIT_CHAIN, "group %s root %s is not its first member"
                        % (g.get("id"), g.get("root")))
        if pos[members[0]] > pos[members[-1]]:
            return fail(EXIT_CHAIN, "group %s members are out of chain order" % g.get("id"))
        for m in members:
            if m in seen:
                return fail(EXIT_CHAIN, "patch %s is in two spine groups" % m)
            seen.add(m)
    return manifest, spine, pos


def group_of(spine, name):
    for g in spine["groups"]:
        if name in g["members"]:
            return g
    return None


def blocked_suffix(group, pos, failed):
    """Members of the group at or after `failed`, in chain order."""
    i = pos[failed]
    return [m for m in group["members"] if pos[m] >= i]


def check_mode(args):
    got = verify_set(args)
    if isinstance(got, int):
        return got
    manifest, spine, pos = got
    rows = []
    for g in spine["groups"]:
        rows.append({"group": g["id"], "file": g.get("file"), "root": g["root"],
                     "members": len(g["members"]),
                     "first_index": pos[g["members"][0]],
                     "max_fanout": max((g.get("fanout") or {}).values() or [0])})
    print(json.dumps({"mode": "check", "patches": len(manifest["patches"]),
                      "spine_groups": rows, "result": "PASS"}, indent=1, ensure_ascii=False))
    return EXIT_PASS


def replay_mode(args):
    got = verify_set(args)
    if isinstance(got, int):
        return got
    manifest, spine, pos = got
    chain = manifest["patches"]
    workdir = args.workdir or tempfile.mkdtemp(prefix="spine-gate-")
    try:
        if not os.path.isdir(os.path.join(workdir, ".git")):
            if os.path.exists(workdir):
                shutil.rmtree(workdir)
            r = git(["clone", "-q", "--no-hardlinks", args.seed, workdir], os.getcwd())
            if r.returncode:
                return fail(EXIT_UNREADABLE, "seed clone failed: %s" % r.stderr.strip())
            r = git(["checkout", "-q", args.seed_commit], workdir)
            if r.returncode:
                return fail(EXIT_UNREADABLE, "seed ref %s: %s" % (args.seed_commit, r.stderr.strip()))
        r = git(["rev-parse", "HEAD^{tree}"], workdir)
        tree = r.stdout.strip()
        want = (spine.get("seed") or {}).get("tree")
        if want and tree != want:
            return fail(EXIT_CHAIN, "seed tree %s != SPINE.json %s" % (tree[:12], want[:12]))

        applied, warned = [], []
        t0 = time.time()
        for name in chain:
            patch = os.path.join(args.patches, name)
            chk = git(["apply", "--check", patch], workdir)
            group = group_of(spine, name)
            if chk.returncode:
                err = (chk.stdout + chk.stderr).strip().splitlines()
                err = err[0] if err else ""
                if group is None and name in args.allow_missing:
                    warned.append({"patch": name, "skipped": "allowed"})
                    continue
                if group is not None:
                    suffix = blocked_suffix(group, pos, name)
                    return fail(EXIT_SPINE, "spine %s root=%s blocked=%d (%s)"
                                % (group["id"], name, len(suffix), err), {
                                    "mode": "replay", "group": group["id"], "root": name,
                                    "blocked": len(suffix), "blocked_members": suffix,
                                    "applied": len(applied), "error": err,
                                    "seconds": round(time.time() - t0, 2)})
                return fail(EXIT_CHAIN, "non-spine patch cannot apply: %s (%s)" % (name, err), {
                    "mode": "replay", "patch": name, "applied": len(applied), "error": err})
            r = git(["apply", patch], workdir)
            if r.returncode:
                err = (r.stdout + r.stderr).strip().splitlines()
                err = err[0] if err else ""
                return fail(EXIT_CHAIN, "patch applied in check but not in apply: %s (%s)"
                            % (name, err))
            applied.append(name)
        print(json.dumps({"mode": "replay", "patches": len(chain), "applied": len(applied),
                          "spine_groups": [g["id"] for g in spine["groups"]],
                          "warned": warned, "seed_tree": tree,
                          "seconds": round(time.time() - t0, 2), "result": "PASS"},
                         indent=1, ensure_ascii=False))
        return EXIT_PASS
    finally:
        if args.workdir is None and not args.keep:
            shutil.rmtree(workdir, ignore_errors=True)


def log_mode(args):
    got = verify_set(args)
    if isinstance(got, int):
        return got
    manifest, spine, pos = got
    chain = set(manifest["patches"])
    applied, skipped = set(), []
    try:
        with open(args.log, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                m = APPLIED_RE.search(line)
                if m:
                    applied.add(os.path.basename(m.group(1)))
                    continue
                m = SKIP_RE.search(line)
                if m:
                    skipped.append(os.path.basename(m.group(1)))
    except OSError as exc:
        return fail(EXIT_UNREADABLE, "log unreadable: %s" % exc)
    own_skips = [s for s in skipped if s in chain]
    spine_skips = [s for s in own_skips if group_of(spine, s)]
    if spine_skips:
        root = min(spine_skips, key=lambda n: pos[n])
        group = group_of(spine, root)
        suffix = blocked_suffix(group, pos, root)
        return fail(EXIT_SPINE, "spine %s root=%s blocked=%d (%s)"
                    % (group["id"], root, len(suffix),
                       "skipped in build log"), {
                        "mode": "log", "group": group["id"], "root": root,
                        "blocked": len(suffix), "blocked_members": suffix,
                        "spine_skips": spine_skips, "own_skips": own_skips,
                        "applied_own": len(applied & chain)})
    other = [s for s in own_skips if s not in args.allow_skip]
    if other:
        return fail(EXIT_CHAIN, "own patches skipped outside the spine: %s" % other,
                    {"mode": "log", "own_skips": other})
    missing = [n for n in manifest["patches"] if n not in applied and n not in args.allow_skip]
    if missing:
        return fail(EXIT_CHAIN, "own patches never applied: %s" % missing[:8],
                    {"mode": "log", "missing": missing[:32], "missing_total": len(missing)})
    print(json.dumps({"mode": "log", "applied_own": len(applied & chain),
                      "spine_skips": [], "allowed": sorted(set(args.allow_skip) & chain),
                      "result": "PASS"}, indent=1, ensure_ascii=False))
    return EXIT_PASS


def main(argv):
    ap = argparse.ArgumentParser(description="atomic spine gate for xnu/patches")
    ap.add_argument("mode", choices=["replay", "log", "check"])
    ap.add_argument("log", nargs="?")
    ap.add_argument("--manifest", default=os.path.join(HERE, "CHAIN.json"))
    ap.add_argument("--spine", default=os.path.join(HERE, "SPINE.json"))
    ap.add_argument("--patches", default=HERE)
    ap.add_argument("--seed", default=None)
    ap.add_argument("--seed-commit", default="HEAD")
    ap.add_argument("--workdir", default=None)
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--allow-missing", action="append", default=[])
    ap.add_argument("--allow-skip", action="append", default=[])
    ap.add_argument("--no-pin", dest="pin", action="store_false")
    a = ap.parse_args(argv)
    # `git apply` runs with cwd=replay worktree, so relative path arguments
    # would be resolved against the fixture.  Pin them to the caller's cwd.
    for name in ("manifest", "spine", "patches", "seed"):
        value = getattr(a, name)
        if value:
            setattr(a, name, os.path.abspath(value))
    if a.workdir:
        a.workdir = os.path.abspath(a.workdir)
    if a.mode == "replay" and not a.seed:
        ap.error("replay needs --seed")
    if a.mode == "log" and not a.log:
        ap.error("log mode needs a log path")
    return {"replay": replay_mode, "log": log_mode, "check": check_mode}[a.mode](a)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))