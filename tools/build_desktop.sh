#!/usr/bin/env bash
# Recompile the game binaries and build the Linux desktop test binary.
#   tools/build_desktop.sh <game dir>
# Uses python3 (with pefile + capstone), cmake and ninja from PATH or $TOOLS_BIN.
set -euo pipefail
cd "$(dirname "$0")/.."
GAME="${1:?usage: build_desktop.sh <game install dir>}"
BIN="${TOOLS_BIN:-}"
PY="${BIN:+$BIN/}python3"; CMAKE="${BIN:+$BIN/}cmake"; NINJA="${BIN:+$BIN/}ninja"
tools/fetch_deps.sh >/dev/null
"$PY" recomp/recomp.py --game "$GAME" --out build/gen
"$CMAKE" -S . -B build/desktop -G Ninja -DCMAKE_MAKE_PROGRAM="$(command -v "$NINJA")" \
  -DRECOMP_GEN_DIR="$PWD/build/gen" -DCMAKE_BUILD_TYPE=Release >/dev/null
"$NINJA" -C build/desktop
echo "built build/desktop/truckport - run: build/desktop/truckport <game dir>"
