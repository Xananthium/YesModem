#!/usr/bin/env bash
# Build a signed debug APK with aapt2 + javac + d8 + zipalign + apksigner.
# No gradle, no network.
set -euo pipefail
cd "$(dirname "$0")"

SDK="${ANDROID_HOME:-$HOME/Library/Android/sdk}"
BT="$SDK/build-tools/36.0.0"
PLATFORM="$SDK/platforms/android-34"
AJAR="$PLATFORM/android.jar"
OUT=out
rm -rf "$OUT"
mkdir -p "$OUT"

# 1. Compile + link resources/manifest (no res/ dir needed).
"$BT/aapt2" link -o "$OUT/base.apk" \
    --manifest AndroidManifest.xml \
    --min-sdk-version 28 --target-sdk-version 34 \
    -I "$AJAR"

# 2. Compile Java.
mkdir -p "$OUT/classes"
javac --release 11 -classpath "$AJAR" -d "$OUT/classes" \
    $(find src -name '*.java')

# 3. Dex.
"$BT/d8" --release --min-api 28 --lib "$AJAR" \
    --output "$OUT" \
    $(find "$OUT/classes" -name '*.class')

# 4. Splice classes.dex into the APK, align, sign with a throwaway debug key.
(cd "$OUT" && zip -q -X -j base.apk classes.dex)
if [ ! -f debug.keystore ]; then
    keytool -genkeypair -keystore debug.keystore \
        -alias androiddebugkey -keyalg RSA -keysize 2048 -validity 10000 \
        -storepass android -keypass android \
        -dname "CN=Android Debug,O=Android,C=US"
fi
"$BT/zipalign" -f 4 "$OUT/base.apk" "$OUT/aligned.apk"
"$BT/apksigner" sign \
    --ks debug.keystore --ks-pass pass:android \
    --ks-key-alias androiddebugkey \
    --out "$OUT/listener-app-debug.apk" "$OUT/aligned.apk"
"$BT/apksigner" verify "$OUT/listener-app-debug.apk"
echo "APK: $PWD/$OUT/listener-app-debug.apk"
