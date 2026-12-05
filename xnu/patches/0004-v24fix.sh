#!/bin/bash
set -euo pipefail
# v24: stock pmap.c calls Apple-PPL helpers that this tree does not carry,
# and calls pmap_phys_write_disable before its static definition.
python3 - <<'PY'
from pathlib import Path
p = Path('osfmk/arm/pmap/pmap.c')
s = p.read_text()
anchor = '#include <arm64/ppl/uat.h>'
if anchor not in s:
    raise SystemExit('0004: uat.h include anchor missing')
block = '''
/*
 * PANDORA 4 KiB kernel: this tree has the PPL headers (sart/uat) but not the
 * Apple PPL implementation. Keep the non-PPL path self-contained and declare
 * pmap_phys_write_disable before its first call.
 */
static inline void
pmap_ppl_lockdown_pages(vm_address_t kva __unused, vm_size_t size __unused,
    uint32_t flags __unused, bool writable __unused)
{
}
static inline void
pmap_ppl_unlockdown_pages(vm_address_t kva __unused, vm_size_t size __unused,
    uint32_t flags __unused, bool writable __unused)
{
}
#define ptep_get_iommu(pte) ((void *)(uintptr_t)(pte))
static void pmap_phys_write_disable(vm_address_t va);
'''
marker = 'PANDORA 4 KiB kernel: this tree has the PPL headers'
if marker not in s:
    s = s.replace(anchor, anchor + '\n' + block, 1)
    p.write_text(s)
PY

grep -q 'pmap_ppl_lockdown_pages(vm_address_t kva __unused' osfmk/arm/pmap/pmap.c || { echo '0004: PPL stub missing' >&2; exit 1; }
grep -q 'static void pmap_phys_write_disable(vm_address_t va);' osfmk/arm/pmap/pmap.c || { echo '0004: pmap_phys prototype missing' >&2; exit 1; }
echo '0004: v24 pmap fixes complete'
