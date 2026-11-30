#!/bin/bash
set -e
here="$(cd "$(dirname "$0")" && pwd)"
if [ -d "$here/seed/xnu" ]; then cp -a "$here/seed/xnu/." .; fi
