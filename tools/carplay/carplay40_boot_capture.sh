#!/usr/bin/env bash
# ============================================================
# change-set CS-CP-1 (2026-12-06, carplay-lane): authority v6 -> v7.
# Derived byte-for-byte from .temp/lane-cp-v7/impl/carplay40_boot_capture.v6.sh
# (e475f87b7bdca2043d5c6e3850169ab9972f1fa857b58dc8b2192606c8702235)
# with pin/authority swap ONLY, plus this banner.
#   runner_base=f9f44cbe...  (v2/v3/v4 staging chain from
#   .temp/lane-cp-v2/impl/carplay40_boot_capture.v4.sh; acceptance:
#   CP_LANEZ 28/28 assertions + CP_LANEV2 v4-contract staging)
# v7 additionally vetoes any lane40-schema document whose RAW (unmapped)
# v4 timing is not ARMED_IN_BUDGET (anti-laundering; CP_LANEV8 F1).
# Rollback: revert this single commit -> live runner 7cf7c4102bd1e76c….
# ============================================================
# carplay40_boot_capture.sh -- lane40 single-boot runner (carplay19-0652).
#
# One boot, no retry, no flash. The resident host agent (carplay40_prearm.py)
# starts BEFORE the device leaves Android: it loads libusb, resolves usbip,
# checks vhci/TCP 3240 and begins polling the export list, then attaches and
# sends SET_CONFIGURATION the moment 05ac:12a8 appears.
#
# Refuses unless all of the following are already true (runbook in
# docs/LANE_CARPLAY40_2026-11-29.md owns these steps):
#   * .temp/lane-carplay40/grant.json exists, allow_boot=true, boots=1
#   * device_queue.py status is empty or head is lane-carplay40
#   * device_lock.py status is owned by lane-carplay40
#   * image sha256 matches the grant
#   * device is Android with sys.boot_completed=1
#
#   bash tools/carplay/carplay40_boot_capture.sh
#
# Env: PROJ, ADB, FB, WSL, DISTRO, SER, IMG, RUN, CAPTURE_S, READY_TIMEOUT,
#      READY_POLL, RETURN_TIMEOUT, RET_POLL, FB_WAIT_ITERS, PREARM_GRACE,
#      KILL_GRACE, POST_SLEEP
#
# Exit codes (v2; every refusal has exactly one meaning):
#    2  cd PROJ failed            13  fastboot not enumerated / product!=nezha
#    3  mkdir RUN failed          14  fastboot boot failed
#   10  grant missing/mismatch    15  preflight not ready (pre-boot refusal)
#   11  lock/queue not ours       16  (retired in v4: the contract judges PRC)
#   12  adb not device / not booted   17  device did not return to Android
#                                 18  prearm READY not observed in time
#                                 19  kernel.txt empty after capture
#                                 20  (retired in v6: the band table owns it)
#                                 21  contract identity/pin mismatch (pre-boot)
#
# v2 change-set vs 999ae5a-era v1: 17 is evaluated BEFORE 16 (v1's PRC gate
# swallowed "still in iOS"); kernel.txt is captured even when prearm failed;
# READY timeout (18) and empty-kernel (19) no longer collide with 15/16;
# WSL project/run paths are derived from PROJ/RUN instead of being hardcoded.
#
# v7 change-set (CS-CP-1): the authoritative verdict is tools/carplay/cp_gate_contract_v7.py.
# v7 (like v6) is the *composite* of v4 (PRC / capture_rc / D2-D5 / D6 /
# lane40 timing) and v5 (lane39 aliases, typed strict, NaN/duplicate rejection).
# v5 alone is
# not a superset: it never reads PRC, capture_rc, D6 or the strict verdict, so
# wiring v5 directly would silently drop four checks.  The runner refuses
# before boot (21) unless the composite self sha and both dependency pins match.
#
# The lane40 gate is still executed, but only as a shadow for differential
# review; its PASS cannot exit the runner successfully.  PRC/capture_rc/D2-D5/
# D6 are judged once, by the composite, and the numbers are preserved in
# prearm_rc.txt / capture_rc.txt / verdict.json.
#
# Exit bands after the boot (refusal codes above are unchanged and disjoint):
#   0  PASS (v4 PROTOCOL_PASS + v5 PASS)   45 D2_D5_FAIL
#   40 WIRE_PASS (no device frame)         46 TRIAL_PREREQ_FAIL / timing fail
#   41 TRIAL_READY                         47 PREARM_MISSING
#   44 ARMED_IN_BUDGET_LEGACY (lane39)     48 INCONCLUSIVE (incl. contract error)
# The raw composite code stays in verdict_exit.txt; band == 0 means "a device
# answered with its own frame AND the typed D2-D5 / PRC / capture checks passed".
set -uo pipefail
PROJ=${PROJ:-/c/Users/1/Documents/Codex/2026-10-31/wo-x}
cd "$PROJ" || exit 2
ADB=${ADB:-D:/turnip-local/platform-tools/adb.exe}
FB=${FB:-D:/turnip-local/platform-tools/fastboot.exe}
WSL=${WSL:-wsl.exe}
DISTRO=${DISTRO:-Unixnu}
SER=${SER:-2d611f9f}
IMG=${IMG:-build/ci-run6/carplay19-0652/nezha-loader-boot.img}
TS=$(date +%Y%m%dT%H%M%S)
RUN=${RUN:-.temp/lane-carplay40/run-$TS}
CAPTURE_S=${CAPTURE_S:-200}
READY_TIMEOUT=${READY_TIMEOUT:-30}
READY_POLL=${READY_POLL:-0.5}
RETURN_TIMEOUT=${RETURN_TIMEOUT:-450}
RET_POLL=${RET_POLL:-5}
FB_WAIT_ITERS=${FB_WAIT_ITERS:-60}
FB_POLL=${FB_POLL:-2}
PREARM_GRACE=${PREARM_GRACE:-60}
KILL_GRACE=${KILL_GRACE:-5}
POST_SLEEP=${POST_SLEEP:-5}
GRANT=.temp/lane-carplay40/grant.json
mkdir -p "$RUN" || exit 3
LOG="$RUN/run.log"
say() { echo "[$(date '+%H:%M:%S')] $*" | tee -a "$LOG"; }
bad() { say "REFUSED: $*"; echo "$1" > "$RUN/exit_code"; exit "$1"; }
recover_android() { say "recovering Android via fastboot reboot"; "$FB" -s "$SER" reboot >>"$LOG" 2>&1 || say "fastboot reboot failed"; }
# v3: a prearm that ignores SIGTERM must not hold the runner open forever.
# TERM, poll KILL_GRACE seconds, then KILL; the caller still owns `wait`.
terminate_prearm() {
  kill "$PREARM" 2>/dev/null
  local i=0
  while jobs -pr | grep -qx "$PREARM" && [ "$i" -lt "$KILL_GRACE" ]; do
    sleep 1
    i=$((i + 1))
  done
  if jobs -pr | grep -qx "$PREARM"; then
    say "prearm ignored SIGTERM after ${KILL_GRACE}s; sending SIGKILL"
    kill -9 "$PREARM" 2>/dev/null
  fi
}
export MSYS_NO_PATHCONV=1

