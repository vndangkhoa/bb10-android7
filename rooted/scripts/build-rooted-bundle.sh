#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
mkdir -p "$REPO_ROOT/build/rooted" "$REPO_ROOT/dist/rooted"

echo "[1/3] Compiling bb10_binder_probe & bb10_pathmgr_link for Linux host..."
gcc -std=c99 -Wall -Wextra -Werror -O2 \
    "$REPO_ROOT/rooted/src/bb10_binder_probe.c" \
    -o "$REPO_ROOT/build/rooted/bb10-binder-probe-host"
gcc -std=c99 -Wall -Wextra -Werror -O2 \
    "$REPO_ROOT/rooted/src/bb10_pathmgr_link.c" \
    -o "$REPO_ROOT/build/rooted/bb10-pathmgr-link-host"

echo "[2/3] Cross-compiling for QNX ARMv7 (Passport) & x86 (Simulator)..."
"$REPO_ROOT/scripts/bbndk-run.sh" '
set -e
ntoarmv7-gcc -std=c99 -D_QNX_SOURCE -DBB10_PROBE_SCREEN -Wall -Wextra -Werror -O2 \
    rooted/src/bb10_binder_probe.c -lscreen \
    -o dist/rooted/bb10-binder-probe-armv7
ntox86-gcc -std=c99 -D_QNX_SOURCE -DBB10_PROBE_SCREEN -Wall -Wextra -Werror -O2 \
    rooted/src/bb10_binder_probe.c -lscreen \
    -o dist/rooted/bb10-binder-probe-x86
ntoarmv7-gcc -std=c99 -D_QNX_SOURCE -Wall -Wextra -Werror -O2 \
    rooted/src/bb10_pathmgr_link.c \
    -o dist/rooted/bb10-pathmgr-link-armv7
ntox86-gcc -std=c99 -D_QNX_SOURCE -Wall -Wextra -Werror -O2 \
    rooted/src/bb10_pathmgr_link.c \
    -o dist/rooted/bb10-pathmgr-link-x86
'

echo "[3/3] Bundling dist/bb10-android7-root-armv7.tar.gz..."
STAGE="$REPO_ROOT/build/rooted/bundle"
rm -rf "$STAGE"
mkdir -p "$STAGE/bin" "$STAGE/packaging"
cp "$REPO_ROOT/dist/rooted/bb10-binder-probe-armv7" "$STAGE/bin/bb10-binder-probe"
cp "$REPO_ROOT/dist/rooted/bb10-pathmgr-link-armv7" "$STAGE/bin/bb10-pathmgr-link"
cp "$REPO_ROOT/rooted/scripts/bb10-root-probe.sh" "$STAGE/bin/bb10-root-probe.sh"
cp "$REPO_ROOT/rooted/scripts/bb10-android-switch.sh" "$STAGE/bin/bb10-android-switch.sh"
cp "$REPO_ROOT/rooted/packaging/APKBUILD" "$STAGE/packaging/APKBUILD"
cp "$REPO_ROOT/rooted/README.md" "$STAGE/README.md"
chmod 755 "$STAGE/bin/bb10-binder-probe" "$STAGE/bin/bb10-pathmgr-link" "$STAGE/bin/bb10-root-probe.sh" "$STAGE/bin/bb10-android-switch.sh"

tar -C "$STAGE" -czf "$REPO_ROOT/dist/bb10-android7-root-armv7.tar.gz" .
echo "Built: dist/bb10-android7-root-armv7.tar.gz"
