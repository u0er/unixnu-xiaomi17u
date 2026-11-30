#!/usr/bin/env bash
# LANE_PATCH15 v2 — repo-side preflight for the FIRST real xnu.yml run.
# Destination in the dispatched repo: ci/patch_preflight.sh
# Runs on macos-15-intel before "Fetch build script", so a broken checkout burns
# ~0 macOS minutes instead of dying 60 s into a 120-min job.
#
# Snapshots are pinned by env so a concurrently-moving chain cannot silently
# become "the thing we tested":
#   EXPECT_COUNT   expected top-level *.patch count        (default: CHAIN.json)
#   CHAIN_SHA256   expected sha256 of xnu/patches/CHAIN.json (optional, recommended)
#   PATCH_SHA256   expected sha256 of the sorted `sha256sum *.patch` listing (optional)
#
# Checks: P1 count · P2 set == manifest · P3 manifest internals · P4 staging set
#         P5 retired numbers · P6 unified-diff headers · P7 snapshot pins
# Usage: bash ci/patch_preflight.sh [REPO_ROOT]
set -u

ROOT="${1:-.}"
PATCHES="$ROOT/xnu/patches"
CHAIN="$PATCHES/CHAIN.json"
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
FAILS=0

fail() { echo "PREFLIGHT-FAIL: $*"; FAILS=$((FAILS + 1)); }
ok()   { echo "PREFLIGHT: $*"; }
sha256() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1"; else shasum -a 256 "$1"; fi; }
sha_stdin() { if command -v sha256sum >/dev/null 2>&1; then sha256sum; else shasum -a 256; fi; }

[ -d "$PATCHES" ] || { echo "PREFLIGHT-FAIL: missing dir $PATCHES"; exit 2; }
[ -f "$CHAIN" ]   || { echo "PREFLIGHT-FAIL: missing $CHAIN"; exit 2; }

# ---- manifest view ----
python3 - "$CHAIN" > "$TMP/expected" <<'PY' || { echo "PREFLIGHT-FAIL: CHAIN.json is not valid JSON"; exit 2; }
import json, sys
d = json.load(open(sys.argv[1], encoding="utf-8"))
for p in d["patches"]:
    print(p if isinstance(p, str) else p.get("patch"))
PY

exp_count=$(grep -c . "$TMP/expected")
[ "$exp_count" -gt 0 ] || { echo "PREFLIGHT-FAIL: CHAIN.json lists no patches"; exit 2; }
want="${EXPECT_COUNT:-$exp_count}"
[ "$exp_count" = "$want" ] || fail "P1 CHAIN.json lists $exp_count patches, pinned/expected $want"

(cd "$PATCHES" && ls -1 *.patch 2>/dev/null) | LC_ALL=C sort | tr -d '\r' > "$TMP/actual"
act_count=$(grep -c . "$TMP/actual")
[ "$act_count" = "$want" ] || fail "P1 found $act_count top-level *.patch, expected $want"

# tr -d '\r': MSYS/Windows sort emits CRLF; the manifest never does. Without this
# every name looks different in both directions (seen: bogus 64 missing + 64 extra).
LC_ALL=C sort "$TMP/expected" | tr -d '\r' > "$TMP/expected.sorted"
missing=$(grep -vxFf "$TMP/actual" "$TMP/expected.sorted" || true)
extra=$(grep -vxFf "$TMP/expected.sorted" "$TMP/actual" || true)
[ -z "$missing" ] || fail "P2 manifest-only: $(echo "$missing" | tr '\n' ' ')"
[ -z "$extra" ]   || fail "P2 on-disk-only: $(echo "$extra" | tr '\n' ' ')"

python3 - "$CHAIN" <<'PY' || FAILS=$((FAILS + 1))
import json, sys
d = json.load(open(sys.argv[1], encoding="utf-8"))
bad = []
if d.get("patch_count") != len(d.get("patches") or []):
    bad.append("patch_count=%r != len(patches)=%r" % (d.get("patch_count"), len(d.get("patches") or [])))
if d.get("index_steps") != d.get("index_ok"):
    bad.append("index_steps=%r index_ok=%r" % (d.get("index_steps"), d.get("index_ok")))
