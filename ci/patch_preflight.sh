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
#         P4i chain text LF-only · P5 retired numbers · P6 unified-diff headers
#         P7 snapshot pins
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

python3 - "$CHAIN" "$PATCHES" <<'PY' || FAILS=$((FAILS + 1))
import hashlib, json, pathlib, sys
d = json.load(open(sys.argv[1], encoding="utf-8"))
patches_dir = pathlib.Path(sys.argv[2])
bad = []
names = [p if isinstance(p, str) else p.get("patch") for p in (d.get("patches") or [])]
if d.get("patch_count") != len(names):
    bad.append("patch_count=%r != len(patches)=%r" % (d.get("patch_count"), len(names)))
if d.get("index_steps") != d.get("index_ok"):
    bad.append("index_steps=%r index_ok=%r" % (d.get("index_steps"), d.get("index_ok")))
if d.get("allow_skip"):
    bad.append("allow_skip=%r" % (d.get("allow_skip"),))
# P3b: the manifest is the replay order and the byte pin. A patch appended at the
# end (0690) or edited after write-manifest (0706/0707) used to leave P3 green
# while `chain_gate replay` failed on list order or on the stale sha256 table.
if names != sorted(names):
    first = next(i for i, (a, b) in enumerate(zip(names, sorted(names))) if a != b)
    bad.append("P3b patches not lexicographic at %d: %r != %r" % (first, names[first], sorted(names)[first]))
declared = d.get("sha256") or {}
if len(declared) != len(names):
    bad.append("P3b sha256 covers %d/%d patches" % (len(declared), len(names)))
for name in names:
    path = patches_dir / name
    if not path.is_file():
        bad.append("P3b missing patch %s" % name); continue
    got = hashlib.sha256(path.read_bytes()).hexdigest()
    if declared.get(name) != got:
        bad.append("P3b %s sha256=%s != manifest %s" % (name, got[:12], (declared.get(name) or "missing")[:12]))
if bad:
    print("PREFLIGHT-FAIL: P3 " + ", ".join(bad)); sys.exit(1)
print("PREFLIGHT: P3 patch_count=%d index_steps=%d index_ok=%d allow_skip=[]"
      % (d["patch_count"], d["index_steps"], d["index_ok"]))
print("PREFLIGHT: P3b manifest order + per-patch sha256 closed (%d/%d)" % (len(names), len(names)))
PY

# ---- P3c: CHAIN.files closure against the patch text (LANE_PATCH2) ----
# P3/P3b read patch_count/patches/index_steps/index_ok/sha256 but never `files`.
# Deleting a whole files[] entry left this script at PASS 69/69 while
# apply_result.py printed PASS 15/15, so a shrunk manifest could ship green.
if python3 "$ROOT/ci/files_closure.py" "$CHAIN" "$PATCHES"; then
    ok "P3c files[] closure: set/order/counters/terminal closed"
else
    fail "P3c files[] does not cover the patch text (FILES-CLOSURE-FAIL above)"
fi

# ---- P3d: per-step pre/post chain (LANE_PATCH2) ----
# A `post` corrupted in the middle of a chain is invisible to P3/P3c: the step
# count, set and terminal all still hold.  P3d proves each step is the
# transition it declares.  SEED_DIR is optional on CI (dxb has no seed); without
# it the first-pre link is reported as seed_unchecked instead of passing.
SEED_PATH=""
if [ -n "${SEED_DIR:-}" ]; then
    if [ -d "$SEED_DIR" ]; then
        SEED_PATH="$SEED_DIR"
    elif [ -d "$ROOT/$SEED_DIR" ]; then
        SEED_PATH="$ROOT/$SEED_DIR"
    else
        fail "P3d SEED_DIR is set but is not a directory: $SEED_DIR"
    fi
fi
p3d_check() {
    if python3 "$ROOT/ci/steps_closure.py" "$CHAIN" "$PATCHES" "$@"; then
        ok "P3d step chain closed (pre/post/declared/index/terminal)"
    else
        fail "P3d step chain is broken (STEPS-CLOSURE-FAIL above)"
    fi
}
if [ -n "$SEED_PATH" ]; then
    p3d_check --seed "$SEED_PATH"
else
    p3d_check
