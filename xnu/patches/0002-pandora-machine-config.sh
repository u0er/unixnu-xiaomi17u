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

# PANDORA has no Apple PAC unit. The stock fallback (no EmbeddedDeviceMap)
# unconditionally rewrites arm64 -> arm64e, so the kernel built arm64e while
# HAS_APPLE_PAC stayed 0 (CPU_HAS_APPLE_PAC requires an Apple CPU). That mixed
# state produced the v18 status.c/pmap cluster (jop_pid, pmap_sign_user_ptr,
# duplicate reserved10). Keep these configs on plain arm64.
stock_arm64e = ('ifneq ($(filter arm64,$(ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG)),)\n'
                'export ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG := arm64e\n'
                'endif')
guarded_arm64e = ('ifneq ($(filter arm64,$(ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG)),)\n'
                  'ifeq ($(filter SWEET FUXI PANDORA,$(CURRENT_MACHINE_CONFIG)),)\n'
                  'export ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG := arm64e\n'
                  'endif\n'
                  'endif')
if 'ifeq ($(filter SWEET FUXI PANDORA,$(CURRENT_MACHINE_CONFIG)),)\nexport ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG := arm64e' not in text:
    if stock_arm64e not in text:
        raise SystemExit('0002: MakeInc.def arm64e fallback block not found')
    text = text.replace(stock_arm64e, guarded_arm64e, 1)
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

# --- 4. proc_reg.h: stock xnu has no SWEET branch in the cache selector ----
# osfmk/arm64/proc_reg.h picks MMU_I_CLINE/MMU_CLINE with one #elif chain and
# ends in `#else / #error processor not supported`. Stock xnu (macOS 13.5,
# xnu-8796) has branches for Apple SoCs, BCM2837 and VMAPPLE but none for the
# SWEET provider board, so -DSWEET=1 alone still reaches the #error: run v17
# (id 46421350983) failed 911 times at proc_reg.h:225 with the machine flags
# already on the command line.
path = Path('osfmk/arm64/proc_reg.h')
text = read(path)
if '#elif defined (SWEET)' not in text:
    anchor = '#elif defined (VMAPPLE)'
    branch = ('#elif defined (SWEET) /* Qualcomm Kryo 470: Cortex-A76 + Cortex-A55 */\n'
              '\n'
              '/* I-Cache. */\n'
              '#define MMU_I_CLINE 6\n'
              '\n'
              '/* D-Cache. */\n'
              '#define MMU_CLINE  6\n'
              '\n')
    if anchor not in text:
        raise SystemExit('0002: proc_reg.h has no VMAPPLE selector to anchor SWEET')
    write(path, text.replace(anchor, branch + anchor, 1))

# --- 3b. pmap.h: stock has two `reserved10` when PAC and Rosetta are both off -
# The first padding is under !CONFIG_ROSETTA, the second under !HAS_APPLE_PAC.
# PANDORA has neither, so both compile and the struct fails with
#   pmap.h:445: error: duplicate member 'reserved10'   (174x in v18).
# Rename only the second padding; layout is unchanged (both are bool).
path = Path('osfmk/arm/pmap/pmap.h')
text = read(path)
if 'bool reserved10b;' not in text:
    anchor = ('#if HAS_APPLE_PAC\n'
              '\tbool disable_jop;\n'
              '#else\n'
              '\tbool reserved10;\n'
              '#endif /* HAS_APPLE_PAC */')
    if text.count(anchor) != 1:
        raise SystemExit('0002: pmap.h PAC/reserved10 block not unique')
    text = text.replace(anchor, anchor.replace('\tbool reserved10;',
                                               '\tbool reserved10b; /* padding; the other reserved10 is !CONFIG_ROSETTA */'), 1)
    write(path, text)

# --- 3c. uio_internal.h: char typedef cannot carry 8-byte alignment ---------
# `typedef char __attribute__((aligned(8))) uio_stackbuf_t` makes an array
# element of size 1 with alignment 8; clang 16 rejects every
# `uio_stackbuf_t buf[UIO_SIZEOF(n)]` (36 errors in v18). Modern xnu declares
# stack buffers as uint64_t arrays; a uint64_t typedef gives both the size
# multiple and the alignment, and callers already pass sizeof(buf) as capacity.
path = Path('bsd/sys/uio_internal.h')
text = read(path)
bad_typedef = 'typedef char __attribute__((aligned(_Alignof(union iovecs)))) uio_stackbuf_t;'
if bad_typedef in text:
    text = text.replace(bad_typedef, 'typedef uint64_t uio_stackbuf_t; /* size multiple/alignment 8; UIO_SIZEOF is bytes */', 1)
    write(path, text)
elif 'typedef uint64_t uio_stackbuf_t;' not in text:
    raise SystemExit('0002: uio_stackbuf_t typedef shape not recognised')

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
[ "$(grep -c '^#elif defined (SWEET)' osfmk/arm64/proc_reg.h)" -eq 1 ]
grep -qF 'ifeq ($(filter SWEET FUXI PANDORA,$(CURRENT_MACHINE_CONFIG)),)' makedefs/MakeInc.def
[ "$(grep -c 'bool reserved10b;' osfmk/arm/pmap/pmap.h)" -eq 1 ]
[ "$(grep -c 'bool reserved10;' osfmk/arm/pmap/pmap.h)" -eq 1 ]
grep -q 'typedef uint64_t uio_stackbuf_t;' bsd/sys/uio_internal.h
echo "0002: PANDORA machine config complete"