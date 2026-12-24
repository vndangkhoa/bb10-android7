#!/usr/bin/env bash
set -euo pipefail

# build-apphost.sh - Build libbb10_apphost.so (app_main.cpp as a shared library + JNI host controls)

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
AOSP="$REPO_ROOT/build/aosp7"
OUT="$REPO_ROOT/build/aosp7-out"
OBJ="$OUT/obj/apphost"
LIB="$OUT/lib"
STRIP="$OUT/stripped"
NINJA="$OUT/app-process.ninja"

if [ ! -f "$NINJA" ]; then
    echo "ERROR: Missing $NINJA. Run ./rooted/aosp7/build-app-process.sh first." >&2
    exit 1
fi

mkdir -p "$OBJ" "$LIB" "$STRIP"

APP_MAIN_OBJ="$OUT/obj/app-process/app_process/app_main_cpp.o"
APP_MAIN_SRC="$AOSP/frameworks/base/cmds/app_process/app_main.cpp"
CMD_LINE=$(ninja -f "$NINJA" -t commands "$APP_MAIN_OBJ" | tail -n 1)

# Replace "-c ... -o ..." with custom output paths
BASE_CMD="${CMD_LINE% -c *}"

echo "=== Compiling app_main_lib.o (-Dmain=bb10_apphost_main) ==="
eval "$BASE_CMD -Dmain=bb10_apphost_main -c '$APP_MAIN_SRC' -o '$OBJ/app_main_lib.o'"

echo "=== Compiling bb10_apphost.o ==="
eval "$BASE_CMD -c '$REPO_ROOT/rooted/aosp7/bb10_apphost.cpp' -o '$OBJ/bb10_apphost.o'"

SIGCHAIN_OBJ="$OUT/obj/app-process/app_process/sigchain_cc.o"
if [ ! -f "$SIGCHAIN_OBJ" ]; then
    echo "=== Compiling sigchain.o ==="
    SIGCHAIN_OBJ="$OBJ/sigchain.o"
    eval "$BASE_CMD -I'$AOSP/art/sigchainlib' -c '$AOSP/art/sigchainlib/sigchain.cc' -o '$SIGCHAIN_OBJ'"
fi

CXX_WRAPPER="$REPO_ROOT/rooted/toolchain/qnx-armv7-clang++.sh"
RPATH_SO='-Wl,--enable-new-dtags -Wl,-rpath,$ORIGIN:/system/lib:/usr/lib'

echo "=== Linking libbb10_apphost.so ==="
"$CXX_WRAPPER" -shared "$OBJ/app_main_lib.o" "$OBJ/bb10_apphost.o" "$SIGCHAIN_OBJ" \
    -Wl,-soname,libbb10_apphost.so $RPATH_SO \
    -L"$LIB" -landroid_runtime -lart -lbinder -lutils -lcutils -lbase -llog -lnativehelper -lbionic \
    "$LIB/libqnx_aosp_compat.a" \
    -o "$LIB/libbb10_apphost.so"

"$REPO_ROOT/scripts/bbndk-run.sh" 'ntoarmv7-strip -s build/aosp7-out/lib/libbb10_apphost.so -o build/aosp7-out/stripped/libbb10_apphost.so'

echo "=== Verifying exported symbols in libbb10_apphost.so ==="
"$REPO_ROOT/scripts/bbndk-run.sh" 'ntoarmv7-nm -D --defined-only build/aosp7-out/stripped/libbb10_apphost.so | grep -E "bb10_apphost|Aosp7ApkLauncher|SignalChain"'
ls -l "$LIB/libbb10_apphost.so" "$STRIP/libbb10_apphost.so"
