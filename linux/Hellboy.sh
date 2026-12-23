#!/bin/sh
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -f "$here/linux/frontend.py" ]; then here="$here/linux"; fi
exec python3 -I -B "$here/frontend.py" "$@"
