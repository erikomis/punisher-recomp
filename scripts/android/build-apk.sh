#!/usr/bin/env bash
# Build the Android app (arm64-v8a): libmain.so with the NDK, then the APK
# with the SDK's own tools (aapt2, javac, d8, zipalign, apksigner), without
# Gradle. Run scripts/android/fetch-deps.sh once first, and the lift
# (scripts/rebuild.sh) so game/src/recomp/gen exists.
#
#   scripts/android/build-apk.sh [extra cmake -D options]
#
# Environment:
#   ANDROID_NDK_HOME   the NDK (required)
#   ANDROID_HOME       the SDK (default ~/Android/sdk): build-tools, a platform
#   ANDROID_API        minSdk (default 31)
#   PUNISHER_ANDROID_DEPS  what fetch-deps.sh built (default ~/.cache/punisher-android-deps)
#   PUNISHER_KEYSTORE  signing key (default ~/.android/punisher-debug.keystore,
#                      made on first use; keep it: Android refuses an update
#                      signed with another key)
#   STRIP=0            keep libmain.so's debug info
# Output: out/punisher-android-arm64.apk
#
# Install and run:
#   adb install -r out/punisher-android-arm64.apk
#   adb push "Punisher, The (USA).iso" /sdcard/Android/data/io.github.erikomis.punisher/files/punisher.iso
#   adb push game_files/default.xbe   /sdcard/Android/data/io.github.erikomis.punisher/files/
set -euo pipefail
HERE="$(cd "$(dirname "$0")/../.." && pwd)"
APP_ID=io.github.erikomis.punisher
SDK="${ANDROID_HOME:-$HOME/Android/sdk}"
NDK="${ANDROID_NDK_HOME:?set ANDROID_NDK_HOME to the NDK}"
# An NDK on a disk image is gone after a reboot until the image is mounted
# again; without this the build below found no compiler, built nothing and
# still ended with status 0.
[ -d "$NDK/toolchains/llvm/prebuilt" ] \
    || { echo "no NDK at $NDK (if it is on a disk image, mount it again)" >&2; exit 1; }
API="${ANDROID_API:-31}"
TARGET_API=35
ABI=arm64-v8a
D="${PUNISHER_ANDROID_DEPS:-$HOME/.cache/punisher-android-deps}"
B="$HERE/game/build-android"
OUT="$B/apk"
HOST_TAG="$(ls "$NDK/toolchains/llvm/prebuilt" | head -1)"
BIN="$NDK/toolchains/llvm/prebuilt/$HOST_TAG/bin"
BT="$(ls -d "$SDK"/build-tools/* | sort -V | tail -1)"
PLATFORM="$(ls -d "$SDK"/platforms/android-* | sort -V | tail -1)"
JAR="$PLATFORM/android.jar"
VNAME="$(git -C "$HERE" describe --tags --always 2>/dev/null || echo 0.1)"
VCODE="$(git -C "$HERE" rev-list --count HEAD 2>/dev/null || echo 1)"

[ -f "$D/SDL2/lib/libSDL2.so" ] || { echo "run scripts/android/fetch-deps.sh first" >&2; exit 1; }
ls "$HERE"/game/src/recomp/gen/*.c >/dev/null 2>&1 || { echo "no generated code: run scripts/rebuild.sh first" >&2; exit 1; }

echo "== native: libmain.so (NDK $(basename "$NDK"), android-$API, $ABI)"
cmake -Wno-deprecated -S "$HERE/game" -B "$B" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=$ABI -DANDROID_PLATFORM=android-$API -DANDROID_STL=c++_shared \
  -DPUNISHER_ANDROID_DEPS="$D" "$@" >/dev/null
cmake --build "$B"

rm -rf "$OUT"
mkdir -p "$OUT/classes" "$OUT/dex" "$OUT/pack/lib/$ABI" "$HERE/out"

echo "== manifest ($(basename "$BT"), $(basename "$PLATFORM")), $VNAME ($VCODE)"
# The launcher icon (android/res, drawn by scripts/make_icon.py).
"$BT/aapt2" compile --dir "$HERE/android/res" -o "$OUT/res.zip"
"$BT/aapt2" link -o "$OUT/base.apk" -I "$JAR" --manifest "$HERE/android/AndroidManifest.xml" \
  "$OUT/res.zip" \
  --version-code "$VCODE" --version-name "$VNAME" \
  --min-sdk-version "$API" --target-sdk-version "$TARGET_API"

echo "== java (SDL's activity and ours)"
find "$D/SDL2/java" "$HERE/android/java" -name '*.java' > "$OUT/sources.txt"
javac -nowarn -Xlint:none -source 17 -target 17 -encoding UTF-8 \
  -classpath "$JAR" -d "$OUT/classes" @"$OUT/sources.txt"
find "$OUT/classes" -name '*.class' > "$OUT/classes.txt"
"$BT/d8" --release --min-api "$API" --lib "$JAR" --output "$OUT/dex" @"$OUT/classes.txt"

echo "== native libraries"
# libc++_shared: SDL2 (its HIDAPI) and glslang are C++.
cp "$B/libmain.so" "$D/SDL2/lib/libSDL2.so" \
   "$NDK/toolchains/llvm/prebuilt/$HOST_TAG/sysroot/usr/lib/aarch64-linux-android/libc++_shared.so" \
   "$OUT/pack/lib/$ABI/"
if [ "${STRIP:-1}" != 0 ]; then
  # The dynamic symbol table stays: a crash report names sub_XXXXXXXX from it.
  for so in "$OUT/pack/lib/$ABI/"*.so; do "$BIN/llvm-strip" --strip-unneeded "$so"; done
fi

echo "== packing"
cp "$OUT/base.apk" "$OUT/unaligned.apk"
cp "$OUT/dex/classes.dex" "$OUT/pack/"
(cd "$OUT/pack" && zip -q -r "$OUT/unaligned.apk" classes.dex lib)
"$BT/zipalign" -f -p 4 "$OUT/unaligned.apk" "$OUT/aligned.apk"

KS="${PUNISHER_KEYSTORE:-$HOME/.android/punisher-debug.keystore}"
if [ ! -f "$KS" ]; then
  mkdir -p "$(dirname "$KS")"
  keytool -genkeypair -keystore "$KS" -storepass android -keypass android \
    -alias punisher -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=punisher debug" >/dev/null
fi
APK="$HERE/out/punisher-android-arm64.apk"
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:android --key-pass pass:android \
  --out "$APK" "$OUT/aligned.apk"
ls -l "$APK"
