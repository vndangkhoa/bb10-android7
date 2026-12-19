#!/usr/bin/env bash
set -euo pipefail

# build-bootclasspath-ext.sh - Compile AOSP 7.1.2 conscrypt.jar, okhttp.jar,
# bouncycastle.jar, and apache-xml.jar using javac + jarjar_rewrite.py + d8.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP="$REPO_ROOT/build/aosp7"
OUT="$REPO_ROOT/build/aosp7-out"
CLS="$OUT/classes"
GEN="$OUT/gen"
FW="$OUT/framework"
JARJAR_PY="$REPO_ROOT/rooted/aosp7/jarjar_rewrite.py"

D8_BIN="${HOME}/Android/Sdk/build-tools/36.0.0/d8"
if [ ! -x "$D8_BIN" ]; then
    D8_BIN="$(find "${HOME}/Android/Sdk/build-tools" -maxdepth 2 -name d8 -type f 2>/dev/null | sort -V | tail -n 1 || true)"
fi
if [ -z "$D8_BIN" ] || [ ! -x "$D8_BIN" ]; then
    echo "ERROR: Android SDK d8 not found under ${HOME}/Android/Sdk/build-tools" >&2
    exit 1
fi

for req in "$CLS/core-all/java/lang/Object.class" \
           "$AOSP/external/conscrypt/jarjar-rules.txt" \
           "$AOSP/external/okhttp/jarjar-rules.txt" \
           "$AOSP/external/bouncycastle/jarjar-rules.txt" \
           "$AOSP/external/apache-xml/src/main/java"; do
    if [ ! -e "$req" ]; then
        echo "ERROR: Missing $req. Run fetch-aosp7.sh and build-bootclasspath.sh first." >&2
        exit 1
    fi
done

mkdir -p "$GEN/conscrypt/org/conscrypt" "$CLS" "$FW"
JAVAC_FLAGS=(-J-Xmx2g -source 1.8 -target 1.8 -encoding UTF-8 -XDignore.symbol.file -nowarn)

echo "=== [1/5] Generating conscrypt NativeConstants.java ==="
g++ -std=c++11 -DOPENSSL_IS_BORINGSSL -I"$AOSP/external/boringssl/src/include" \
    "$AOSP/external/conscrypt/src/gen/native/generate_constants.cc" \
    -o "$GEN/conscrypt/generate_constants"
"$GEN/conscrypt/generate_constants" > "$GEN/conscrypt/org/conscrypt/NativeConstants.java"

echo "=== [2/5] Building conscrypt.jar ==="
rm -rf "$CLS/conscrypt-raw" "$CLS/conscrypt"
mkdir -p "$CLS/conscrypt-raw" "$CLS/conscrypt"
{
    find "$AOSP/external/conscrypt/src/main/java" "$AOSP/external/conscrypt/src/platform/java" -name '*.java'
    echo "$GEN/conscrypt/org/conscrypt/NativeConstants.java"
} | sort > "$CLS/conscrypt.list"
echo "conscrypt sources: $(wc -l < "$CLS/conscrypt.list")"
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/core-all" -d "$CLS/conscrypt-raw" "@$CLS/conscrypt.list"
python3 "$JARJAR_PY" "$CLS/conscrypt-raw" "$CLS/conscrypt" "$AOSP/external/conscrypt/jarjar-rules.txt"
jar cf "$CLS/conscrypt-classes.jar" -C "$CLS/conscrypt" .
"$D8_BIN" --min-api 25 --output "$FW/conscrypt.jar" "$CLS/conscrypt-classes.jar"

