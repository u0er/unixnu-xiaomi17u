#!/usr/bin/env python3
"""Generate the inline script-pin block inside ci/patch_preflight.sh (LANE_PATCH30).

Why inline and not "read scripts_pins.json at runtime":

  * ci/patch_preflight.sh is copied into the dispatched repo as a *single file*.
    A preflight that opens ci/lane_patch29/scripts_pins.json is blind again the
    moment that neighbour is not shipped -- which is exactly the failure class
    this lane closes. Inlining keeps the gate self-contained.
  * The duplication is then generated, not hand-maintained: this writer emits the
    block between the two markers, and test_preflight_pins.py asserts the block
    still equals scripts_pins.json byte for byte. Drift turns CI red instead of
    quietly becoming "the new truth".

Single source of truth: ci/lane_patch29/scripts_pins.json (itself generated from
pins.contract.json by gen_pins.py). This script is idempotent: writing twice
produces identical bytes, and it refuses to run if the markers are missing.

Usage:
  python3 ci/lane_patch30/gen_preflight_pins.py [ROOT] [--check]
  --check : exit 1 if the block is stale, write nothing (CI mode)
"""
import argparse
import json
import pathlib
import sys

HERE = pathlib.Path(__file__).resolve().parent
BEGIN = "# ---- BEGIN GENERATED: script pin set (ci/lane_patch30/gen_preflight_pins.py) ----"
END = "# ---- END GENERATED: script pin set ----"
PREFLIGHT = pathlib.Path("ci") / "patch_preflight.sh"
PINS = pathlib.Path("ci") / "lane_patch29" / "scripts_pins.json"


def render(pins: dict) -> str:
    rw = pins["workflow_rewrite"]
    lines = [BEGIN]
    lines.append("# Repo bytes AND post-sed runner bytes. A repo-only pin is incomplete: the")
    lines.append("# runner rewrites 3 of these scripts after this gate and before they execute.")
    lines.append("# name|bytes|sha256|post_copy_sha256|sed_sites|required")
    lines.append("SCRIPT_PIN_ROOT='%s'" % pins["root"])
    lines.append("SCRIPT_RW_MATCH='%s'" % rw["match"])
    lines.append("SCRIPT_RW_REPLACE='%s'" % rw["replace"])
    lines.append("SCRIPT_PIN_TABLE='")
    for s in pins["scripts"]:
        lines.append("%s|%d|%s|%s|%d|%s"
                     % (s["name"], s["bytes"], s["sha256"],
                        s["post_copy_sha256"], s.get("sed_sites", 0),
                        "required" if s.get("required") else "optional"))
    lines.append("'")
    lines.append(END)
    return "\n".join(lines) + "\n"


def splice(text: str, block: str) -> str:
    i = text.index(BEGIN)
    j = text.index(END) + len(END) + 1
    return text[:i] + block + text[j:]


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("root", nargs="?", default=".")
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args()
    root = pathlib.Path(a.root).resolve()

    pins_path = root / PINS
    pre_path = root / PREFLIGHT
    for p in (pins_path, pre_path):
        if not p.is_file():
            print("GEN-FAIL: missing %s" % p, file=sys.stderr)
            return 2
    pins = json.loads(pins_path.read_text(encoding="utf-8"))
    block = render(pins)
    old = pre_path.read_text(encoding="utf-8")
    if BEGIN not in old or END not in old:
        print("GEN-FAIL: markers absent in %s" % pre_path, file=sys.stderr)
        return 2
    new = splice(old, block)
    if new == old:
        print("GEN: block already current (%d scripts pinned)" % len(pins["scripts"]))
        return 0
    if a.check:
        print("GEN-FAIL: inline block is stale; run gen_preflight_pins.py", file=sys.stderr)
        return 1
    tmp = pre_path.with_suffix(".sh.tmp")
    tmp.write_bytes(new.encode("utf-8"))
    tmp.replace(pre_path)
    print("GEN: rewrote %s (%d scripts pinned)" % (pre_path, len(pins["scripts"])))
    return 0


if __name__ == "__main__":
    sys.exit(main())