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

# ---- P4c full script pin set (LANE_PATCH30) ----
# P1..P7 and P4b only ever saw *.patch plus three staging scripts. 0002-0007 carry
# the PANDORA fixes and were unpinned: v28 was proof -- 0006 was rewritten, executed,
# printed "complete", and changed nothing, while this gate stayed green.
# P4c closes the set: every on-disk *.sh must be pinned, and each pin covers BOTH the
# repo bytes and the bytes the runner executes after its sed rewrite.
# ---- BEGIN GENERATED: script pin set (ci/lane_patch30/gen_preflight_pins.py) ----
# Repo bytes AND post-sed runner bytes. A repo-only pin is incomplete: the
# runner rewrites 3 of these scripts after this gate and before they execute.
# name|bytes|sha256|post_copy_sha256|sed_sites|required
SCRIPT_PIN_ROOT='xnu/patches'
SCRIPT_RW_MATCH='[[ "${MACHINE_CONFIG:-}" == SWEET ]]'
SCRIPT_RW_REPLACE='[[ "${MACHINE_CONFIG:-}" =~ ^(SWEET|FUXI|PANDORA)$ ]]'
SCRIPT_PIN_TABLE='
0001-inject-pandora.sh|676|e47c85eabc0f08757f0700fbdeb66bec77b2a7af86c57ecdd2eb9a2ff84653f4|e47c85eabc0f08757f0700fbdeb66bec77b2a7af86c57ecdd2eb9a2ff84653f4|0|optional
0002-pandora-machine-config.sh|8695|1315e977bebf710a22a58770b531b983bf685e848a0887e70295831d45e00777|1315e977bebf710a22a58770b531b983bf685e848a0887e70295831d45e00777|0|optional
0003-v21fix.sh|2590|192e9866cfa921bb1615e7ab8f35f34f25b9085775e92765cf5fefd2753e5489|192e9866cfa921bb1615e7ab8f35f34f25b9085775e92765cf5fefd2753e5489|0|optional
0004-v24fix.sh|1501|b71b7abd890375cfd6bbba733ecd50a4fcb88ccc5e256911536eb178a95d5f55|b71b7abd890375cfd6bbba733ecd50a4fcb88ccc5e256911536eb178a95d5f55|0|optional
0005-v27fix.sh|622|1e11116610481f12829375471b151e11f7938461af89c8d3faf3a9175fcb5790|1e11116610481f12829375471b151e11f7938461af89c8d3faf3a9175fcb5790|0|optional
0006-v28fix.sh|902|a3f20af53926ea9431d28a852702a3599d3e21033d988e1ee921d9c3202fc137|a3f20af53926ea9431d28a852702a3599d3e21033d988e1ee921d9c3202fc137|0|optional
0007-v30fix.sh|972|34ad98bc683181128421a92709ffb5390b914af93386a2de1360a666591af7ec|34ad98bc683181128421a92709ffb5390b914af93386a2de1360a666591af7ec|0|optional
0008-pandora-files.sh|600|820759ff39947e0f0c06b0b6f4dae3038ab943573b1f99f4e483729f2b20fe1f|820759ff39947e0f0c06b0b6f4dae3038ab943573b1f99f4e483729f2b20fe1f|0|required
0009-qmi-seed.sh|448|1c47ca4a69aae814ce4bb99e40edeefce336fd9f5918d6dd3de24938d7928e43|1c47ca4a69aae814ce4bb99e40edeefce336fd9f5918d6dd3de24938d7928e43|0|optional
0019-stage-libpthread.sh|2891|76db7a8c6db0fb4ce2dd70be21c2738749a60702951eb4542652389a693707c1|2b9f8e75bf6734f49a71fbb5f4f7122dce2e8c736a90987bbdcdd68ba5c4e840|1|optional
0020-stage-bearssl.sh|2083|7cb12c6b2e927289be24a0cc8a4da71072500e8138a0c47d862b0f6571c0f37f|91138c1a405045cec833e178b9bf40ea89a47f232712b7c8b5fc64f89e4dc3b0|1|optional
0026-stage-hfs.sh|2209|40e0504ad4097be017f1c60efe99ea263a498f8c0ca2f8914b2e093d85710a5b|10aa37d897562711c602f7325bcfebeec168db72a58c121bd96aee166bcc9cca|1|required
'
# ---- END GENERATED: script pin set ----
if [ -n "${SCRIPT_PIN_TABLE:-}" ]; then
    # One python pass, not ~50 subprocess spawns: each spawn costs ~0.3-1.8 s on the
    # authoring host, so a per-script shell loop added 35 s to a 59 s gate. Same checks,
    # one process; the independent implementation lives in ci/lane_patch29/check_script_pins.py.
    # The python block writes TWO outputs: the human detail stream ($TMP/p4c) and a
    # machine verdict ($TMP/p4c.verdict). The verdict, not the stream, decides the gate,
    # so a consumer that loses lines can no longer turn "checked nothing" into PASS.
    SCRIPT_PIN_TABLE="$SCRIPT_PIN_TABLE" python3 - "$ROOT/$SCRIPT_PIN_ROOT" "$SCRIPT_RW_MATCH" "$SCRIPT_RW_REPLACE" "$TMP/p4c.verdict" <<'PY' > "$TMP/p4c" || true
import hashlib, os, pathlib, sys
d, match, repl = pathlib.Path(sys.argv[1]), sys.argv[2], sys.argv[3]
verdict = pathlib.Path(sys.argv[4])
emitted = 0
bad = 0
def emit(s):
    global emitted
    emitted += 1
    print(s)
def bad_line(s):
    global bad
    bad += 1
    emit("FAIL " + s)
table_lines = [l for l in os.environ["SCRIPT_PIN_TABLE"].splitlines() if l.strip()]
rows = {}
for line in table_lines:
    f = line.split("|")
    if len(f) >= 6 and f[0]:
        try:
            rows[f[0]] = (int(f[1]), f[2], f[3], int(f[4]))
        except ValueError:
            bad_line("P4c malformed pin row: %s" % line)
    else:
        bad_line("P4c malformed pin row: %s" % line)
if not rows:
    bad_line("P4c script pin table is empty")
on_disk = sorted(p.name for p in d.glob("*.sh") if p.is_file())
for name in on_disk:
    if name not in rows:
        bad_line("P4c unpinned script on disk: %s (no content pin covers the bytes the runner executes)" % name)
for name in rows:
    if name not in on_disk:
        bad_line("P4c pinned script missing from tree: %s" % name)
if set(on_disk) <= set(rows):
    emit("OK P4c script set closed: %d/%d on-disk *.sh pinned" % (len(on_disk), len(rows)))
evaluated = 0
for name in on_disk:
    if name not in rows:
        continue
    want_b, want_sha, want_post, want_sites = rows[name]
    raw = (d / name).read_bytes()
    text = raw.decode("utf-8")
    got_sha = hashlib.sha256(raw).hexdigest()
    if len(raw) != want_b:
        bad_line("P4c %s bytes=%d, pinned %d" % (name, len(raw), want_b))
    if got_sha != want_sha:
        bad_line("P4c %s sha256=%s, pinned %s" % (name, got_sha, want_sha))
        continue
    evaluated += 1
    sites = text.count(match)
    if sites != want_sites:
        bad_line("P4c %s rewrite sites=%d, pinned %d" % (name, sites, want_sites))
    post = hashlib.sha256(text.replace(match, repl).encode("utf-8")).hexdigest()
    if post != want_post:
        bad_line("P4c %s post-copy sha256=%s, pinned %s (runner would execute different bytes)"
                 % (name, post, want_post))
