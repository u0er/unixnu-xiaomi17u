#!/bin/bash
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
if [ -f "$here/seed3/xnu/bsd/dev/pandora_qmi.c" ]; then cp -a "$here/seed3/xnu/bsd/dev/pandora_qmi.c" bsd/dev/pandora_qmi.c; fi
grep -Fqx 'bsd/dev/pandora_qmi.c			standard' bsd/conf/files 2>/dev/null || printf 'bsd/dev/pandora_qmi.c\t\t\tstandard\n' >> bsd/conf/files
test -f bsd/dev/pandora_qmi.c
grep -q 'bsd/dev/pandora_qmi.c' bsd/conf/files
echo '0009: qmi seeded and listed'
