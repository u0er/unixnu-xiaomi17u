#!/usr/bin/env python3
"""P3c: close CHAIN.files against the patch text it claims to describe.

CHAIN.json declares, for every touched file, the ordered steps (patch/pre/post)
and a terminal blob.  Before this gate nothing read that claim: deleting a whole
`files` entry left `PASS 15/15` in apply_result.py, zeroing `index_steps` left
`PASS 69/69` in patch_preflight.sh, and P3d alone cannot see a deleted file
because its steps disappear with it.

This script derives the file set, the per-file step order and the index counters
from the 69 patch files themselves and refuses a manifest that disagrees.

Exit: 0 closed / 2 closure mismatch (FILES-CLOSURE-FAIL) / 4 unreadable input.
"""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

HEX40 = re.compile(r"^[0-9a-f]{40}$")
DIFF = re.compile(r"^diff --git a/(\S+) b/(\S+)\s*$")
INDEX = re.compile(r"^index ([0-9a-f]{4,64})\.\.([0-9a-f]{4,64})")


class ClosureError(Exception):
    """Input the gate refuses to interpret (bad JSON, missing dir)."""


def parse_patch(path: Path) -> tuple[list[str], dict[str, list[tuple[str, str]]]]:
    """Return (files touched in text order, {file: [(old,new) index pairs]})."""
    files: list[str] = []
    indexes: dict[str, list[tuple[str, str]]] = {}
    current: str | None = None
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        m = DIFF.match(line)
        if m:
            current = m.group(2)
            files.append(current)
            continue
        if current is not None:
            m2 = INDEX.match(line)
            if m2:
                indexes.setdefault(current, []).append((m2.group(1), m2.group(2)))
    return files, indexes


def _load(chain_path: Path) -> dict:
    try:
        return json.loads(chain_path.read_text(encoding="utf-8"))
    except OSError as e:
        raise ClosureError(f"FILES-CLOSURE-UNREADABLE: {e}") from None
    except (UnicodeDecodeError, json.JSONDecodeError) as e:
        raise ClosureError(f"FILES-CLOSURE-UNREADABLE: {e}") from None


