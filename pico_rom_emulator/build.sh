#!/usr/bin/env bash
#
# Build the Pico firmware against the SDK that the VS Code extension installed
# under ~/.pico-sdk.
#
# Two traps this script exists to encode:
#
#   1. The SDK's bundled mbedtls declares a cmake_minimum_required that modern
#      CMake (4.x) refuses, so /usr/local/bin/cmake fails during configure with
#      an error inside lib/mbedtls that has nothing to do with this project.
#      The SDK ships its own CMake 3.28.6; use that one.
#
#   2. CMakeLists.txt reads $ENV{PICO_SDK_PATH}, so the variable must be
#      exported for *every* invocation, not just the first configure. Without
#      it a plain `ninja` in an already-configured build/ fails when it tries to
#      regenerate build.ninja.
#
# Usage:  ./build.sh [clean]
set -euo pipefail

PICO_ROOT="${PICO_ROOT:-$HOME/.pico-sdk}"

export PICO_SDK_PATH="${PICO_SDK_PATH:-$PICO_ROOT/sdk/2.0.0}"
export PATH="$PICO_ROOT/cmake/v3.28.6/bin:$PICO_ROOT/toolchain/13_2_Rel1/bin:$PICO_ROOT/ninja/v1.12.1:$PATH"

cd "$(dirname "$0")"

if [ "${1:-}" = "clean" ]; then
    rm -rf build
fi

if [ ! -f build/build.ninja ]; then
    mkdir -p build
    ( cd build && cmake -G Ninja -DPICO_BOARD=pico_w .. )
fi

ninja -C build

echo
echo "built: $(pwd)/build/pico_rom_emulator.uf2"