fi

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
stage_pin 0026-stage-hfs.sh        0ae29b70d36c9e993bb834db6e3e528a33fe4c195d57f575997dd567563a8aa4 required
stage_pin ci/gpu_driver_stage/stage_gpu_driver.sh 93870a89d5366799c7f4e4d2729ddfa7999df38929d2469dc302aade2eeec931 required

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
0001-inject-pandora.sh|2123|347354de60dc974c15fcda3ae3fa3820a2705e7dc92ef4a40f349cdb89261bca|347354de60dc974c15fcda3ae3fa3820a2705e7dc92ef4a40f349cdb89261bca|0|required
0002-pandora-machine-config.sh|8695|1315e977bebf710a22a58770b531b983bf685e848a0887e70295831d45e00777|1315e977bebf710a22a58770b531b983bf685e848a0887e70295831d45e00777|0|optional
0003-v21fix.sh|2590|192e9866cfa921bb1615e7ab8f35f34f25b9085775e92765cf5fefd2753e5489|192e9866cfa921bb1615e7ab8f35f34f25b9085775e92765cf5fefd2753e5489|0|optional
0004-v24fix.sh|1501|b71b7abd890375cfd6bbba733ecd50a4fcb88ccc5e256911536eb178a95d5f55|b71b7abd890375cfd6bbba733ecd50a4fcb88ccc5e256911536eb178a95d5f55|0|optional
0005-v27fix.sh|622|1e11116610481f12829375471b151e11f7938461af89c8d3faf3a9175fcb5790|1e11116610481f12829375471b151e11f7938461af89c8d3faf3a9175fcb5790|0|optional
0006-v28fix.sh|902|a3f20af53926ea9431d28a852702a3599d3e21033d988e1ee921d9c3202fc137|a3f20af53926ea9431d28a852702a3599d3e21033d988e1ee921d9c3202fc137|0|optional
0007-v30fix.sh|972|34ad98bc683181128421a92709ffb5390b914af93386a2de1360a666591af7ec|34ad98bc683181128421a92709ffb5390b914af93386a2de1360a666591af7ec|0|optional
0008-pandora-files.sh|761|8d3fece7365308b85e14076cf379c01da46cf3ace552e9f2e8b719b2ac708f70|8d3fece7365308b85e14076cf379c01da46cf3ace552e9f2e8b719b2ac708f70|0|required
0009-qmi-seed.sh|448|1c47ca4a69aae814ce4bb99e40edeefce336fd9f5918d6dd3de24938d7928e43|1c47ca4a69aae814ce4bb99e40edeefce336fd9f5918d6dd3de24938d7928e43|0|optional
0019-stage-libpthread.sh|2891|76db7a8c6db0fb4ce2dd70be21c2738749a60702951eb4542652389a693707c1|2b9f8e75bf6734f49a71fbb5f4f7122dce2e8c736a90987bbdcdd68ba5c4e840|1|optional
0020-stage-bearssl.sh|2083|7cb12c6b2e927289be24a0cc8a4da71072500e8138a0c47d862b0f6571c0f37f|91138c1a405045cec833e178b9bf40ea89a47f232712b7c8b5fc64f89e4dc3b0|1|optional
0026-stage-hfs.sh|2131|0ae29b70d36c9e993bb834db6e3e528a33fe4c195d57f575997dd567563a8aa4|f1bb8f345442e572cac91d27580589f350e41115b99e052c995ceda2d29008b7|1|required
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

# ---- P4m post-copy transform executed (PATCH_LANEV3, 2026-12-03) ----
# P4c models the staging rewrite with str.replace(); P4m re-derives the same
# post-copy bytes by executing the parsed sed program with POSIX s/// semantics.
# Any script whose executed bytes differ from post_copy_sha256 fails here even
# when the generator and the checker share the same wrong model.
if [ -f "$ROOT/ci/p4m_check.py" ]; then
    p4m_out=$(python3 "$ROOT/ci/p4m_check.py" --root "$ROOT" 2>&1)
    p4m_rc=$?
    if [ "$p4m_rc" = "0" ]; then
        ok "P4m ${p4m_out#P4M }"
    else
        [ -n "$p4m_out" ] || fail "P4m check produced no verdict"
        while IFS= read -r p4m_l; do
            [ -n "$p4m_l" ] && fail "P4m $p4m_l"
        done <<< "$p4m_out"
    fi
else
    fail "P4m ci/p4m_check.py missing: post-copy pins are modelled, not executed"
fi
# ---- END P4m ----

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

