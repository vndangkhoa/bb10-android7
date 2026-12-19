#!/usr/bin/env bash
set -euo pipefail

# build-ffmpeg-qnx.sh - Cross-compile minimal static FFmpeg 6.1.2 (decoders + swscale + swresample) for QNX ARMv7.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="$REPO_ROOT/build/aosp7-out"
SRC_DIR="$OUT/src"
OBJ_DIR="$OUT/obj/ffmpeg-qnx"
PREFIX="$OUT/ffmpeg-qnx"

TARBALL="$SRC_DIR/ffmpeg-6.1.2.tar.xz"
FF_SRC="$SRC_DIR/ffmpeg-6.1.2"
URL="https://ffmpeg.org/releases/ffmpeg-6.1.2.tar.xz"

if [ -f "$PREFIX/lib/libavcodec.a" ] && [ -f "$PREFIX/lib/libswscale.a" ] && \
   [ -f "$PREFIX/lib/libswresample.a" ] && [ -f "$PREFIX/lib/libavutil.a" ]; then
    echo "[skip] Static FFmpeg libraries already built in $PREFIX/lib"
    ls -lh "$PREFIX/lib/"*.a
    exit 0
fi

mkdir -p "$SRC_DIR" "$OBJ_DIR" "$PREFIX"

if [ ! -f "$TARBALL" ]; then
    echo "=== Downloading FFmpeg 6.1.2 ==="
    curl -fsSL "$URL" -o "$TARBALL.tmp"
    mv "$TARBALL.tmp" "$TARBALL"
fi

if [ ! -d "$FF_SRC" ]; then
    echo "=== Extracting FFmpeg 6.1.2 ==="
    tar -xf "$TARBALL" -C "$SRC_DIR"
fi

CC_BIN="$REPO_ROOT/rooted/toolchain/qnx-armv7-clang.sh"
CXX_BIN="$REPO_ROOT/rooted/toolchain/qnx-armv7-clang++.sh"
AR_BIN="$REPO_ROOT/rooted/toolchain/qnx-armv7-ar.sh"
NM_BIN="/home/khoavo/.local/share/swiftly/bin/llvm-nm"
RANLIB_BIN="/home/khoavo/.local/share/swiftly/bin/llvm-ranlib"

[ -x "$NM_BIN" ] || NM_BIN="$(command -v nm)"
[ -x "$RANLIB_BIN" ] || RANLIB_BIN="$(command -v ranlib || echo true)"

# Trigger sysroot creation if not already prepared
"$CC_BIN" --version >/dev/null 2>&1 || true

# bbndk-run.sh mounts $REPO_ROOT as /work; keep TMPDIR inside $OUT so Docker sees configure temp files
export TMPDIR="$OUT/tmp/ffmpeg"
mkdir -p "$TMPDIR"

cd "$OBJ_DIR"

echo "=== Configuring FFmpeg 6.1.2 for QNX ARMv7 ==="
"$FF_SRC/configure" \
    --prefix="$PREFIX" \
    --target-os=qnx \
    --arch=arm \
    --cpu=cortex-a15 \
    --enable-cross-compile \
    --cc="$CC_BIN" \
    --cxx="$CXX_BIN" \
    --as="$CC_BIN" \
    --ar="$AR_BIN" \
    --nm="$NM_BIN" \
    --ranlib="$RANLIB_BIN" \
    --strip=true \
    --enable-static \
    --disable-shared \
    --enable-pic \
    --enable-asm \
    --enable-neon \
    --enable-vfp \
    --disable-programs \
    --disable-doc \
    --disable-network \
    --disable-avdevice \
    --disable-avformat \
    --disable-avfilter \
    --disable-postproc \
    --disable-everything \
    --enable-swscale \
    --enable-swresample \
    --enable-decoder=h264,aac,aac_latm,mp3,opus,vp8,vp9,mpeg4 \
    --enable-parser=h264,aac,aac_latm,mpegaudio,opus,vp8,vp9 \
    --enable-bsf=h264_mp4toannexb \
    --extra-cflags="-D__QNXNTO__=1 -Dmax_align_t=double -O3 -mfpu=neon -fPIC"

echo "=== Building FFmpeg 6.1.2 (-j$(nproc)) ==="
make -j"$(nproc)"
make install

echo "=== Installed static FFmpeg libraries ==="
ls -lh "$PREFIX/lib/"*.a
