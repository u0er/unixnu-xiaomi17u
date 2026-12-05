#!/usr/bin/env python3
"""LANE_PATCH16 v2 — acceptance checker for a REAL xnu.yml job log.

v1 (lane-patch15) counted every `Applying patch:` line in the job log. A real
dxb job also applies ~440-505 blacktop stock patches and skips a 6-7 patch
baseline, so v1 reports FAIL on a good run. v2 scopes every assertion to the
chain manifest:
  * count / missing / duplicates -> only names in CHAIN.json
  * skips -> only our names fail; stock skips are reported, never fatal
  * retired numbers -> fatal whether the log applied OR skipped them
  * early-failure signatures -> only used to explain a run that never reached
    the patch loop (they also occur in successful logs: `find .../fakeroot`).
Exit: 0 PASS · 2 chain mismatch · 3 no patch loop · 4 unreadable.
"""
from __future__ import annotations
import argparse, hashlib, json, re, sys
from pathlib import Path

APPLIED = re.compile(r"Applying patch:\s+(\S+)")
SKIPPED = re.compile(r"Skipping patch\s+(\S+)")
EARLY = [
    ("cannot stat 'xnu/patches/*.sh'", "STAGING_GLOB: 'Fetch build script' died on cp xnu/patches/*.sh — repo has no staging script"),
    ("MACHINE_CONFIG: command not found", "SED_BROKEN: sed rewrite of dxb staging guards did not match"),
    ("Process completed with exit code", "STEP_EXIT: first non-zero step decides the run"),
]


def names(path: Path) -> list[str]:
    d = json.loads(path.read_text(encoding="utf-8"))
    return [p if isinstance(p, str) else p["patch"] for p in d["patches"]]


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("--manifest", default="xnu/patches/CHAIN.json")
    ap.add_argument("--manifest-sha256", default=None)
    ap.add_argument("--count", type=int, default=None)
    ap.add_argument("--require", nargs="*", default=["0677", "0679", "0680"])
    ap.add_argument("--forbid", nargs="*", default=["0633", "0634"])
    ap.add_argument("--strict-extra", action="store_true")
    ap.add_argument("--json", action="store_true")
    a = ap.parse_args(argv)

    try:
        lines = Path(a.log).read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError as e:
        print(f"LOG-UNREADABLE: {e}"); return 4
    try:
        raw = Path(a.manifest).read_bytes()
        if a.manifest_sha256:
            got = hashlib.sha256(raw).hexdigest()
            if got != a.manifest_sha256:
                print(f"MANIFEST-PIN-MISMATCH: {got} != {a.manifest_sha256}"); return 4
        expected = names(Path(a.manifest))
    except Exception as e:  # noqa: BLE001
        print(f"MANIFEST-UNREADABLE: {e}"); return 4

    applied_all, skipped_all = [], []
    for ln in lines:
        m = APPLIED.search(ln)
        if m:
            applied_all.append(Path(m.group(1)).name); continue
        m = SKIPPED.search(ln)
        if m:
            skipped_all.append(Path(m.group(1)).name)

    want = a.count if a.count is not None else len(expected)
    exp = set(expected)
    applied_own = [n for n in applied_all if n in exp]
    applied_set = set(applied_own)
    skipped_own = [n for n in skipped_all if n in exp]
    other = sorted(set(applied_all) - exp)

    missing = sorted(exp - applied_set)
    dupes = sorted({n for n in applied_own if applied_own.count(n) > 1})
    absent_req = [r for r in a.require if not any(n.startswith(r) for n in applied_set)]
    seen = set(applied_all) | set(skipped_all)
    present_forbid = [f for f in a.forbid if any(n.startswith(f) for n in seen)]

    v = {"log": a.log, "expected": want, "applied_own": len(applied_set),
         "applied_lines_own": len(applied_own), "applied_total": len(applied_all),
         "skipped_own": skipped_own, "skipped_total": len(skipped_all),
         "other_family_applied": len(other), "missing": missing, "duplicates": dupes,
         "required_absent": absent_req, "forbidden_present": present_forbid}

    reasons = []
    if not applied_set:
        early = []
        for needle, code in EARLY:
            for ln in lines:
                if needle in ln:
                    early.append({"code": code, "line": ln.strip()[:200]}); break
        v.update(verdict="NO_PATCH_LOOP", early_signatures=early)
        if not a.json:
            print("VERDICT NO_PATCH_LOOP  run never reached the dxb patch loop")
            for e in early:
                print(f"  ! {e['code']}: {e['line']}")
        else:
            print(json.dumps(v, indent=1, sort_keys=True))
        return 3

    if len(applied_set) != want: reasons.append(f"applied {len(applied_set)} != {want}")
    if skipped_own: reasons.append(f"our patches skipped: {', '.join(skipped_own)}")
    if missing: reasons.append(f"missing {len(missing)}: {', '.join(missing[:6])}")
    if dupes: reasons.append(f"duplicates: {', '.join(dupes)}")
    if absent_req: reasons.append(f"required absent: {', '.join(absent_req)}")
    if present_forbid: reasons.append(f"retired present: {', '.join(present_forbid)}")
    if a.strict_extra and other: reasons.append(f"unexpected applied: {', '.join(other[:6])}")

    v["verdict"] = "FAIL" if reasons else "PASS"
    v["reasons"] = reasons
    if a.json:
        print(json.dumps(v, indent=1, sort_keys=True))
    else:
        print(f"VERDICT {v['verdict']}  own={len(applied_set)}/{want} "
              f"own_skipped={len(skipped_own)} other_family={len(other)} "
              f"skipped_total={len(skipped_all)}")
        for r in reasons:
            print(f"  - {r}")
    return 2 if reasons else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