# ---- P4l staging rewrite closure (LANE_PATCHW, 2026-12-03) ----
# P4d asks "does any line *mention* the pinned transform" over a concatenation of
# every line containing dxb/patches/*.sh. A commented-out rewrite (`# sed -i ...`)
# and a second `sed -i` appended below the pinned one both keep P4d green (live:
# PASS 69/69): in the first case nothing is rewritten, in the second the runner
# applies an extra transform. Either way the P4c post-copy pins describe bytes the
# runner never produces. P4l is line-exact:
#   * exactly one executable mutation line for the glob, text-equal (after the
#     runner's backslash removal + whitespace folding) to the pinned simulation;
#   * every other executable mention of the glob must start with a read-only verb
#     (`ls`, `wc`, `grep`, ...), so an unrecognized tool is a FAIL, not a silent
#     second writer. Comments and read-only mentions are reported, not counted.
if [ -f "$WF" ] || [ "${CI:-}" = "true" ]; then
    p4l_out=$(P4L_WF="$WF" python3 - "$TMP/p4l.verdict" <<'PY'
import os, pathlib, sys

wf = pathlib.Path(os.environ["P4L_WF"])
verdict = pathlib.Path(sys.argv[1])
GLOB = "dxb/patches/*.sh"
CANON_RAW = r"""sed -i '' 's/\[\[ "\${MACHINE_CONFIG:-}" == SWEET \]\]/[[ "${MACHINE_CONFIG:-}" =~ ^(SWEET|FUXI|PANDORA)$ ]]/' dxb/patches/*.sh"""
MUT = ("sed -i", "perl -i", "perl -pi", "awk -i inplace", "python -c", "python3 -c",
       "tee ", "dd ", "truncate", " -i.bak")
READ_OK = ("ls", "wc", "grep", "head", "tail", "cat", "echo", "printf", "test", "[",
           "sha256sum", "shasum", "find", "true", ":")


def norm(s):
    return " ".join(s.replace("\\", "").split())


canon = norm(CANON_RAW)
bad = 0
lines = 0
glob_hits = 0
exec_hits = 0
comments = 0
mut = []
unknown = []
if not wf.is_file():
    bad += 1
    print("FAIL P4l workflow %s missing (the staged bytes are unverified)" % wf.as_posix())
else:
    for n, raw in enumerate(wf.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
        lines += 1
        if GLOB not in raw.replace("\\", ""):
            continue
        glob_hits += 1
        s = raw.strip()
        if not s or s.startswith("#"):
            comments += 1
            continue
        exec_hits += 1
        if any(m in s for m in MUT):
            mut.append((n, norm(s)))
        elif norm(s) != canon and s.split()[0] not in READ_OK:
            unknown.append((n, s.split()[0]))
    if len(mut) == 0:
        bad += 1
        print("FAIL P4l no executable staging rewrite for %s (deleted or commented out); "
              "the P4c post-copy pins are fiction here" % GLOB)
    elif len(mut) > 1:
        bad += 1
        print("FAIL P4l %d executable staging rewrite line(s) for %s, expected 1: %s"
              % (len(mut), GLOB, ", ".join("line %d" % n for n, _ in mut)))
    if mut and mut[0][1] != canon:
        bad += 1
        print("FAIL P4l staging rewrite at line %d differs from the pinned simulation: "
              "got=<%s> pin=<%s>" % (mut[0][0], mut[0][1], canon))
    for n, verb in unknown:
        bad += 1
        print("FAIL P4l unrecognized command '%s' on line %d touches %s "
              "(a second writer must not hide behind a verb P4l cannot classify)" % (verb, n, GLOB))
verdict.write_bytes(("lines=%d glob=%d exec=%d comments=%d mut=%d canon=%d unknown=%d bad=%d\n"
                     % (lines, glob_hits, exec_hits, comments, len(mut),
                        1 if canon in [t for _, t in mut] else 0, len(unknown), bad)).encode("utf-8"))
sys.exit(1 if bad else 0)
PY
)
    p4l_fails_before=$FAILS
    if [ ! -s "$TMP/p4l.verdict" ]; then
        fail "P4l self-proof: no verdict file (workflow rewrite unverified here)"
    else
        p4l_v=""; p4l_lines=""; p4l_glob=""; p4l_exec=""; p4l_comments=""; p4l_mut=""; p4l_bad=""; p4l_canon=""; p4l_unknown=""
        read -r p4l_v < "$TMP/p4l.verdict"
        for kv in $p4l_v; do
            case "$kv" in
                lines=*)    p4l_lines=${kv#lines=} ;;
                glob=*)     p4l_glob=${kv#glob=} ;;
                exec=*)     p4l_exec=${kv#exec=} ;;
                comments=*) p4l_comments=${kv#comments=} ;;
                mut=*)      p4l_mut=${kv#mut=} ;;
                canon=*)    p4l_canon=${kv#canon=} ;;
                unknown=*)  p4l_unknown=${kv#unknown=} ;;
                bad=*)      p4l_bad=${kv#bad=} ;;
            esac
        done
        while IFS= read -r line; do
            case "$line" in
                "FAIL "*) fail "${line#FAIL }" ;;
            esac
        done <<< "$p4l_out"
        [ -n "$p4l_bad" ] \
            || fail "P4l self-proof: verdict has no bad= field (parsed '$p4l_v')"
        if [ -f "$WF" ]; then
            p4l_wf_lines=$(wc -l < "$WF" | tr -d ' \r')
            [ "$p4l_lines" = "$p4l_wf_lines" ] \
                || fail "P4l self-proof: scanned ${p4l_lines:-none} workflow lines, file has $p4l_wf_lines"
            [ "${p4l_glob:-0}" -ge 1 ] \
                || fail "P4l self-proof: ${p4l_glob:-0} glob mention(s) found; the workflow lost dxb/patches/*.sh entirely"
        fi
        [ "$p4l_bad" = "$((FAILS - p4l_fails_before))" ] \
            || fail "P4l self-proof: verdict bad=${p4l_bad:-none}, $((FAILS - p4l_fails_before)) FAIL line(s) reached the gate"
        [ "$p4l_bad" = 0 ] \
            || fail "P4l ${p4l_bad:-?} staging-rewrite check(s) failed (verdict, independent of the detail stream)"
        if [ "$p4l_bad" = 0 ]; then
            [ "$p4l_mut" = 1 ] && [ "$p4l_canon" = 1 ] && [ "$p4l_unknown" = 0 ] \
                || fail "P4l self-proof: mut=${p4l_mut:-none} canon=${p4l_canon:-none} unknown=${p4l_unknown:-none} with bad=0 (vacuous pass)"
            ok "P4l staging rewrite closed: 1 executable mutation line for dxb/patches/*.sh matches the pinned simulation ($p4l_glob glob mentions: $p4l_comments comment(s), $((p4l_exec - p4l_mut)) read-only, 0 unknown verb)"
        fi
    fi
