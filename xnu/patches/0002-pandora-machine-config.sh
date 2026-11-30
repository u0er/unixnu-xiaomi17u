#!/bin/bash
# Complete the PANDORA machine configuration in the dxb xnu checkout.
#
# 0001-inject-pandora.sh seeds the sources and rewrites the supported-config
# line, but the stock MakeInc.def carries no MACHINE_FLAGS_ARM64_PANDORA and
# the tree has no config/MASTER.arm64.pandora. The kernel then builds with no
# -DARM64_BOARD_CONFIG_* at all:
#   osfmk/arm64/proc_reg.h:225: error: processor not supported
# and every consumer of the exported headers fails (1,485 errors in run v9).
#
# dxb runs patches/*.sh from the XNU source root before applying *.patch.
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
[[ -f makedefs/MakeInc.def ]] || { echo "0002: run from the xnu source root" >&2; exit 1; }

python3 - "$here" <<'PY'
from pathlib import Path
import re
import shutil
import sys

here = Path(sys.argv[1])


def read(path):
    return Path(path).read_text()


def write(path, text):
    Path(path).write_text(text)


# --- 1. MakeInc.def: supported list, machine flags, arch filter -------------
path = Path('makedefs/MakeInc.def')
text = read(path)


def add_token(match):
    value = match.group(2)
    tokens = value.split()
    # The _Sim/_host branches are literally "NONE": leave them alone.
    if 'PANDORA' in tokens or tokens == ['NONE']:
        return match.group(0)
    return match.group(1) + value + ' PANDORA'


text = re.sub(r'(?m)^(SUPPORTED_ARM64_MACHINE_CONFIGS = )(.*)$', add_token, text)

flags = ('MACHINE_FLAGS_ARM64_PANDORA = -DARM64_BOARD_CONFIG_SWEET -DSWEET=1 -DFUXI=1 '
         '-DPANDORA=1 -march=armv8.2-a+crypto')
if 'MACHINE_FLAGS_ARM64_PANDORA' not in text:
    block = ('# Xiaomi 17 Pro (pandora, SM8850): SWEET/Fuxi providers, 4 KiB pages.\n'
             + flags + '\n')
    anchor = re.search(r'(?m)^MACHINE_FLAGS_ARM64_FUXI = .*\n', text)
    if anchor:
        text = text[:anchor.end()] + block + text[anchor.end():]
    else:
        text += '\n' + block

text = text.replace(
    'ifeq ($(filter SWEET FUXI,$(CURRENT_MACHINE_CONFIG)),)',
    'ifeq ($(filter SWEET FUXI PANDORA,$(CURRENT_MACHINE_CONFIG)),)')
write(path, text)

# --- 2. provider templates must build for PANDORA too ----------------------
for rel in ('bsd/conf/Makefile.template', 'libkern/conf/Makefile.template'):
    path = Path(rel)
    if not path.exists():
        continue
    text = read(path).replace(
        '$(filter SWEET FUXI,$(CURRENT_MACHINE_CONFIG))',
        '$(filter SWEET FUXI PANDORA,$(CURRENT_MACHINE_CONFIG))')
    write(path, text)

# --- 3. SWEET.h: 4 KiB granule, not Apple's 16 KiB -------------------------
path = Path('pexpert/pexpert/arm64/SWEET.h')
text = read(path)
if '__ARM64_PMAP_SUBPAGE_L1__' not in text:
    marker = '#define __ARM_16K_PG__            1'
    replacement = ('#if defined(PANDORA)\n'
                   '/* SM8850 (Oryon) has no 16K translation granule: 4 KiB pages. */\n'
                   '#define __ARM64_PMAP_SUBPAGE_L1__ 1\n'
                   '#else\n'
                   + marker + '\n'
                   '#endif')
    if marker not in text:
        raise SystemExit('0002: SWEET.h 16K marker not found')
    write(path, text.replace(marker, replacement, 1))

# --- 4. MASTER config (the seed copy is authoritative) ---------------------
master = Path('config/MASTER.arm64.pandora')
if not master.exists():
    source = here / 'seed/xnu/config/MASTER.arm64.pandora'
    if not source.exists():
        raise SystemExit('0002: seed/xnu/config/MASTER.arm64.pandora missing')
    master.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, master)
PY

# --- 5. No machine-config guard, and prove that nothing was a silent no-op --
sed -i.bak '/Unsupported CURRENT_MACHINE_CONFIG/d' makedefs/MakeInc.kernel

grep -q '^SUPPORTED_ARM64_MACHINE_CONFIGS = .*PANDORA' makedefs/MakeInc.def
grep -q '^MACHINE_FLAGS_ARM64_PANDORA = .*PANDORA' makedefs/MakeInc.def
grep -q 'filter SWEET FUXI PANDORA' bsd/conf/Makefile.template
grep -q 'filter SWEET FUXI PANDORA' libkern/conf/Makefile.template
grep -q '__ARM64_PMAP_SUBPAGE_L1__' pexpert/pexpert/arm64/SWEET.h
test -f config/MASTER.arm64.pandora
! grep -q 'Unsupported CURRENT_MACHINE_CONFIG' makedefs/MakeInc.kernel
echo "0002: PANDORA machine config complete"