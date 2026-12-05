#!/usr/bin/env python3
"""Regenerate ci/gate_pins.json and its two anchors (PATCH_LANEY, P4k).

Two anchors, both rewritten here so a single command produces one consistent
change-set:

  1. ci/patch_preflight.sh embeds GATE_PIN_CHECK_SHA256=<sha of the checker>.
     The checker is pinned by constant instead of by the table it reads,
     otherwise a replaced checker could print its own OK. The edge is one-way
     (workflow -> table -> preflight -> checker), so the graph stays acyclic.
  2. .github/workflows/xnu.yml embeds GATE_PINS_SHA256=<sha of the table>.
     The workflow is the root of trust; it cannot be pinned by the table
     without a cycle, so it is covered by change-set review.

The gate set lives in ci/gate_pin_check.py:REQUIRED_PATHS (single source). The
order below is what keeps generation convergent in one pass: sync the checker
constant in the preflight text first, hash the resulting preflight, then write
the table, then anchor the table in the workflow.

Usage:
  python3 ci/lane_patchy/gen_gate_pins.py [REPO_ROOT] [--check] [--no-workflow]

  --check        do not write; report which of preflight/table/workflow would
                 change and exit 2 on drift
  --no-workflow  skip the workflow anchor rewrite (fixture trees without .github)
"""
from __future__ import annotations

import hashlib
import json
import pathlib
import re
import sys

_TABLE_REL = "ci/gate_pins.json"
_PREFLIGHT_REL = "ci/patch_preflight.sh"
_CHECKER_REL = "ci/gate_pin_check.py"
_WORKFLOW_REL = ".github/workflows/xnu.yml"
_ANCHOR_RE = re.compile(r"^(\s*)GATE_PINS_SHA256:.*$", re.M)
_CHECKER_PIN_RE = re.compile(r"GATE_PIN_CHECK_SHA256='[0-9a-f]{64}'")


def _sha(raw: bytes) -> str:
    return hashlib.sha256(raw).hexdigest()


def _load_required(root: pathlib.Path):
    sys.path.insert(0, str(root / "ci"))
    import gate_pin_check  # noqa: E402  (deliberate: single source of truth)

    return tuple(gate_pin_check.REQUIRED_PATHS)


def sync_checker_pin(root: pathlib.Path):
    """Return (new_preflight_bytes, changed) with the checker constant synced."""
    pre = root / _PREFLIGHT_REL
    checker = root / _CHECKER_REL
    text = pre.read_text(encoding="utf-8")
    if len(_CHECKER_PIN_RE.findall(text)) != 1:
        raise SystemExit("GATE-PIN-GEN-PREFLIGHT: expected exactly 1 GATE_PIN_CHECK_SHA256='<64hex>' "
                         "in %s (P4k block missing or duplicated)" % _PREFLIGHT_REL)
    want = _sha(checker.read_bytes())
    new = _CHECKER_PIN_RE.sub("GATE_PIN_CHECK_SHA256='%s'" % want, text, count=1)
    return new.encode("utf-8"), new != text


def build_table(root: pathlib.Path, required, override=None) -> bytes:
    override = override or {}
    rows = []
    missing = []
    for rel in required:
        if rel in override:
            raw = override[rel]
        else:
            p = root / rel
            if not p.is_file():
                missing.append(rel)
                continue
            raw = p.read_bytes()
        rows.append({"path": rel, "bytes": len(raw), "sha256": _sha(raw)})
    if missing:
        raise SystemExit("GATE-PIN-GEN-MISSING: %s" % ", ".join(missing))
    doc = {"schema": "nezha-gate-pins/1", "rows": rows}
    text = json.dumps(doc, indent=2, sort_keys=True, ensure_ascii=False) + "\n"
    return text.encode("utf-8")


def main(argv) -> int:
    args = [a for a in argv[1:] if not a.startswith("--")]
    flags = {a for a in argv[1:] if a.startswith("--")}
    root = pathlib.Path(args[0] if args else ".")
    required = _load_required(root)

    pre_new, pre_changed = sync_checker_pin(root)
    override = {_PREFLIGHT_REL: pre_new} if pre_changed else {}
    table = build_table(root, required, override=override)
    table_sha = _sha(table)
    table_path = root / _TABLE_REL
    old_table = table_path.read_bytes() if table_path.is_file() else None

    drift = []
    if pre_changed:
        drift.append(_PREFLIGHT_REL)
    if old_table != table:
        drift.append(_TABLE_REL)

    wf_path = root / _WORKFLOW_REL
    wf_old = wf_path.read_text(encoding="utf-8") if wf_path.is_file() else None
    wf_new = None
    if wf_old is not None and "--no-workflow" not in flags:
        matches = _ANCHOR_RE.findall(wf_old)
        if len(matches) != 1:
            raise SystemExit("GATE-PIN-GEN-WORKFLOW: expected exactly 1 GATE_PINS_SHA256 line in %s, found %d"
                             % (_WORKFLOW_REL, len(matches)))
        wf_new = _ANCHOR_RE.sub(lambda m: "%sGATE_PINS_SHA256: %s" % (m.group(1), table_sha), wf_old, count=1)
        if wf_new != wf_old:
            drift.append(_WORKFLOW_REL)

    if "--check" in flags:
        for rel in drift:
            print("GATE-PIN-GEN-DRIFT: %s" % rel)
        print("GATE-PIN-GEN %s sha256=%s rows=%d" % ("DRIFT" if drift else "STABLE", table_sha, len(required)))
        return 2 if drift else 0

    if pre_changed:
        (root / _PREFLIGHT_REL).write_bytes(pre_new)
    table_path.parent.mkdir(parents=True, exist_ok=True)
    table_path.write_bytes(table)
    if wf_new is not None and wf_new != wf_old:
        wf_path.write_text(wf_new, encoding="utf-8", newline="\n")
    print("GATE-PIN-GEN table sha256=%s rows=%d bytes=%d" % (table_sha, len(required), len(table)))
    print("GATE-PIN-GEN preflight checker-pin %s" % ("rewritten" if pre_changed else "unchanged"))
    print("GATE-PIN-GEN workflow anchor %s" % ("rewritten" if wf_new is not None and wf_new != wf_old else "unchanged"))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))