#!/bin/bash
set -euo pipefail
# v22-correction (candidate; do not push without lead approval):
#   1. SWEET.h: GICD group-0 enable bit (pe_fiq.c:167).
#   2. mockfs_fsnode.c: pair the typed allocator on BOTH sides.
#
# v22 defect this replaces: the free was replaced in memory, but q.write_text()
# sat inside the for loop *after* break, so it never ran; and the inverted
# `! grep` gate is exempt from `set -e` (bash: "the command's return value is
# being inverted with !"), so the script still printed success. Gates below are
# explicit if/exit so a miss aborts.
#
# Why the kalloc side must change too: `mockfs_fsnode_t` is
# `struct mockfs_fsnode *`, so kalloc_type(mockfs_fsnode_t, ...) sizes the zone
# at 8 bytes and returns `struct mockfs_fsnode **` (v20 log:
#   mockfs_fsnode.c:88: warning: incompatible pointer types assigning to
#   'mockfs_fsnode_t' ... from 'mockfs_fsnode_t *').
# The node is then filled through `(*fsnpp)->size/type/mnt/...`, i.e. 40+ bytes
# into an 8-byte allocation. Replacing only the free with kfree() silences the
# static assert and keeps the overflow. mockfs_vfsops.c already pairs
# `struct mockfs_mount` on both sides; this restores the same convention.
python3 - <<'PY'
from pathlib import Path

p = Path('pexpert/pexpert/arm64/SWEET.h')
s = p.read_text()
if 'GICD_CTLR_ENABLEGRP0' not in s:
    anchor = '#define GICD_CTLR_ENABLEGRP1      0x1'
    if anchor not in s:
        raise SystemExit('0003: SWEET.h GICD_CTLR_ENABLEGRP1 anchor missing')
    s = s.replace(anchor,
                  '#define GICD_CTLR_ENABLEGRP0      0x1   /* group 0 (FIQ) enable */\n' + anchor, 1)
    p.write_text(s)

q = Path('bsd/miscfs/mockfs/mockfs_fsnode.c')
t = q.read_text()
t = t.replace('kalloc_type(mockfs_fsnode_t,', 'kalloc_type(struct mockfs_fsnode,', 1)
t = t.replace('kfree_type(mockfs_fsnode_t, fsnp);', 'kfree_type(struct mockfs_fsnode, fsnp);', 1)
q.write_text(t)
PY

die() { echo "$1" >&2; exit 1; }

grep -q 'GICD_CTLR_ENABLEGRP0' pexpert/pexpert/arm64/SWEET.h || die '0003: GICD bit missing'
grep -q 'kfree_type(struct mockfs_fsnode, fsnp);' bsd/miscfs/mockfs/mockfs_fsnode.c || die '0003: kfree_type not paired'
grep -q 'kalloc_type(struct mockfs_fsnode,' bsd/miscfs/mockfs/mockfs_fsnode.c || die '0003: kalloc_type not paired'
# the typedef is a normal parameter type; only its use as an allocator type is a defect
if grep -qE 'k(alloc|free)_type\(mockfs_fsnode_t' bsd/miscfs/mockfs/mockfs_fsnode.c; then
        die '0003: pointer typedef still used as an allocator type'
fi
echo '0003: v22 fixes complete (mockfs typed-allocator pair fixed)'