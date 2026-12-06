#!/usr/bin/env bash
# stage_gpu_driver.sh v2 — S2 six/eight-piece change-set. Gates G1-G5 per S2_CHANGESET §5.
# v2 fixes (gpu-s2-exec-r3 F3): sysroot->xcrun, patch applied in-seed (no -I injection), backslash normalization, TU count assertion, honest G5.
set -euo pipefail
STAGE_DIR="$(cd "$(dirname "$0")" && pwd)"
WORK="${RUNNER_TEMP:-${TMPDIR:-/tmp}}/gpu-driver-stage"
SEED_TGZ="$STAGE_DIR/mesa_vulkan_seed.tar.gz"
PATCH="$STAGE_DIR/gpu_driver_v7_merged.patch"
MANIFEST="$STAGE_DIR/manifest.json"
mkdir -p "$WORK"
exec > >(tee -a "$WORK/stage.log") 2>&1
log() { echo "[stage] $*"; }
sha256() { if command -v sha256sum >/dev/null 2>&1; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi; }
# G2 patch bytes
EXP_PATCH=$(python3 -c "import json;print(json.load(open('$MANIFEST'))['patch_sequence'][0]['sha256'])")
GOT=$(sha256 "$PATCH")
[ "$GOT" = "$EXP_PATCH" ] || { echo "G2 FAIL: $GOT != $EXP_PATCH"; exit 1; }
log "G2 PASS"
# seed integrity + unpack
EXP_SEED=$(python3 -c "import json;print(json.load(open('$MANIFEST'))['mesa_seed_sha256'])")
GOT=$(sha256 "$SEED_TGZ")
[ "$GOT" = "$EXP_SEED" ] || { echo "SEED FAIL"; exit 1; }
rm -rf "$WORK/seed"; mkdir -p "$WORK/seed"
tar -xzf "$SEED_TGZ" -C "$WORK/seed"
log "seed unpacked"
# G1 base_pins 5/5
python3 - "$WORK/seed" "$MANIFEST" <<'PY'
import json, hashlib, os, sys
seed, mf = sys.argv[1:3]
m = json.load(open(mf))
bad = [(rel, 'missing') if not os.path.exists(os.path.join(seed, rel)) else (rel, hashlib.sha256(open(os.path.join(seed, rel),'rb').read()).hexdigest()) for rel, exp in m['base_pins'].items() if not os.path.exists(os.path.join(seed, rel)) or hashlib.sha256(open(os.path.join(seed, rel),'rb').read()).hexdigest() != exp]
if bad: print('G1 FAIL:', bad); sys.exit(1)
print('G1 PASS 5/5')
PY
log "G1 PASS"
# in-seed git repo: base commit then apply patch in place (merged state == seed paths; no -I injection needed)
git -C "$WORK/seed" init -q
git -C "$WORK/seed" config core.autocrlf false
git -C "$WORK/seed" add -A -f
git -C "$WORK/seed" -c user.name=stage -c user.email=stage@ci commit -qm base
git -C "$WORK/seed" apply --check "$PATCH"
git -C "$WORK/seed" apply "$PATCH"
log "patch applied in-seed"
# G3 merged_pins 6/6 (seed paths now carry merged bytes)
python3 - "$WORK/seed" "$MANIFEST" <<'PY'
import json, hashlib, os, sys
seed, mf = sys.argv[1:3]
m = json.load(open(mf))
bad = [(rel, 'missing') if not os.path.exists(os.path.join(seed, rel)) else (rel, hashlib.sha256(open(os.path.join(seed, rel),'rb').read()).hexdigest()) for rel, exp in m['merged_pins'].items() if not os.path.exists(os.path.join(seed, rel)) or hashlib.sha256(open(os.path.join(seed, rel),'rb').read()).hexdigest() != exp]
if bad: print('G3 FAIL:', bad); sys.exit(1)
print('G3 PASS 6/6')
PY
log "G3 PASS"
# V8 sequence entry (applied after V7; DISTINGUISHABLE gate = terminal file change)
V8PATCH="$STAGE_DIR/p0-3jkl-aborted.patch"
EXP_V8="2aa46c309f6da917b163451d5e2e7743c541e4daff9abd4f0be3a854fe1b63fc"
[ "$(sha256 "$V8PATCH")" = "$EXP_V8" ] || { echo "V8 patch FAIL"; exit 1; }
git -C "$WORK/seed" apply --check "$V8PATCH"
git -C "$WORK/seed" apply "$V8PATCH"
python3 - "$WORK/seed" <<'PY'
import hashlib, os, sys
seed = sys.argv[1]
p = os.path.join(seed, "src/freedreno/vulkan/tu_knl_darwin.cc")
got = hashlib.sha256(open(p, "rb").read()).hexdigest()
exp = "4de40a0c243c6568e4f7ce46753ed7d062b1de4b963e0574a4c423d94387e146"
print("V8 terminal tu_knl:", got[:16])
sys.exit(0 if got == exp else 1)
PY
log "V8 terminal PASS (DISTINGUISHABLE=1: tu_knl 4da620e0->4de40a0c)"
# locate pinned compile template (sha feb18b97...)
python3 - "$WORK/seed" > "$WORK/.tplpath" <<'PY'
import hashlib, os, sys
root = sys.argv[1]
target = 'feb18b97a3b89ae400509699f36051dae81472a8360e1ed6422887bf1c21825c'
for dp, dn, fn in os.walk(root):
    for f in fn:
        p = os.path.join(dp, f)
        try:
            if hashlib.sha256(open(p,'rb').read()).hexdigest() == target:
                print(p); sys.exit(0)
        except OSError: pass
sys.exit(1)
PY
TEMPLATE="$(cat "$WORK/.tplpath")"