def check(chain_path: Path, patches_dir: Path) -> tuple[list[str], dict]:
    """Return (errors, stats).  Empty errors means the manifest is closed."""
    chain_path, patches_dir = Path(chain_path), Path(patches_dir)
    chain = _load(chain_path)
    if not patches_dir.is_dir():
        raise ClosureError(f"FILES-CLOSURE-UNREADABLE: no patch dir {patches_dir}")

    names = [p if isinstance(p, str) else p.get("patch") for p in (chain.get("patches") or [])]
    files = chain.get("files") or []
    errors: list[str] = []

    if not names:
        errors.append("CHAIN.patches is empty")
    if not files:
        errors.append("CHAIN.files is empty")
    if any(not isinstance(n, str) or not n for n in names):
        errors.append("CHAIN.patches carries a non-string entry")
        names = [n for n in names if isinstance(n, str) and n]

    # --- patch text: the only universe a files[] entry may draw from ---
    touched: dict[str, list[str]] = {}
    indexes: dict[str, dict[str, list[tuple[str, str]]]] = {}
    for name in names:
        path = patches_dir / name
        if not path.is_file():
            errors.append(f"{name}: patch file missing on disk")
            touched[name] = []
            indexes[name] = {}
            continue
        tf, ix = parse_patch(path)
        touched[name] = tf
        indexes[name] = ix
        if len(tf) != len(set(tf)):
            errors.append(f"{name}: duplicate diff --git block for the same file")

    # P2 owns "on-disk == manifest.patches"; P3c only requires that every
    # declared patch exists.  A subset fixture (e.g. the 68-patch merge chain
    # evaluated against the 69-patch tree) must not be rejected here.

    # --- declared steps: one entry per (file, patch), order == patch order ---
    declared: dict[str, list[str]] = {}
    seen_pairs: set[tuple[str, str]] = set()
    seen_files: set[str] = set()
    for entry in files:
        if not isinstance(entry, dict) or not isinstance(entry.get("file"), str):
            errors.append("files[] carries a non-object or file-less entry")
            continue
        rel = entry["file"]
        if rel in seen_files:
            errors.append(f"{rel}: duplicate files[] entry")
        seen_files.add(rel)
        steps = entry.get("steps") or []
        declared[rel] = []
        if not steps:
            errors.append(f"{rel}: empty steps")
            continue
        for s in steps:
            if not isinstance(s, dict) or not isinstance(s.get("patch"), str):
                errors.append(f"{rel}: step without a patch name")
                continue
            declared[rel].append(s["patch"])
            if (rel, s["patch"]) in seen_pairs:
                errors.append(f"{rel}: patch {s['patch']} listed twice")
            seen_pairs.add((rel, s["patch"]))

    for rel, steps in declared.items():
        for p in steps:
            if p not in touched:
                errors.append(f"{rel}: step {p} not in CHAIN.patches")
    undeclared = sorted(set(seen_files) - set().union(*[set(v) for v in touched.values()]) if touched else set())
    for rel in undeclared:
        errors.append(f"{rel}: declared but no patch touches it")

    # --- the two directions of coverage ---
    order = {n: i for i, n in enumerate(names)}
    for name in names:
        want = sorted(set(touched.get(name) or []))
        got = sorted({f for f, ps in declared.items() if name in ps})
        if want != got:
            errors.append(f"{name}: text touches {want} but files[] declares {got}")
        if len(touched.get(name) or []) == 0:
            errors.append(f"{name}: patch text declares no diff --git path")

    for rel, steps in declared.items():
        want = [n for n in names if rel in (touched.get(n) or [])]
        if steps != want:
            errors.append(f"{rel}: steps order {steps} != patch order {want}")

    # --- counters are recomputed, never trusted ---
    all_steps = [s for entry in files if isinstance(entry, dict) for s in (entry.get("steps") or []) if isinstance(s, dict)]
    ok_steps = [s for s in all_steps if "ok" in s]
    noidx_steps = [s for s in all_steps if "ok" not in s]
    if chain.get("index_steps") != len(ok_steps):
        errors.append(f"index_steps {chain.get('index_steps')!r} != {len(ok_steps)} steps carrying ok")
    if chain.get("index_ok") != sum(1 for s in ok_steps if s.get("ok") is True):
        errors.append(f"index_ok {chain.get('index_ok')!r} != {sum(1 for s in ok_steps if s.get('ok') is True)} true steps")
    for s in ok_steps:
        if "declared" not in s:
            errors.append(f"{s.get('patch')}: ok step without declared range")
    for s in noidx_steps:
        if "declared" in s:
            errors.append(f"{s.get('patch')}: no-index step carries declared")
        if indexes.get(s.get("patch"), {}).get(next((f for f, ps in declared.items() if s.get("patch") in ps), ""), []):
            errors.append(f"{s.get('patch')}: no-index step but patch has an index header")

    no_index = chain.get("no_index") or []
    derived_no_index = sorted({n for n in names if not any(indexes.get(n, {}).values())})
    if sorted(no_index) != derived_no_index:
        errors.append(f"no_index {sorted(no_index)} != text {derived_no_index}")
    want_noidx = sum(len(touched.get(p) or []) for p in no_index if isinstance(p, str))
    if len(noidx_steps) != want_noidx:
        errors.append(f"no-index steps {len(noidx_steps)} != {want_noidx} from no_index patches")

    # --- terminal: 40 hex and equal to the last post of its own chain ---
    for rel, steps in declared.items():
        entry = next(f for f in files if isinstance(f, dict) and f.get("file") == rel)
        term = entry.get("terminal")
        last = next((s for s in reversed(entry.get("steps") or []) if isinstance(s, dict)), None)
        if not isinstance(term, str) or not HEX40.match(term):
            errors.append(f"{rel}: terminal {term!r} is not a 40-hex blob")
        if last is None or term != last.get("post"):
            errors.append(f"{rel}: terminal != last post")
        for s in entry.get("steps") or []:
            for k in ("pre", "post"):
                v = s.get(k)
                if not isinstance(v, str) or not HEX40.match(v):
                    errors.append(f"{rel}: step {s.get('patch')} {k}={v!r} is not 40-hex")

    stats = {
        "files": len(declared),
        "steps": len(all_steps),
        "index_steps": len(ok_steps),
        "index_ok": sum(1 for s in ok_steps if s.get("ok") is True),
        "no_index_steps": len(noidx_steps),
        "patches": len(names),
    }
    return errors, stats


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print("usage: files_closure.py CHAIN.json PATCH_DIR", file=sys.stderr)
        return 4
    try:
        errors, stats = check(Path(argv[0]), Path(argv[1]))
    except ClosureError as e:
        print(str(e))
        return 4
    if errors:
        print(f"FILES-CLOSURE-FAIL ({len(errors)}): " + " | ".join(errors[:10]))
        return 2
    print(
        "FILES-CLOSURE PASS %d patches / %d files / %d steps / %d index / %d ok / %d no-index"
        % (stats["patches"], stats["files"], stats["steps"], stats["index_steps"], stats["index_ok"], stats["no_index_steps"])
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))