#!/bin/bash
# Build the Android libraries the port needs, once, into $PUNISHER_ANDROID_DEPS
# (default ~/.cache/punisher-android-deps):
#   SDL2/     libSDL2.so for arm64-v8a, headers, CMake package, and SDL's Java
#             activity (it must match the library's version)
#   glslang/  static glslang (no optimizer): the Vulkan back end compiles the
#             front-end's GLSL to SPIR-V on the device
# Steps follow the takedawn project's tools/android/fetch-deps.sh (MIT).
#
# Needs: curl, tar, cmake 3.20+, ninja, the Android NDK (ANDROID_NDK_HOME).
set -euo pipefail
NDK="${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME to the NDK}"
PREFIX="${PUNISHER_ANDROID_DEPS:-$HOME/.cache/punisher-android-deps}"
API="${ANDROID_API:-31}"
ABI=arm64-v8a
SDL2_VER=2.32.10
GLSLANG_TAG=16.6.0
JOBS="${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || nproc)}"
TC=(-G Ninja -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake"
    -DANDROID_ABI=$ABI -DANDROID_PLATFORM=android-$API -DANDROID_STL=c++_shared)

mkdir -p "$PREFIX/dl"
cd "$PREFIX"
fetch() { [ -s "dl/$2" ] || curl -fL --retry 3 -o "dl/$2" "$1"; }

if [ ! -f SDL2/lib/libSDL2.so ]; then
  A="SDL2-$SDL2_VER.tar.gz"
  fetch "https://github.com/libsdl-org/SDL/releases/download/release-$SDL2_VER/$A" "$A"
  rm -rf SDL2-src SDL2-build && mkdir SDL2-src && tar -xf "dl/$A" -C SDL2-src --strip-components 1
  cmake -S SDL2-src -B SDL2-build "${TC[@]}" -DCMAKE_INSTALL_PREFIX="$PREFIX/SDL2" \
    -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF
  cmake --build SDL2-build -j"$JOBS"
  cmake --install SDL2-build
  rm -rf SDL2/java && mkdir -p SDL2/java
  cp -R SDL2-src/android-project/app/src/main/java/org SDL2/java/
  rm -rf SDL2-build
fi

if [ ! -f glslang/lib/libglslang.a ]; then
  A="glslang-$GLSLANG_TAG.tar.gz"
  fetch "https://github.com/KhronosGroup/glslang/archive/refs/tags/$GLSLANG_TAG.tar.gz" "$A"
  rm -rf glslang-src glslang-build && mkdir glslang-src && tar -xf "dl/$A" -C glslang-src --strip-components 1
  cmake -S glslang-src -B glslang-build "${TC[@]}" -DCMAKE_INSTALL_PREFIX="$PREFIX/glslang" \
    -DBUILD_SHARED_LIBS=OFF -DENABLE_OPT=OFF -DENABLE_GLSLANG_BINARIES=OFF \
    -DENABLE_CTEST=OFF -DBUILD_EXTERNAL=OFF -DGLSLANG_TESTS=OFF
  cmake --build glslang-build -j"$JOBS"
  cmake --install glslang-build
  rm -rf glslang-build glslang-src
fi
echo "deps ready in $PREFIX"
