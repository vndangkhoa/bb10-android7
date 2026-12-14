#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

ANDROID_NDK="${ANDROID_NDK_HOME:-/config/Android/Sdk/ndk/22.1.7171670}"
ANDROID_CC="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/armv7a-linux-androideabi24-clang"

if [ ! -x "$ANDROID_CC" ]; then
    echo "ERROR: Android NDK API 24 clang not found at $ANDROID_CC" >&2
    exit 1
fi

mkdir -p build/qnx dist assets

echo "[1/5] Generating Passport icon..."
python3 scripts/generate-icon.py

echo "[2/5] Building Android 7 (API 24) armeabi-v7a guest library..."
"$ANDROID_CC" \
    -shared -fPIC -O2 -Wall -Wextra \
    tests/android_guest_so/guest_android7.c \
    -llog -lm \
    -o dist/libguest_android7.so

echo "[3/5] Building & running host x86_64 ELF/shim verification test..."
gcc -std=c99 -Wall -Wextra -O2 \
    src/bionic_loader/bionic_elf.c \
    src/bionic_loader/bionic_shims.c \
    tests/host_elf_test.c \
    -o build/host_elf_test
./build/host_elf_test dist/libguest_android7.so

echo "[4/5] Cross-compiling QNX ARMv7 binaries inside BB10 NDK container..."
./scripts/bbndk-run.sh '
set -e
mkdir -p build/qnx dist
ntoarmv7-gcc -std=c99 -D_QNX_SOURCE -Wall -Wextra -O2 \
    src/bionic_loader/bionic_elf.c \
    src/bionic_loader/bionic_shims.c \
    src/bionic_loader/bionic_loader_cli.c \
    -lm -o build/qnx/bionic_loader_test

ntoarmv7-gcc -std=c99 -D_QNX_SOURCE -Wall -Wextra -O2 \
    src/bionic_loader/bionic_elf.c \
    src/bionic_loader/bionic_shims.c \
    src/shell/main.c \
    -lscreen -lbps -lEGL -lGLESv2 -lm \
    -o build/qnx/bb10-android7-host

cp build/qnx/bionic_loader_test dist/bionic_loader_test
cp build/qnx/bb10-android7-host dist/bb10-android7-host
'

echo "[5/5] Packaging BB10 Passport .bar (devMode)..."
./scripts/bbndk-run.sh '
set -e
blackberry-nativepackager -package dist/bb10-android7-m1.bar -devMode bar-descriptor.xml
'

echo "=== Build Complete ==="
ls -lh dist/
