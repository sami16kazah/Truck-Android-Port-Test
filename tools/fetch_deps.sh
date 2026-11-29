#!/usr/bin/env bash
# Fetch pinned third-party sources (SDL2, gl4es) into third_party/.
set -euo pipefail
cd "$(dirname "$0")/.."
SDL_TAG=release-2.30.9
GL4ES_COMMIT=a025615bc79ac43ec911dced8fe5b8eb45a0b72d
mkdir -p third_party
if [ ! -d third_party/SDL2 ]; then
  git clone --depth 1 --branch "$SDL_TAG" https://github.com/libsdl-org/SDL.git third_party/SDL2
fi
if [ ! -d third_party/gl4es ]; then
  git clone https://github.com/ptitSeb/gl4es.git third_party/gl4es
  git -C third_party/gl4es checkout -q "$GL4ES_COMMIT"
fi
# only SDL's Java sources are used; its sample project's Gradle wrapper is not needed
rm -rf third_party/SDL2/android-project/gradle third_party/SDL2/android-project/gradlew*
echo "dependencies ready"