if not bad:
    emit("OK P4c script content + post-copy transform pinned for %d scripts" % len(on_disk))
# Written even when the detail stream is truncated by the consumer; absent if this
# process never ran. newline="\n"-equivalent by writing bytes, so MSYS `read` sees no CR.
verdict.write_bytes(("table=%d parsed=%d on_disk=%d evaluated=%d bad=%d lines=%d\n"
                     % (len(table_lines), len(rows), len(on_disk), evaluated, bad, emitted)).encode("utf-8"))
sys.exit(1 if bad else 0)
PY
    # The loop body MUST stay process-free. LANE_PATCH30 shipped a per-script shell loop
    # whose body ran `sha256sum "$f" | cut -d' ' -f1`; on MSYS bash 5.3.20 that pipeline
    # consumes the here-document the loop itself is reading, so the loop ended after row
    # one and 9 of 10 scripts were never content-checked while the gate printed 10/10.
    # A bare `case`/`ok`/`fail` body cannot touch fd 0 (proof: ci/lane_patch31/test_pin_selfproof.py).
    P4C_LINES_READ=0
    P4C_FAIL_LINES=0
    while IFS= read -r line; do
        P4C_LINES_READ=$((P4C_LINES_READ + 1))
        case "$line" in
            "OK "*)   ok "${line#OK }" ;;
            "FAIL "*) P4C_FAIL_LINES=$((P4C_FAIL_LINES + 1)); fail "${line#FAIL }" ;;
        esac
    done < "$TMP/p4c"
    # ---- P4c self-proof (LANE_PATCH31) ----
    # Empty stream == zero FAILS == PASS was the remaining silent-pass path: a missing
    # python3, an invalid-UTF-8 script, a crash, or a truncated stream all left FAILS
    # untouched. Every such case is now a FAIL, and the verdict file is authoritative.
    p4c_rows=$(printf '%s\n' "$SCRIPT_PIN_TABLE" | grep -c '^[0-9][0-9][0-9][0-9]-[^|]*|' || true)
    p4c_v=""; p4c_table=""; p4c_parsed=""; p4c_eval=""; p4c_disk=""; p4c_bad=""; p4c_lines=""
    p4c_fails_before=$FAILS
    if [ ! -s "$TMP/p4c.verdict" ]; then
        fail "P4c self-proof: no verdict file (python block did not run: 0002-0007 are unverified here)"
    else
        read -r p4c_v < "$TMP/p4c.verdict"
        p4c_field() {
            for kv in $2; do
                case "$kv" in
                    "$1="*) printf '%s' "${kv#"$1="}"; return 0 ;;
                esac
            done
        }
        p4c_table=$(p4c_field table "$p4c_v")
        p4c_parsed=$(p4c_field parsed "$p4c_v")
        p4c_eval=$(p4c_field evaluated "$p4c_v")
        p4c_disk=$(p4c_field on_disk "$p4c_v")
        p4c_bad=$(p4c_field bad "$p4c_v")
        p4c_lines=$(p4c_field lines "$p4c_v")
        p4c_stream=$(wc -l < "$TMP/p4c" | tr -d ' \r')
        [ "$p4c_table" = "$p4c_rows" ] \
            || fail "P4c self-proof: pin table has ${p4c_rows:-0} rows, python parsed ${p4c_table:-none}"
        [ -n "$p4c_parsed" ] && [ "$p4c_parsed" = "$p4c_table" ] \
            || fail "P4c self-proof: parsed=${p4c_parsed:-none} of table=${p4c_table:-none} rows (a pin row was swallowed)"
        # LANE_PATCH32: a pass that parses every row but compares none of them is the
        # same false PASS as the starved loop, one layer down. `evaluated` is the only
        # field that says a sha was actually compared; the detail stream cannot prove
        # it (the stream and the verdict are written by the same process either way).
        # Only asserted when bad=0: a sha mismatch legitimately skips evaluation of
        # that row (`continue`) and is already diagnosed by name above.
        if [ "$p4c_bad" = 0 ]; then
            [ -n "$p4c_eval" ] && [ "$p4c_eval" = "$p4c_parsed" ] \
                || fail "P4c self-proof: evaluated=${p4c_eval:-none} of parsed=${p4c_parsed:-none} rows (content pass did no work; no sha was compared)"
            [ -n "$p4c_disk" ] && [ "$p4c_disk" = "$p4c_parsed" ] \
                || fail "P4c self-proof: on_disk=${p4c_disk:-none} vs parsed=${p4c_parsed:-none} (the pin set left the closure)"
        fi
        [ "$p4c_stream" = "${p4c_lines:-none}" ] \
            || fail "P4c self-proof: detail stream has $p4c_stream lines, python wrote ${p4c_lines:-unknown} (truncated)"
        [ "$P4C_LINES_READ" = "${p4c_lines:-none}" ] \
            || fail "P4c self-proof: read loop consumed $P4C_LINES_READ of ${p4c_lines:-unknown} lines (MSYS while-read starvation); verdict still applied"
        [ "$p4c_bad" = "$P4C_FAIL_LINES" ] \
            || fail "P4c self-proof: python bad=${p4c_bad:-none}, $P4C_FAIL_LINES FAIL lines reached the gate"
        [ "$p4c_bad" = 0 ] \
            || fail "P4c ${p4c_bad:-?} pinned script check(s) failed (verdict, independent of the detail stream)"
        [ "$FAILS" = "$p4c_fails_before" ] && [ "$p4c_bad" = 0 ] \
            && ok "P4c self-proof: ${p4c_table:-0} rows parsed, ${p4c_eval:-0} content-checked, ${p4c_lines:-0}/${p4c_lines:-0} detail lines read, verdict bad=0"
    fi
else
    fail "P4c script pin block absent: 0002-0007 are unverified here (run ci/lane_patch30/gen_preflight_pins.py)"
fi

# ---- P4d the rewrite simulation is only faithful if the workflow still does it ----
# The workflow's sed escapes [] and $ for the regex, so compare the *unescaped* text of
# the one line that stages dxb/patches/*.sh. If that line changes, the P4c post-copy pins
# stop describing what the runner executes and must fail rather than continue to pass.
WF="$ROOT/.github/workflows/xnu.yml"
if [ -f "$WF" ]; then
    WF_SED=$(grep "dxb/patches/\*\.sh" "$WF" | tr -d '\\')
    case "$WF_SED" in
        *"$SCRIPT_RW_MATCH"*)   ok "P4d workflow rewrite source matches the pinned simulation" ;;
        *) fail "P4d workflow no longer rewrites '$SCRIPT_RW_MATCH'; the P4c post-copy pins are fiction" ;;
    esac
    case "$WF_SED" in
        *"$SCRIPT_RW_REPLACE"*) ok "P4d workflow replacement matches the pinned simulation" ;;
        *) fail "P4d workflow replacement '$SCRIPT_RW_REPLACE' absent; P4c simulated the wrong transform" ;;
    esac
    nsed=$(printf '%s\n' "$WF_SED" | grep -c 'sed -i')
    [ "$nsed" -ge 1 ] || fail "P4d no staging rewrite line found (expected 1)"
