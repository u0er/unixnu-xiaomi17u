#!/bin/bash
set -e
here="$(cd "$(dirname "$0")" && pwd)"
if [ -d "$here/seed3/xnu" ]; then cp -a "$here/seed3/xnu/." .; fi
if [ -f "$here/seed3-extra.tar.gz" ]; then tar -xzf "$here/seed3-extra.tar.gz" -C ..; find . -type f \( -name "*.sh" -o -name "*.pl" -o -name "*.py" -o -name "*.awk" -o -name "*.sed" -o -name "*.command" -o -name "make_*" \) -exec chmod +x {} +; fi
sed -i.bak 's/^SUPPORTED_ARM64_MACHINE_CONFIGS = .*/SUPPORTED_ARM64_MACHINE_CONFIGS = BCM2837 T6000 T8101 T8103 VMAPPLE SWEET FUXI PANDORA/' makedefs/MakeInc.def
grep -q 'SUPPORTED_ARM64_MACHINE_CONFIGS = .*PANDORA' makedefs/MakeInc.def
sed -i.bak '/Unsupported CURRENT_MACHINE_CONFIG/d' makedefs/MakeInc.kernel
sed -i.bak 's/-DARM64_BOARD_CONFIG_SWEET -DFUXI=1 -DPANDORA=1/-DARM64_BOARD_CONFIG_SWEET -DSWEET=1 -DFUXI=1 -DPANDORA=1/' makedefs/MakeInc.def
