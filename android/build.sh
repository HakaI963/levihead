#!/bin/sh
# Rebuild the Android display/input APK.  Resources are unchanged, so this
# reuses android/unsigned.apk (manifest+resources) and replaces classes.dex.
# Requires: javac, d8, apksigner, zip (Android build-tools).
set -e
ROOT=$(cd "$(dirname "$0")" && pwd)
AJ="${ANDROID_JAR:?set ANDROID_JAR to android.jar}"
D8="${D8:-d8}"
APKSIGNER="${APKSIGNER:-apksigner}"
KS="${KS:-$HOME/.android/debug.keystore}"
OUT="$ROOT/build"
rm -rf "$OUT"; mkdir -p "$OUT/classes" "$OUT/dex"
javac -source 11 -target 11 -Xlint:-options -classpath "$AJ" \
  -d "$OUT/classes" $(find "$ROOT/src" -name '*.java')
"$D8" --lib "$AJ" --min-api 26 --output "$OUT/dex" \
  $(find "$OUT/classes" -name '*.class')
cp "$ROOT/unsigned.apk" "$OUT/LeviHead-unsigned.apk"
(cd "$OUT/dex" && zip -q "$OUT/LeviHead-unsigned.apk" classes.dex)
"$APKSIGNER" sign --ks "$KS" --ks-key-alias androiddebugkey \
  --ks-pass pass:android --key-pass pass:android \
  --out "$ROOT/../dist/LeviHead-v1.1.apk" "$OUT/LeviHead-unsigned.apk"
echo "signed: $ROOT/../dist/LeviHead-v1.1.apk"
