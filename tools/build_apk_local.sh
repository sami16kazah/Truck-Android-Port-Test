#!/usr/bin/env bash
# Build a playable APK from your own game files, entirely on this machine.
#   tools/build_apk_local.sh "/path/to/18 Wheels of Steel Hard Truck"
# Needs podman or docker. The first run builds a ~3 GB image with the Android SDK.
set -euo pipefail
cd "$(dirname "$0")/.."
GAME="$(cd "${1:?usage: build_apk_local.sh <game install dir>}" && pwd)"
ENGINE="$(command -v podman || command -v docker)"
tools/fetch_deps.sh
"$ENGINE" build -t truckport-android -f tools/android-build.Containerfile tools
mkdir -p build
"$ENGINE" run --rm -v "$PWD":/src:z -v "$GAME":/game:ro,z -w /src truckport-android bash -c '
  python3 recomp/recomp.py --game /game --out build/gen-android &&
  gradle -p android assembleRelease -PrecompGenDir=/src/build/gen-android --no-daemon'
cp android/app/build/outputs/apk/release/app-release.apk build/HardTruckPort.apk
echo "APK: build/HardTruckPort.apk"