else
    echo "PREFLIGHT: warn P4d $WF absent (offline tree; post-copy pins unverified here)"
fi

# ---- P4e seed content pin set (LANE_PATCH39) ----
# P4c proves the scripts were not edited; it cannot see what they consume. Since 07:40
# 0008 only verifies seed-authored conf files, and 0009 copies one seed C file, so a
# seed edit, an added source, or a deleted registration file used to leave this gate
# green. P4e closes the set path by path, inlines its own manifest (the preflight ships
# as one file), and writes a machine verdict so a partially-read detail stream cannot
# turn "checked nothing" into PASS.
# ---- BEGIN GENERATED: seed pin set (ci/lane_patch39/gen_seed_pins.py) ----
# Every file under xnu/patches/seed is content-pinned, path by path.
# P4c pins the scripts; this pins the seed they verify (0008) and copy (0009).
# path|bytes|sha256
SEED_PIN_ROOT='xnu/patches/seed3'
SEED_PIN_COUNT=186
SEED_PIN_TOTAL_BYTES=6843357
SEED_PIN_TABLE='
pandora.files.append|3128|d0e1e61336e08eaf84348c1d2c6c30b579f3201201bdc945ad88318c6fb9f8ab
xnu/bsd/conf/Makefile.template|28479|cdc3d88a9798f9d7627f0aa7120cd746e45adad3318b5ac93a83b5eef4de1c7c
xnu/bsd/conf/files|29287|68a96a914f1d2435a53ea00e74a9122abe2d0a22819a75f6460efe098dc30d9f
xnu/bsd/dev/LICENSE.NativeAdreno|1082|16fbc0170994a48f60938d9f0d992d3bad113383cf90882f75c206e079c2a2dc
xnu/bsd/dev/NativeAdrenoABI.h|7953|0b4b7cea8edffe3eada988b850f6cbacf14a0298a6b5dc500f1a8ced544733d1
xnu/bsd/dev/adreno/ArmSmmu4K.c|5786|0adb19b483e56e723014ed6cfe2c29f9d9735ae2770f62cf0057b22937dbd157
xnu/bsd/dev/adreno/ArmSmmu4K.h|3161|e25063b9134afc7eb79e7c030bc2858608cf0ade5da714d5dfd600fee5007e8e
xnu/bsd/dev/adreno/ArmSmmu4KContext.c|4753|b8e32e32d1f07e71de65f31b12963ab8b01c05755f8c60c2d6f40cb03fe4eca8
xnu/bsd/dev/adreno/ArmSmmu4KContext.h|2163|c842e78f37eab2e7cbba28cb89f4b993d9202503e75fee9e49a871101b936e53
xnu/bsd/dev/adreno/ArmSmmu4KMmio.c|1724|439e6b50a3431c607611aa3b9af1f4f548e53b2fa1c452645a458c0606f7df38
xnu/bsd/dev/adreno/ArmSmmu4KMmio.h|799|face552cf67de969e8e741c0195496949f2c62b418d973e4d71a02f18ab83109
xnu/bsd/dev/adreno/ArmSmmu4KProgram.c|10776|3b1d4911b0a48f90b09c721ffd2eb95dbfc02e96165009b23f8c98841f36e2b0
xnu/bsd/dev/adreno/ArmSmmu4KProgram.h|4451|171900c3ed400b805c3a1587959f66bc4a19db18aedc8111e862651a90bb8d8f
xnu/bsd/dev/adreno/ArmSmmu4KStreams.c|9223|359610de6974c1885b4b7bbf72e6b321a013e1cc44200e1a8f566d09722c009a
xnu/bsd/dev/adreno/ArmSmmu4KStreams.h|3858|1cfca0b4e3acba420cc829098b52d61c4905ec64d2aa57883dedae9dfb212969
xnu/bsd/dev/adreno/LICENSE.ArmSmmu4K|1079|7a730b868c1ff986cdfc210a7b140ab4e0a31bf7db1d15db901427973efaa70f
xnu/bsd/dev/adreno/SOURCE.txt|64|6b4da627b9b0b231a06f8a987b63cb377aedb0e32bbc8b2fc3fa7fda9076b6dc
xnu/bsd/dev/apple_services.c|30979|6f2a4d6253353ade6f00b84b1edee2f4e42c619196369040cc092a32fd68eedd
xnu/bsd/dev/apple_usb.h|1961|276a550644298ac09967e2ae0bc865881636fdba2348ee7c8b19e7ac6c73fd5f
xnu/bsd/dev/apple_usbmux.c|16318|aad220236d259c4b4248dda2c625bdc2a8a8528c331e110c8d88f5c463697bb6
xnu/bsd/dev/fuxi_abi_wire.h|4219|b8f78301b5c7c34e5bdc8a03f4f251cda82d14d0e5706f37dc499271804033d8
xnu/bsd/dev/fuxi_adreno.c|25214|3548a95b60741cc96c54f7a2e44edf2bc4e1dd68a9a4b77527265bae980b9bae
xnu/bsd/dev/fuxi_adreno.h|1349|bdec92647f8584bf23bda4d37863705a26362e90ec8d8d6343283e0da9a12ff2
xnu/bsd/dev/fuxi_gpu_abi.h|1114|905c0e624a8a26ec94e27a246bb132d67f12dfe5930447b5ffdd0c5dd0493882
xnu/bsd/dev/fuxi_gpu_abi_backend.inc|14622|b5c6398db03e51c862877f5318030a50fe17629d1ac6b3c72072ee444dbc2fab
xnu/bsd/dev/fuxi_keys.c|23106|7fa4040547fdb6cb6d5562ca18bc9e14d158dbecbcc824890ea9b9bf0e773304
xnu/bsd/dev/fuxi_perf.c|16652|ce658b62ede15ef43f77b33b01b5653a91ff1f17a4eb43dcee129bbccd289e0e
xnu/bsd/dev/fuxi_perf_logic.h|1219|baaf380996c928f172467c7097b04189dadcc780e65d46b0c26914e5c169a0f3
xnu/bsd/dev/fuxi_touch.c|22316|84ff70c8ff30aebdd8ada86688131be057d7a8c92eb0a729810e7b3e0b5ed862
xnu/bsd/dev/fuxi_wlan.c|105299|ace748386ef31d1bbe32ae61969577378bae7c350dc3f89c9dfed260804e5e1a
xnu/bsd/dev/gpu-a740.h|6642|aac9fecfa8a3766a68d3754d8ecb7e55da59c0310c931b10aeb64c7da8c5af41
xnu/bsd/dev/gpu-handoff.h|808|d802b33e60c97aac532fe541324ec8230ae750c3ec46066ed55b68194b7c5bda
xnu/bsd/dev/gpu-zap.h|11941|f466bfc22c56c468fbc01c3b2590c86a4ab6418fb4b2e66b6b9a1b4cfe094686
xnu/bsd/dev/gpu.c|81831|5540537cd6e063d3ed7cd2637e907581065e2d961b124e58652b88c956f0561e
xnu/bsd/dev/pandora_adsp.c|123593|8a71f33036021ecb80d0f216f2f3abaf1ae27f3c1157165ae22ff484fc4987eb
xnu/bsd/dev/pandora_amp.c|71848|70db0cada0e8a1b48f81c22254a7b2b7e6896793accab0a6ec9e99e02b628dc6
xnu/bsd/dev/pandora_amp_tas.c|27441|8dd4f75338064e86129e81ddff5ce96d4db6973c03807fc0dd4d43e6b480c3d2
xnu/bsd/dev/pandora_autoswipe.c|3978|fdb2cbb3d8a7af05450d3b5a4059965820b6964873dcb47b1f00cba95d45ef06
xnu/bsd/dev/pandora_battery.h|1913|51453c19bd5cff356e20954d5a6f07ed4e04d64d103cb4fdc60ddd0bcdf34676
xnu/bsd/dev/pandora_bt.c|203324|4dd0cf7340e4e3ca60d4820d3e1ff84ac2228c899c398275ee985396f15ea9ab
xnu/bsd/dev/pandora_bt_fw.h|2804926|d072041828c6d430774bf73feb13b83a09760f4ae9cba384ecee5a0871700f61
xnu/bsd/dev/pandora_camera.c|342424|4c922d95a6617dea65acca3b3d77955c48feeb6516a4dc5f9e4b9a96e7b1abc9
xnu/bsd/dev/pandora_camera_init_tables.h|473494|7f4ba557da33bc7a7b5169dd5575f8a0707daf3a7f2d46b820a79e4493735bab
xnu/bsd/dev/pandora_cell.c|98884|948cfebda2f984c7d02f552a5d7f2285f2971c8b12b9568a6583e1d3d2ab2426
xnu/bsd/dev/pandora_cell.h|10635|7d3b974eb994f4f4ed41896a85e740284de317ab1c6feb247920d03f4bdc5b1d
xnu/bsd/dev/pandora_cpu.c|35561|8f3046f13acb53f2f5006a7f03c5e12ffcc8bf450937327da8214a633aafd51a
xnu/bsd/dev/pandora_csfw.c|9911|72b4f643093187eef28db254185875551c27141eb1a0535d9234a088529dd2da
xnu/bsd/dev/pandora_csfw.h|4214|1ad67c04ebe26d16239cfc42ba2164d6bdf9dab6671c4fa28f53927dacd3b0b4
xnu/bsd/dev/pandora_csiphy_lane_regs.h|3217|38cc89ede6d82006fb1686b94bd265f70774d2cae9ddbf6ea5c7815c8c35bcf1
xnu/bsd/dev/pandora_dpu.c|39855|bd78e0630bd081f5a71174818a538e5eef1429dceb686566a3c2e1a72a8382f1
xnu/bsd/dev/pandora_files.c|12444|c789ff9cdbc6766c230ec3740559313b9f69f67aa839cefa9caca8cb12c48f20
xnu/bsd/dev/pandora_fw.c|6114|4085c1c31a6a56c26b80543fc56c9902bbc4947bdefb45bc2f81eb4815648846
xnu/bsd/dev/pandora_fw.h|895|260116ef7e5c60eddc567bbf5f16d36980beeb3fa9716efa55e39b2a374f394d
xnu/bsd/dev/pandora_gpi.c|13658|885297ff75154cc0a92e0fa412eb39d24d9bbffad23a614fde381d6492aecd98
xnu/bsd/dev/pandora_gpi.h|5241|b78837124fd983876647e9d5a31461cba11d3752a007f3f376f83857aeb5c24c
xnu/bsd/dev/pandora_gpu.c|166819|93b34909bbe22667039a51b3e8fe202c68e4bce8cda6fcb66cfce680fb51c88a
xnu/bsd/dev/pandora_ipa.c|126531|b020c6e9dad0a319bef4111f192b58d25a27e9336f686233ee495bd4378541c4
xnu/bsd/dev/pandora_ipa.h|4167|8582e9e0e2395a6a55f6d732c1ca0d51fef370f56f9a5f244965c1ab28336696
xnu/bsd/dev/pandora_modem.h|6302|3a2a2770fc52052aebc2793674db86f9a0efe49fd5f4a63dc601d8b0f3c0b572
xnu/bsd/dev/pandora_mpss.c|76708|ac9975591f7764025c037f635c1ae1aedfb762633760d80b08903904f0dd8189
xnu/bsd/dev/pandora_ntc.h|1371|d5bd97e23948d6816c2a7626595a9d5f694eeb4948d4e9a57ac0dd30e277eba3
xnu/bsd/dev/pandora_ntc_table.h|1650|75f2511b3d95f8a4dba37d51db87ae8c1a579689e791df75cf4bbc7d0ba46314
xnu/bsd/dev/pandora_part.h|1143|a667ecf7194ef71f98f38eb8dc98f59df16ddca788ad0223c06ee303d97bf874
xnu/bsd/dev/pandora_pas.c|35304|4335b7a7f31f14b72f3593a86e1fed8c7b91fe793a90e19cd84e8aa951975dec
xnu/bsd/dev/pandora_pas.h|935|c5f585012d28e20f9826aa653106ca2c911c3cb3029f85ede6125465a5bac554
xnu/bsd/dev/pandora_qmi.c|15626|a7223c5b592d6849a56a2a9a46a9fe4a2a2183ad0a74cfd502029c0f12131fc4
xnu/bsd/dev/pandora_qrtr.c|25162|be5dac7270bf0b3373c10634d5ceb758d26e0316737add3fe9a475c5d493535d
xnu/bsd/dev/pandora_qrtr.h|5352|992168e2ac41d947b035676f98378cc03fc6ce170e861afae4728d59708aa99d
xnu/bsd/dev/pandora_rmtfs.c|56541|c022d419d574f739410513a2207364342ccc9571c9345b02dff8ea4419b1002e
xnu/bsd/dev/pandora_selftest.c|4015|e7bd3c2727a987ed0b0cf60174fc08a667a27d606457b2e95259338985647bc3
xnu/bsd/dev/pandora_therm.c|28514|c2aa872e879813a433a11e3a581f959c53d23a2eacb31cbd7e8d569f6b730760
xnu/bsd/dev/pandora_touch.c|51372|d19f06f3f7f4df7ee1af87f2ad8e265d5143f94be22ad4b9c9c2bc535b21f51c
xnu/bsd/dev/pandora_usb.c|19050|a8c4e21b36ef46f50468528065a0e63c6ea151f7c23bfa8debed468caacb67ab
xnu/bsd/dev/pandora_vidc.c|107195|47cc92fd2027531a43b28cba666b6d4b178e6d7e8998cb18b046b204f9d01620
xnu/bsd/dev/pandora_wifi.c|73451|ba9c6a41b660c86624ca39749cce1f90ddc545edd50154a91f42461e331ecfda
xnu/bsd/dev/qcom/FatVolume.c|9657|6e00c31149c4d52733bce0eea360e2db3647c32f01f14ae7c4550ac641f62779
xnu/bsd/dev/qcom/FatVolume.h|2339|a438bcc5519bacfbfa6b6c55646fe4a3f7787f37a50c52103d8094c6871b67e7
xnu/bsd/dev/qcom/LICENSE.UniXNU|2673|5b1d3d911103cb0f41641ec0964c5ac1f7e229f57aa072b6ac38bae913a1307b
xnu/bsd/dev/qcom/NezhaPcieData.h|4924|52aeb7f8918f3d4f9bf249ee73e6710ce610cd5e0b78ff97faa8474505e7a5b9
xnu/bsd/dev/qcom/PeachApple80211.c|14121|2ae7510f42fd6431f00b7cddae770be40d946c8ae0b91c8d6d35900f62be0b13
xnu/bsd/dev/qcom/PeachApple80211.h|358|67b556ed55477297d2eaff7a0ea213ec2cf79dbc8b7e5bbb0a4e1e388752372a
xnu/bsd/dev/qcom/PeachCe.c|10078|e828d337e835b272e2de64a9c1b1fdf25aff5fa825251de8bfdec8cbfe81f3f3
xnu/bsd/dev/qcom/PeachCe.h|2161|25a14f131a8bb95ecdb9cee678d8bbb0c23f0f8d763aefa7d93fa69f4ebd73a9
xnu/bsd/dev/qcom/PeachControl.h|1109|32b49d1a5a13cf756fe6f5a3ef70f2e0f5babf3fa96e1c7ac3f3a961a4c9c0f3
xnu/bsd/dev/qcom/PeachHtc.c|7588|f22c9a376e713301049e319926e6d672374c2b019333cf0ca75f9863a1dcd3b8
xnu/bsd/dev/qcom/PeachHtc.h|1601|c4c2948866ec25e77b10769fd2d2cd6b21d6a58ea6a33fbcb9d9880836ebf1ba
xnu/bsd/dev/qcom/PeachHtt.c|14792|1f4ff916f8818d670afd475625e7893ac9ec9558c4eec91292177ee797076d18
xnu/bsd/dev/qcom/PeachHtt.h|2359|00212dd8a901e037a743a826a1e64ba7085b742c964e85b09310b686c97c9ff3
xnu/bsd/dev/qcom/PeachMhiFirmware.c|8855|3d9e8188f61db92217a789bc6d4c2ab48c1be124f23b124c1b0c3a073a608040
xnu/bsd/dev/qcom/PeachMhiFirmware.h|3129|d05b191df563f94dbc3f8186bac9d180feb5f812e9996a79d34ec9ddeb1ed9cb
xnu/bsd/dev/qcom/PeachMhiHost.c|12905|935e054c42b3df2f358b5076006b77784b7da24f4382bd5f15edb164f3849e02
xnu/bsd/dev/qcom/PeachMhiHost.h|1889|d2e09c161cfc5c387588d189a9011fbc5c9eb917cd875ad3c1bb66ecc75260f2
xnu/bsd/dev/qcom/PeachNet.c|19814|af2639595b9e9f07829482faa10219395f43233f91b6deb82a0b2b6a1c688956
xnu/bsd/dev/qcom/PeachNet.h|1263|5cb30dd89952af16ee7283ce84b8414ea4fb96e9a5883b43b56f7139bce5848a
xnu/bsd/dev/qcom/PeachRsn.c|19526|fc260946a796ea87c13323be1cd860901ca7176ec8de27e8e01795e0e1aeb511
xnu/bsd/dev/qcom/PeachRsn.h|2273|3c39d96ea6dd9fe45a3163bb272f8b48308f1c20c91f5482021313ba679bccb8
xnu/bsd/dev/qcom/PeachRx.c|16583|d5729b9f1c798e31553f0f55a69b301da311099abe4bbe0508ae91b7bb340914
xnu/bsd/dev/qcom/PeachRx.h|2126|255ad14ab00c0ff5968d388aca8357bedb6e0ac14f41336a43375ed54e5fc0bc
xnu/bsd/dev/qcom/PeachSrng.c|9521|a84db9c8446311be32850c5c0e830418f63525a0101ba5d85ffd33f4fa43b964
xnu/bsd/dev/qcom/PeachSrng.h|1877|2f812f28962901ed59af3b8cbc16de363844f2e1ca1ae22971458a1967b1fa24
xnu/bsd/dev/qcom/PeachStation.c|14619|f948c2e8ea30a698a91118570806e35e1ce3ac9a5c690451756f18716518e909
xnu/bsd/dev/qcom/PeachStation.h|1841|69f00d4b51b05f5a3d456753dd730060387f78f9a3ae2d7188489c6083082877
xnu/bsd/dev/qcom/PeachTx.c|12056|4478f372ca147e8d7376f5ddba5c359a82db6b3a09b17f0a40eae0b0550c835e
xnu/bsd/dev/qcom/PeachTx.h|1977|d461f4dfb645e6ebc1f13919ee051ae854d77d2e13a1563239ea02695a307864
xnu/bsd/dev/qcom/PeachWlfw.c|24720|c150de748b5c25a3fa5cdcc1e6806d741b5aa847f6b7663f3ba168a051164b54
xnu/bsd/dev/qcom/PeachWlfw.h|2945|dfff8776810d94b6227e0f4fd27bd5fafc698fe94279a84ea5c3defcdae702cc
xnu/bsd/dev/qcom/PeachWmi.c|65241|c4d3d6b96987a90a3c2ca6a3fba67bd3840672d957e88901d4a8ed43521fe9fd
xnu/bsd/dev/qcom/PeachWmi.h|8322|fdd363e01274bd90c2a7ab9c56d980cb894d3ba73c0bf2a87dca19e2f7a1ad7c
xnu/bsd/dev/qcom/QcomGlink.c|20027|fbf684505c7f76d955cf79d700d32360db1a4ef8af1933f7e4c876acf6bacbdd
xnu/bsd/dev/qcom/QcomGlink.h|5962|db69626e949242c7421970a89b63017316d20a612173d68486e6d63322b72c64
xnu/bsd/dev/qcom/QcomSmem.c|5861|4e9eb0ee22458dad30e1fcb7edb74a9d762222aff0623a6d5b85fb4a6e08bd03
xnu/bsd/dev/qcom/QcomSmem.h|2005|f2a25e807bfa0556f2ec19258d8b2f47782acdc5fe1d9bdab23ecbb9f948ae37
xnu/bsd/dev/qcom/QcomSmp2p.c|4497|f91c38e60fe86c5a55cbf9e822e0486997f7104d564ea90d6afe6ab40ac9d60b
xnu/bsd/dev/qcom/QcomSmp2p.h|2717|894f36fd14be184252ce64c4c8c908d161d31433185b190041f4bd18d47d68c6
xnu/bsd/dev/qcom/SOURCE.txt|308|01145ebf0b20bd7226b990b0200bc4885321195759ade0d8a88ae6bead97ded2
xnu/bsd/dev/qcom/ShengGpr.c|4165|c4f498f07e2cb601b593e64a8d32474a21d6a87375618e1a67b99d52c5d3160e
xnu/bsd/dev/qcom/ShengGpr.h|3041|a274dded1f4d1e2709b9f966759bcb1f57d12747ee0f57743dea1fa97d95d23e
xnu/bsd/dev/qcomusb/LICENSE.nabu-usb-cdc|1091|00d44745eb9b3c6ab36571eeab0633055d27b78c7484bb07c7934e633dcff30f
xnu/bsd/dev/qcomusb/include/QcomUsbPrepare.h|1554|6fc11f52dab8254ebefe3e0913c7b56a6bb9f69c62f33d7c14cf88181eb1df46
xnu/bsd/dev/qcomusb/include/QcomUsbScreenshot.h|1836|6dee606bbf1314be4dc8fccda8a30d9dfd748b2e8bc243679348c84222e38dee
xnu/bsd/dev/qcomusb/include/QcomUsbSoc.h|4692|b5df430c9ab25720ceea95beca3b6cb1cfb5db24c376f478ce2cacaa3907cd2b
xnu/bsd/dev/qcomusb/include/QcomXnuUsbDebug.h|6098|a8759a4dfc018e0ef70471b83613d330d0558b6f74cf594c9887700ca9dc5271
xnu/bsd/dev/qcomusb/kernel/QcomUsbBuffer.h|3306|857ba276de22d2f1b297a72bd6db4c14afc1a1442a493640e0c0d666e27cabc4
xnu/bsd/dev/qcomusb/kernel/QcomUsbControl.h|13221|622c9eda7f4c2a1d30e3512067fbaf5ef70389aae43de162c984a706685f7534
xnu/bsd/dev/qcomusb/kernel/QcomUsbScreenshot.c|4738|1963a2c4de0457e3035360adbf22c7826c962c17bfe6c5fcb42eb72d4b5a186b
xnu/bsd/dev/qcomusb/kernel/QcomUsbScreenshot.h|563|551d4e291de1670a18c653c898cea8a99b80f99366bf92baf9bf07ec1e1353e2
xnu/bsd/dev/qcomusb/kernel/QcomXnuUsbDebug.c|73074|061fe7b52028d4dfab36e750f75fc56421d550fe3da70136733e37d60de7401d
xnu/bsd/dev/qcomusb/soc/QcomUsbBypass.c|8946|16ded11d7b5a4d7a02372d8bab9c08173a2b41eeaae7b2e6b87fee69b3d58f38
xnu/bsd/dev/qcomusb/soc/QcomUsbBypass.h|2193|fb6c0b42454e25f09154dc90d879cdfabc721155b09bf5357494aa0f6b461143
xnu/bsd/dev/qcomusb/soc/QcomUsbDmaDomain.c|22513|73c5a537947a6e506222abe4772e42b8cf779ed731897ab1fc4d3a80a6f8f0d3
xnu/bsd/dev/qcomusb/soc/QcomUsbDmaDomain.h|3340|ea49591c96d71278dd6c6e44a574e386812151f52be6bfe314c23530541fafcc
xnu/bsd/dev/qcomusb/soc/QcomUsbPrepare.c|15164|ee88eeeec8d93d4de3689e819e09890305a7227ab787620fadaf91174a0cc5c1
xnu/bsd/dev/qcomusb/soc/QcomUsbQualify.c|24234|27457eb5893d063cad898ad589d2eb2f4cb5e319626ebc0529275c848460b6ae
xnu/bsd/dev/qcomusb/soc/QcomUsbQualify.h|6471|cdab6990be438f896ccf74e8ee15ca0302cce0d86d839c848c98cc2d94893bcf
xnu/bsd/dev/qcomusb/soc/Sm8850.h|3419|c4a4c9dbf6b064d06cb371770665c367e05902591886cdb100c3ebbfc8e9ea11
xnu/bsd/dev/qcomusb/usb/Dwc3.c|27497|5a65e72507ebd638799f04e48df933b333b99c457bd8e2b5c5f68e5a7ea55bb3
xnu/bsd/dev/qcomusb/usb/Dwc3.h|3860|9cbb1ff8ad03af1ed91fd291ae6678f898be3c736f71895bc9a77de76fb8dca8
xnu/bsd/dev/qcomusb/usb/Dwc3Regs.h|21849|5e9a362cfa6385f55a793b48965963559fc2c1f167cab9d3afa3845603328e4b
xnu/bsd/dev/qcomusb/usb/LICENSE.m1n1|1076|11ca423a564b52d3b7f260398baa20d016c25ae180fbdd0067c27b7d1ed7b420
xnu/bsd/dev/sweet_keys.c|5674|0d6aa0ebd62d92b7a718cb8ee30714eb00e905e4ab49804121a5cf2d4c606c2c
xnu/bsd/dev/sweet_rpmh.c|11658|45c1c6cfe722a813aed3d6cb53551486222ea884772fb67094373d331896c530
xnu/bsd/dev/sweet_sample.c|2481|04557a5d21577fb819317afde2c3ae45d8f84fb1eb3c9ce6180c7f6e507a08ac
xnu/bsd/dev/sweet_spmi.c|3598|2ad89a1e69caf1f577d8af4f200313831fb5bfe71e6e3b3b01a7de1bea96778a
xnu/bsd/dev/sweet_spmi.h|395|2c06d6d15274d7a3ac7b1f5a3908580f0ab9d32bc2e0a881df6c636bdba74320
xnu/bsd/dev/sweet_touch.c|21152|54363943add43be82956541f099ccfb45296dae7674888e3725c562250645c06
xnu/bsd/dev/sweet_ufs.c|83856|74e9dd340e50ca01a1820001e4a0dab3fe6afc53a8546ec24edb129c19347119
xnu/bsd/dev/sweet_usb.c|34358|fc4eeb084c7c5289e1b4e0f8149b6e6950fef44c16f90a353de9634aa56c7b7b
xnu/bsd/dev/wlan.c|22660|9d15f41a87493acf52d16802552f6a96f5e991db5d1ee785de83d5ec3b6519c0
xnu/bsd/kern/sweet_amfi.c|22227|d3bfc133df6b50ac8277f748a4cc0b0878f5448d65c2e0e989dbe9588f0b9456
xnu/bsd/kern/sweet_execswap.h|1170|69433a7683d87052c1e5a3a679e109823841d5201b73af7061b82bb3a6bf8d1f
xnu/bsd/pthread/sweet_pthread_compat.h|989|c71983e7093390d79617feefea341d3996c69332ccb933e458bed7d49b726122
xnu/bsd/pthread/sweet_pthread_init.c|976|450bf44b56fa23a198140efa20b2f374a455bb0d6c614f4d23789b85bfd5d2f6
xnu/bsd/pthread/sweet_pthread_support.c|239|e92d885c3899ab0c52e38bac6ffb15ce6c73f09a7240c7796ba1c6c761d3a199
xnu/bsd/pthread/sweet_pthread_synch.c|237|fa8ff8f0a81a2e90c280d4f30f63ac55ec1e483505d1d20a49281d21ded764ea
xnu/bsd/sys/uio_internal.h|8673|5d70d1f2a9eeaaeabd31c8d195fb69593577dcccc1af8a5526f0d150fc07e6de
xnu/config/MASTER.arm64.pandora|7483|bc4ee39164bba0eae1772bdfa3616535fac1f91357b1b2b6cbc77d98ad2712ff
xnu/iokit/Kernel/arm/FuxiAdrenoUserClient.cpp|21719|bb7df7c36dfc512278e1354701c7be6125e660587aa02ceb2c11a7637418bcd6
xnu/iokit/Kernel/arm/SweetFramebuffer.cpp|84443|12e25aeb6ab924ac367d029b6acacbb5c36a24441f85a1900251fee9e35881b7
xnu/iokit/Kernel/arm/SweetSurface.cpp|39923|b60891d9b74dbd28fbbcf906ca355593321c783eaf40d86ec782f90a75009305
xnu/iokit/Kernel/arm/SweetSurface.h|2689|6c20d76df4a5a438e67264c3424e311c5f95621038a330d9528c84bd585e3012
xnu/iokit/Kernel/arm/fuxi_gpu_abi.h|1114|905c0e624a8a26ec94e27a246bb132d67f12dfe5930447b5ffdd0c5dd0493882
xnu/iokit/Makefile|408|71f5296fd59e9cbb411214fb94e20312b4c8749dd86de2035c50b7f703f29358
xnu/iokit/conf/Makefile|1792|46b458056bec1a49b04c0aff4199ef7df507bba95ecb2656f2f15584d667673b
xnu/iokit/conf/files.arm64|457|194dd056de8e88d494756bab80cb73b2f4a941bf23958b4ec26452a3e2ee443f
xnu/libkern/conf/Makefile.template|8327|eedc75113a85590b0bf8544fd872e2e7c385a1878bd1a12d82950fc896cc6868
xnu/osfmk/arm/fuxi_adreno_host.c|504|0e7055ae26c5fd4699b36c822588058b7cd11e7793ba73d4db7dbb80433c165c
xnu/osfmk/arm/pandora_cpu_idle.c|7428|9286aa6043e27c47f0380eac76454b44c76a9758c7df6e2719c079bd162464cf
xnu/osfmk/arm/pmap/pmap_misc.c|2689|45b58f0c9bf7802243425a8ce83de9d942e10fbe2ad60c779200365426ea0d0e
xnu/osfmk/arm64/amcc_rorgn_common.c|403|aa8489e6c20929ec267970acb111d00107d201334960f9a4800d4a3ed3ce6018
xnu/osfmk/arm64/amcc_rorgn_ppl.c|403|aa8489e6c20929ec267970acb111d00107d201334960f9a4800d4a3ed3ce6018
xnu/osfmk/arm64/caches_asm.s|12754|8f41904bbf51577deabf397070e8801e3c9f62047b8879779cfa6fa5eae9b18c
xnu/osfmk/arm64/kpc.c|2178|3d024d8d896c4127d6e36c4daa8cb8ff048b5faf04522b127450b0471b87f9b6
xnu/osfmk/arm64/ppl/sart.h|286|598b846cf34ec04e673d709a7f4a915f1d9e6ae4aeee43fd3c7655bb471b23df
xnu/osfmk/arm64/ppl/uat.h|283|13b3918db1230721adc0e66d0efb5bac2ba0f4985dbc81ef7e010380b1a9e8bc
xnu/osfmk/arm64/sweet_early.h|637|e62427529dfbebe92a6d2279adee3e5078f4681f9c64c6f4739ef7fd4f541b13
xnu/osfmk/arm64/tunables/tunables.s|275|c43b86ebffc18080c336d6b0d99afccb7e942a5b79d71cc4e5f5401ccf5655ed
xnu/osfmk/conf/files.arm64|4014|1110bfb12539414c2f8fb18edf206a9d87c84a08c21900d3d689143741292fe9
xnu/osfmk/kern/kalloc.c|98415|9f8ff0a08afb58b20dfe30f781d289a123f483d3f15fb5a13ebd77ff61256cac
xnu/osfmk/mach/arm/vm_param.h|13043|207a7240ab33c4cdd93e1539b08306e510575f61a3c5889411dd9ee5f00beabb
xnu/osfmk/vm/vm_compressor_backing_store.c|70794|eba86f59716d05ec4912f84e24efae541a0050d7429b43fbab75e1a875517a36
xnu/pexpert/arm/pe_serial.c|40270|a4823728cc7b4ec46165e36b69b93dbee2c2c6a97662ba44cfc96ba953444911
xnu/pexpert/arm64/sweet_early.h|637|e62427529dfbebe92a6d2279adee3e5078f4681f9c64c6f4739ef7fd4f541b13
xnu/pexpert/pexpert/arm/protos.h|1610|b2827d1c7650215775cf593074a66de4e4b00bb566faa7a7575b11b564763875
xnu/pexpert/pexpert/arm64/Makefile|1237|03465a5e61a07420f0d4631d25e1cd6626698200b6bc13a113aad7ae67907a6b
xnu/pexpert/pexpert/arm64/SWEET.h|3584|dcfae3115e4e58e910649657f81b8550388f4ac3dd7e8e6c56344453517834d3
xnu/pexpert/pexpert/arm64/board_config.h|4521|31a7f1399776ccd58ba93a653ea080fe40ed9b161d869ec9e02a688dc754d455
'
# ---- END GENERATED: seed pin set ----
if [ -n "${SEED_PIN_TABLE:-}" ]; then
    SEED_PIN_TABLE="$SEED_PIN_TABLE" SEED_PIN_ROOT="$SEED_PIN_ROOT" \
      SEED_PIN_COUNT="$SEED_PIN_COUNT" SEED_PIN_TOTAL_BYTES="$SEED_PIN_TOTAL_BYTES" \
      python3 - "$ROOT/$SEED_PIN_ROOT" "$TMP/p4e.verdict" <<'PY' > "$TMP/p4e" || true
