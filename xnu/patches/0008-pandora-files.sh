#!/bin/bash
set -euo pipefail
# v32: the source files exist but stock bsd/conf/files has no pandora/sweet entries.
here="$(cd "$(dirname "$0")" && pwd)"
missing=0
while IFS= read -r line; do
  [ -n "$line" ] || continue
  case "$line" in
    iokit/*) target="iokit/conf/files.arm64" ;;
    *) target="bsd/conf/files" ;;
  esac
  grep -Fqx "$line" "$target" 2>/dev/null || { printf '%s\n' "$line" >> "$target"; missing=$((missing+1)); }
done < "$here/seed/pandora.files.append"
echo "0008: pandora files entries added=$missing"
# verify the critical sources are now named by the build
grep -q 'bsd/dev/pandora_pas.c' bsd/conf/files
grep -q 'iokit/Kernel/arm/SweetFramebuffer.cpp' iokit/conf/files.arm64