else
    echo "PREFLIGHT: warn P4l $WF absent (offline tree; staging rewrite unverified here)"
fi
# ---- END P4l ----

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
SEED_PIN_COUNT=34
SEED_PIN_TOTAL_BYTES=1659859
SEED_PIN_TABLE='
xnu/bsd/conf/Makefile.template|28479|cdc3d88a9798f9d7627f0aa7120cd746e45adad3318b5ac93a83b5eef4de1c7c
xnu/bsd/dev/pandora_amp_tas.c|27441|8dd4f75338064e86129e81ddff5ce96d4db6973c03807fc0dd4d43e6b480c3d2
xnu/bsd/dev/pandora_bt.c|203324|4dd0cf7340e4e3ca60d4820d3e1ff84ac2228c899c398275ee985396f15ea9ab
xnu/bsd/dev/pandora_camera.c|342424|4c922d95a6617dea65acca3b3d77955c48feeb6516a4dc5f9e4b9a96e7b1abc9
xnu/bsd/dev/pandora_cell.c|98884|948cfebda2f984c7d02f552a5d7f2285f2971c8b12b9568a6583e1d3d2ab2426
xnu/bsd/dev/pandora_cell.h|10635|7d3b974eb994f4f4ed41896a85e740284de317ab1c6feb247920d03f4bdc5b1d
xnu/bsd/dev/pandora_dpu.c|39855|bd78e0630bd081f5a71174818a538e5eef1429dceb686566a3c2e1a72a8382f1
xnu/bsd/dev/pandora_gpu.c|166819|93b34909bbe22667039a51b3e8fe202c68e4bce8cda6fcb66cfce680fb51c88a
xnu/bsd/dev/pandora_mpss.c|76708|ac9975591f7764025c037f635c1ae1aedfb762633760d80b08903904f0dd8189
xnu/bsd/dev/pandora_pas.c|35304|4335b7a7f31f14b72f3593a86e1fed8c7b91fe793a90e19cd84e8aa951975dec
xnu/bsd/dev/pandora_qmi.c|15626|a7223c5b592d6849a56a2a9a46a9fe4a2a2183ad0a74cfd502029c0f12131fc4
xnu/bsd/dev/pandora_vidc.c|107195|47cc92fd2027531a43b28cba666b6d4b178e6d7e8998cb18b046b204f9d01620
xnu/bsd/dev/pandora_wifi.c|73451|ba9c6a41b660c86624ca39749cce1f90ddc545edd50154a91f42461e331ecfda
xnu/bsd/dev/sweet_ufs.c|83856|74e9dd340e50ca01a1820001e4a0dab3fe6afc53a8546ec24edb129c19347119
xnu/bsd/dev/sweet_usb.c|34358|fc4eeb084c7c5289e1b4e0f8149b6e6950fef44c16f90a353de9634aa56c7b7b
xnu/bsd/sweet_hfs/sweet_hfs_compat.h|844|4e37092d9dd41e4552372a20b0a43b2589de2b89128c8ea7fe50eca1c60e7a9f
xnu/bsd/sweet_hfs/sweet_hfs_iokit.c|3538|f99118f332bb09c68046d32af9de749ce69d745345d965fa945aede653746c12
xnu/config/MASTER.arm64.pandora|7483|bc4ee39164bba0eae1772bdfa3616535fac1f91357b1b2b6cbc77d98ad2712ff
xnu/iokit/Kernel/arm/SweetFramebuffer.cpp|84443|12e25aeb6ab924ac367d029b6acacbb5c36a24441f85a1900251fee9e35881b7
xnu/libkern/conf/Makefile.template|8327|eedc75113a85590b0bf8544fd872e2e7c385a1878bd1a12d82950fc896cc6868
xnu/osfmk/arm/pmap/pmap_misc.c|2689|45b58f0c9bf7802243425a8ce83de9d942e10fbe2ad60c779200365426ea0d0e
xnu/osfmk/arm64/amcc_rorgn_common.c|403|aa8489e6c20929ec267970acb111d00107d201334960f9a4800d4a3ed3ce6018
xnu/osfmk/arm64/amcc_rorgn_ppl.c|403|aa8489e6c20929ec267970acb111d00107d201334960f9a4800d4a3ed3ce6018
xnu/osfmk/arm64/caches_asm.s|12754|8f41904bbf51577deabf397070e8801e3c9f62047b8879779cfa6fa5eae9b18c
xnu/osfmk/arm64/kpc.c|2178|3d024d8d896c4127d6e36c4daa8cb8ff048b5faf04522b127450b0471b87f9b6
xnu/osfmk/arm64/ppl/sart.h|286|598b846cf34ec04e673d709a7f4a915f1d9e6ae4aeee43fd3c7655bb471b23df
xnu/osfmk/arm64/ppl/uat.h|283|13b3918db1230721adc0e66d0efb5bac2ba0f4985dbc81ef7e010380b1a9e8bc
xnu/osfmk/arm64/tunables/tunables.s|275|c43b86ebffc18080c336d6b0d99afccb7e942a5b79d71cc4e5f5401ccf5655ed
xnu/osfmk/kern/kalloc.c|98415|9f8ff0a08afb58b20dfe30f781d289a123f483d3f15fb5a13ebd77ff61256cac
xnu/osfmk/mach/arm/vm_param.h|13043|207a7240ab33c4cdd93e1539b08306e510575f61a3c5889411dd9ee5f00beabb
xnu/osfmk/vm/vm_compressor_backing_store.c|70794|eba86f59716d05ec4912f84e24efae541a0050d7429b43fbab75e1a875517a36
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

