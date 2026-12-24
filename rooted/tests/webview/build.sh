#!/usr/bin/env bash
set -euo pipefail
src=$(cd "$(dirname "$0")" && pwd)
out="$src/../../../build/webview-test"
sdk="${ANDROID_HOME:-$HOME/Android/Sdk}"
tools="$sdk/build-tools/${BUILD_TOOLS_VERSION:-37.0.0}"
android="$sdk/platforms/${PLATFORM:-android-35}/android.jar"
mkdir -p "$out"/{classes,dex}
javac --release 8 -cp "$android" -d "$out/classes" "$src/Probe.java"
"$tools/d8" --min-api 25 --lib "$android" --output "$out/dex" "$out"/classes/org/bb10/webviewtest/*.class
"$tools/aapt" package -f -M "$src/AndroidManifest.xml" -I "$android" -F "$out/test.apk" "$out/dex"
"$tools/zipalign" -f 4 "$out/test.apk" "$out/WebView-Test.apk"
