#!/usr/bin/env bash
set -euo pipefail

# build-screen-bridge.sh - Compile libbb10screen_bridge.so (QNX Screen + Input JNI bridge)

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="$REPO_ROOT/build/aosp7-out"
OBJ="$OUT/obj/screen_bridge"
LIB="$OUT/lib"
STRIP="$OUT/stripped"

mkdir -p "$OBJ" "$LIB" "$STRIP"
ln -sf libscreen.so.1 "$OUT/bb10-egl/libscreen.so"

CXX="$REPO_ROOT/rooted/toolchain/qnx-armv7-clang++.sh"
SRC="$REPO_ROOT/rooted/aosp7"
AOSP="$REPO_ROOT/build/aosp7"
SKIA="$AOSP/external/skia"
COMPAT_INC="$REPO_ROOT/rooted/qnx_compat/include"
COMPAT_HDR="$COMPAT_INC/qnx_aosp_compat.h"

for unit in qnx_screen_bridge qnx_yuv; do
"$CXX" -std=c++14 -fPIC -O3 -mfpu=neon -g -fno-rtti \
    -U__ANDROID__ -D__QNXNTO__=1 -DSK_RELEASE -DNDEBUG \
    -Wno-unused-parameter -Wno-inconsistent-missing-override \
    -I"$COMPAT_INC" -include "$COMPAT_HDR" \
    -I"$AOSP/frameworks/base/libs/hwui" \
    -I"$AOSP/frameworks/base/include" \
    -I"$AOSP/frameworks/native/include" \
    -I"$AOSP/frameworks/minikin/include" \
    -I"$SKIA/include/core" \
    -I"$SKIA/include/config" \
    -I"$SKIA/include/gpu" \
    -I"$SKIA/src/gpu" \
    -I"$SKIA/include/private" \
    -I"$SKIA/include/effects" \
    -I"$SKIA/include/utils" \
    -I"$AOSP/libnativehelper/include/nativehelper" \
    -I"$AOSP/system/core/include" \
    -c "$SRC/$unit.cpp" -o "$OBJ/$unit.o"
done

"$CXX" -shared \
    "$OBJ/qnx_screen_bridge.o" "$OBJ/qnx_yuv.o" \
    -Wl,-soname,libbb10screen_bridge.so \
    -Wl,--enable-new-dtags \
    -Wl,-rpath,'$ORIGIN:/usr/lib:/system/lib' \
    "$OUT/bb10-egl/libEGL.so.1" "$OUT/bb10-egl/libGLESv2.so.1" \
    -L"$OUT/bb10-egl" -L"$LIB" \
    -lhwui -lskia -lscreen -lbps -llog \
    -o "$LIB/libbb10screen_bridge.so"

"$REPO_ROOT/scripts/bbndk-run.sh" 'ntoarmv7-strip -s build/aosp7-out/lib/libbb10screen_bridge.so -o build/aosp7-out/stripped/libbb10screen_bridge.so'

echo "=== readelf NEEDED + UND check ==="
readelf -d "$STRIP/libbb10screen_bridge.so" | grep NEEDED
readelf -Ws "$STRIP/libbb10screen_bridge.so" | grep "NOTYPE  GLOBAL DEFAULT  UND" | head -n 30 || true
ls -lh "$LIB/libbb10screen_bridge.so" "$STRIP/libbb10screen_bridge.so"
