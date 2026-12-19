#!/usr/bin/env bash
set -euo pipefail

# build-dex2oat.sh - Cross-compile AOSP 7.1.2 dex2oat as libdex2oat.so for BB10 QNX ARMv7.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP="$REPO_ROOT/build/aosp7"
OUT="$REPO_ROOT/build/aosp7-out"
OBJ="$OUT/obj/dex2oat"
LIB="$OUT/lib"
STRIP="$OUT/stripped"

CXX_WRAPPER="$REPO_ROOT/rooted/toolchain/qnx-armv7-clang++.sh"
COMPAT_INC="$REPO_ROOT/rooted/qnx_compat/include"
COMPAT_HDR="$COMPAT_INC/qnx_aosp_compat.h"

for req in libart.so libart-compiler.so libqnx_aosp_compat.a libcutils.so liblog.so libbase.so libutils.so libziparchive.so libnativehelper.so libz.so libbionic.so; do
    if [ ! -f "$LIB/$req" ]; then
        echo "ERROR: Missing $LIB/$req" >&2
        exit 1
    fi
done

mkdir -p "$OBJ" "$LIB" "$STRIP"

ART_INC=(
    "-I$COMPAT_INC"
    "-I$AOSP/art/dex2oat"
    "-I$AOSP/art/compiler"
    "-I$AOSP/art/runtime"
    "-I$AOSP/art"
    "-I$AOSP/art/disassembler"
    "-I$AOSP/art/cmdline"
    "-I$AOSP/art/sigchainlib"
    "-I$OUT/gen/art"
    "-I$OUT/gen/art-compiler"
    "-I$AOSP/external/lz4/lib"
    "-I$AOSP/system/core/include"
    "-I$AOSP/system/core/base/include"
    "-I$AOSP/system/core/libnativebridge/include"
    "-I$AOSP/system/core/libnativeloader/include"
    "-I$AOSP/system/core/libziparchive/include"
    "-I$AOSP/libnativehelper/include"
    "-I$AOSP/libnativehelper/include/nativehelper"
    "-I$AOSP/libcore/include"
)

ART_DEFS=(
    -DNDEBUG
    -U__ANDROID__
    -DBUILDING_LIBART=1
    -DBB10_DEX2OAT_SHARED=1
    -DART_DEFAULT_GC_TYPE_IS_CMS=1
    -DIMT_SIZE=64
    -DART_STACK_OVERFLOW_GAP_arm=8192
    -DART_BASE_ADDRESS=0x70000000
    '-DART_DEFAULT_INSTRUCTION_SET_FEATURES="default"'
    -DART_FRAME_SIZE_LIMIT=1736
    -DART_BASE_ADDRESS_MIN_DELTA=-0x1000000
    -DART_BASE_ADDRESS_MAX_DELTA=0x1000000
    -DART_ENABLE_CODEGEN_arm=1
    -fno-rtti
    -fPIC
    -O2
    -g
    -fno-strict-aliasing
    -Wno-unused-parameter
    -Wno-sign-compare
    -Wno-deprecated-declarations
    -Wno-missing-field-initializers
    -Wno-shadow
    -Wno-unused-variable
    -Wno-unused-function
    -Wno-inconsistent-missing-override
    -Wno-pragma-pack
    -Wno-dtor-typedef
    "-include" "$COMPAT_HDR"
)

"$CXX_WRAPPER" -std=c++14 "${ART_DEFS[@]}" "${ART_INC[@]}" \
    -c "$AOSP/art/dex2oat/dex2oat.cc" -o "$OBJ/dex2oat.o"

RPATH_SO='-Wl,--enable-new-dtags -Wl,-rpath,$ORIGIN:/system/lib:/usr/lib'
"$CXX_WRAPPER" -shared "$OBJ/dex2oat.o" \
    -Wl,-soname,libdex2oat.so $RPATH_SO \
    -L"$LIB" -lart-compiler -lart -lcutils -llog -lbase -lutils \
    -lziparchive -lnativehelper -lz -lbionic -lsocket \
    "$OUT/obj/art/liblz4.a" "$LIB/libqnx_aosp_compat.a" -lm \
    -o "$LIB/libdex2oat.so"

"$REPO_ROOT/scripts/bbndk-run.sh" 'ntoarmv7-strip -s build/aosp7-out/lib/libdex2oat.so -o build/aosp7-out/stripped/libdex2oat.so'
"$REPO_ROOT/scripts/bbndk-run.sh" 'ntoarmv7-readelf -d build/aosp7-out/stripped/libdex2oat.so | grep NEEDED; ntoarmv7-nm -D build/aosp7-out/stripped/libdex2oat.so | grep bb10_dex2oat_main; ntoarmv7-nm -D -u build/aosp7-out/stripped/libdex2oat.so | head -n 40'
ls -l "$LIB/libdex2oat.so" "$STRIP/libdex2oat.so"
