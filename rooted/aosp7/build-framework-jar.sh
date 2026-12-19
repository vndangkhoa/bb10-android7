#!/usr/bin/env bash
set -euo pipefail

# build-framework-jar.sh - Build AOSP 7.1.2 framework-res.apk, ext.jar, and framework.jar
# using host aapt, aidl, javac (-source 1.8 -target 1.8), jarjar_rewrite.py, and d8.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP="$REPO_ROOT/build/aosp7"
FB="$AOSP/frameworks/base"
OUT="$REPO_ROOT/build/aosp7-out"
CLS="$OUT/classes"
GEN="$OUT/gen"
FW="$OUT/framework"
EXT_AIDL="$OUT/ext-aidl"
EXT_SRC="$OUT/ext-src"
JARJAR_PY="$REPO_ROOT/rooted/aosp7/jarjar_rewrite.py"

SDK_BT="${HOME}/Android/Sdk/build-tools/36.0.0"
AAPT_BIN="$SDK_BT/aapt"
AIDL_BIN="$SDK_BT/aidl"
D8_BIN="$SDK_BT/d8"

for tool in "$AAPT_BIN" "$AIDL_BIN" "$D8_BIN"; do
    if [ ! -x "$tool" ]; then
        echo "ERROR: Missing Android SDK tool $tool" >&2
        exit 1
    fi
done

for req in "$FB/Android.mk" "$CLS/core-all/java/lang/Object.class" \
           "$CLS/conscrypt" "$CLS/okhttp" "$CLS/bouncycastle" "$CLS/apache-xml"; do
    if [ ! -e "$req" ]; then
        echo "ERROR: Missing $req" >&2
        exit 1
    fi
done

mkdir -p "$GEN/framework-res" "$GEN/framework-aidl" "$GEN/framework-logtags" "$GEN/framework-proto" "$CLS" "$FW"
JAVAC_FLAGS=(-J-Xmx4g -source 1.8 -target 1.8 -encoding UTF-8 -XDignore.symbol.file -nowarn)

echo "=== [3a] Packaging framework-res.apk + generating R.java / Manifest.java ==="
if [ -f "$FW/framework-res.apk" ] && [ -f "$GEN/framework-res/android/R.java" ] && [ -f "$GEN/framework-res/com/android/internal/R.java" ]; then
    echo "[skip] framework-res.apk and R.java already generated"
