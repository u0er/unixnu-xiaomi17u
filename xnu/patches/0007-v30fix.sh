#!/bin/bash
set -euo pipefail
# v30: stock macOS 13.5 export lists still name Apple PPL/IOMMU symbols that
# this non-Apple PANDORA kernel does not export. Remove those names from the
# export surface instead of skipping check_all_exports.
python3 - <<'PY'
from pathlib import Path
import re
pat = re.compile(
    r'^(?:__?Z?N?.*IOUnifiedAddressTranslator|vtable for IOUnifiedAddressTranslator|'
    r'_nvme_ppl_get_desc|_pmap_cs_|_pmap_has_iofilter_protected_write|'
    r'_pmap_iommu_|_sart_get_desc|_t6000dart_|_t8020dart_|_t8110dart_|_uat_get_desc)'
)
changed = 0
for p in Path('config').glob('*.exports'):
    lines = p.read_text().splitlines()
    out = [l for l in lines if not pat.search(l)]
    if out != lines:
        p.write_text('\n'.join(out) + ('\n' if out else ''))
        changed += 1
print('0007: export files cleaned', changed)
PY
# deliberate: no skip of check_all_exports; the cleaned lists must pass it
echo '0007: PANDORA export allowlist cleaned'
