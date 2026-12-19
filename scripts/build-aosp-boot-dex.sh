#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${ROOT_DIR}/simulator/aosp30"
JAR_URL="https://repo1.maven.org/maven2/org/robolectric/android-all/11-robolectric-6757853/android-all-11-robolectric-6757853.jar"
RAW_JAR="${OUT_DIR}/android-all-11.jar"
FILTERED_JAR="${OUT_DIR}/android-all-11-filtered.jar"
BOOT_DEX_JAR="${OUT_DIR}/aosp30-boot.jar"

mkdir -p "${OUT_DIR}"

if [ ! -f "${RAW_JAR}" ] || [ "$(stat -c%s "${RAW_JAR}" 2>/dev/null || echo 0)" -lt 100000000 ]; then
    echo "Downloading AOSP 11 (API 30) android-all JAR..."
    curl -fL --retry 3 -o "${RAW_JAR}.part" "${JAR_URL}"
    mv "${RAW_JAR}.part" "${RAW_JAR}"
fi

D8_BIN="${HOME}/Android/Sdk/build-tools/36.0.0/d8"
if [ ! -x "${D8_BIN}" ]; then
    D8_BIN="$(find "${HOME}/Android/Sdk/build-tools" -maxdepth 2 -name d8 -type f 2>/dev/null | sort -V | tail -n 1 || true)"
fi
if [ -z "${D8_BIN}" ] || [ ! -x "${D8_BIN}" ]; then
    echo "ERROR: Android SDK d8 not found under ${HOME}/Android/Sdk/build-tools" >&2
    exit 1
fi
echo "Using d8: ${D8_BIN}"

if [ ! -f "${BOOT_DEX_JAR}" ] || [ "${RAW_JAR}" -nt "${BOOT_DEX_JAR}" ]; then
    echo "Filtering android-all-11.jar for standard AOSP boot packages..."
    python3 - "${RAW_JAR}" "${FILTERED_JAR}" <<'PY'
import sys, zipfile

src_path, dst_path = sys.argv[1], sys.argv[2]
keep_prefixes = (
    'java/', 'javax/', 'android/', 'com/android/', 'org/json/',
    'org/xml/', 'org/xmlpull/', 'org/w3c/', 'dalvik/', 'libcore/', 'sun/'
)
seen = set()
kept = 0
skipped = 0
with zipfile.ZipFile(src_path, 'r') as zin, zipfile.ZipFile(dst_path, 'w', compression=zipfile.ZIP_STORED) as zout:
    for info in zin.infolist():
        name = info.filename
        if not name.endswith('.class') or name.endswith('module-info.class') or name.endswith('package-info.class'):
            skipped += 1
            continue
        if not name.startswith(keep_prefixes):
            skipped += 1
            continue
        if name in seen:
            skipped += 1
            continue
        seen.add(name)
        zout.writestr(name, zin.read(info))
        kept += 1
print(f"Filtered classes: kept={kept}, skipped={skipped}")
PY

    echo "Compiling AOSP 11 classes to standard unquickened multi-DEX via d8 (--min-api 21)..."
    rm -f "${BOOT_DEX_JAR}.tmp.jar"
    "${D8_BIN}" --min-api 21 --output "${BOOT_DEX_JAR}.tmp.jar" "${FILTERED_JAR}"
    mv "${BOOT_DEX_JAR}.tmp.jar" "${BOOT_DEX_JAR}"
    rm -f "${FILTERED_JAR}"
fi

echo "Verifying ${BOOT_DEX_JAR}..."
python3 - "${BOOT_DEX_JAR}" <<'PY'
import sys, zipfile, struct

W = [1]*256
for op in (0x02,0x05,0x08,0x13,0x15,0x16,0x19,0x1a,0x1c,0x1f,0x20,0x22,0x23,0x29,
           0x2d,0x2e,0x2f,0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x3b,0x3c,0x3d,
           0x44,0x45,0x46,0x47,0x48,0x49,0x4a,0x4b,0x4c,0x4d,0x4e,0x4f,0x50,0x51,
           0x52,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x5b,0x5c,0x5d,0x5e,0x5f,
           0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x6b,0x6c,0x6d,
           0x90,0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f,
           0xa0,0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xab,0xac,0xad,0xae,0xaf,
           0xd0,0xd1,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xdb,0xdc,0xdd,0xde,0xdf,0xe0,0xe1,0xe2):
    W[op] = 2
