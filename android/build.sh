#!/bin/sh
# Build the LeviHead display APK entirely from source (no prebuilt template).
#
# Requires: javac, keytool, zip, and the Android SDK build-tools
# (aapt2, d8, zipalign, apksigner) plus platforms/android-35/android.jar.
# Environment:
#   ANDROID_HOME (or ANDROID_SDK_ROOT)  SDK root
#   ANDROID_JAR                         android.jar (default: $ANDROID_HOME/platforms/android-35/android.jar)
#   BUILD_TOOLS                         build-tools dir (default: newest under $ANDROID_HOME/build-tools)
#   KS                                  debug keystore path (~/.android/debug.keystore)
# Output: dist/LeviHead-v1.1.apk   (git-ignored; built by GitHub Actions)
set -eu
ROOT=$(cd "$(dirname "$0")" && pwd)
SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}}"
AJ="${ANDROID_JAR:-$SDK/platforms/android-35/android.jar}"
BT="${BUILD_TOOLS:-$(ls -d "$SDK"/build-tools/*/ 2>/dev/null | sort -V | tail -1)}"
KS="${KS:-$HOME/.android/debug.keystore}"
OUT="$ROOT/build"
mkdir -p "$ROOT/../dist"
rm -rf "$OUT"; mkdir -p "$OUT/classes" "$OUT/dex"

# 1. Java sources -> classes.dex
javac -source 11 -target 11 -Xlint:-options -classpath "$AJ" \
  -d "$OUT/classes" $(find "$ROOT/src" -name '*.java')
"$BT/d8" --lib "$AJ" --min-api 26 --output "$OUT/dex" \
  $(find "$OUT/classes" -name '*.class')

# 2. Manifest + resources -> unsigned APK (from source, nothing prebuilt)
"$BT/aapt2" compile --dir "$ROOT/res" -o "$OUT/res.zip"
"$BT/aapt2" link -o "$OUT/LeviHead-unsigned.apk" -I "$AJ" \
  --manifest "$ROOT/AndroidManifest.xml" \
  --min-sdk-version 26 --target-sdk-version 35 \
  "$OUT/res.zip"
(cd "$OUT/dex" && zip -q "$OUT/LeviHead-unsigned.apk" classes.dex)

# 3. Align + debug-sign
"$BT/zipalign" -f 4 "$OUT/LeviHead-unsigned.apk" "$OUT/LeviHead-aligned.apk"
if [ ! -f "$KS" ]; then
  mkdir -p "$(dirname "$KS")"
  keytool -genkeypair -keystore "$KS" -storepass android -keypass android \
    -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
    -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
fi
"$BT/apksigner" sign --ks "$KS" --ks-key-alias androiddebugkey \
  --ks-pass pass:android --key-pass pass:android \
  --out "$ROOT/../dist/LeviHead-v1.1.apk" "$OUT/LeviHead-aligned.apk"
echo "signed: $ROOT/../dist/LeviHead-v1.1.apk"
