#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

if [ -n "${ANDROID_NDK_HOME:-}" ]; then
    ANDROID_NDK="$ANDROID_NDK_HOME"
elif [ -d "/config/Android/Sdk/ndk/22.1.7171670" ]; then
    ANDROID_NDK="/config/Android/Sdk/ndk/22.1.7171670"
else
    ANDROID_NDK="$HOME/Android/Sdk/ndk/22.1.7171670"
fi
export ANDROID_NDK_HOME="$ANDROID_NDK"

ANDROID_CC="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/armv7a-linux-androideabi24-clang"
ANDROID_X86_CC="$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/i686-linux-android24-clang"

if [ ! -x "$ANDROID_CC" ] || [ ! -x "$ANDROID_X86_CC" ]; then
    echo "ERROR: Android NDK API 24 clang not found under $ANDROID_NDK" >&2
    exit 1
fi

mkdir -p build/qnx build/qnx-x86 build/m2b_arm build/m2b_x86 dist assets

echo "[1/6] Generating Passport icon..."
python3 scripts/generate-icon.py

echo "[2/6] Building Android 7 (API 24) armeabi-v7a & x86 guest & multi-DSO libraries..."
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

"$ANDROID_CC" \
    -shared -fPIC -O2 -Wall -Wextra \
    -Wl,-soname,libdep_math.so \
    tests/android_guest_so/dep_math.c \
    -lm \
    -o build/m2b_arm/libdep_math.so

"$ANDROID_CC" \
    -shared -fPIC -O2 -Wall -Wextra \
    -Wl,-soname,libdep_app.so \
    tests/android_guest_so/dep_app.c \
    -Lbuild/m2b_arm -ldep_math -llog -ldl -lm \
    -o build/m2b_arm/libdep_app.so

"$ANDROID_X86_CC" \
    -shared -fPIC -O2 -Wall -Wextra \
    -Wl,-soname,libdep_math.so \
    tests/android_guest_so/dep_math.c \
    -lm \
    -o build/m2b_x86/libdep_math.so

"$ANDROID_X86_CC" \
    -shared -fPIC -O2 -Wall -Wextra \
    -Wl,-soname,libdep_app.so \
    tests/android_guest_so/dep_app.c \
    -Lbuild/m2b_x86 -ldep_math -llog -ldl -lm \
    -o build/m2b_x86/libdep_app.so

echo "[3/6] Building sample Android 7.1.2 (API 25) APKs..."
python3 scripts/build-sample-apk.py

echo "[4/6] Building & running ALL host unit tests (M2a, M2b, M3, M4/M5)..."
BIONIC_SRCS=(
    src/bionic_loader/bionic_elf.c
    src/bionic_loader/bionic_shims.c
    src/bionic_loader/bionic_linux_compat.c
    src/bionic_loader/bionic_net_compat.c
)
APK_ART_SRCS=(
    src/apk/apk_reader.c
    src/apk/axml_parser.c
    src/apk/axml_layout.c
    src/dalvik_art/dex_parser.c
    src/dalvik_art/art_vm.c
    src/dalvik_art/art_libcore.c
    src/dalvik_art/art_jni.c
    src/dalvik_art/art_net_io.c
    src/dalvik_art/art_graphics.c
)
FRAMEWORK_SRCS=(
    src/render/gl_canvas.c
    src/framework/android_canvas.c
    src/framework/android_views.c
    src/framework/android_inflater.c
    src/framework/android_framework.c
    src/framework/android_m5_bridges.c
)

gcc -std=c99 -DHAVE_ZLIB -Wall -Wextra -O2 \
    "${BIONIC_SRCS[@]}" \
    tests/host_elf_test.c \
    -lz -lpthread -lm \
    -o build/host_elf_test
./build/host_elf_test dist/libguest_android7.so
./build/host_elf_test dist/libguest_android7_x86.so

gcc -std=c99 -DHAVE_ZLIB -Wall -Wextra -O2 \
    "${BIONIC_SRCS[@]}" \
    tests/test_m2b_loader.c \
    -lz -lpthread -lm \
    -o build/test_m2b_loader
./build/test_m2b_loader build/m2b_arm
./build/test_m2b_loader build/m2b_x86

gcc -std=c99 -DHAVE_ZLIB -Wall -Wextra -Werror -O2 \
    "${BIONIC_SRCS[@]}" \
    "${APK_ART_SRCS[@]}" \
    tests/test_apk_art.c \
    -lssl -lcrypto -lz -lpthread -lm \
    -o build/test_apk_art