echo "=== [3/5] Building okhttp.jar ==="
rm -rf "$CLS/okhttp-raw" "$CLS/okhttp"
mkdir -p "$CLS/okhttp-raw" "$CLS/okhttp"
{
    find "$AOSP/external/okhttp/okhttp/src/main/java" \
         "$AOSP/external/okhttp/okhttp-urlconnection/src/main/java" \
         "$AOSP/external/okhttp/okhttp-android-support/src/main/java" \
         "$AOSP/external/okhttp/okio/okio/src/main/java" \
         -name '*.java' | grep -v '/Platform\.java$'
    find "$AOSP/external/okhttp/android/main/java" -name '*.java'
} | sort > "$CLS/okhttp.list"
echo "okhttp sources: $(wc -l < "$CLS/okhttp.list")"
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/core-all:$CLS/conscrypt" -d "$CLS/okhttp-raw" "@$CLS/okhttp.list"
python3 "$JARJAR_PY" "$CLS/okhttp-raw" "$CLS/okhttp" "$AOSP/external/okhttp/jarjar-rules.txt"
jar cf "$CLS/okhttp-classes.jar" -C "$CLS/okhttp" .
"$D8_BIN" --min-api 25 --output "$FW/okhttp.jar" "$CLS/okhttp-classes.jar"

echo "=== [4/5] Building bouncycastle.jar ==="
rm -rf "$CLS/bouncycastle-raw" "$CLS/bouncycastle"
mkdir -p "$CLS/bouncycastle-raw" "$CLS/bouncycastle"
find "$AOSP/external/bouncycastle/bcprov/src/main/java" -name '*.java' \
    | grep -v '/ocsp/' \
    | grep -v '/AndroidDigestFactoryBouncyCastle\.java$' \
    | sort > "$CLS/bouncycastle.list"
echo "bouncycastle sources: $(wc -l < "$CLS/bouncycastle.list")"
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/core-all:$CLS/conscrypt" -d "$CLS/bouncycastle-raw" "@$CLS/bouncycastle.list"
python3 "$JARJAR_PY" "$CLS/bouncycastle-raw" "$CLS/bouncycastle" "$AOSP/external/bouncycastle/jarjar-rules.txt"
jar cf "$CLS/bouncycastle-classes.jar" -C "$CLS/bouncycastle" .
"$D8_BIN" --min-api 25 --output "$FW/bouncycastle.jar" "$CLS/bouncycastle-classes.jar"

echo "=== [5/5] Building apache-xml.jar ==="
rm -rf "$CLS/apache-xml"
mkdir -p "$CLS/apache-xml"
find "$AOSP/external/apache-xml/src/main/java" -name '*.java' | sort > "$CLS/apache-xml.list"
echo "apache-xml sources: $(wc -l < "$CLS/apache-xml.list")"
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/core-all" -d "$CLS/apache-xml" "@$CLS/apache-xml.list"
jar cf "$CLS/apache-xml-classes.jar" -C "$CLS/apache-xml" .
"$D8_BIN" --min-api 25 --output "$FW/apache-xml.jar.tmp.jar" "$CLS/apache-xml-classes.jar"

python3 - "$AOSP/external/apache-xml/src/main/java" "$FW/apache-xml.jar.tmp.jar" "$FW/apache-xml.jar" <<'PY'
import os, sys, zipfile

res_root, dex_in, jar_out = sys.argv[1:4]
seen = set()
with zipfile.ZipFile(dex_in, "r") as zin, \
     zipfile.ZipFile(jar_out + ".part", "w", compression=zipfile.ZIP_DEFLATED) as zout:
    for info in zin.infolist():
        seen.add(info.filename)
        zout.writestr(info, zin.read(info.filename))
    res_count = 0
    for root, _, fns in os.walk(res_root):
        for fn in sorted(fns):
            if fn.endswith(".java") or fn.endswith(".class"):
                continue
            full = os.path.join(root, fn)
            rel = os.path.relpath(full, res_root).replace(os.sep, "/")
            if rel in seen:
                continue
            seen.add(rel)
            zout.write(full, rel)
            res_count += 1
    print(f"Packaged apache-xml.jar: {len(zin.namelist())} dex entries + {res_count} resources")
os.replace(jar_out + ".part", jar_out)
os.remove(dex_in)
PY

echo "=== Verifying built BOOTCLASSPATH extension JARs ==="
ls -lh "$FW"/conscrypt.jar "$FW"/okhttp.jar "$FW"/bouncycastle.jar "$FW"/apache-xml.jar
for j in conscrypt okhttp bouncycastle apache-xml; do
    echo "--- $j.jar ---"
    unzip -l "$FW/$j.jar" | grep -E "classes.*\.dex"
done
echo "DONE: Extended BOOTCLASSPATH JARs ready under $FW"
