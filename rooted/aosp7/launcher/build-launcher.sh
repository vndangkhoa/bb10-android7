#!/usr/bin/env bash
set -euo pipefail

# build-launcher.sh - Compile QnxScreenBridge + Aosp7HostContext + Aosp7ApkLauncher into aosp7-launcher.jar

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
    "$REPO_ROOT/rooted/aosp7/launcher/QnxScreenBridge.java" \
    "$REPO_ROOT/rooted/aosp7/launcher/Aosp7HostContext.java" \
    "$REPO_ROOT/rooted/aosp7/launcher/Aosp7ApkLauncher.java"

echo "=== Packaging $JAR via d8 --min-api 25 ==="
"$D8" --min-api 25 --output "$JAR" $(find "$CLS" -name '*.class')
ls -lh "$JAR"
