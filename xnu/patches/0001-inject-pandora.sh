#!/bin/bash
set -e
here="$(cd "$(dirname "$0")" && pwd)"
if [ -d "$here/seed/xnu" ]; then cp -a "$here/seed/xnu/." .; fi
sed -i.bak 's/SUPPORTED_ARM64_MACHINE_CONFIGS = NONE/SUPPORTED_ARM64_MACHINE_CONFIGS = BCM2837 T6000 T8101 T8103 VMAPPLE SWEET FUXI PANDORA/g' makedefs/MakeInc.def
grep -q 'SUPPORTED_ARM64_MACHINE_CONFIGS = .*PANDORA' makedefs/MakeInc.def
sed -i.bak '/Unsupported CURRENT_MACHINE_CONFIG/d' makedefs/MakeInc.kernel
