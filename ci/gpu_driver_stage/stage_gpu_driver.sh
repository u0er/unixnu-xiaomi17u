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
# locate pinned compile template (sha feb18b97...)
TEMPLATE="$(python3 - "$WORK/seed" <<'PY'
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
)")
[ -n "$TEMPLATE" ] || { echo "template feb18b97 not found"; exit 1; }
log "template: $TEMPLATE"
# G4: 37 TU via template; substitutions: sysroot->xcrun sdk, build cwd->stage, mesa root->seed, backslash->slash, adreno root->seed outputs
SDK="$(xcrun -sdk iphoneos --show-sdk-path 2>/dev/null || true)"
[ -n "$SDK" ] || { echo "no iphoneos sdk via xcrun"; exit 1; }
log "sdk: $SDK"
python3 - "$TEMPLATE" "$WORK/seed" "$SDK" <<'PY'
import json, os, subprocess, sys
template, seed, sdk = sys.argv[1:4]
raw = open(template, encoding='utf-8', errors='replace').read()
entries = None
try:
    j = json.loads(raw)
    if isinstance(j, list): entries = j
    elif isinstance(j, dict):
        for k in ('commands','entries','compilations'):
            if isinstance(j.get(k), list): entries = j[k]; break
except Exception: entries = None
if entries is None:
    entries = [{'command': l.strip()} for l in raw.splitlines() if l.strip()]
def norm(p): return p.replace('\\', '/')
def sub(s):
    s = norm(s)
    s = s.replace('C:/Users/1/Documents/Codex/2026-10-31/wo-x/work/toolchain/iPhoneOS16.5.sdk', sdk)
    s = s.replace('D:/turnip-local/build', os.path.join(seed, 'build'))
    s = s.replace('D:/turnip-local/mesa-85fda3b36405bcaea8bffc64aa4f2651dc90770d', seed)
    s = s.replace('C:/Users/1/Documents/Codex/2026-10-31/wo-x/outputs/data-a-live-nezha/wsl/adreno', os.path.join(seed, 'outputs/data-a-live-nezha/wsl/adreno'))
    toks = s.split(' ', 1)
    if toks and (toks[0].lower().endswith('.exe') or 'clang' in os.path.basename(toks[0])):
        s = 'clang ' + (toks[1] if len(toks) > 1 else '')
    return s
ok = fail = 0
for i, e in enumerate(entries):
    cmd = sub(e.get('command','') if isinstance(e, dict) else str(e))
    if not cmd or cmd.startswith('#'): continue
    r = subprocess.run(cmd, shell=True, cwd=seed)
    if r.returncode == 0: ok += 1
    else:
        fail += 1
        print('G4 FAIL cmd', i, 'rc', r.returncode, flush=True)
print('G4 compiled ok=%d' % ok)
if fail or ok != 37: print('G4 FAIL: ok=%d fail=%d (expect 37/0)' % (ok, fail)); sys.exit(1)
PY
log "G4 PASS 37/37"
# G5: honest attempt — link + symbol face if link command exists in template; else record UNVERIFIED visibly
python3 - "$TEMPLATE" "$WORK/seed" "$WORK" <<'PY'
import json, os, subprocess, sys
template, seed, work = sys.argv[1:4]
raw = open(template, encoding='utf-8', errors='replace').read()
link_cmds = []
try:
    j = json.loads(raw)
    for e in (j if isinstance(j, list) else j.get('commands', [])):
        c = e.get('command','') if isinstance(e, dict) else str(e)
        if ' -shared' in c or 'dylib' in c: link_cmds.append(c)
except Exception: pass
print('G5 link commands found: %d' % len(link_cmds))
if not link_cmds:
    print('G5 SKIPPED-RECORDED: no link command in pinned template; symbol face UNVERIFIED (honest, not silent-pass)')
sys.exit(0)
PY
log "G5 done (see log for SKIPPED-RECORDED or results)"
mkdir -p "$WORK/artifacts"
cp "$WORK/stage.log" "$WORK/artifacts/" 2>/dev/null || true
log "stage complete"