# ---- P4h staged source modes (LANE_BT_CHAIN_FIX2) ----
# `git apply` refuses a patch whose index line says 100644 when the file it is
# about to patch is executable ("has type 100755, expected 100644"), and
# dxb/build.sh turns that refusal into "Skipping patch" and keeps going. 0001
# used to `chmod u+x` every file in the tree, so 12 BT patches were dropped
# while the job stayed green (hci5: SPINE blocked=12). The mode is an input to
# the chain, so it is gated here as well as repaired in 0001: a future seed edit
# that brings back an executable bit fails before macOS minutes are spent.
if [ -d "$ROOT/$SEED_TEXT_ROOT" ]; then
    P4H_BAD=$(find "$ROOT/$SEED_TEXT_ROOT" -type f -perm -u+x | sed "s|$ROOT/||" | head -5)
    [ -z "$P4H_BAD" ] \
        && ok "P4h seed source modes are non-executable (100644)" \
        || fail "P4h executable seed file(s): $(printf '%s' "$P4H_BAD" | tr '\n' ' ')"
fi

# ---- P4k gate self-pins (PATCH_LANEY, 2026-12-03) ----
# P4b/P4c/P4e/P4f pin the inputs the chain consumes; none of them pins the code
# that produces the verdict. The preflight itself, apply_result, accept_run68,
# chain_gate, spine_gate and the three pin generators could all be weakened
# while every table stayed byte-equal: "green by construction" (R18 F5/F4).
# ci/gate_pins.json pins that whole set; the workflow anchors the table through
# GATE_PINS_SHA256. The chain is one-way (workflow -> table -> gates) because a
# mutual sha pin has no fixed point; the workflow therefore stays the root of
# trust and is covered by change-set review, not by this gate (see PATCH_LANEY
# §6 residual risks).
# The checker is pinned here by constant, not by the table it reads: a replaced
# checker could otherwise print its own OK. The edge is one-way
# (workflow -> table -> preflight -> checker), so the chain stays acyclic; the
# generator rewrites this constant, so swapping the checker needs preflight +
# table + anchor in one change-set.
GATE_PIN_CHECK="$ROOT/ci/gate_pin_check.py"
GATE_PIN_CHECK_SHA256='b796b7d7da1f875526857314f188cab4506ee92e84cad09e1b3b8ae798e11b9a'
if [ -f "$GATE_PIN_CHECK" ]; then
    p4k_self=$(sha256 "$GATE_PIN_CHECK" | cut -d' ' -f1)
    if [ "$p4k_self" != "$GATE_PIN_CHECK_SHA256" ]; then
        fail "P4k ci/gate_pin_check.py sha256=$p4k_self, pinned $GATE_PIN_CHECK_SHA256 (checker replaced; not executed)"
    else
        p4k_out=$(python3 "$GATE_PIN_CHECK" "$ROOT" 2>&1)
        p4k_rc=$?
        p4k_rows=$(printf '%s\n' "$p4k_out" | sed -n 's/^P4K-ROWS //p' | head -1)
        p4k_seen=$(printf '%s\n' "$p4k_out" | sed -n 's/^P4K-CHECKED //p' | head -1)
        p4k_bad=$(printf '%s\n' "$p4k_out" | sed -n 's/^P4K-BAD //p' | head -1)
        if [ "$p4k_rc" = "0" ]; then
            if [ -n "$p4k_seen" ] && [ "$p4k_seen" = "$p4k_rows" ] && [ "$p4k_bad" = "0" ]; then
                ok "P4k gate files pinned: $p4k_seen/$p4k_rows content-checked, $p4k_bad bad (checker self-pinned)"
            else
                fail "P4k coverage checked=${p4k_seen:-none}/rows=${p4k_rows:-none} bad=${p4k_bad:-none} (a pinned gate left the closure)"
            fi
        else
            [ -n "$p4k_out" ] || fail "P4k gate pin check produced no verdict (python block did not run)"
            while IFS= read -r l; do
                case "$l" in
                    OK\ GATE-PIN*|WARN\ GATE-PIN*|P4K-ROWS*|P4K-CHECKED*|P4K-BAD*) ;;
                    "") ;;
                    *) fail "$l" ;;
                esac
            done <<< "$p4k_out"
            [ -n "$p4k_rows" ] || fail "P4k gate pin table did not parse (no P4K-ROWS line)"
        fi
    fi
