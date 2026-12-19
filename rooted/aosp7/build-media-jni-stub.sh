#!/usr/bin/env bash
set -euo pipefail

# build-media-jni-stub.sh - Compile libmedia_jni.so with static FFmpeg decoders for QNX ARMv7

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="$REPO_ROOT/build/aosp7-out"
OBJ="$OUT/obj/media_jni_stub"
LIB="$OUT/lib"
STRIP="$OUT/stripped"
FF="$OUT/ffmpeg-qnx"

for a in libavcodec.a libswresample.a libavutil.a; do
    if [ ! -f "$FF/lib/$a" ]; then
        echo "ERROR: Missing $FF/lib/$a — run bash rooted/aosp7/build-ffmpeg-qnx.sh first" >&2
        exit 1
    fi
done

mkdir -p "$OBJ" "$LIB" "$STRIP"

CXX="$REPO_ROOT/rooted/toolchain/qnx-armv7-clang++.sh"
SRC="$REPO_ROOT/rooted/aosp7/qnx_media_jni_stub.cpp"

"$CXX" -std=c++14 -fPIC -O3 -mfpu=neon -g \
    -D__QNXNTO__=1 \
    -I"$REPO_ROOT/build/aosp7/libnativehelper/include/nativehelper" \
    -I"$FF/include" \
    -c "$SRC" -o "$OBJ/qnx_media_jni_stub.o"

"$CXX" -shared \
    "$OBJ/qnx_media_jni_stub.o" \
    "$FF/lib/libavcodec.a" \
    "$FF/lib/libswresample.a" \
    "$FF/lib/libavutil.a" \
    -Wl,-soname,libmedia_jni.so \
    -Wl,--enable-new-dtags \
    -Wl,-rpath,'$ORIGIN:/usr/lib:/system/lib' \
    -L"$LIB" -lbionic -liconv -lz -lm \
    -o "$LIB/libmedia_jni.so"

"$REPO_ROOT/scripts/bbndk-run.sh" 'ntoarmv7-strip -s build/aosp7-out/lib/libmedia_jni.so -o build/aosp7-out/stripped/libmedia_jni.so'

echo "=== readelf NEEDED + JNI_OnLoad + UND check ==="
readelf -d "$STRIP/libmedia_jni.so" | grep NEEDED || true
readelf -Ws "$STRIP/libmedia_jni.so" | grep JNI_OnLoad
readelf -Ws "$STRIP/libmedia_jni.so" | grep "NOTYPE  GLOBAL DEFAULT  UND" | head -n 30 || true
ls -lh "$LIB/libmedia_jni.so" "$STRIP/libmedia_jni.so"
