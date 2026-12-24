#!/usr/bin/env bash
set -euo pipefail

# Build the Android 7 launcher used by the BB10 host.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
OUT="$REPO_ROOT/build/aosp7-out"
CLS="$OUT/classes/launcher"
JAR="$OUT/framework/aosp7-launcher.jar"

D8="${D8:-/home/khoavo/Android/Sdk/build-tools/37.0.0/d8}"
if [ ! -x "$D8" ]; then
    D8=$(find /home /opt /usr -name d8 -type f 2>/dev/null | head -n 1 || true)
fi
if [ ! -x "$D8" ]; then
    echo "ERROR: d8 not found" >&2
    exit 1
fi

rm -rf "$CLS"
mkdir -p "$CLS" "$OUT/framework"

CP="$OUT/classes/core-all:$OUT/classes/core-oj:$OUT/classes/core-libart:$OUT/classes/framework"

echo "=== Compiling AOSP 7.1.2 APK Launcher Java sources ==="
javac --release 8 -cp "$CP" -d "$CLS" \
    "$REPO_ROOT/rooted/aosp7/launcher/"*.java

echo "=== Packaging $JAR via d8 --min-api 25 ==="
# Keep the dex uncompressed as on the Passport, so ART can map it directly.
mkdir -p "$CLS/dex"
"$D8" --min-api 25 --output "$CLS/dex" $(find "$CLS" -name '*.class')
jar c0Mf "$CLS/launcher.jar" -C "$CLS/dex" .
"$(dirname "$D8")/zipalign" -f 4 "$CLS/launcher.jar" "$JAR"
ls -lh "$JAR"
