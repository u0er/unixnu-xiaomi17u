#!/bin/bash
set -e
here="$(cd "$(dirname "$0")" && pwd)"
if [ -d "$here/seed3/xnu" ]; then cp -a "$here/seed3/xnu/." .; fi
if [ -f "$here/seed3-extra.tar.gz" ]; then
  tar -xzf "$here/seed3-extra.tar.gz" -C ..
  # Modes are chain input, not cosmetics: `git apply` compares the mode on the
  # patch's index line with the file it is about to patch and refuses the patch
  # wholesale -- "bsd/dev/pandora_bt.c has type 100755, expected 100644" -- while
  # dxb/build.sh prints "Skipping patch" and keeps going, so the job stays green
  # with 12 BT patches missing (hci5: SPINE blocked=12). The blanket `chmod u+x`
  # that used to run here made every source file 100755. Nothing under xnu/ is
  # executed by path (build.sh runs the staging scripts with `bash`, the kernel
  # is built by make), so the tree needs no executable bit at all: normalise
  # instead of setting, which also repairs an archive that ships stray +x.
  find . -type f -perm -u+x -exec chmod u-x {} +
fi
sed -i.bak 's/^SUPPORTED_ARM64_MACHINE_CONFIGS = .*/SUPPORTED_ARM64_MACHINE_CONFIGS = BCM2837 T6000 T8101 T8103 VMAPPLE SWEET FUXI PANDORA/' makedefs/MakeInc.def
grep -q 'SUPPORTED_ARM64_MACHINE_CONFIGS = .*PANDORA' makedefs/MakeInc.def
sed -i.bak '/Unsupported CURRENT_MACHINE_CONFIG/d' makedefs/MakeInc.kernel
sed -i.bak 's/-DARM64_BOARD_CONFIG_SWEET -DFUXI=1 -DPANDORA=1/-DARM64_BOARD_CONFIG_SWEET -DSWEET=1 -DFUXI=1 -DPANDORA=1/' makedefs/MakeInc.def