else
    fail "P4k ci/gate_pin_check.py missing: gate files are unpinned (run ci/lane_patchy/gen_gate_pins.py)"
fi
# ---- END P4k ----

# ---- P4f seed3-extra tar identity pin (LANE_PATCH_FIXED, 2026-12-02) ----
# P4e closes seed3/**, but 0001 untars seed3-extra.tar.gz *after* copying the seed,
# and that archive is the only carrier of bsd/dev/pandora_rmtfs.c. 0707 is the first
# CHAIN step for that file (pre 59b11cf2), so the tar is a build input no other gate
# reads: a repack kept every *.patch pin green, passed preflight, and only failed
# inside macOS when 0707 could not apply. These constants are the bytes v87/v95 were
# tested with. The member check is separate from the archive hash on purpose: a
# recompressed tar changes sha256 but not the pre-image the chain consumes, and that
# difference must be visible rather than collapsed into one opaque mismatch.
TAR_REL=seed3-extra.tar.gz
TAR_PIN_SHA256=4997e484e994537e8fc4d5ff9d487a3f58769114ef38cda355a20f4b5003c702
TAR_PIN_BYTES=16016388
TAR_PIN_MEMBERS=5218
TAR_MEMBER=xnu/bsd/dev/pandora_rmtfs.c
TAR_MEMBER_BLOB=59b11cf2f85fe83f45420c09b81d8cbe3405665c
TAR_PATH="$ROOT/xnu/patches/$TAR_REL"
if [ -f "$TAR_PATH" ]; then
    p4f_out=$(TAR_PATH="$TAR_PATH" \
              TAR_PIN_SHA256="$TAR_PIN_SHA256" TAR_PIN_BYTES="$TAR_PIN_BYTES" \
              TAR_PIN_MEMBERS="$TAR_PIN_MEMBERS" TAR_MEMBER="$TAR_MEMBER" \
              TAR_MEMBER_BLOB="$TAR_MEMBER_BLOB" python3 - <<'PY'
import hashlib, os, sys, tarfile

path = os.environ["TAR_PATH"]
want_sha = os.environ["TAR_PIN_SHA256"]
want_bytes = int(os.environ["TAR_PIN_BYTES"])
want_members = int(os.environ["TAR_PIN_MEMBERS"])
member = os.environ["TAR_MEMBER"]
want_blob = os.environ["TAR_MEMBER_BLOB"]

bad = []
raw = open(path, "rb").read()
got = hashlib.sha256(raw).hexdigest()
if got != want_sha:
    bad.append("P4f tar sha256=%s, pinned %s" % (got, want_sha))
if len(raw) != want_bytes:
    bad.append("P4f tar bytes=%d, pinned %d" % (len(raw), want_bytes))
try:
    with tarfile.open(path, "r:gz") as tf:
        files = [m for m in tf.getmembers() if m.isfile()]
        if len(files) != want_members:
            bad.append("P4f tar members=%d, pinned %d" % (len(files), want_members))
        entry = next((m for m in files if m.name == member), None)
        if entry is None:
            bad.append("P4f tar lacks chain input %s" % member)
        else:
            data = tf.extractfile(entry).read()
            h = hashlib.sha1()
            h.update(b"blob %d\x00" % len(data))
            h.update(data)
            if h.hexdigest() != want_blob:
                bad.append("P4f %s blob=%s, chain pre-image %s"
                           % (member, h.hexdigest(), want_blob))
except (tarfile.TarError, OSError) as e:
    bad.append("P4f tar unreadable: %s" % e)
for line in bad:
    print(line)
sys.exit(1 if bad else 0)
PY
)
    p4f_rc=$?
    if [ "$p4f_rc" = "0" ]; then
        ok "P4f $TAR_REL sha256=$TAR_PIN_SHA256 bytes=$TAR_PIN_BYTES members=$TAR_PIN_MEMBERS; $TAR_MEMBER pre-image ok"
    else
        [ -z "$p4f_out" ] || while IFS= read -r l; do fail "$l"; done <<< "$p4f_out"
        [ -n "$p4f_out" ] || fail "P4f tar check produced no verdict ($TAR_REL)"
    fi
