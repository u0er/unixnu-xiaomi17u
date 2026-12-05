#!/usr/bin/env python3
"""P3d: close CHAIN.files[].steps against the patch headers and the seed.

P3c proves the *set* of files and the *order* of steps.  This gate proves each
step is the transition it claims: `declared` matches pre/post (prefix semantics,
never `pre[:7]` equality -- live carries five longer ranges), an `ok` step's
index old/new match pre/post, a no-index step really has no `index` header, and
every step's `pre` is the previous step's `post` (the first one is the seed blob).

`--seed` is optional because CI has no seed checkout in dxb: without it the
first-pre link is reported as `seed_unchecked` instead of silently passing.

Exit: 0 closed / 2 broken (STEPS-CLOSURE-FAIL) / 4 unreadable input.
"""
from __future__ import annotations

import json
import re
import subprocess
import sys
from pathlib import Path

HEX40 = re.compile(r"^[0-9a-f]{40}$")
HEX = re.compile(r"^[0-9a-f]{7,40}$")
DIFF = re.compile(r"^diff --git a/(\S+) b/(\S+)\s*$")
INDEX = re.compile(r"^index ([0-9a-f]{4,64})\.\.([0-9a-f]{4,64})")


class ClosureError(Exception):
    pass


def parse_patch(path: Path) -> tuple[list[str], dict[str, list[tuple[str, str]]]]:
    files: list[str] = []
    out: dict[str, list[tuple[str, str]]] = {}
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
                out.setdefault(current, []).append((m2.group(1), m2.group(2)))
    return files, out


def _load(chain_path: Path) -> dict:
    try:
        return json.loads(chain_path.read_text(encoding="utf-8"))
    except OSError as e:
        raise ClosureError(f"STEPS-CLOSURE-UNREADABLE: {e}") from None
    except (UnicodeDecodeError, json.JSONDecodeError) as e:
        raise ClosureError(f"STEPS-CLOSURE-UNREADABLE: {e}") from None


def _seed_blob(seed: Path, rel: str) -> str | None:
    p = subprocess.run(["git", "-C", str(seed), "rev-parse", f"HEAD:{rel}"], capture_output=True, text=True, errors="replace")
    return p.stdout.strip() if p.returncode == 0 else None


