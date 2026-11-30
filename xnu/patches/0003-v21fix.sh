#!/bin/bash
set -euo pipefail
# v21: stock xnu 13.5 lacks the SWEET GICD group-0 bit and uses kfree_type
# against a pointer whose static assert does not accept mockfs_fsnode.
python3 - <<'PY'
from pathlib import Path
p = Path('pexpert/pexpert/arm64/SWEET.h')
s = p.read_text()
if 'GICD_CTLR_ENABLEGRP0' not in s:
    s = s.replace('#endif /* ! _PEXPERT_ARM64_SWEET_H */',
                  '#define GICD_CTLR_ENABLEGRP0 0x1\n\n#endif /* ! _PEXPERT_ARM64_SWEET_H */', 1)
    p.write_text(s)
q = Path('bsd/miscfs/mockfs/mockfs_fsnode.c')
t = q.read_text()
for old in ('kfree_type(mockfs_fsnode_t, fsnp);', 'kfree_type(struct mockfs_fsnode, fsnp);'):
    if old in t:
        t = t.replace(old, 'kfree(fsnp);', 1)
        break
    q.write_text(t)
PY
grep -q 'GICD_CTLR_ENABLEGRP0' pexpert/pexpert/arm64/SWEET.h
! grep -q 'kfree_type(mockfs_fsnode_t, fsnp)' bsd/miscfs/mockfs/mockfs_fsnode.c
echo '0003: v21 fixes complete'
