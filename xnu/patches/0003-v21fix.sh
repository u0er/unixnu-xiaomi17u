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
if 'kfree_type(struct mockfs_fsnode, fsnp);' in t:
    t = t.replace('kfree_type(struct mockfs_fsnode, fsnp);', 'kfree(fsnp);', 1)
    q.write_text(t)
PY
grep -q 'GICD_CTLR_ENABLEGRP0' pexpert/pexpert/arm64/SWEET.h
! grep -q 'kfree_type(struct mockfs_fsnode' bsd/miscfs/mockfs/mockfs_fsnode.c
echo '0003: v21 fixes complete'
