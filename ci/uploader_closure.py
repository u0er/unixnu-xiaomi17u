#!/usr/bin/env python3
"""Uploader surface closure for .github/workflows/xnu.yml (PATCH_LANEX).

CHANGE-SET DISCIPLINE #3 requires the objects that carry the chain to macOS --
the patch set, seed3 and seed3-extra.tar.gz -- to move in the same commit as the
scripts they feed.  P4d only matches the single ``dxb/patches/*.sh`` sed line, so
deleting an upload statement still produced ``PREFLIGHT: PASS 69/69``.

This gate parses the ``Fetch build script`` step and requires six statements as
uncommented whole lines.  Whole-line matching is deliberate: substring matching
also accepted ``# cp ...`` (commented out) and an ``echo 'cp ...'`` elsewhere in
the workflow.  The statement strings are pinned on purpose; rewriting an upload
as an equivalent command must update both the workflow and this list, which is
the review point CHANGE-SET DISCIPLINE asks for.

Usage: uploader_closure.py WORKFLOW.yml
Exit: 0 closed / 2 statement missing or step absent / 4 unreadable input.
"""
from __future__ import annotations

import pathlib
import sys

STEP = "- name: Fetch build script"

REQUIRED = (
    "cp xnu/patches/*.patch dxb/patches/",
    "cp -a xnu/patches/seed3 dxb/patches/",
    "cp xnu/patches/seed3-extra.tar.gz dxb/patches/",
    "test -f xnu/patches/0026-stage-hfs.sh",
    "for f in xnu/patches/*.sh; do",
    'cp "$f" dxb/patches/',
)


def _step_lines(lines: list[str]) -> list[str] | None:
    """Return stripped, uncommented command lines inside the upload step."""
    start = None
    for i, line in enumerate(lines):
        if line.strip() == STEP:
            start = i
            break
    if start is None:
        return None
    indent = len(lines[start]) - len(lines[start].lstrip())
    end = len(lines)
    for j in range(start + 1, len(lines)):
        line = lines[j]
        if line.lstrip().startswith("- ") and len(line) - len(line.lstrip()) <= indent:
            end = j
            break
    block = []
    for line in lines[start + 1:end]:
        text = line.strip()
        if not text or text.startswith("#"):
            continue
        block.append(text)
    return block


def check(path: pathlib.Path) -> tuple[list[str], int]:
    """Return (errors, command-line count). Empty errors means closed."""
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError as exc:
        return ["UPLOADER-CLOSURE-FAIL: workflow unreadable: %s" % exc], 0
    block = _step_lines(lines)
    if block is None:
        return ["UPLOADER-CLOSURE-FAIL: no '%s' step in %s" % (STEP, path.name)], 0
    errors = ["UPLOADER-CLOSURE-FAIL: missing or commented out: %s" % need
              for need in REQUIRED if need not in block]
    return errors, len(block)


def main(argv: list[str]) -> int:
    if len(argv) != 1:
        print("usage: uploader_closure.py WORKFLOW.yml", file=sys.stderr)
        return 4
    path = pathlib.Path(argv[0])
    if not path.is_file():
        print("UPLOADER-CLOSURE-FAIL: workflow missing: %s" % path)
        return 4
    errors, count = check(path)
    if errors:
        for line in errors:
            print(line)
        return 2
    print("UPLOADER-CLOSURE PASS %d/%d statements, %d command lines in Fetch build script"
          % (len(REQUIRED), len(REQUIRED), count))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
