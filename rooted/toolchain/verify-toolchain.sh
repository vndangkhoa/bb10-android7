#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

echo "=== Verifying QNX BBNDK Toolchain for Rooted BB10 Targets ==="
"$REPO_ROOT/scripts/bbndk-run.sh" '
set -e
QNX_LIB="$QNX_TARGET/armle-v7/usr/lib"
for tool in ntoarmv7-gcc ntoarmv7-g++ ntoarmv7-readelf ntox86-gcc ntox86-readelf; do
    path=$(command -v "$tool")
    echo "TOOL $tool -> $path"
done
echo "ARMv7 GCC version: $(ntoarmv7-gcc --version | head -n 1)"
echo "ARMv7 G++ version: $(ntoarmv7-g++ --version | head -n 1)"
echo "QNX Target: $QNX_TARGET"
for lib in libscreen.so libbps.so libEGL.so libGLESv2.so libc.so libm.so libssl.so libcrypto.so; do
    if ls "$QNX_LIB/$lib"* >/dev/null 2>&1 || ls "$QNX_TARGET/armle-v7/lib/$lib"* >/dev/null 2>&1; then
        echo "LIB_OK $lib"
    else
        echo "LIB_MISSING $lib" >&2
        exit 1
    fi
done
echo "PASS: QNX ARMv7 & x86 rooted bring-up toolchain verified."
'
