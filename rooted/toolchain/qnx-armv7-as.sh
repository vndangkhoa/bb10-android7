#!/usr/bin/env bash
set -euo pipefail

# qnx-armv7-as.sh - Assemble ARMv7 .S files via BBNDK GNU assembler (matching AOSP -no-integrated-as).

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

to_repo_rel() {
    local val="$1"
    case "$val" in
        -I"$REPO_ROOT"/*)
            printf '%s' "-I${val#-I$REPO_ROOT/}"
            ;;
        "$REPO_ROOT"/*)
            printf '%s' "${val#$REPO_ROOT/}"
            ;;
        *)
            printf '%s' "$val"
            ;;
    esac
}

CMD="arm-unknown-nto-qnx8.0.0eabi-gcc -D__QNX__=1 -D__QNXNTO__=1 -D_QNX_SOURCE=1 -D__ARM__=1 -D__ARMEL__=1 -D__LITTLEENDIAN__=1 -D__ARM_ARCH_7A__=1 -D__ARM_EABI__=1 -march=armv7-a -mfloat-abi=softfp -mfpu=vfpv3-d16"
for a in "$@"; do
    rel="$(to_repo_rel "$a")"
    CMD="$CMD '$rel'"
done

exec "$REPO_ROOT/scripts/bbndk-run.sh" "$CMD"