def check(chain_path: Path, patches_dir: Path, seed: Path | None = None) -> tuple[list[str], dict]:
    chain_path, patches_dir = Path(chain_path), Path(patches_dir)
    chain = _load(chain_path)
    if not patches_dir.is_dir():
        raise ClosureError(f"STEPS-CLOSURE-UNREADABLE: no patch dir {patches_dir}")

    names = [p if isinstance(p, str) else p.get("patch") for p in (chain.get("patches") or [])]
    files = chain.get("files") or []
    errors: list[str] = []
    text: dict[str, tuple[list[str], dict[str, list[tuple[str, str]]]]] = {}
    for n in names:
        p = patches_dir / n
        text[n] = parse_patch(p) if p.is_file() else ([], {})
        if not p.is_file():
            errors.append(f"{n}: patch file missing on disk")

    pairs_seen: dict[tuple[str, str], int] = {}
    steps_total = 0
    seed_checked = 0
    seed_unchecked = 0

    for entry in files:
        if not isinstance(entry, dict) or not isinstance(entry.get("file"), str):
            errors.append("files[] carries a non-object or file-less entry")
            continue
        rel = entry["file"]
        steps = [s for s in (entry.get("steps") or []) if isinstance(s, dict)]
        if not steps:
            errors.append(f"{rel}: empty steps")
            continue
        for i, s in enumerate(steps):
            steps_total += 1
            name = s.get("patch")
            if not isinstance(name, str):
                errors.append(f"{rel}: step {i} has no patch name")
                continue
            pairs_seen[(rel, name)] = pairs_seen.get((rel, name), 0) + 1
            ix = (text.get(name) or ([], {}))[1].get(rel, [])
            pre, post = s.get("pre"), s.get("post")
            if not isinstance(pre, str) or not HEX40.match(pre):
                errors.append(f"{rel}/{name}: pre {pre!r} is not 40-hex")
                pre = ""
            if not isinstance(post, str) or not HEX40.match(post):
                errors.append(f"{rel}/{name}: post {post!r} is not 40-hex")
                post = ""

            declared = s.get("declared")
            if declared is not None:
                parts = declared.split("..") if isinstance(declared, str) else []
                if len(parts) != 2 or not all(HEX.match(x or "") for x in parts):
                    errors.append(f"{rel}/{name}: declared {declared!r} is not <hex>..<hex>")
                elif not (pre.startswith(parts[0]) and post.startswith(parts[1])):
                    errors.append(f"{rel}/{name}: declared {declared} != pre/post {pre[:7]}..{post[:7]}")

            if "ok" in s:
                if s.get("ok") is not True:
                    errors.append(f"{rel}/{name}: ok={s.get('ok')!r} is not true")
                if not ix:
                    errors.append(f"{rel}/{name}: ok step but patch carries no index header for this file")
                elif not (pre.startswith(ix[0][0]) and post.startswith(ix[0][1])):
                    errors.append(f"{rel}/{name}: index {ix[0][0][:7]}..{ix[0][1][:7]} != pre/post {pre[:7]}..{post[:7]}")
            else:
                if ix:
                    errors.append(f"{rel}/{name}: no-index step but patch carries index {ix[0][0][:7]}..{ix[0][1][:7]}")

            if i:
                prev_post = steps[i - 1].get("post")
                if not isinstance(prev_post, str) or prev_post != pre:
                    errors.append(f"{rel}: step {i} pre {str(pre)[:12]} != prev post {str(prev_post)[:12]}")
            elif seed is not None:
                got = _seed_blob(seed, rel)
                if got is None:
                    errors.append(f"{rel}: seed blob missing at HEAD:{rel}")
                elif got != pre:
                    errors.append(f"{rel}: first pre {str(pre)[:12]} != seed blob {got[:12]}")
                else:
                    seed_checked += 1
            else:
                seed_unchecked += 1

        term = entry.get("terminal")
        last_post = steps[-1].get("post") if steps else None
        if not isinstance(term, str) or not HEX40.match(term):
            errors.append(f"{rel}: terminal {term!r} is not a 40-hex blob")
        elif term != last_post:
            errors.append(f"{rel}: terminal {str(term)[:12]} != last post {str(last_post)[:12]}")

    for (rel, name), count in pairs_seen.items():
        if count > 1:
            errors.append(f"{rel}: step {name} appears {count} times")
    expected_pairs = {
        (f["file"], s.get("patch"))
        for f in files
        if isinstance(f, dict) and isinstance(f.get("file"), str)
        for s in (f.get("steps") or [])
        if isinstance(s, dict)
    }
    for name in names:
        touched = set((text.get(name) or ([], {}))[0])
        declared_here = {rel for (rel, p) in expected_pairs if p == name}
        if touched != declared_here:
            errors.append(f"{name}: text files {sorted(touched)} != declared {sorted(declared_here)}")

    stats = {
        "files": sum(1 for f in files if isinstance(f, dict)),
        "steps": steps_total,
        "seed_checked": seed_checked,
        "seed_unchecked": seed_unchecked,
        "errors": len(errors),
    }
    return errors, stats


def main(argv: list[str]) -> int:
    args = argv[:]
    seed: Path | None = None
    if "--seed" in args:
        i = args.index("--seed")
        if i + 1 >= len(args):
            print("usage: steps_closure.py CHAIN.json PATCH_DIR [--seed SEED_DIR]", file=sys.stderr)
            return 4
        seed = Path(args[i + 1])
        del args[i:i + 2]
    if len(args) != 2:
        print("usage: steps_closure.py CHAIN.json PATCH_DIR [--seed SEED_DIR]", file=sys.stderr)
        return 4
    try:
        errors, stats = check(Path(args[0]), Path(args[1]), seed)
    except ClosureError as e:
        print(str(e))
        return 4
    if errors:
        print(f"STEPS-CLOSURE-FAIL ({len(errors)}): " + " | ".join(errors[:10]))
        return 2
    print(
        "STEPS-CLOSURE PASS %d files / %d steps / seed_checked=%d / seed_unchecked=%d"
        % (stats["files"], stats["steps"], stats["seed_checked"], stats["seed_unchecked"])
    )
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))