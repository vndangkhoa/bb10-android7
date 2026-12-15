#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

ANDROID_NDK="${ANDROID_NDK_HOME:-/config/Android/Sdk/ndk/22.1.7171670}"
ANDROID_CC="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/armv7a-linux-androideabi24-clang"
ANDROID_X86_CC="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/i686-linux-android24-clang"

if [ ! -x "$ANDROID_CC" ] || [ ! -x "$ANDROID_X86_CC" ]; then
    echo "ERROR: Android NDK API 24 clang not found under $ANDROID_NDK" >&2
    exit 1
fi

mkdir -p build/qnx build/qnx-x86 dist assets

echo "[1/5] Generating Passport icon..."
python3 scripts/generate-icon.py

echo "[2/5] Building Android 7 (API 24) armeabi-v7a & x86 guest libraries..."
"$ANDROID_CC" \
    -shared -fPIC -O2 -Wall -Wextra \
    tests/android_guest_so/guest_android7.c \
    -llog -lm \
    -o dist/libguest_android7.so

"$ANDROID_X86_CC" \
    -shared -fPIC -O2 -Wall -Wextra \
    tests/android_guest_so/guest_android7.c \
    -llog -lm \
    -o dist/libguest_android7_x86.so

echo "[3/5] Building & running host x86_64 ELF/shim verification tests..."
gcc -std=c99 -Wall -Wextra -O2 \
    src/bionic_loader/bionic_elf.c \
    src/bionic_loader/bionic_shims.c \
    tests/host_elf_test.c \
    -o build/host_elf_test
./build/host_elf_test dist/libguest_android7.so
./build/host_elf_test dist/libguest_android7_x86.so

echo "[4/5] Cross-compiling QNX ARMv7 & x86 binaries inside BB10 NDK container..."
./scripts/bbndk-run.sh '
set -e
mkdir -p build/qnx build/qnx-x86 dist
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

ntox86-gcc -std=c99 -D_QNX_SOURCE -Wall -Wextra -O2 \
    src/bionic_loader/bionic_elf.c \
    src/bionic_loader/bionic_shims.c \
    src/shell/main.c \
    -lscreen -lbps -lEGL -lGLESv2 -lm \
    -o build/qnx-x86/bb10-android7-host

cp build/qnx/bionic_loader_test dist/bionic_loader_test
cp build/qnx/bb10-android7-host dist/bb10-android7-host
cp build/qnx-x86/bb10-android7-host dist/bb10-android7-host-x86
'

echo "[5/5] Packaging BB10 Passport (ARMv7) & Simulator (x86) .bar packages (devMode)..."
./scripts/bbndk-run.sh '
set -e
blackberry-nativepackager -package dist/bb10-android7-m1.bar -devMode bar-descriptor.xml
blackberry-nativepackager -package dist/bb10-android7-m1-x86.bar -devMode bar-descriptor-x86.xml
'

echo "=== Build Complete ==="
ls -lh dist/