if d.get("allow_skip"):
    bad.append("allow_skip=%r" % (d.get("allow_skip"),))
if bad:
    print("PREFLIGHT-FAIL: P3 " + ", ".join(bad)); sys.exit(1)
print("PREFLIGHT: P3 patch_count=%d index_steps=%d index_ok=%d allow_skip=[]"
      % (d["patch_count"], d["index_steps"], d["index_ok"]))
PY

# ---- P4 staging scripts: 0026 is content-required by 0577/0586 ----
if [ -f "$PATCHES/0026-stage-hfs.sh" ]; then
    ok "P4 0026-stage-hfs.sh present ($(wc -c < "$PATCHES/0026-stage-hfs.sh" | tr -d ' ') B)"
else
    fail "P4 0026-stage-hfs.sh missing: 0577/0586 modify bsd/sweet_hfs/core/FileExtentMapping.c and WILL be skipped"
fi
for s in 0019-stage-libpthread.sh 0020-stage-bearssl.sh; do
    [ -f "$PATCHES/$s" ] || echo "PREFLIGHT: warn $s absent (no patch in the chain consumes it)"
done

# ---- P4b staging content pins (LANE_PATCH17) ----
# P4 only proves the files exist: a 19 B "exit 0" 0026 passed it and produced an
# empty bsd/sweet_hfs stage, so 0577/0586 were skipped only at the chain gate.
# These are the exact bytes the 64-patch snapshot was tested with (lane20 §3).
# macOS /bin/bash is 3.2: no associative arrays, no local -n.
stage_pin() {
    s=$1; want=$2; required=$3
    f="$PATCHES/$s"
    if [ ! -f "$f" ]; then
        if [ "$required" != required ]; then
            ok "P4b $s absent (optional; no patch in the chain consumes it)"
        fi
        return 0
    fi
    got=$(sha256 "$f" | cut -d' ' -f1)
    if [ "$got" = "$want" ]; then
        ok "P4b $s sha256=$got"
    else
        fail "P4b $s sha256=$got, pinned $want"
    fi
}
stage_pin 0019-stage-libpthread.sh 76db7a8c6db0fb4ce2dd70be21c2738749a60702951eb4542652389a693707c1 optional
stage_pin 0020-stage-bearssl.sh    7cb12c6b2e927289be24a0cc8a4da71072500e8138a0c47d862b0f6571c0f37f optional
stage_pin 0026-stage-hfs.sh        40e0504ad4097be017f1c60efe99ea263a498f8c0ca2f8914b2e093d85710a5b required

# ---- P5 retired numbers ----
for n in 0633 0634; do
    grep -q "^$n-" "$TMP/actual" && fail "P5 retired number $n is on disk"
done

# ---- P6 headers ----
bad=0
while IFS= read -r p; do
    head -1 "$PATCHES/$p" | grep -q '^diff --git ' || { fail "P6 $p: first line is not 'diff --git'"; bad=$((bad + 1)); }
done < "$TMP/actual"
[ "$bad" = "0" ] && ok "P6 all $act_count headers start with 'diff --git'"

# ---- P7 snapshot pins ----
if [ -n "${CHAIN_SHA256:-}" ]; then
    got=$(sha256 "$CHAIN" | cut -d' ' -f1)
    [ "$got" = "$CHAIN_SHA256" ] && ok "P7 CHAIN.json sha256=$got" || fail "P7 CHAIN.json sha256=$got, pinned $CHAIN_SHA256"
else
    echo "PREFLIGHT: warn CHAIN_SHA256 unset (chain snapshot not pinned)"
fi
if [ -n "${PATCH_SHA256:-}" ]; then
    got=$(cd "$PATCHES" && for p in *.patch; do sha256 "$p" | sed "s| .*$|  $p|"; done | LC_ALL=C sort -k2 | sha_stdin | cut -d' ' -f1)
    [ "$got" = "$PATCH_SHA256" ] && ok "P7 patch manifest sha256=$got" || fail "P7 patch manifest sha256=$got, pinned $PATCH_SHA256"
fi

[ "$FAILS" = "0" ] || { echo "PREFLIGHT: FAIL ($FAILS)"; exit 1; }
echo "PREFLIGHT: PASS $act_count/$act_count patches, staging set complete, pins OK"