import hashlib, os, pathlib, sys
d = pathlib.Path(sys.argv[1])
verdict = pathlib.Path(sys.argv[2])
emitted = 0
bad = 0
def emit(s):
    global emitted
    emitted += 1
    print(s)
def bad_line(s):
    global bad
    bad += 1
    emit("FAIL " + s)
table = [l for l in os.environ["SEED_PIN_TABLE"].splitlines() if l.strip()]
want_count = int(os.environ["SEED_PIN_COUNT"] or 0)
want_bytes = int(os.environ["SEED_PIN_TOTAL_BYTES"] or 0)
rows = {}
for line in table:
    f = line.split("|")
    if len(f) == 3 and f[0]:
        try:
            rows[f[0]] = (int(f[1]), f[2])
        except ValueError:
            bad_line("P4e malformed seed pin row: %s" % line)
    else:
        bad_line("P4e malformed seed pin row: %s" % line)
if not rows:
    bad_line("P4e seed pin table is empty")
if len(table) != want_count:
    bad_line("P4e seed pin table declares %d files, carries %d rows" % (want_count, len(table)))
live = {}
for p in d.rglob("*"):
    if p.is_symlink():
        bad_line("P4e seed tree contains a symlink (unpinnable): %s" % p.relative_to(d).as_posix())
        continue
    if p.is_file():
        live[p.relative_to(d).as_posix()] = p