# 0. Contract identity, before any grant/queue/adb action.  The composite pins
#    v4 and v5 by bytes; a mismatch is a refusal (21), not a verdict.
# Hard pins: no environment override.  A tampered copy must be refused, not
# re-pinned by the caller.
CP_V7_SHA=fecf4c2982af8f4bc81fc26cce08e1e93d5d1dc8affe1a4c2a56573741f192e2
CP_V4_SHA=e121ef85c3f75087623a2bc1302b15777bb86a96e36716b982999f1d47bc1dc6
CP_V5_SHA=475aa72cb213f98d0f45cc54970c9ea9104c7401a9f99e5e29d99f267eaf819e
say "contract identity:"
GOT_V7=$(sha256sum tools/carplay/cp_gate_contract_v7.py 2>/dev/null | cut -d' ' -f1)
[ "$GOT_V7" = "$CP_V7_SHA" ] || bad 21 "v7 contract sha mismatch (got ${GOT_V7:-missing})"
python -B tools/carplay/cp_gate_contract_v7.py --identity > "$RUN/contract-identity.json" 2>"$RUN/contract-identity.err" \
  || bad 21 "contract identity failed (see contract-identity.err)"
python -B tools/carplay/cp_gate_contract_v7.py --require tools/carplay/cp_gate_contract_v4.py --expect-sha "$CP_V4_SHA" > "$RUN/require-v4.json" 2>&1 \
  || bad 21 "v4 pin mismatch (see require-v4.json)"
