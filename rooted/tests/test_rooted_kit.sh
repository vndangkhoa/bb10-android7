#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"

echo "[1/4] Checking POSIX shell syntax..."
sh -n "$REPO_ROOT/rooted/scripts/bb10-root-probe.sh"
sh -n "$REPO_ROOT/rooted/scripts/bb10-android-switch.sh"
bash -n "$REPO_ROOT/rooted/toolchain/verify-toolchain.sh"
bash -n "$REPO_ROOT/rooted/scripts/build-rooted-bundle.sh"

echo "[2/4] Verifying host binder probe binary..."
HOST_OUT=$("$REPO_ROOT/build/rooted/bb10-binder-probe-host")
printf '%s\n' "$HOST_OUT" | grep -q "=== BB10 Rooted Android ABI Probe ==="
JSON_OUT=$("$REPO_ROOT/build/rooted/bb10-binder-probe-host" --json)
printf '%s\n' "$JSON_OUT" | python3 -c "import sys,json; d=json.load(sys.stdin); assert 'binder' in d and 'paths' in d"

echo "[3/4] Verifying QNX ARMv7 & x86 ELF architectures..."
ARM_HDR=$(readelf -h "$REPO_ROOT/dist/rooted/bb10-binder-probe-armv7")
printf '%s\n' "$ARM_HDR" | grep -q "Machine:.*ARM"
X86_HDR=$(readelf -h "$REPO_ROOT/dist/rooted/bb10-binder-probe-x86")
printf '%s\n' "$X86_HDR" | grep -q "Machine:.*80386"
ARM_LINK_HDR=$(readelf -h "$REPO_ROOT/dist/rooted/bb10-pathmgr-link-armv7")
printf '%s\n' "$ARM_LINK_HDR" | grep -q "Machine:.*ARM"
X86_LINK_HDR=$(readelf -h "$REPO_ROOT/dist/rooted/bb10-pathmgr-link-x86")
printf '%s\n' "$X86_LINK_HDR" | grep -q "Machine:.*80386"

echo "[4/4] Testing non-destructive switcher state machine (dry-run)..."
TMP_DIR=$(mktemp -d)
trap 'rm -rf "$TMP_DIR"' EXIT

SW="$REPO_ROOT/rooted/scripts/bb10-android-switch.sh"
"$SW" --dry-run --root-dir "$TMP_DIR" status | grep -q "State        : STOCK"

if "$SW" --dry-run --root-dir "$TMP_DIR" verify >/dev/null 2>&1; then
    echo "ERROR: verify should fail when AOSP rootfs is missing" >&2
    exit 1
fi

"$SW" --dry-run --root-dir "$TMP_DIR" --mark-overlay clone-stock | grep -q "CLONE_STOCK_OK"
grep -q '^ro.bb10.android7.overlay=1$' "$TMP_DIR/system/build.cfg"
"$SW" --dry-run --root-dir "$TMP_DIR" verify >/dev/null
"$SW" --dry-run --root-dir "$TMP_DIR" arm | grep -q "ARMED:"
"$SW" --dry-run --root-dir "$TMP_DIR" status | grep -q "State        : ARMED"
"$SW" --dry-run --root-dir "$TMP_DIR" disarm | grep -q "DISARMED:"
"$SW" --dry-run --root-dir "$TMP_DIR" status | grep -q "State        : STOCK"
"$SW" --dry-run --root-dir "$TMP_DIR" uninstall >/dev/null

tar -tzf "$REPO_ROOT/dist/bb10-android7-root-armv7.tar.gz" | grep -q "./bin/bb10-binder-probe"
echo "PASS: All rooted BB10 bring-up kit tests passed."