for rel in sorted(live):
    if rel not in rows:
        bad_line("P4e unpinned seed file: %s (no content pin covers the bytes copied into the build tree)" % rel)
for rel in rows:
    if rel not in live:
        bad_line("P4e pinned seed file missing: %s" % rel)
if set(live) <= set(rows):
    emit("OK P4e seed set closed: %d/%d on-disk seed files pinned" % (len(live), len(rows)))
evaluated = 0
total = 0
for rel in sorted(live):
    if rel not in rows:
        continue
    want_b, want_sha = rows[rel]
    raw = live[rel].read_bytes()
    total += len(raw)
    got = hashlib.sha256(raw).hexdigest()
    if len(raw) != want_b:
        bad_line("P4e %s bytes=%d, pinned %d" % (rel, len(raw), want_b))
    if got != want_sha:
        bad_line("P4e %s sha256=%s, pinned %s" % (rel, got, want_sha))
        continue
    evaluated += 1
if total != want_bytes:
    bad_line("P4e seed tree bytes=%d, pinned %d" % (total, want_bytes))
if not bad:
    emit("OK P4e seed content pinned for %d files (%d B)" % (len(live), total))
verdict.write_bytes(("table=%d parsed=%d on_disk=%d evaluated=%d bad=%d lines=%d count=%d bytes=%d\n"
                     % (len(table), len(rows), len(live), evaluated, bad, emitted, want_count, total)).encode("utf-8"))
