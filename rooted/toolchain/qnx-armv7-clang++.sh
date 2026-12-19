#!/usr/bin/env bash
set -euo pipefail

# qnx-armv7-clang++.sh - Compile C/C++14/asm with host Clang 21 targeting BB10 QNX ARMv7,
# and link executables (-pie) or shared libraries (-shared) via BBNDK ntoarmv7-g++-4.8.3.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
CLANGXX="${QNX_CLANGXX:-/home/khoavo/.local/share/swiftly/bin/clang++}"
CLANG_RES_INC="$("$CLANGXX" -print-resource-dir)/include"
SYSROOT="$REPO_ROOT/build/qnx-sysroot"

if [ ! -x "$CLANGXX" ]; then
    echo "ERROR: clang++ not found at $CLANGXX" >&2
    exit 1
fi

if [ ! -f "$SYSROOT/.patched" ]; then
    "$REPO_ROOT/scripts/bbndk-run.sh" '
    set -e
    mkdir -p build/qnx-sysroot/usr/include build/qnx-sysroot/gcc48-include
    cp -a "$QNX_TARGET/usr/include/." build/qnx-sysroot/usr/include/
    cp -a /home/admin/bin/bbndk/host_10_3_1_12/linux/x86/usr/lib/gcc/arm-unknown-nto-qnx8.0.0eabi/4.8.3/include/. build/qnx-sysroot/gcc48-include/
    rm -f build/qnx-sysroot/gcc48-include/arm_neon.h
    '
    python3 -c '
p = "'"$SYSROOT"'/usr/include/sys/platform.h"
s = open(p).read()
old = "#ifdef __cplusplus\n_STD_BEGIN\ntypedef bool _Bool;"
new = "#if defined(__cplusplus) && !defined(_Bool)\n_STD_BEGIN\ntypedef bool _Bool;"
if old in s:
    open(p, "w").write(s.replace(old, new, 1))
'
    touch "$SYSROOT/.patched"
fi