python -B tools/carplay/cp_gate_contract_v7.py --require tools/carplay/cp_gate_contract_v5.py --expect-sha "$CP_V5_SHA" > "$RUN/require-v5.json" 2>&1 \
  || bad 21 "v5 pin mismatch (see require-v5.json)"
say "identity ok: v7=$(printf %s "$GOT_V7" | cut -c1-16) v4=$(printf %s "$CP_V4_SHA" | cut -c1-16) v5=$(printf %s "$CP_V5_SHA" | cut -c1-16)"

# Windows (C:/x or /c/x) or POSIX path -> path visible inside WSL.
win_to_linux() {
  local p=$1
  case "$p" in
    [A-Za-z]:[\\/]*) p="/${p:0:1}${p:2}" ;;
  esac
  case "$p" in
    /mnt/*) printf '%s' "$p" ;;
    /[A-Za-z]/*) printf '/mnt%s' "$p" ;;
    *) printf '%s' "$p" ;;
  esac
}
RUN_ABS=$(cd "$RUN" && pwd) || bad 3 "cannot resolve RUN=$RUN"
LINUX_PROJ=${LINUX_PROJ:-$(win_to_linux "$PROJ")}
LINUX_RUN=${LINUX_RUN:-$(win_to_linux "$RUN_ABS")}
LINUX_PROJ=${LINUX_PROJ%/}
READY_ITERS=$(python -B -c 'import math,sys; t=float(sys.argv[1]); p=float(sys.argv[2]); print(max(1, int(math.ceil(t/p))))' "$READY_TIMEOUT" "$READY_POLL") \
  || bad 2 "bad READY_TIMEOUT/READY_POLL (t=$READY_TIMEOUT p=$READY_POLL)"

[ -s "$GRANT" ] || bad 10 "no grant.json (allow_boot=true + boots=1 required)"
python -B - "$GRANT" "$IMG" <<'PY' || bad 10 "grant/image mismatch"
import hashlib, json, sys
g = json.load(open(sys.argv[1]))
assert g.get('allow_boot') is True, 'allow_boot is not true'
assert (g.get('boot_grant') or {}).get('boots') == 1, 'boots != 1'
h = hashlib.sha256(open(sys.argv[2], 'rb').read()).hexdigest()
assert h == g['image']['sha256'], 'image sha %s != grant %s' % (h, g['image']['sha256'])
print('grant ok: %s boots=1 sha=%s' % (g.get('lane'), h[:16]))
PY

python -B .temp/device_lock.py status > "$RUN/lock-before.txt" 2>&1
grep -qE '^owner[[:space:]]*:[[:space:]]*lane-carplay40 boot' "$RUN/lock-before.txt" \
  || bad 11 "device lock is not owned by lane-carplay40 (see lock-before.txt)"
python -B .temp/device_queue.py status > "$RUN/queue-before.txt" 2>&1
QHEAD="$(sed -n 's/^[[:space:]]*1\. \([^ ]*\).*/\1/p' "$RUN/queue-before.txt" | head -1)"
if ! grep -q 'queue: empty' "$RUN/queue-before.txt" && [ "$QHEAD" != "lane-carplay40" ]; then
  bad 11 "device queue head is ${QHEAD:-unknown}, not lane-carplay40 (see queue-before.txt)"
fi
[ "$("$ADB" -s "$SER" get-state 2>/dev/null | tr -d '\r\n')" = device ] \
  || bad 12 "adb not device"
[ "$("$ADB" -s "$SER" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r\n')" = 1 ] \
  || bad 12 "boot_completed != 1"
say "pre ok: Android, lock owned, image $(sha256sum "$IMG" | cut -c1-16)"

# 0.5 Preflight before any device state change. This is the only place that
#     can refuse a stale 05ac import while the phone is still in Android.
"$WSL" -d "$DISTRO" -u root -- bash -lc \
  'cd "$1" && python3 -B tools/carplay/carplay40_prearm.py preflight "$2"' \
  prearm "$LINUX_PROJ" "$LINUX_RUN" \
  > "$RUN/preflight-wsl.log" 2>&1 \
  || bad 15 "preflight not ready (see preflight-wsl.log; stale 05ac?)"
