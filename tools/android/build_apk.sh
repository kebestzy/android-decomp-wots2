#!/usr/bin/env bash
# Build the WOTS2 Android APK without Gradle.
#
# Why not Gradle: in this VM sandbox, Java TCP (including localhost) is
# intercepted, so the Gradle daemon cannot even talk to its client
# ("Could not receive a message from the daemon", type tag 109 = the
# intercept banner) and dependency downloads fail the same way.  The
# Gradle project in android/ is kept for a normal machine; here the same
# steps are done with the SDK tools directly:
#   cmake/NDK (native, Release -O3) -> aapt2 (resources+manifest)
#   -> javac -> d8 -> zip -> zipalign -> apksigner (debug key)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
[ -f "$HOME/workspace/toolchain/env.sh" ] && source "$HOME/workspace/toolchain/env.sh"
SDK="$ANDROID_SDK_ROOT"
BT="$SDK/build-tools/34.0.0"
ANDROID_JAR="$SDK/platforms/android-34/android.jar"
APP="$ROOT/android/app/src/main"
BUILD="$ROOT/build"
OUT_APK="${1:-$BUILD/WOTS2-Android-Beta-2.apk}"
VERSION_CODE=14
VERSION_NAME="Beta 2"

mkdir -p "$BUILD/apk" "$BUILD/gen" "$BUILD/classes" "$BUILD/dex" "$BUILD/lib/arm64-v8a"

echo "== native (arm64-v8a, Release) =="
cmake -S "$APP/cpp" -B "$BUILD/native" -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DANDROID_STL=c++_static \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON >/dev/null
cmake --build "$BUILD/native" -j 2

STRIP="$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip"
cp "$BUILD/native/libwots2.so" "$BUILD/lib/arm64-v8a/libwots2.so"
cp "$BUILD/native/SDL2-build/libSDL2.so" "$BUILD/lib/arm64-v8a/libSDL2.so"
"$STRIP" "$BUILD/lib/arm64-v8a/libwots2.so" "$BUILD/lib/arm64-v8a/libSDL2.so"

echo "== resources =="
"$BT/aapt2" compile --dir "$APP/res" -o "$BUILD/apk/compiled-res.zip"
"$BT/aapt2" link -o "$BUILD/apk/base.apk" \
  -I "$ANDROID_JAR" \
  --manifest "$APP/AndroidManifest.xml" \
  --java "$BUILD/gen" \
  --min-sdk-version 24 --target-sdk-version 34 \
  --rename-manifest-package com.zuher.wots2 \
  --version-code "$VERSION_CODE" --version-name "$VERSION_NAME" \
  "$BUILD/apk/compiled-res.zip"

echo "== java =="
find "$APP/java" "$BUILD/gen" -name '*.java' > "$BUILD/sources.txt"
"$JAVA_HOME/bin/javac" -encoding UTF-8 -source 17 -target 17 \
  -cp "$ANDROID_JAR" -d "$BUILD/classes" @"$BUILD/sources.txt"

echo "== dex =="
rm -f "$BUILD/dex/classes.dex"
"$BT/d8" --lib "$ANDROID_JAR" --min-api 24 --output "$BUILD/dex" \
  $(find "$BUILD/classes" -name '*.class')

echo "== package =="
cp "$BUILD/apk/base.apk" "$BUILD/apk/unsigned.apk"
cd "$BUILD"
# .so stored uncompressed + page-aligned by zipalign -p below.
mkdir -p apk-stage/lib/arm64-v8a
cp lib/arm64-v8a/libwots2.so lib/arm64-v8a/libSDL2.so apk-stage/lib/arm64-v8a/
cp dex/classes.dex apk-stage/classes.dex
(cd apk-stage && zip -q -0 -r ../apk/unsigned.apk classes.dex lib)
"$BT/zipalign" -f -p 4 "$BUILD/apk/unsigned.apk" "$BUILD/apk/aligned.apk"

KEYSTORE="$BUILD/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
  "$JAVA_HOME/bin/keytool" -genkeypair -keystore "$KEYSTORE" \
    -storepass android -keypass android -alias androiddebugkey \
    -dname "CN=Android Debug,O=Android,C=US" -keyalg RSA -keysize 2048 -validity 10000
fi
"$BT/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android \
  --out "$OUT_APK" "$BUILD/apk/aligned.apk"
"$BT/apksigner" verify --verbose "$OUT_APK"
echo "APK: $OUT_APK"
ls -lh "$OUT_APK"
sha256sum "$OUT_APK"
md5sum "$OUT_APK"
