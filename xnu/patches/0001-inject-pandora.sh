#!/bin/bash
set -e
here="$(cd "$(dirname "$0")" && pwd)"
if [ -d "$here/seed3/xnu" ]; then cp -a "$here/seed3/xnu/." .; fi
if [ -f "$here/seed3-extra.tar.gz" ]; then
  tar -xzf "$here/seed3-extra.tar.gz" -C ..
  # Modes are chain input, not cosmetics. Two CI failures bracket this block:
  #   hci5  - a tree-wide `chmod u+x` made every patched file 100755, `git apply`
  #           logged "has type 100755, expected 100644" and the wrapper skipped
  #           12 BT patches (the content conflict was the real cause; the mode
  #           noise buried it).
  #   hci6b - a tree-wide strip made installhdrs die before the first compile:
  #           "/bin/sh: xnu/bsd/sys/make_posix_availability.sh: Permission
  #           denied ... Error 126", likewise make_symbol_aliasing.sh and
  #           san/tools/validate_blacklist.sh. The archive stores every member
  #           as 0666, so those upstream 0755 scripts arrive non-executable.
  # The archive's own first two bytes are the authority for what is a program:
  # restore +x only for shebang members, then force the files this chain patches
  # back to 0644 so `git apply` compares 100644 and emits no mode warning.
  tar -tzf "$here/seed3-extra.tar.gz" | while IFS= read -r member; do
    case "$member" in
      */) continue ;;
    esac
    if [ -f "../$member" ] && [ "$(head -c 2 "../$member")" = '#!' ]; then
      chmod u+x "../$member"
    fi
  done
  for p in "$here"/*.patch; do
    sed -n 's|^+++ b/||p' "$p"
  done | sort -u | while IFS= read -r target; do
    if [ -f "$target" ]; then
      case "$target" in *.sh) chmod u+x "$target" ;; *) chmod u-x "$target" ;; esac
    fi
  done
fi
sed -i.bak 's/^SUPPORTED_ARM64_MACHINE_CONFIGS = .*/SUPPORTED_ARM64_MACHINE_CONFIGS = BCM2837 T6000 T8101 T8103 VMAPPLE SWEET FUXI PANDORA/' makedefs/MakeInc.def
grep -q 'SUPPORTED_ARM64_MACHINE_CONFIGS = .*PANDORA' makedefs/MakeInc.def
sed -i.bak '/Unsupported CURRENT_MACHINE_CONFIG/d' makedefs/MakeInc.kernel
sed -i.bak 's/-DARM64_BOARD_CONFIG_SWEET -DFUXI=1 -DPANDORA=1/-DARM64_BOARD_CONFIG_SWEET -DSWEET=1 -DFUXI=1 -DPANDORA=1/' makedefs/MakeInc.def