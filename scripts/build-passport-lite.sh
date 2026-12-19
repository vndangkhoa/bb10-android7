#!/usr/bin/env bash
# Incremental ARM build using the existing sample APKs and boot jar.
set -euo pipefail
cd "$(dirname "$0")/.."
for asset in dist/{sample-api25-app,bb10-notes-api25}.apk assets/icon.png simulator/aosp30/aosp30-boot.jar; do
    test -s "$asset" || { echo "Missing $asset" >&2; exit 1; }
done
# Keep the optional guest self-test out of the Passport startup path.
desc=$(mktemp --suffix=.xml .passport-XXXXXXXX)
trap 'rm -f "$desc"' EXIT
sed -e 's|<versionNumber>.*</versionNumber>|<versionNumber>0.1.6</versionNumber>|' \
    -e '/libguest_android7.so/d' \
    -e 's|build/qnx/bb10-android7-host|build/passport-arm/bb10-android7-host|' \
    -e '/<\/qnx>/i\    <asset path="simulator/aosp30/aosp30-boot.jar">assets/aosp30-boot.jar</asset>' \
    bar-descriptor.xml > "$desc"
bash scripts/bbndk-run.sh '
set -e
mkdir -p build/passport-arm
ntoarmv7-gcc -std=c99 -D_QNX_SOURCE -DHAVE_ZLIB -Wall -Wextra -Werror -O2 \
    -Wl,-z,stacksize=4194304 \
    src/bionic_loader/{bionic_elf,bionic_shims,bionic_linux_compat,bionic_net_compat}.c \
    src/apk/{apk_reader,axml_parser,axml_layout}.c \
    src/dalvik_art/{dex_parser,art_vm,art_libcore,art_jni,art_net_io,art_graphics}.c \
    src/render/gl_canvas.c src/framework/{android_canvas,android_views,android_inflater,android_framework,android_m5_bridges}.c \
    src/shell/main.c -lscreen -lbps -lEGL -lGLESv2 -lssl -lcrypto -lsocket -lz -lm \
    -o build/passport-arm/bb10-android7-host
blackberry-nativepackager -package build/passport-arm/lite.bar -devMode '"$desc"
python3 - <<'PY'
from pathlib import Path
from zipfile import ZipFile
bar = Path('build/passport-arm/lite.bar')
with ZipFile(bar) as z:
    if (z.read('native/bb10-android7-host') != bar.with_name('bb10-android7-host').read_bytes()
            or 'native/assets/libguest_android7.so' in z.namelist()
            or 'native/assets/aosp30-boot.jar' not in z.namelist()
            or b'Package-Version: 0.1.6' not in z.read('META-INF/MANIFEST.MF')):
        raise SystemExit('Passport BAR verification failed')
bar.replace('dist/bb10-android7-0.1.6.bar')
print('Ready for Sachesi: dist/bb10-android7-0.1.6.bar')
PY