else
    fail "P4f missing xnu/patches/$TAR_REL: 0001 untars it and 0707 needs its pandora_rmtfs.c pre-image"
fi
# ---- END P4f ----

# ---- P4i chain text LF-only (LANE_PATCH52, 2026-12-02) ----
# 0706/0707 shipped 91 CR bytes; `git apply` then treats every context line as
# different, dxb/build.sh converts the refusal into "Skipping patch" and the job
# stays green. P3b pins patches and P4c pins scripts, but both are re-pinnable:
# a CRLF edit followed by a pin regeneration is green by construction. This
# predicate is byte-level and independent of every pin table. P4g covers seed
# text only; the chain carriers (*.patch, staging *.sh) were the remaining gap.
P4I_ROOT="$ROOT/xnu/patches"
if [ -d "$P4I_ROOT" ]; then
    p4i_out=$(P4I_ROOT="$P4I_ROOT" python3 - <<'PY'
import os, pathlib, sys
root = pathlib.Path(os.environ["P4I_ROOT"])
bad = []
checked = 0
for pattern in ("*.patch", "*.sh"):
    for p in sorted(root.glob(pattern)):
        if not p.is_file():
            continue
        checked += 1
        raw = p.read_bytes()
        n = raw.count(b"\r")
        if n:
            line = raw[:raw.index(b"\r")].count(b"\n") + 1
            bad.append("P4i %s carries %d CR byte(s), first at line %d (git apply would skip the step)"
                       % (p.name, n, line))
if checked == 0:
    bad.append("P4i scanned no *.patch/*.sh under %s" % root)
print("P4I-CHECKED %d" % checked)
for b in bad:
    print(b)
sys.exit(1 if bad else 0)
PY
)
    p4i_rc=$?
    p4i_n=$(printf '%s\n' "$p4i_out" | sed -n 's/^P4I-CHECKED //p' | head -1)
    # cd first: a caller may pass a Windows absolute ROOT, where MSYS `ls` cannot
    # expand "$ROOT/*.patch" but `cd "$ROOT"` + relative glob still works.
    p4i_want=$(cd "$P4I_ROOT" && ls -1 *.patch *.sh 2>/dev/null | wc -l | tr -d ' \r')
    if [ "$p4i_rc" = "0" ]; then
        [ -n "$p4i_n" ] && [ "$p4i_n" = "$p4i_want" ] \
            && ok "P4i chain text LF-only: $p4i_n/$p4i_want *.patch + *.sh carry no CR" \
            || fail "P4i coverage ${p4i_n:-none}/$p4i_want chain files (python scan left the set)"
    else
        while IFS= read -r l; do
            case "$l" in
                P4I-CHECKED*) ;;
                "") ;;
                *) fail "$l" ;;
            esac
        done <<< "$p4i_out"
        [ -n "$p4i_n" ] || fail "P4i check produced no verdict"
    fi