else
    rm -rf "$GEN/framework-res"/*
    "$AAPT_BIN" package -f -x -m --private-symbols com.android.internal \
        -M "$FB/core/res/AndroidManifest.xml" \
        -S "$FB/core/res/res" \
        -J "$GEN/framework-res" \
        -F "$FW/framework-res.apk" \
        --auto-add-overlay
    if [ ! -f "$GEN/framework-res/android/R.java" ]; then
        mkdir -p "$GEN/framework-res-pub"
        "$AAPT_BIN" package -f -x -m \
            -M "$FB/core/res/AndroidManifest.xml" \
            -S "$FB/core/res/res" \
            -J "$GEN/framework-res-pub" \
            --auto-add-overlay
        cp -a "$GEN/framework-res-pub/android" "$GEN/framework-res/"
    fi
fi
find "$GEN/framework-res" -name '*.java' | sort

echo "=== [3b] Generating EventLogTags + proto constant Java classes ==="
rm -rf "$GEN/framework-logtags"/* "$GEN/framework-proto"/*
python3 - "$FB" "$GEN/framework-logtags" "$GEN/framework-proto" <<'PY'
import os, re, sys

FB, LOG_OUT, PROTO_OUT = sys.argv[1:4]

# 1. .logtags -> Java
logtags_files = [
    ("core/java/android/app/admin/SecurityLogTags.logtags", "SecurityLogTags"),
    ("core/java/android/content/EventLogTags.logtags", "EventLogTags"),
    ("core/java/android/speech/tts/EventLogTags.logtags", "EventLogTags"),
    ("core/java/android/webkit/EventLogTags.logtags", "EventLogTags"),
    ("core/java/com/android/internal/logging/EventLogTags.logtags", "EventLogTags"),
]

type_map = {"1": "int", "2": "long", "3": "String", "4": "Object[]", "5": "float"}

def camel(name):
    return "".join(p[:1].upper() + p[1:] for p in name.split("_") if p)

def java_ident(s):
    s = re.sub(r"[^A-Za-z0-9_]", "_", s.strip())
    if s and s[0].isdigit():
        s = "_" + s
    return s

for rel, cls_name in logtags_files:
    pkg = None
    entries = []
    with open(os.path.join(FB, rel), "r") as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            m = re.match(r"^option\s+java_package\s+([A-Za-z0-9_.]+)\s*;?$", line)
            if m:
                pkg = m.group(1)
                continue
            m = re.match(r"^(\d+)\s+([A-Za-z0-9_]+)\s*(.*)$", line)
            if m:
                tag_id = int(m.group(1))
                tag_name = m.group(2)
                rest = m.group(3).strip()
                params = []
                if rest:
                    for idx, pm in enumerate(re.finditer(r"\(([^)]+)\)", rest)):
                        parts = [x.strip() for x in pm.group(1).split("|")]
                        pname = java_ident(parts[0].lower().replace(" ", "_"))
                        ptype = type_map.get(parts[1] if len(parts) > 1 else "3", "String")
                        # disambiguate duplicate param names
                        base_n = pname
                        k = 2
                        while any(p[1] == pname for p in params):
                            pname = f"{base_n}{k}"
                            k += 1
                        params.append((ptype, pname))
                entries.append((tag_id, tag_name, params))

    out_dir = os.path.join(LOG_OUT, pkg.replace(".", "/"))
    os.makedirs(out_dir, exist_ok=True)
    out_java = os.path.join(out_dir, f"{cls_name}.java")
    with open(out_java, "w") as out:
        out.write(f"package {pkg};\n\n")
        out.write(f"public class {cls_name} {{\n")
        out.write(f"    private {cls_name}() {{}}\n\n")
        for tag_id, tag_name, params in entries:
            const_name = tag_name.upper()
            out.write(f"    public static final int {const_name} = {tag_id};\n")
            sig = ", ".join(f"{t} {n}" for t, n in params)
            args = ", ".join([const_name] + [n for _, n in params])
            out.write(f"    public static void write{camel(tag_name)}({sig}) {{\n")
            if params:
                out.write(f"        android.util.EventLog.writeEvent({args});\n")
            else:
                out.write(f"        android.util.EventLog.writeEvent({const_name});\n")
            out.write("    }\n\n")
        out.write("}\n")
    print(f"Generated {out_java} ({len(entries)} tags)")

# 2. Pure enum protos -> Java classes matching protobuf nano layout
def emit_proto_enum(proto_rel, pkg, outer_cls, inner_cls):
    consts = []
    with open(os.path.join(FB, proto_rel), "r") as f:
        for raw in f:
            line = raw.split("//", 1)[0].strip()
            m = re.match(r"^([A-Za-z0-9_]+)\s*=\s*(-?\d+)\s*;$", line)
            if m:
                consts.append((m.group(1), m.group(2)))
    out_dir = os.path.join(PROTO_OUT, pkg.replace(".", "/"))
    os.makedirs(out_dir, exist_ok=True)
    out_java = os.path.join(out_dir, f"{outer_cls}.java")
    with open(out_java, "w") as out:
        out.write(f"package {pkg};\n\n")
        out.write(f"public interface {outer_cls} {{\n")
        out.write(f"    public interface {inner_cls} {{\n")
        for name, val in consts:
            out.write(f"        public static final int {name} = {val};\n")
        out.write("    }\n")
        out.write("}\n")
    print(f"Generated {out_java} ({len(consts)} constants)")

emit_proto_enum("proto/src/system_messages.proto", "com.android.internal.messages", "SystemMessageProto", "SystemMessage")
emit_proto_enum("proto/src/metrics_constants.proto", "com.android.internal.logging", "MetricsProto", "MetricsEvent")
PY

echo "=== [3c] Building framework-ext-deps (junit + tagsoup + repackaged libphonenumber) + ext.jar ==="
rm -rf "$CLS/framework-ext-raw" "$CLS/framework-ext-deps"
mkdir -p "$CLS/framework-ext-raw" "$CLS/framework-ext-deps"
find "$EXT_SRC/junit" -name '*.java' | grep -v '/JUnit4Test' | sort > "$CLS/ext-junit.list"
find "$EXT_SRC/tagsoup" -name '*.java' | sort >> "$CLS/ext-junit.list"
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/core-all" -d "$CLS/framework-ext-deps" "@$CLS/ext-junit.list"
find "$EXT_SRC/libphonenumber" -name '*.java' | sort > "$CLS/ext-phone.list"
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$CLS/core-all" -d "$CLS/framework-ext-raw" "@$CLS/ext-phone.list"
cat > "$CLS/libphonenumber-jarjar.txt" <<'EOF'
rule com.google.i18n.phonenumbers.** com.android.i18n.phonenumbers.@1
EOF
python3 "$JARJAR_PY" "$CLS/framework-ext-raw" "$CLS/framework-ext-phone" "$CLS/libphonenumber-jarjar.txt"
cp -a "$CLS/framework-ext-phone/." "$CLS/framework-ext-deps/"
jar cf "$CLS/ext-classes.jar" -C "$CLS/framework-ext-deps" .
"$D8_BIN" --min-api 25 --output "$FW/ext.jar" "$CLS/ext-classes.jar"

echo "=== [3d] Generating Java sources from framework .aidl files ==="
rm -rf "$GEN/framework-aidl"/*
python3 - "$AOSP" "$FB" "$EXT_AIDL" "$GEN/framework-aidl" "$AIDL_BIN" <<'PY'
import os, re, subprocess, sys

AOSP, FB, EXT_AIDL, AIDL_OUT, AIDL_BIN = sys.argv[1:6]

# Extract LOCAL_SRC_FILES .aidl entries from frameworks/base/Android.mk (lines 60..478)
aidl_files = []
with open(os.path.join(FB, "Android.mk"), "r") as f:
    for idx, raw in enumerate(f, 1):
        if idx < 60 or idx > 480:
            continue
        line = raw.split("#", 1)[0].strip().rstrip("\\").strip()
        for tok in line.split():
            if tok.endswith(".aidl"):
                if tok.startswith("../av/camera/aidl/"):
                    p = os.path.join(EXT_AIDL, "frameworks_av_camera_aidl", tok[len("../av/camera/aidl/"):])
                elif tok.startswith("../../system/update_engine/binder_bindings/"):
                    p = os.path.join(EXT_AIDL, "system_update_engine_binder", tok[len("../../system/update_engine/binder_bindings/"):])
                elif tok.startswith("../../system/netd/server/binder/"):
                    p = os.path.join(EXT_AIDL, "system_netd_binder", tok[len("../../system/netd/server/binder/"):])
                else:
                    p = os.path.join(FB, tok)
                if not os.path.isfile(p):
                    raise FileNotFoundError(f"Missing aidl source: {p} (from {tok})")
                aidl_files.append(p)

inc_roots = [
    os.path.join(FB, "core/java"),
    os.path.join(FB, "graphics/java"),
    os.path.join(FB, "location/java"),
    os.path.join(FB, "media/java"),
    os.path.join(FB, "media/mca/effect/java"),
    os.path.join(FB, "media/mca/filterfw/java"),
    os.path.join(FB, "media/mca/filterpacks/java"),
    os.path.join(FB, "opengl/java"),
    os.path.join(FB, "sax/java"),
    os.path.join(FB, "telecomm/java"),
    os.path.join(FB, "telephony/java"),
    os.path.join(FB, "wifi/java"),
    os.path.join(FB, "keystore/java"),
    os.path.join(FB, "rs/java"),
    os.path.join(FB, "drm/java"),
    os.path.join(FB, "packages/services/PacProcessor"),
    os.path.join(FB, "packages/services/Proxy"),
    os.path.join(AOSP, "frameworks/native/aidl/binder"),
    os.path.join(AOSP, "frameworks/native/aidl/gui"),
    os.path.join(EXT_AIDL, "frameworks_av_camera_aidl"),
    os.path.join(EXT_AIDL, "system_update_engine_binder"),
    os.path.join(EXT_AIDL, "system_netd_binder"),
]
inc_flags = []
for r in inc_roots:
    inc_flags.append(f"-I{r}")

# Invoke aidl per file
ok = 0
for src in aidl_files:
    cmd = [AIDL_BIN] + inc_flags + ["-o", AIDL_OUT, src]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        print(f"AIDL FAILED on {src}:\n{res.stdout}\n{res.stderr}", file=sys.stderr)
        sys.exit(1)
    ok += 1
print(f"Generated Java for {ok} .aidl interfaces -> {AIDL_OUT}")
PY

echo "=== [3e] Collecting framework Java sources & compiling with javac ==="
rm -rf "$CLS/framework"
mkdir -p "$CLS/framework"
{
    for d in core/java graphics/java location/java media/java \
             media/mca/effect/java media/mca/filterfw/java media/mca/filterpacks/java \
             opengl/java sax/java telecomm/java telephony/java wifi/java \
             keystore/java rs/java drm/java; do
        if [ -d "$FB/$d" ]; then
            find "$FB/$d" -name '*.java'
        fi
    done
    find "$GEN/framework-res" "$GEN/framework-aidl" "$GEN/framework-logtags" "$GEN/framework-proto" -name '*.java'
} | grep -v '/package\.html$' | sort -u > "$CLS/framework.list"
echo "framework Java sources: $(wc -l < "$CLS/framework.list")"

BCP="$CLS/core-all:$CLS/conscrypt:$CLS/okhttp:$CLS/bouncycastle:$CLS/apache-xml:$CLS/framework-ext-deps"
javac "${JAVAC_FLAGS[@]}" -bootclasspath "$BCP" -d "$CLS/framework" "@$CLS/framework.list"

echo "=== [3f] Packaging multi-dex framework.jar with d8 (--min-api 25) ==="
jar cf "$CLS/framework-classes.jar" -C "$CLS/framework" .
"$D8_BIN" --min-api 25 --output "$FW/framework.jar" "$CLS/framework-classes.jar"

ls -lh "$FW/framework-res.apk" "$FW/ext.jar" "$FW/framework.jar"
unzip -l "$FW/framework.jar" | grep -E "classes.*\.dex"
echo "DONE: framework-res.apk, ext.jar, and framework.jar built."
