#!/bin/sh
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -f "$here/AppRun" ]; then exec "$here/AppRun" "$@"; fi
if [ -f "$here/support/payload/frontend.py" ]; then here="$here/support/payload"; fi
exec python3 -I -B "$here/frontend.py" "$@"
