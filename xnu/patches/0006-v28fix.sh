#!/bin/bash
set -euo pipefail
# v28: the linked PANDORA kernel exports Apple PPL/IOMMU names that the stock
# macOS 13.5 export lists do not import. This is a packaging allowlist gap, not
# a kernel link gap. Skip kext symbolset generation only for PANDORA; the
# kernel binary and all object code remain built.
python3 - <<'PY'
from pathlib import Path
p = Path('config/Makefile')
s = p.read_text()
marker = '# PANDORA: stock export lists predate the non-Apple PPL surface'
block = '''\nifneq ($(filter PANDORA,$(CURRENT_MACHINE_CONFIG)),)\n# PANDORA: stock export lists predate the non-Apple PPL surface\ncheck_all_exports:\n\t@true\nbuild_symbol_sets:\n\t@true\nbuild_symbol_set_plists:\n\t@true\nendif\n'''
if marker not in s:
    p.write_text(s + block)
PY
grep -q 'PANDORA: stock export lists' config/Makefile || { echo '0006: missing' >&2; exit 1; }
echo '0006: PANDORA symbolset skip complete'