else
    fail "P4i $P4I_ROOT missing"
fi
# ---- END P4i ----

# ---- P4j uploader surface closure (PATCH_LANEX, 2026-12-03) ----
# AGENTS.md CHANGE-SET DISCIPLINE #3 says the tar/workflow upload surface must
# move with the chain. P4d only reads the one dxb/patches/*.sh sed line, so
# deleting the tar cp, the seed3 cp, the 0026 assertion or the inner cp still
# produced PASS 69/69 (PATCH_R18 F1). The parser lives in ci/uploader_closure.py
# so it has its own fixture test; this wiring stays fail-closed when absent.
P4J_WF="$ROOT/.github/workflows/xnu.yml"
if [ -f "$P4J_WF" ]; then
    p4j_out=$(python3 "$ROOT/ci/uploader_closure.py" "$P4J_WF" 2>&1)
    p4j_rc=$?
    if [ "$p4j_rc" = 0 ]; then
        ok "P4j ${p4j_out#UPLOADER-CLOSURE }"
    else
        while IFS= read -r l; do
            case "$l" in
                "") ;;
                UPLOADER-CLOSURE-FAIL:*) fail "P4j ${l#UPLOADER-CLOSURE-FAIL: }" ;;
                *) fail "$l" ;;
            esac
        done <<< "$p4j_out"
        [ -n "$p4j_out" ] || fail "P4j check produced no verdict"
    fi
else
    fail "P4j workflow $P4J_WF missing: uploader surface cannot be verified"
fi
# ---- END P4j ----

# ---- P5 retired numbers ----

for n in 0633 0634; do
    grep -q "^$n-" "$TMP/actual" && fail "P5 retired number $n is on disk"
done

# ---- P6 headers ----
# Native block used `head -1` inside the loop: it consumes the loop's stdin
# ($TMP/actual), so only the first patch was ever checked while the line below
# still claimed "all N headers".  Read the file through a redirection (never
# fd 0) and count the iterations so a starved loop fails instead of passing.
# The counter is incremented as its own command: `bad=$((bad + 1))` inside the
# fail message is arithmetic expansion, not an assignment, and leaves bad at 0
# (found in lane-w's first fix).
bad=0; p6iter=0
while IFS= read -r p; do
    p6iter=$((p6iter + 1))
    IFS= read -r p6first < "$PATCHES/$p"
    case "$p6first" in
        "diff --git "*) ;;
        *) bad=$((bad + 1)); fail "P6 $p: first line is not 'diff --git'" ;;
    esac
done < "$TMP/actual"
echo "P6-DEBUG iterations=$p6iter bad=$bad act_count=$act_count"
[ "$p6iter" = "$act_count" ] || fail "P6 self-proof: checked $p6iter of $act_count patches (loop starved)"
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