say "preflight ok: $(grep -o '"ready": [a-z]*' "$RUN/preflight.json" 2>/dev/null | head -1)"

# 1. Resident host agent BEFORE the boot. It waits for 05ac:12a8, attaches,
#    arms (raw 00/09), claims and captures in one warm process.
#    v3: a reused RUN keeps the previous run's host-timeline.json.  The first
#    poll can read its stale READY before WSL/Python overwrites the file, so
#    the barrier must start from a clean slate.
rm -f "$RUN/host-timeline.json"
"$WSL" -d "$DISTRO" -u root -- bash -lc \
  'cd "$1" && python3 -B tools/carplay/carplay40_prearm.py arm "$2" --wait 600 --capture "$3" --expect-ncm 0x84' \
  prearm "$LINUX_PROJ" "$LINUX_RUN" "$CAPTURE_S" \
  > "$RUN/prearm-wsl.log" 2>&1 &
PREARM=$!
say "prearm40 started pid=$PREARM run=$RUN ready=${READY_TIMEOUT}s capture=${CAPTURE_S}s"

# 1.5 READY barrier: the old runner rebooted immediately after spawning the
#     resident agent, so a slow warm-up spent the only boot before READY.
ready=0
READY_T0=$(date +%s%N)
for _ in $(seq 1 "$READY_ITERS"); do
  python -B - "$RUN/host-timeline.json" <<'PY'
import json, sys
try:
    d = json.load(open(sys.argv[1]))
except Exception:
    sys.exit(1)
sys.exit(0 if any(p.get("phase") == "READY" for p in d.get("phases", [])) else 1)
PY
  [ $? -eq 0 ] && { ready=1; break; }
  kill -0 "$PREARM" 2>/dev/null || break
  sleep "$READY_POLL"
done
READY_T1=$(date +%s%N)
echo "$(( (READY_T1 - READY_T0) / 1000000 ))" > "$RUN/ready_wait_ms.txt"
if [ "$ready" != 1 ]; then
  terminate_prearm
  wait "$PREARM" 2>/dev/null
  bad 18 "prearm READY not observed within ${READY_TIMEOUT}s"
fi
say "prearm READY observed"

# 2. One boot. No retry path exists in this script.
"$ADB" -s "$SER" reboot bootloader >>"$LOG" 2>&1 || bad 13 "adb reboot bootloader"
FBOK=0
for _ in $(seq 1 "$FB_WAIT_ITERS"); do
  "$FB" -s "$SER" devices 2>/dev/null | grep -q "$SER" && { FBOK=1; break; }
  sleep "$FB_POLL"
done
[ "$FBOK" = 1 ] || { recover_android; bad 13 "fastboot not enumerated"; }
"$FB" -s "$SER" getvar product 2>&1 | tee -a "$LOG" | grep -q 'product: nezha' \
  || { recover_android; bad 13 "fastboot product != nezha"; }
say "fastboot boot $(basename "$IMG")"
date +%s.%N > "$RUN/boot_cmd_start.txt"
"$FB" -s "$SER" boot "$IMG" >>"$LOG" 2>&1 || { recover_android; bad 14 "fastboot boot failed"; }
EPOCH=$(date +%s)
date +%s.%N > "$RUN/boot_cmd_done.txt"
echo "$EPOCH" > "$RUN/boot_epoch.txt"
say "boot sent epoch=$EPOCH"

# 3. Wait for Android, then collect the ring. Order matters: "still in iOS"
#    (17) must win over "prearm failed" (16), and the prearm is waited with a
#    bound so a hung resident process cannot hold the runner open forever.
RET=0
RET_ITERS=$((RETURN_TIMEOUT / RET_POLL))
[ "$RET_ITERS" -lt 1 ] && RET_ITERS=1
for _ in $(seq 1 "$RET_ITERS"); do
  if [ "$("$ADB" -s "$SER" get-state 2>/dev/null | tr -d '\r\n')" = device ] \
     && [ "$("$ADB" -s "$SER" shell getprop sys.boot_completed 2>/dev/null | tr -d '\r\n')" = 1 ]; then
    RET=1; break
  fi
  sleep "$RET_POLL"