to_repo_rel() {
    local val="$1"
    case "$val" in
        -L"$REPO_ROOT"/*)
            printf '%s' "-L${val#-L$REPO_ROOT/}"
            ;;
        -L"$REPO_ROOT")
            printf '%s' "-L."
            ;;
        "$REPO_ROOT"/*)
            printf '%s' "${val#$REPO_ROOT/}"
            ;;
        *)
            printf '%s' "$val"
            ;;
    esac
}

COMPILE_ONLY=0
IS_SHARED=0
HAS_PIC_FLAG=0
HAS_CPP_INPUT=1
OUT_FILE=""
CXX_STD="-std=c++14"
COMPILE_ARGS=()
LINK_ARGS=()
SRCS=()
LINK_INPUTS=()

while [ "$#" -gt 0 ]; do
    case "$1" in
        -c)
            COMPILE_ONLY=1
            shift
            ;;
        -o)
            [ "$#" -ge 2 ] || { echo "Missing argument after -o" >&2; exit 2; }
            OUT_FILE="$2"
            shift 2
            ;;
        -shared)
            IS_SHARED=1
            HAS_PIC_FLAG=1
            LINK_ARGS+=("-shared")
            shift
            ;;
        -fPIC|-fpic)
            HAS_PIC_FLAG=1
            COMPILE_ARGS+=("$1")
            shift
            ;;
        -fPIE|-fpie)
            COMPILE_ARGS+=("$1")
            shift
            ;;
        -pie)
            shift
            ;;
        -std=*)
            CXX_STD="$1"
            shift
            ;;
        -isystem|-include|-x|-Xclang|-MF|-MT|-MQ)
            [ "$#" -ge 2 ] || { echo "Missing argument after $1" >&2; exit 2; }
            COMPILE_ARGS+=("$1" "$2")
            shift 2
            ;;
        -MD|-MMD|-MP|-pthread|-pipe)
            COMPILE_ARGS+=("$1")
            shift
            ;;
        -l*|-L*|-Wl,*|-static-libstdc++|-static-libgcc|-nostdlib)
            LINK_ARGS+=("$(to_repo_rel "$1")")
            shift
            ;;
        -I*|-D*|-U*|-O*|-g*|-W*|-f*|-m*)
            COMPILE_ARGS+=("$1")
            shift
            ;;
        *.c|*.cc|*.cpp|*.cxx|*.s|*.S)
            SRCS+=("$1")
            shift
            ;;
        *.o|*.a|*.so|*.so.*)
            LINK_INPUTS+=("$(to_repo_rel "$1")")
            shift
            ;;
        *)
            LINK_ARGS+=("$(to_repo_rel "$1")")
            shift
            ;;
    esac
done

PIC_FLAG="-fPIE"
if [ "$HAS_PIC_FLAG" -eq 1 ]; then
    PIC_FLAG="-fPIC"
fi

CLANG_COMMON_FLAGS=(
    --target=armv7-none-eabi
    -march=armv7-a
    -mfloat-abi=softfp
    -mfpu=vfpv3-d16
    -mthumb
    "$PIC_FLAG"
    -gdwarf-4
    -fno-sized-deallocation
    -nostdinc
    -nostdinc++
    -D__QNX__=1
    -D__QNXNTO__=1
    -D_QNX_SOURCE=1
    -D__ARM__=1
    -D__ARMEL__=1
    -D__LITTLEENDIAN__=1
    -D__ARM_ARCH_7A__=1
    -D__ARM_EABI__=1
    -D__ARM_PCS=1
    -D__VFP_FP__=1
    -D__THUMBEL__=1
    -D_GLIBCXX_USE_C99_STDINT_TR1=1
    -isystem "$SYSROOT/usr/include/c++/4.8.3"
    -isystem "$SYSROOT/usr/include/c++/4.8.3/arm-unknown-nto-qnx8.0.0eabi"
    -isystem "$SYSROOT/usr/include/c++/4.8.3/backward"
    -isystem "$SYSROOT/gcc48-include"
    -isystem "$SYSROOT/usr/include"
    -isystem "$CLANG_RES_INC"
)

if [ "$COMPILE_ONLY" -eq 1 ]; then
    [ -n "$OUT_FILE" ] || { echo "Specify -o <obj> with -c" >&2; exit 2; }
    exec "$CLANGXX" "$CXX_STD" "${CLANG_COMMON_FLAGS[@]}" "${COMPILE_ARGS[@]}" -c "${SRCS[@]}" -o "$OUT_FILE"
fi

[ -n "$OUT_FILE" ] || OUT_FILE="a.out"
OBJS=()
TMP_OBJ_DIR=""
if [ "${#SRCS[@]}" -gt 0 ]; then
    TMP_OBJ_DIR=$(mktemp -d "$REPO_ROOT/build/qnx_clang_XXXXXX")
    trap 'rm -rf "$TMP_OBJ_DIR"' EXIT
    IDX=0
    for src in "${SRCS[@]}"; do
        obj="$TMP_OBJ_DIR/obj_${IDX}.o"
        "$CLANGXX" "$CXX_STD" "${CLANG_COMMON_FLAGS[@]}" "${COMPILE_ARGS[@]}" -c "$src" -o "$obj"
        OBJS+=("$(to_repo_rel "$obj")")
        IDX=$((IDX + 1))
    done
fi

if [ "$IS_SHARED" -eq 1 ]; then
    LINK_CMD="ntoarmv7-g++-4.8.3 -shared -Wl,--allow-shlib-undefined"
else
    LINK_CMD="ntoarmv7-g++-4.8.3 -fPIE -pie -Wl,--allow-shlib-undefined"
fi

for o in "${OBJS[@]}"; do
    LINK_CMD="$LINK_CMD '$o'"
done
for li in "${LINK_INPUTS[@]}"; do
    LINK_CMD="$LINK_CMD '$li'"
done
for la in "${LINK_ARGS[@]}"; do
    LINK_CMD="$LINK_CMD '$la'"
done
OUT_REL="$(to_repo_rel "$OUT_FILE")"
mkdir -p "$(dirname "$OUT_FILE")"
LINK_CMD="$LINK_CMD -o '$OUT_REL'"

"$REPO_ROOT/scripts/bbndk-run.sh" "$LINK_CMD"
