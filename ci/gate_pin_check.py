#!/usr/bin/env python3
"""Gate-file content pins for the nezha xnu.yml patch chain (P4k, PATCH_LANEY).

P4b/P4c/P4e/P4f pin the *inputs* the chain consumes (patches, staging scripts,
seed, tar). None of them pin the code that produces the verdict: patch_preflight,
apply_result, accept_run68, chain_gate, spine_gate, and the pin generators can be
weakened while every table above stays byte-identical -- "green by construction".

This checker closes that set with one table, ci/gate_pins.json:

    {"schema": "nezha-gate-pins/1",
     "rows": [{"path": "ci/patch_preflight.sh", "bytes": 38321, "sha256": "..."}]}

Ground rules:
  * rows are repo-relative; absolute paths and '..' segments are rejected;
  * the row set must equal REQUIRED_PATHS exactly (no missing, no extra). Adding
    or removing a gate is therefore an explicit edit of this file AND a table
    regeneration -- a visible change-set, not a silent one;
  * every row is content-checked (bytes + sha256); a missing file fails closed;
  * .github/workflows/xnu.yml must carry the sha256 of this table in
    GATE_PINS_SHA256: (the workflow is the root of trust; it is one-directional:
    workflow -> table -> gate files. A two-way pin is unsatisfiable, so the
    workflow itself stays unpinned here -- labelled residual risk, not hidden);
  * a tree without .github/workflows/xnu.yml (fixture/offline) prints a warning
    and still verifies the table, so the checker is testable off-repo.

Exit: 0 all rows + workflow pin agree · 2 mismatch/missing/closure/unsafe row
      4 table unreadable (missing file, bad JSON, non-object root).

Usage: python3 ci/gate_pin_check.py [REPO_ROOT]
"""
from __future__ import annotations

import hashlib
import json
import pathlib
import re
import sys

SCHEMA = "nezha-gate-pins/1"
TABLE_REL = "ci/gate_pins.json"
WORKFLOW_REL = ".github/workflows/xnu.yml"

# Single source of truth for the pinned gate set. The generator (and its fixture
# test) read this list instead of keeping a second copy; editing it changes this
# file's sha256, so the table must be regenerated in the same change-set.
REQUIRED_PATHS = (
    "ci/patch_preflight.sh",
    "ci/apply_result.py",
    "ci/accept_run68.py",
    "ci/gate_pin_check.py",
    "ci/lane_patchy/gen_gate_pins.py",
    "ci/lane_patch29/gen_pins.py",
    "ci/lane_patch30/gen_preflight_pins.py",
    "ci/lane_patch39/gen_seed_pins.py",
    "xnu/patches/chain_gate.py",
    "xnu/patches/spine_gate.py",
    "xnu/patches/seed_row_gate.py",
    "ci/files_closure.py",
    "ci/steps_closure.py",
    "ci/uploader_closure.py",
    "ci/p4m_check.py",
)

_SHA_RE = re.compile(r"^\s*GATE_PINS_SHA256:\s*['\"]?([0-9a-fA-F]{64})['\"]?\s*$", re.M)


def sha256_bytes(raw: bytes) -> str:
    return hashlib.sha256(raw).hexdigest()


def _unsafe(rel: str) -> bool:
    p = pathlib.PurePosixPath(rel)
    return p.is_absolute() or any(part == ".." for part in p.parts) or "\\" in rel


def _workflow_pin(root: pathlib.Path):
    """Return (state, detail) for the workflow GATE_PINS_SHA256 line.

    state: "ok" | "mismatch" | "missing-line" | "absent-file" | "ambiguous"
    """
    wf = root / WORKFLOW_REL
    try:
        text = wf.read_text(encoding="utf-8")
    except OSError:
        return "absent-file", str(wf)
    values = _SHA_RE.findall(text)
    if not values:
        return "missing-line", str(wf)
    if len(set(v.lower() for v in values)) != 1:
        return "ambiguous", "%d distinct GATE_PINS_SHA256 values" % len(set(v.lower() for v in values))
    return "ok", values[0].lower()


