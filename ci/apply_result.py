#!/usr/bin/env python3
"""Pin the CI *application result*: the 15 terminal blobs the chain owns.

`chain_gate.py check-log` reads the build log and proves an `Applying patch:`
line exists for every chain member.  That line is printed before `git apply`,
so it records intent, not the tree.  This script closes the other half: after
`dxb/build.sh` has run, every path listed under `files` in CHAIN.json must hash
to the blob pinned as `terminal` there.  A patch that applies but leaves stale
content behind -- a staging script that staged a different base, a hunk that
applied to the wrong version, a later family patch touching the same file --
is invisible to the log-only gate and fails here.

The manifest is validated before anything is hashed.  A truncated or partly
written CHAIN.json used to walk an empty `files` list and report
`APPLY-RESULT PASS 0/0` with exit 0; a manifest without a `patches` key used
to die with a Python traceback (exit 1).  Both now exit 4 -- the same code as
an unreadable manifest -- because a broken manifest must never look like a
clean tree.  A zero-patch manifest is refused for the same reason: the chain
this gate pins is not empty, so an empty patch list is a generation failure,
not a valid target.

Usage:
  apply_result.py [TREE] [--manifest PATH] [--json OUT]

TREE defaults to the build tree dxb/build.sh patches in place (dxb/xnu).
Exit: 0 PASS / 2 mismatch (including files absent from TREE) / 4 unreadable
or structurally invalid manifest, or missing TREE.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

BLOB_ID = re.compile(r"^[0-9a-f]{4,64}$")


class ManifestError(Exception):
    """A manifest the gate refuses to trust; the message is the whole line."""


def hash_object(tree: Path, rel: str) -> tuple[str, int, str]:
    try:
        p = subprocess.run(
            ["git", "-C", str(tree), "hash-object", "--", rel],
            capture_output=True, text=True, errors="replace",
        )
    except OSError as e:  # git not installed / not executable on this runner
        return "", 127, str(e)
    got = p.stdout.strip() if p.returncode == 0 else ""
    return got, p.returncode, (p.stderr or "").strip()


def load_manifest(path: Path) -> tuple[bytes, dict, list[dict]]:
    """Read CHAIN.json and prove it can be trusted as a gate input.

    Returns (raw bytes, chain object, files list).  Every rejection carries a
    `CHAIN-*` line so the build log says which invariant broke instead of
    ending in a traceback.
    """
    try:
        raw = path.read_bytes()
    except OSError as e:  # noqa: BLE001 - message is the contract
        raise ManifestError(f"CHAIN-UNREADABLE: {e}") from None
    try:
        chain = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as e:
        raise ManifestError(f"CHAIN-UNREADABLE: {e}") from None

    if not isinstance(chain, dict):
        raise ManifestError(f"CHAIN-BAD: manifest root is {type(chain).__name__}, expected object")

    if "patches" not in chain:
        raise ManifestError("CHAIN-BAD: manifest has no 'patches' key")
    patches = chain["patches"]
    if not isinstance(patches, list):
        raise ManifestError(f"CHAIN-BAD: 'patches' is {type(patches).__name__}, expected list")
    if not patches:
        raise ManifestError("CHAIN-BAD: 'patches' list is empty")

    if "files" not in chain:
        raise ManifestError("CHAIN-BAD: manifest has no 'files' key")
    files = chain["files"]
    if not isinstance(files, list):
        raise ManifestError(f"CHAIN-BAD: 'files' is {type(files).__name__}, expected list")
    if not files:
        raise ManifestError("CHAIN-EMPTY: 'files' list is empty")

    seen: set[str] = set()
    for i, entry in enumerate(files):
        if not isinstance(entry, dict):
            raise ManifestError(f"CHAIN-BAD: files[{i}] is {type(entry).__name__}, expected object")
        rel = entry.get("file")
        want = entry.get("terminal")
        if not isinstance(rel, str) or not rel.strip():
            raise ManifestError(f"CHAIN-BAD: files[{i}].file is missing or not a non-empty string")
        if rel in seen:
            raise ManifestError(f"CHAIN-BAD: files[{i}].file repeats an earlier entry: {rel}")
        seen.add(rel)
        if not isinstance(want, str) or not BLOB_ID.match(want):
            raise ManifestError(f"CHAIN-BAD: files[{i}].terminal is not a blob id: {want!r}")

    patch_count = chain.get("patch_count")
    if patch_count is not None:
        if not isinstance(patch_count, int) or isinstance(patch_count, bool) or patch_count != len(patches):
            raise ManifestError(
                f"CHAIN-BAD: patch_count {patch_count!r} != len(patches) {len(patches)}"
            )

    return raw, chain, files


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("tree", nargs="?", default="dxb/xnu")
    ap.add_argument("--manifest", default="xnu/patches/CHAIN.json")
    ap.add_argument("--json", dest="json_out", default=None)
    a = ap.parse_args(argv)

    try:
        raw, chain, files = load_manifest(Path(a.manifest))
    except ManifestError as e:
        print(str(e))
        return 4

    tree = Path(a.tree)
    if not tree.is_dir():
        print(f"TREE-MISSING: {tree} (run after dxb/build.sh)")
        return 4

    rows, bad, missing, unreadable = [], [], [], []
    for f in files:
        rel, want = f["file"], f["terminal"]
        got, rc, err = hash_object(tree, rel)
        if rc != 0:
            if (tree / rel).is_file():
                unreadable.append({
                    "file": rel,
                    "returncode": rc,
                    "stderr": err.splitlines()[0] if err else "",
                })
            else:
                missing.append(rel)
        ok = rc == 0 and got == want
        rows.append({"file": rel, "want": want, "got": got, "ok": ok})
        if not ok:
            bad.append(rel)

    record = {
        "mode": "apply-result",
        "tree": tree.as_posix(),
        "chain_sha256": hashlib.sha256(raw).hexdigest(),
        "chain_patches": len(chain["patches"]),
        "files": len(files),
        "ok": len(files) - len(bad),
        "bad": bad,
        "missing": missing,
        "unreadable": unreadable,
        "terminals": {r["file"]: r["got"] for r in rows},
        "verdict": "PASS" if not bad else "FAIL",
    }
    text = json.dumps(record, indent=1, sort_keys=True)
    print(text)
    if a.json_out:
        out = Path(a.json_out)
        out.parent.mkdir(parents=True, exist_ok=True)
        with open(out, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(text + "\n")

    if missing:
        print("APPLY-RESULT MISSING: " + ", ".join(missing))
    for u in unreadable:
        print(f"APPLY-RESULT UNREADABLE: {u['file']} (git rc={u['returncode']}: {u['stderr']})")
    if bad:
        print("APPLY-RESULT FAIL: " + ", ".join(bad))
        return 2
    print(f"APPLY-RESULT PASS {len(files)}/{len(files)} terminals match CHAIN")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
