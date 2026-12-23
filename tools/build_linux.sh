#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
build=${BUILD_DIR:-out/build/linux-host}
mkdir -p "$build"
cmake -S linux -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER="${CC:-clang-22}" -DCMAKE_CXX_COMPILER="${CXX:-clang++-22}" \
    -DCMAKE_CXX_FLAGS_RELEASE="-O2 -DNDEBUG" -Dsdl_archive="${SDL_ARCHIVE:-}" "$@"
cmake --build "$build" --parallel "${JOBS:-10}" --target xex_recomp Hellboy -- -k 0