done
echo "$RET" > "$RUN/android_returned.txt"
say "Android returned=$RET"

PREARM_WAITED=0
while jobs -pr | grep -qx "$PREARM"; do
  if [ "$PREARM_WAITED" -ge "$PREARM_GRACE" ]; then
    say "prearm alive after ${PREARM_GRACE}s; terminating"
    terminate_prearm
    break
  fi
  sleep 1
  PREARM_WAITED=$((PREARM_WAITED + 1))
done
wait "$PREARM" 2>/dev/null; PRC=$?
echo "$PRC" > "$RUN/prearm_rc.txt"
say "prearm rc=$PRC"
say "prearm summary: $(tail -6 "$RUN/prearm-wsl.log" 2>/dev/null | tr '\n' ' ' | cut -c1-320)"

if [ "$RET" = 1 ]; then
  sleep "$POST_SLEEP"
  python -B work/w2_capture_log.py --adb "$ADB" --serial "$SER" --out "$RUN" --epoch "$EPOCH" \
    > "$RUN/capture-log.txt" 2>&1
  echo "$?" > "$RUN/capture_rc.txt"
else
  say "device not in Android; kernel.txt capture skipped"
fi

# 3.5 Attribution first, refusal second.
if [ "$RET" != 1 ]; then bad 17 "device did not return to Android (prearm rc=$PRC)"; fi
# v4: PRC is evidence, not a refusal here.  Exiting 16 before judging would leave
# the run without verdict.json, which is exactly the state the contract exists
# to make impossible.  The contract records PREARM_RC_<n> and the band follows.
[ -s "$RUN/kernel.txt" ] || bad 19 "kernel.txt empty after capture"

# 4. Verdict: strict owns D2-D5, the composite owns the final word.  The lane40
#    gate still runs, but only as a shadow: its PASS is no longer authoritative.
say "strict:"
python -B tools/carplay/carplay33_strict.py "$RUN" --json "$RUN/d2-d5-strict.json" \
  > "$RUN/strict.txt" 2>&1; SRC=$?
say "strict rc=$SRC $(grep -o '"verdict": "[A-Z_]*"' "$RUN/d2-d5-strict.json" 2>/dev/null | head -1)"
say "gate40 (shadow, not authoritative):"
python -B tools/carplay/carplay40_gate.py "$RUN" --combine --json "$RUN/gate40.json" \
  > "$RUN/gate40.txt" 2>&1; GRC=$?
say "gate40 rc=$GRC $(grep -o '"verdict": "[A-Z_]*"' "$RUN/gate40.json" 2>/dev/null | head -1)"

say "contract v7 (composite v4+v5, raw-timing veto):"
python -B tools/carplay/cp_gate_contract_v7.py "$RUN" --combine --json "$RUN/verdict.json" \
  > "$RUN/verdict.txt" 2>&1; VRC=$?
echo "$VRC" > "$RUN/verdict_exit.txt"
case "$VRC" in
  0)  BAND=0;  VNAME=PASS ;;
  10) BAND=40; VNAME=WIRE_PASS ;;
  11) BAND=41; VNAME=TRIAL_READY ;;
  13) BAND=44; VNAME=ARMED_IN_BUDGET_LEGACY ;;
  4)  BAND=45; VNAME=D2_D5_FAIL ;;
  2)  BAND=46; VNAME=TIMING_FAIL ;;
  3)  BAND=47; VNAME=PREARM_MISSING ;;
  12) BAND=48; VNAME=INCONCLUSIVE ;;
  *)  BAND=48; VNAME=CONTRACT_ERROR ;;
esac
echo "$BAND" > "$RUN/verdict_band.txt"
echo "$VNAME" > "$RUN/verdict_name.txt"
echo "$SRC" > "$RUN/strict_rc.txt"
echo "$GRC" > "$RUN/gate40_rc.txt"
say "contract rc=$VRC $VNAME -> band=$BAND; shadow gate40 rc=$GRC"
echo "$BAND" > "$RUN/exit_code"
say "DONE run=$RUN verdict=$VNAME (composite rc=$VRC, band=$BAND, shadow gate40 rc=$GRC)"
exit "$BAND"
