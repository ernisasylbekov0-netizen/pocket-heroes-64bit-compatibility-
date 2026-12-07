#!/usr/bin/env bash
# Build the arm64 runtime (lib/arm64-v8a/libgame.so) from source.
# Needs: Android NDK (ANDROID_NDK_HOME), cmake, ninja, git, Boost headers.
#   Ubuntu/Debian: sudo apt install cmake ninja-build git libboost-dev
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_LATEST_HOME:-}}"
[ -n "$NDK" ] && [ -f "$NDK/build/cmake/android.toolchain.cmake" ] || { echo "Set ANDROID_NDK_HOME to your NDK (r26+)"; exit 1; }
BOOST_SRC="${BOOST_INCLUDE:-/usr/include}"
[ -f "$BOOST_SRC/boost/version.hpp" ] || { echo "Boost headers not found (install libboost-dev or set BOOST_INCLUDE)"; exit 1; }

EXT="$ROOT/ext"; mkdir -p "$EXT"
DYNARMIC_COMMIT=a46601580d5512d324104f985b5f0209dc980ddc   # azahar-emu/dynarmic, tested
if [ ! -d "$EXT/dynarmic/.git" ]; then
  git clone https://github.com/azahar-emu/dynarmic "$EXT/dynarmic"
fi
git -C "$EXT/dynarmic" fetch --quiet origin "$DYNARMIC_COMMIT" || true
git -C "$EXT/dynarmic" checkout --quiet "$DYNARMIC_COMMIT"
git -C "$EXT/dynarmic" submodule update --init --recursive --depth 1

# the NDK toolchain only searches its sysroot, so give it a private copy of the Boost headers
mkdir -p "$EXT/boostinc"; [ -d "$EXT/boostinc/boost" ] || cp -r "$BOOST_SRC/boost" "$EXT/boostinc/"

TC="-DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26"
cmake -S "$EXT/dynarmic" -B "$EXT/dynarmic/build-a64" -G Ninja -DCMAKE_BUILD_TYPE=Release $TC \
  -DDYNARMIC_TESTS=OFF -DDYNARMIC_USE_BUNDLED_EXTERNALS=ON -DDYNARMIC_WARNINGS_AS_ERRORS=OFF -DDYNARMIC_FRONTENDS=A32 \
  -DBoost_NO_BOOST_CMAKE=ON -DBoost_INCLUDE_DIR="$EXT/boostinc" -DCMAKE_FIND_ROOT_PATH="$EXT/boostinc"
ninja -C "$EXT/dynarmic/build-a64"

# runtime/CMakeLists.txt expects dynarmic at ../ext/dynarmic
cmake -S "$ROOT/runtime" -B "$ROOT/runtime/build-a64" -G Ninja -DCMAKE_BUILD_TYPE=Release $TC \
  -DDYNARMIC_BUILD="$EXT/dynarmic/build-a64"
ninja -C "$ROOT/runtime/build-a64" game

mkdir -p "$ROOT/out"
"$NDK"/toolchains/llvm/prebuilt/*/bin/llvm-strip -o "$ROOT/out/libgame.so" "$ROOT/runtime/build-a64/libgame.so"
echo "built: $ROOT/out/libgame.so"
