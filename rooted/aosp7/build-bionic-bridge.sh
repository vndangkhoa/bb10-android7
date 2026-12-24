#!/usr/bin/env bash
set -euo pipefail

# build-bionic-bridge.sh - Compile libbb10_bionic_bridge.so (ART NativeBridge -> Bionic ELF32 ARMv7 loader)

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP="$REPO_ROOT/build/aosp7"
OUT="$REPO_ROOT/build/aosp7-out"
OBJ="$OUT/obj/bionic_bridge"
LIB="$OUT/lib"
STRIP="$OUT/stripped"
DEPLOY_LIB="$OUT/deploy-lib"

mkdir -p "$OBJ" "$LIB" "$STRIP" "$DEPLOY_LIB"

CC="$REPO_ROOT/rooted/toolchain/qnx-armv7-clang.sh"
CXX="$REPO_ROOT/rooted/toolchain/qnx-armv7-clang++.sh"
COMPAT_INC="$REPO_ROOT/rooted/qnx_compat/include"
COMPAT_HDR="$COMPAT_INC/qnx_aosp_compat.h"

for req in "$LIB/libandroid_runtime.so" "$LIB/libskia.so" "$LIB/libandroidfw.so" "$LIB/libutils.so" "$LIB/liblog.so"; do
    if [ ! -f "$req" ]; then
        echo "ERROR: Missing $req" >&2
        exit 1
    fi
done

echo "=== Compiling Bionic loader C sources for QNX ARMv7 ==="
CFLAGS=(
    -std=c99 -fPIC -O2 -g -Wno-pragma-pack
    -D__QNXNTO__=1 -D_QNX_SOURCE=1 -DHAVE_ZLIB=1
    -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers
    -I"$REPO_ROOT/src/bionic_loader"
    -I"$AOSP/external/zlib"
)
"$CC" "${CFLAGS[@]}" -c "$REPO_ROOT/src/bionic_loader/bb_safe_printf.c" -o "$OBJ/bb_safe_printf.o"
"$CC" "${CFLAGS[@]}" -c "$REPO_ROOT/src/bionic_loader/bionic_elf.c" -o "$OBJ/bionic_elf.o"
"$CC" "${CFLAGS[@]}" -c "$REPO_ROOT/src/bionic_loader/bionic_shims.c" -o "$OBJ/bionic_shims.o"
"$CC" "${CFLAGS[@]}" -c "$REPO_ROOT/src/bionic_loader/bionic_linux_compat.c" -o "$OBJ/bionic_linux_compat.o"
"$CC" "${CFLAGS[@]}" -c "$REPO_ROOT/src/bionic_loader/bionic_net_compat.c" -o "$OBJ/bionic_net_compat.o"

echo "=== Compiling AOSP AssetManager NDK & NativeBridge C++ sources ==="
CXXFLAGS=(
    -std=gnu++14 -fPIC -O2 -g -Wno-pragma-pack
    -DANDROID -DNDEBUG -D__QNXNTO__=1 -D_GNU_SOURCE
    -Wno-unused-parameter -Wno-sign-compare -Wno-missing-field-initializers
    -Wno-non-virtual-dtor -Wno-inconsistent-missing-override
    -I"$COMPAT_INC" -include "$COMPAT_HDR"
    -I"$REPO_ROOT/src/bionic_loader"
    -I"$AOSP/frameworks/base/include"
    -I"$AOSP/frameworks/base/native/include"
    -I"$AOSP/frameworks/native/include"
    -I"$AOSP/system/core/include"
    -I"$AOSP/libnativehelper/include"
    -I"$AOSP/libnativehelper/include/nativehelper"
)
"$CXX" "${CXXFLAGS[@]}" -c "$AOSP/frameworks/base/native/android/asset_manager.cpp" -o "$OBJ/asset_manager.o"
"$CXX" "${CXXFLAGS[@]}" -c "$REPO_ROOT/rooted/aosp7/bb10_bionic_bridge.cpp" -o "$OBJ/bb10_bionic_bridge.o"

# Use the same pixel lock/refcount implementation as AOSP libjnigraphics.
"$CXX" "${CXXFLAGS[@]}" -DSK_RELEASE -DNDEBUG -DHWUI_NEW_OPS=1 \
    -I"$AOSP/frameworks/base/core/jni/android/graphics" \
    -I"$AOSP/frameworks/base/libs/hwui" -I"$AOSP/frameworks/native/opengl/include" \
    -I"$AOSP/external/skia/include/"{core,config,private,utils,android,effects,gpu,codec,images,ports} \
    -I"$AOSP/external/skia/src/core" \
    -c "$AOSP/frameworks/base/native/graphics/jni/bitmap.cpp" -o "$OBJ/bitmap.o"

"$CXX" "${CXXFLAGS[@]}" -I"$AOSP/frameworks/native/include" \
    -c "$AOSP/frameworks/base/native/android/looper.cpp" -o "$OBJ/alooper.o"

echo "=== Linking libbb10_bionic_bridge.so ==="
"$CXX" -shared \
    "$OBJ/bb_safe_printf.o" \
    "$OBJ/bionic_elf.o" \
    "$OBJ/bionic_shims.o" \
    "$OBJ/bionic_linux_compat.o" \
    "$OBJ/bionic_net_compat.o" \
    "$OBJ/alooper.o" "$OBJ/bitmap.o" "$OBJ/asset_manager.o" \
    "$OBJ/bb10_bionic_bridge.o" \
    -Wl,-soname,libbb10_bionic_bridge.so \
    -Wl,--enable-new-dtags \
    -Wl,-rpath,'$ORIGIN:/system/lib:/usr/lib' \
    -L"$LIB" \
    -landroid_runtime -lskia -landroidfw -lutils -llog -lz -lsocket -lm \
    -o "$LIB/libbb10_bionic_bridge.so"

"$REPO_ROOT/scripts/bbndk-run.sh" \
    'ntoarmv7-strip -s build/aosp7-out/lib/libbb10_bionic_bridge.so -o build/aosp7-out/deploy-lib/libbb10_bionic_bridge.so'
cp -f "$DEPLOY_LIB/libbb10_bionic_bridge.so" "$STRIP/libbb10_bionic_bridge.so"

echo "=== readelf NEEDED + NativeBridgeItf + UND check ==="
readelf -d "$DEPLOY_LIB/libbb10_bionic_bridge.so" | grep NEEDED
readelf -Ws "$LIB/libbb10_bionic_bridge.so" | grep NativeBridgeItf
readelf -Ws "$DEPLOY_LIB/libbb10_bionic_bridge.so" | grep "NOTYPE  GLOBAL DEFAULT  UND" | head -n 30 || true
ls -lh "$LIB/libbb10_bionic_bridge.so" "$DEPLOY_LIB/libbb10_bionic_bridge.so"
