#!/bin/sh
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -f "$here/../../AppRun" ] && [ "${HELLBOY_APPIMAGE:-}" != "1" ]; then exec "$here/../../AppRun" "$@"; fi
export RECOMPLAUNCHER=1
case "${1:-}" in
    prepare) shift; exec python3 -I -B "$here/setup.py" --prepare "$@" ;;
    launch)  shift; exec python3 -I -B "$here/frontend.py" --play "$@" ;;
    *) echo "Expected prepare or launch." >&2; exit 2 ;;
esac
