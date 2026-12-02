#!/bin/bash
set -euo pipefail
# v35: the seed now carries the complete known-good bsd/conf/files (26 pandora entries).
# Do not append a second broad list; verify the one authoritative registration.
test -f bsd/conf/files
if [ -f bsd/dev/pandora_vidc.c ] && ! grep -q '^bsd/dev/pandora_vidc.c' bsd/conf/files; then printf 'bsd/dev/pandora_vidc.c\t\tstandard\n' >> bsd/conf/files; fi
if [ -f bsd/dev/pandora_tap.c ] && ! grep -q '^bsd/dev/pandora_tap.c' bsd/conf/files; then printf 'bsd/dev/pandora_tap.c\t\tstandard\n' >> bsd/conf/files; fi
n=$(grep -c '^bsd/dev/pandora_.*\.c' bsd/conf/files || true)
test "$n" -ge 26 || { echo "0008: expected >=26 pandora entries, got $n" >&2; exit 1; }
grep -q '^bsd/dev/pandora_pas.c' bsd/conf/files
grep -q '^bsd/dev/pandora_bt.c' bsd/conf/files
grep -q '^iokit/Kernel/arm/SweetFramebuffer.cpp' iokit/conf/files.arm64
echo "0008: complete seed conf verified ($n pandora entries)"