sys.exit(1 if bad else 0)
PY
    p4e_rows=$(printf '%s\n' "$SEED_PIN_TABLE" | awk -F'|' 'NF==3 && $1!="" {n++} END{print n+0}')
    p4e_v=""; p4e_table=""; p4e_parsed=""; p4e_eval=""; p4e_disk=""; p4e_bad=""; p4e_lines=""
    p4e_fails_before=$FAILS
    if [ ! -s "$TMP/p4e.verdict" ]; then
        fail "P4e self-proof: no verdict file (python block did not run: the seed is unverified here)"
    else
        read -r p4e_v < "$TMP/p4e.verdict"
        p4e_field() {
            for kv in $2; do
                case "$kv" in
                    "$1="*) printf '%s' "${kv#"$1="}"; return 0 ;;
                esac
            done
        }
        p4e_table=$(p4e_field table "$p4e_v")
        p4e_parsed=$(p4e_field parsed "$p4e_v")
        p4e_eval=$(p4e_field evaluated "$p4e_v")
        p4e_disk=$(p4e_field on_disk "$p4e_v")
        p4e_bad=$(p4e_field bad "$p4e_v")
        p4e_lines=$(p4e_field lines "$p4e_v")
        p4e_stream=$(wc -l < "$TMP/p4e" | tr -d ' \r')
        p4e_seen=0
        while IFS= read -r line; do
            p4e_seen=$((p4e_seen + 1))
            case "$line" in
                "OK "*)   ok "${line#OK }" ;;
                "FAIL "*) fail "${line#FAIL }" ;;
            esac
        done < "$TMP/p4e"
        [ "$p4e_table" = "$p4e_rows" ] \
            || fail "P4e self-proof: pin table has ${p4e_rows:-0} rows, python parsed ${p4e_table:-none}"
        [ "$p4e_parsed" = "$p4e_table" ] \
            || fail "P4e self-proof: parsed=${p4e_parsed:-none} of table=${p4e_table:-none} rows (a pin row was swallowed)"
        if [ "$p4e_bad" = 0 ]; then
            [ "$p4e_eval" = "$p4e_parsed" ] \
                || fail "P4e self-proof: evaluated=${p4e_eval:-none} of parsed=${p4e_parsed:-none} rows (no sha was compared)"
            [ "$p4e_disk" = "$p4e_parsed" ] \
                || fail "P4e self-proof: on_disk=${p4e_disk:-none} vs parsed=${p4e_parsed:-none} (the pin set left the closure)"
        fi
        [ "$p4e_stream" = "${p4e_lines:-none}" ] \
            || fail "P4e self-proof: detail stream has $p4e_stream lines, python wrote ${p4e_lines:-unknown} (truncated)"
        [ "$p4e_seen" = "${p4e_lines:-none}" ] \
            || fail "P4e self-proof: read loop consumed $p4e_seen of ${p4e_lines:-unknown} lines; verdict still applied"
        [ "$p4e_bad" = "$((FAILS - p4e_fails_before))" ] \
            || fail "P4e self-proof: python bad=${p4e_bad:-none}, $((FAILS - p4e_fails_before)) FAIL lines reached the gate"
        [ "$p4e_bad" = 0 ] \
            || fail "P4e ${p4e_bad:-?} pinned seed check(s) failed (verdict, independent of the detail stream)"
        [ "$FAILS" = "$p4e_fails_before" ] && [ "$p4e_bad" = 0 ] \
            && ok "P4e self-proof: ${p4e_table:-0} seed rows parsed, ${p4e_eval:-0} content-checked, ${p4e_lines:-0} detail lines read, verdict bad=0"
    fi