./build/test_apk_art dist/sample-api25-app.apk dist/bb10-notes-api25.apk

gcc -std=c99 -DHAVE_ZLIB -DBB10_HEADLESS_TEST -Wall -Wextra -Werror -O2 \
    "${BIONIC_SRCS[@]}" \
    "${APK_ART_SRCS[@]}" \
    "${FRAMEWORK_SRCS[@]}" \
    tests/test_framework_ui.c \
    -lssl -lcrypto -lz -lpthread -lm \
    -o build/test_framework_ui
./build/test_framework_ui

echo "[5/6] Cross-compiling QNX ARMv7 & x86 binaries inside BB10 NDK container..."
./scripts/bbndk-run.sh '
set -e
mkdir -p build/qnx build/qnx-x86 dist

BIONIC_SRCS="src/bionic_loader/bionic_elf.c src/bionic_loader/bionic_shims.c src/bionic_loader/bionic_linux_compat.c src/bionic_loader/bionic_net_compat.c"
APK_ART_SRCS="src/apk/apk_reader.c src/apk/axml_parser.c src/apk/axml_layout.c src/dalvik_art/dex_parser.c src/dalvik_art/art_vm.c src/dalvik_art/art_libcore.c src/dalvik_art/art_jni.c src/dalvik_art/art_net_io.c src/dalvik_art/art_graphics.c"
FRAMEWORK_SRCS="src/render/gl_canvas.c src/framework/android_canvas.c src/framework/android_views.c src/framework/android_inflater.c src/framework/android_framework.c src/framework/android_m5_bridges.c"

ntoarmv7-gcc -std=c99 -D_QNX_SOURCE -DHAVE_ZLIB -Wall -Wextra -Werror -O2 \
    $BIONIC_SRCS \
    src/bionic_loader/bionic_loader_cli.c \
    -lz -lm -o build/qnx/bionic_loader_test

ntoarmv7-gcc -std=c99 -D_QNX_SOURCE -DHAVE_ZLIB -Wall -Wextra -Werror -O2 \
    -Wl,-z,stacksize=4194304 \
    $BIONIC_SRCS \
    $APK_ART_SRCS \
    $FRAMEWORK_SRCS \
    src/shell/main.c \
    -lscreen -lbps -lEGL -lGLESv2 -lssl -lcrypto -lsocket -lz -lm \
    -o build/qnx/bb10-android7-host

ntox86-gcc -std=c99 -D_QNX_SOURCE -DHAVE_ZLIB -Wall -Wextra -Werror -O2 \
    -Wl,-z,stacksize=4194304 \
    $BIONIC_SRCS \
    $APK_ART_SRCS \
    $FRAMEWORK_SRCS \
    src/shell/main.c \
    -lscreen -lbps -lEGL -lGLESv2 -lssl -lcrypto -lsocket -lz -lm \
    -o build/qnx-x86/bb10-android7-host

cp build/qnx/bionic_loader_test dist/bionic_loader_test
cp build/qnx/bb10-android7-host dist/bb10-android7-host
cp build/qnx-x86/bb10-android7-host dist/bb10-android7-host-x86
'

echo "[6/6] Packaging BB10 Passport (ARMv7) & Simulator (x86) .bar packages (devMode)..."
./scripts/bbndk-run.sh '
set -e
cleanup_desc() { rm -f .bar-descriptor-tmp.xml .bar-descriptor-x86-tmp.xml; }
trap cleanup_desc EXIT
DESC_ARM=bar-descriptor.xml
DESC_X86=bar-descriptor-x86.xml
if [ -f simulator/aosp30/aosp30-boot.jar ]; then
    sed "s|</qnx>|    <asset path=\"simulator/aosp30/aosp30-boot.jar\">assets/aosp30-boot.jar</asset>\n</qnx>|" bar-descriptor.xml > .bar-descriptor-tmp.xml
    sed "s|</qnx>|    <asset path=\"simulator/aosp30/aosp30-boot.jar\">assets/aosp30-boot.jar</asset>\n</qnx>|" bar-descriptor-x86.xml > .bar-descriptor-x86-tmp.xml
    DESC_ARM=.bar-descriptor-tmp.xml
    DESC_X86=.bar-descriptor-x86-tmp.xml
fi
blackberry-nativepackager -package dist/bb10-android7-m1.bar -devMode "$DESC_ARM"
blackberry-nativepackager -package dist/bb10-android7-m1-x86.bar -devMode "$DESC_X86"
cp dist/bb10-android7-m1.bar dist/bb10-android7.bar
'

echo "=== Build Complete ==="
ls -lh dist/
