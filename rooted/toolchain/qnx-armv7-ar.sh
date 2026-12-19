#!/usr/bin/env bash
set -euo pipefail

# qnx-armv7-ar.sh - Static archiver for QNX ARMv7 objects (uses host llvm-ar for speed).

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
LLVM_AR="${QNX_AR:-/home/khoavo/.local/share/swiftly/bin/llvm-ar}"

if [ -x "$LLVM_AR" ]; then
    exec "$LLVM_AR" "$@"
fi

ARGS_STR=""
for a in "$@"; do
    case "$a" in
        "$REPO_ROOT"/*) a="${a#$REPO_ROOT/}" ;;
    esac
    ARGS_STR="$ARGS_STR '$a'"
done
exec "$REPO_ROOT/scripts/bbndk-run.sh" "arm-unknown-nto-qnx8.0.0eabi-ar $ARGS_STR"