else
    fail "P4e seed pin block absent: 0008/0009 consume an unpinned seed (run ci/lane_patch39/gen_seed_pins.py)"
fi

# ---- P4g seed text integrity: LF + header closure (LANE_PATCH41) ----
# P4e pins the bytes that are on disk, so a CRLF rewrite or a wrong include path can be
# re-pinned green. These predicates are independent of the pin table:
#   1. every text file the seed carries is LF-only. In */conf/files* a CRLF puts \r in
#      the last word (`optional iokitcpp\r`); 0009 appends a conf line and must be LF.
#   2. a quoted include whose basename exists inside the seed must resolve through the
#      including file's directory, the seed root, or a standard xnu include root.
#      `FuxiAdrenoUserClient.cpp` shipped a bare "fuxi_abi_wire.h" that lives in
#      bsd/dev: a compile-time file-not-found that no byte pin can see.
SEED_TEXT_ROOT="${SEED_PIN_ROOT:-xnu/patches/seed3}"
if [ -d "$ROOT/$SEED_TEXT_ROOT" ]; then
    p4g_out=$(SEED_ROOT="$ROOT/$SEED_TEXT_ROOT" python3 - "$ROOT/xnu/patches/0009-qmi-seed.sh" <<'PY'
import os, pathlib, re, sys
seed = pathlib.Path(os.environ["SEED_ROOT"])
extra = pathlib.Path(sys.argv[1])
bad = []
skip = 0
index = {}
for p in seed.rglob("*"):
    if p.is_file():
        index.setdefault(p.name, []).append(p.relative_to(seed).as_posix())
roots = ("bsd", "osfmk", "iokit", "libkern", "pexpert")
q = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)
for p in sorted(seed.rglob("*")):
    if not p.is_file():
        continue
    raw = p.read_bytes()
    rel = p.relative_to(seed).as_posix()
    try:
        text = raw.decode("utf-8")
    except UnicodeDecodeError:
        skip += 1
        continue
    if b"\0" in raw:
        skip += 1
        continue
    if b"\r" in raw:
        bad.append("P4g CRLF in seed text: %s" % rel)
    if p.suffix in (".c", ".cpp", ".h"):
        for m in q.finditer(text):
            inc = m.group(1)
            cands = [p.parent / inc, seed / inc] + [seed / r / inc for r in roots]
            if any(c.is_file() for c in cands):
                continue
            base = pathlib.PurePosixPath(inc).name
            if base in index:
                bad.append("P4g include %r at %s:%d names a seed header that lives at %s"
                           % (inc, rel, text[:m.start()].count("\n") + 1,
                              ", ".join(index[base][:4])))
if extra.is_file() and b"\r" in extra.read_bytes():
    bad.append("P4g CRLF in %s" % extra)
for line in bad:
    print(line)
sys.exit(1 if bad else 0)
PY
) && [ -z "$p4g_out" ] \
        && ok "P4g seed text LF-only; every seed-shipped include resolves" \
        || { [ -z "$p4g_out" ] || while IFS= read -r l; do fail "$l"; done <<< "$p4g_out"; [ -n "$p4g_out" ] || fail "P4g check produced no verdict"; }
else
    fail "P4g seed root $SEED_TEXT_ROOT missing"
fi
# ---- END P4g ----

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