def main(argv) -> int:
    root = pathlib.Path(argv[1] if len(argv) > 1 else ".")
    table_path = root / TABLE_REL

    if not table_path.is_file():
        print("FAIL GATE-PIN-TABLE-MISSING: %s (regenerate with ci/lane_patchy/gen_gate_pins.py)" % TABLE_REL)
        return 2
    raw_table = table_path.read_bytes()
    try:
        doc = json.loads(raw_table.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as e:
        print("GATE-PINS-UNREADABLE: %s" % e)
        return 4
    if not isinstance(doc, dict):
        print("GATE-PINS-UNREADABLE: gate pin table root is not a JSON object")
        return 4
    if doc.get("schema") != SCHEMA:
        print("FAIL GATE-PIN-TABLE-SCHEMA: %r != %r" % (doc.get("schema"), SCHEMA))
        return 2
    rows = doc.get("rows")
    if not isinstance(rows, list) or not rows:
        print("GATE-PINS-UNREADABLE: gate pin table has no rows list")
        return 4

    bad = 0
    checked = 0
    seen = {}
    for row in rows:
        if not isinstance(row, dict):
            print("FAIL GATE-PIN malformed row (not an object): %r" % (row,))
            bad += 1
            continue
        rel = row.get("path")
        if not isinstance(rel, str) or not rel:
            print("FAIL GATE-PIN malformed row (no path): %r" % (row,))
            bad += 1
            continue
        if _unsafe(rel):
            print("FAIL GATE-PIN unsafe path (absolute, '..', or backslash): %s" % rel)
            bad += 1
            continue
        if rel in seen:
            print("FAIL GATE-PIN duplicate row: %s" % rel)
            bad += 1
            continue
        seen[rel] = row
        want_b = row.get("bytes")
        want_sha = row.get("sha256")
        path = root / rel
        if not path.is_file():
            print("FAIL GATE-PIN missing file: %s" % rel)
            bad += 1
            continue
        data = path.read_bytes()
        checked += 1
        got = sha256_bytes(data)
        if not isinstance(want_b, int) or len(data) != want_b:
            print("FAIL GATE-PIN %s bytes=%d, pinned %r" % (rel, len(data), want_b))
            bad += 1
        if not isinstance(want_sha, str) or got != want_sha:
            print("FAIL GATE-PIN %s sha256=%s, pinned %s" % (rel, got, want_sha))
            bad += 1
        if isinstance(want_b, int) and isinstance(want_sha, str) and len(data) == want_b and got == want_sha:
            print("OK GATE-PIN %s bytes=%d sha256=%s" % (rel, len(data), got))

    missing = [rel for rel in REQUIRED_PATHS if rel not in seen]
    extra = sorted(rel for rel in seen if rel not in REQUIRED_PATHS)
    if missing:
        print("FAIL GATE-PIN closure: required gate(s) absent from table: %s" % ", ".join(missing))
        bad += 1
    if extra:
        print("FAIL GATE-PIN closure: unpinned-by-contract row(s): %s" % ", ".join(extra))
        bad += 1

    table_sha = sha256_bytes(raw_table)
    state, detail = _workflow_pin(root)
    if state == "absent-file":
        print("WARN GATE-PIN workflow %s absent (offline tree; table sha256=%s unanchored)"
              % (WORKFLOW_REL, table_sha))
    elif state == "missing-line":
        print("FAIL GATE-PIN %s has no GATE_PINS_SHA256 line (table sha256=%s)" % (WORKFLOW_REL, table_sha))
        bad += 1
    elif state == "ambiguous":
        print("FAIL GATE-PIN %s carries conflicting pins (%s)" % (WORKFLOW_REL, detail))
        bad += 1
    elif detail != table_sha:
        print("FAIL GATE-PIN workflow GATE_PINS_SHA256=%s, table sha256=%s (stale pin; regenerate)"
              % (detail, table_sha))
        bad += 1
    else:
        print("OK GATE-PIN workflow anchors table sha256=%s" % table_sha)

    print("P4K-ROWS %d" % len(rows))
    print("P4K-CHECKED %d" % checked)
    print("P4K-BAD %d" % bad)
    return 2 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))