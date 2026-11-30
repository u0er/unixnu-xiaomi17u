#!/bin/bash
set -euo pipefail
# v27: keep the stock machine_routines.c (the chain patches it); only provide
# the ml_enable_monitor entry that the non-PPL PANDORA link needs.
python3 - <<'PY'
from pathlib import Path
p = Path('osfmk/arm64/machine_routines.c')
s = p.read_text()
stub = '\n/* PANDORA non-PPL link stub; the real monitor is Apple PPL-only. */\nvoid\nml_enable_monitor(void)\n{\n}\n'
if 'ml_enable_monitor(void)' not in s:
    p.write_text(s + stub)
PY
grep -q 'ml_enable_monitor(void)' osfmk/arm64/machine_routines.c || { echo '0005: stub missing' >&2; exit 1; }
echo '0005: ml_enable_monitor stub complete'