for op in (0x03,0x06,0x09,0x14,0x17,0x1b,0x24,0x25,0x26,0x2a,0x2b,0x2c,
           0x6e,0x6f,0x70,0x71,0x72,0x74,0x75,0x76,0x77,0x78):
    W[op] = 3
W[0x18] = 5

def uleb(data, o):
    r = s = 0
    while True:
        b = data[o]; o += 1; r |= (b & 0x7f) << s
        if not (b & 0x80): return r, o
        s += 7

need = {
    'Ljava/time/LocalDate;',
    'Ljava/math/BigInteger;',
    'Landroid/util/JsonReader;',
    'Landroid/graphics/drawable/ShapeDrawable;',
    'Landroid/text/StaticLayout;',
    'Lcom/android/okhttp/OkHttpClient;',
}
found = set()
total_cls = 0
total_quick = 0
dex_entries = []

with zipfile.ZipFile(sys.argv[1], 'r') as zf:
    for name in sorted(zf.namelist()):
        if not (name.startswith('classes') and name.endswith('.dex')):
            continue
        data = zf.read(name)
        c_cnt, c_off = struct.unpack_from('<II', data, 96)
        s_cnt, s_off = struct.unpack_from('<II', data, 56)
        t_cnt, t_off = struct.unpack_from('<II', data, 64)
        total_cls += c_cnt
        dex_entries.append((name, len(data), c_cnt))
        # quick type check for key classes
        for n in list(need):
            if n.encode('utf-8') in data:
                # verify exact type descriptor in this dex
                for i in range(c_cnt):
                    ci = struct.unpack_from('<I', data, c_off + i*32)[0]
                    si = struct.unpack_from('<I', data, t_off + ci*4)[0]
                    so = struct.unpack_from('<I', data, s_off + si*4)[0]
                    _, p = uleb(data, so)
                    end = data.index(0, p)
                    if data[p:end].decode('utf-8', 'replace') == n:
                        found.add(n)
                        break
        # verify zero quickened opcodes across all methods
        for i in range(c_cnt):
            cd = struct.unpack_from('<I', data, c_off + i*32 + 24)[0]
            if not cd: continue
            sf, p = uleb(data, cd); inf, p = uleb(data, p); dm, p = uleb(data, p); vm, p = uleb(data, p)
            for _ in range(sf + inf): _, p = uleb(data, p); _, p = uleb(data, p)
            for _ in range(dm + vm):
                _, p = uleb(data, p); _, p = uleb(data, p); co, p = uleb(data, p)
                if not co: continue
                ins_sz = struct.unpack_from('<I', data, co + 12)[0]
                pc = 0
                while pc < ins_sz:
                    w0 = struct.unpack_from('<H', data, co + 16 + pc*2)[0]
                    op = w0 & 0xff
                    if w0 == 0x0100: step = struct.unpack_from('<H', data, co + 16 + (pc+1)*2)[0]*2 + 4
                    elif w0 == 0x0200: step = struct.unpack_from('<H', data, co + 16 + (pc+1)*2)[0]*4 + 2
                    elif w0 == 0x0300:
                        ew = struct.unpack_from('<H', data, co + 16 + (pc+1)*2)[0]
                        sz = struct.unpack_from('<I', data, co + 16 + (pc+2)*2)[0]
                        step = (sz*ew + 1)//2 + 4
                    else:
                        if op >= 0xe3 or op == 0x73:
                            total_quick += 1
                            break
                        step = W[op]
                    pc += step

print(f"DEX entries ({len(dex_entries)}): {dex_entries}")
print(f"Total AOSP 11 classes: {total_cls}, quickened methods: {total_quick}")
print(f"Found key classes ({len(found)}/{len(need)}): {sorted(found)}")
missing = need - found
if missing or total_quick > 0:
    print(f"WARNING missing={sorted(missing)} quick={total_quick}")
    sys.exit(1 if total_quick > 0 else 0)
PY
echo "DONE: ${BOOT_DEX_JAR}"
