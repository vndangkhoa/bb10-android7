#!/usr/bin/env bash
set -euo pipefail

# build-bootclasspath.sh - Compile AOSP 7.1.2 core-oj.jar, core-libart.jar, and
# rooted/tests/Aosp7Hello.java -> aosp7_hello.jar using host javac (-source 1.8 -target 1.8) + d8.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP="$REPO_ROOT/build/aosp7"
OUT="$REPO_ROOT/build/aosp7-out"
CLS="$OUT/classes"
FW="$OUT/framework"

D8_BIN="${HOME}/Android/Sdk/build-tools/36.0.0/d8"
if [ ! -x "$D8_BIN" ]; then
    D8_BIN="$(find "${HOME}/Android/Sdk/build-tools" -maxdepth 2 -name d8 -type f 2>/dev/null | sort -V | tail -n 1 || true)"
fi
if [ -z "$D8_BIN" ] || [ ! -x "$D8_BIN" ]; then
    echo "ERROR: Android SDK d8 not found under ${HOME}/Android/Sdk/build-tools" >&2
    exit 1
fi

for req in "$AOSP/libcore/openjdk_java_files.mk" \
           "$AOSP/libcore/non_openjdk_java_files.mk" \
           "$AOSP/external/icu/android_icu4j/src/main/java"; do
    if [ ! -e "$req" ]; then
        echo "ERROR: Missing $req. Run ./rooted/aosp7/fetch-aosp7.sh first." >&2
        exit 1
    fi
done

mkdir -p "$CLS/empty" "$CLS/core-all" "$CLS/core-oj" "$CLS/core-libart" "$CLS/hello" "$FW"

python3 - "$REPO_ROOT" "$AOSP" "$OUT" <<'PY'
import os, re, sys

REPO_ROOT, AOSP, OUT = sys.argv[1:4]
LIBCORE = os.path.join(AOSP, "libcore")
CLS = os.path.join(OUT, "classes")

def parse_mk_vars(mk_path):
    vars_map = {}
    cur_var = None
    collecting = False
    pat = re.compile(r"^\s*([A-Za-z0-9_]+)\s*(\+|:)?=\s*(.*)$")
    with open(mk_path, "r") as f:
        for raw in f:
            line = raw.split("#", 1)[0].rstrip("\r\n")
            if not collecting:
                m = pat.match(line)
                if not m:
                    continue
                name, op, rhs = m.group(1), m.group(2), m.group(3).strip()
                if op != "+" or name not in vars_map:
                    vars_map[name] = []
                cont = rhs.endswith("\\")
                rhs = rhs.rstrip("\\").strip()
                if rhs:
                    vars_map[name].extend(rhs.split())
                cur_var = name
                collecting = cont
            else:
                cont = line.rstrip().endswith("\\")
                chunk = line.rstrip().rstrip("\\").strip()
                if chunk:
                    vars_map[cur_var].extend(chunk.split())
                collecting = cont

    def resolve(name, depth=0):
        if depth > 5:
            return []
        out = []
        for tok in vars_map.get(name, []):
            m = re.match(r"^\$\(([A-Za-z0-9_]+)\)$", tok)
            if m:
                out.extend(resolve(m.group(1), depth + 1))
            else:
                out.append(tok)
        return out

    return {k: resolve(k) for k in vars_map}

oj_vars = parse_mk_vars(os.path.join(LIBCORE, "openjdk_java_files.mk"))
non_oj_vars = parse_mk_vars(os.path.join(LIBCORE, "non_openjdk_java_files.mk"))

oj_files = [os.path.join(LIBCORE, p) for p in oj_vars["openjdk_java_files"]]
lambda_files = [os.path.join(LIBCORE, p) for p in oj_vars["openjdk_lambda_stub_files"]]
non_oj_files = [os.path.join(LIBCORE, p) for p in non_oj_vars["non_openjdk_java_files"]]

icu4j_dir = os.path.join(AOSP, "external/icu/android_icu4j/src/main/java")
icu4j_files = []
for root, _, fns in os.walk(icu4j_dir):
    for fn in sorted(fns):
        if fn.endswith(".java"):
            icu4j_files.append(os.path.join(root, fn))

# Note: openjdk_java_files + non_openjdk_java_files include some core-all overlapping types? Deduplicate preserving order.
def dedup(seq):
    seen = set()
    out = []
    for x in seq:
        nx = os.path.normpath(x)
        if nx not in seen:
            seen.add(nx)
            out.append(nx)
    return out

core_all = dedup(oj_files + non_oj_files + icu4j_files + lambda_files)
core_oj = dedup(oj_files)
core_libart = dedup(non_oj_files + icu4j_files)

for name, lst in [("core-all.list", core_all), ("core-oj.list", core_oj), ("core-libart.list", core_libart)]:
    with open(os.path.join(CLS, name), "w") as f:
        for p in lst:
            f.write(p + "\n")
    print(f"Wrote {name}: {len(lst)} Java files")
PY

JAVAC_FLAGS=(-J-Xmx2g -source 1.8 -target 1.8 -encoding UTF-8 -XDignore.symbol.file -nowarn)

echo "=== [1/4] Compiling core-all classes with javac ==="
rm -rf "$CLS/core-all"/*
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/empty" -d "$CLS/core-all" "@$CLS/core-all.list"

echo "=== [2/4] Compiling core-oj classes against core-all ==="
rm -rf "$CLS/core-oj"/*
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/core-all" -d "$CLS/core-oj" "@$CLS/core-oj.list"

echo "=== [3/4] Compiling core-libart classes against core-all ==="
rm -rf "$CLS/core-libart"/*
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/core-all" -d "$CLS/core-libart" "@$CLS/core-libart.list"

echo "=== [4/4] Packaging DEX JARs with d8 (--min-api 25) + resources ==="
jar cf "$CLS/core-oj-classes.jar" -C "$CLS/core-oj" .
jar cf "$CLS/core-libart-classes.jar" -C "$CLS/core-libart" .

"$D8_BIN" --min-api 25 --output "$FW/core-oj.jar.tmp.jar" "$CLS/core-oj-classes.jar"
"$D8_BIN" --min-api 25 --output "$FW/core-libart.jar.tmp.jar" "$CLS/core-libart-classes.jar"

python3 - "$AOSP" "$FW/core-oj.jar.tmp.jar" "$FW/core-oj.jar" \
           "$FW/core-libart.jar.tmp.jar" "$FW/core-libart.jar" <<'PY'
import os, sys, zipfile

AOSP, oj_in, oj_out, libart_in, libart_out = sys.argv[1:6]

def add_resources(dex_jar_in, jar_out, res_dirs):
    seen = set()
    with zipfile.ZipFile(dex_jar_in, "r") as zin, \
         zipfile.ZipFile(jar_out + ".part", "w", compression=zipfile.ZIP_DEFLATED) as zout:
        for info in zin.infolist():
            seen.add(info.filename)
            zout.writestr(info, zin.read(info.filename))
        res_count = 0
        for rdir in res_dirs:
            if not os.path.isdir(rdir):
                continue
            for root, _, fns in os.walk(rdir):
                for fn in sorted(fns):
                    if fn.endswith(".java") or fn.endswith(".class"):
                        continue
                    full = os.path.join(root, fn)
                    rel = os.path.relpath(full, rdir).replace(os.sep, "/")
                    if rel in seen:
                        continue
                    seen.add(rel)
                    zout.write(full, rel)
                    res_count += 1
        print(f"Packaged {os.path.basename(jar_out)}: {len(zin.namelist())} dex entries + {res_count} resources")
    os.replace(jar_out + ".part", jar_out)
    os.remove(dex_jar_in)

add_resources(oj_in, oj_out, [
    os.path.join(AOSP, "libcore/luni/src/main/java"),
    os.path.join(AOSP, "libcore/ojluni/src/main/resources"),
])
add_resources(libart_in, libart_out, [
    os.path.join(AOSP, "external/icu/android_icu4j/resources"),
])
PY

echo "=== Compiling rooted/tests/Aosp7Hello.java -> aosp7_hello.jar ==="
rm -rf "$CLS/hello"/*
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/core-all" -d "$CLS/hello" "$REPO_ROOT/rooted/tests/Aosp7Hello.java"
jar cf "$CLS/hello-classes.jar" -C "$CLS/hello" .
"$D8_BIN" --min-api 25 --output "$FW/aosp7_hello.jar" "$CLS/hello-classes.jar"

ls -lh "$FW"/core-oj.jar "$FW"/core-libart.jar "$FW"/aosp7_hello.jar
unzip -l "$FW/core-oj.jar" | grep "classes.*\.dex"
unzip -l "$FW/core-libart.jar" | grep "classes.*\.dex"
echo "DONE: Bootclasspath DEX JARs built under $FW"
