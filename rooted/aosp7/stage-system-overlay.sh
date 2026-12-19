#!/usr/bin/env bash
set -euo pipefail

# stage-system-overlay.sh - Stage /var/bb10-android7-root/system overlay and sync
# AOSP 7.1.2 runtime artifacts cleanly on BlackBerry Passport without touching stock /apps.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="$REPO_ROOT/build/aosp7-out"
TARGET="${1:-root@192.168.31.234}"
RECLONE="${RECLONE:-0}"

SSH_KEY="${BB10_SSH_KEY:-/mnt/data/Projects/kv-bb/firmware/autoroot/id_rsa4x}"
SSH_OPTS=(
    -i "$SSH_KEY"
    -o IdentitiesOnly=yes
    -o PubkeyAcceptedAlgorithms=+ssh-rsa
    -o HostKeyAlgorithms=+ssh-rsa
    -o Ciphers=aes128-ctr,aes256-ctr
    -o StrictHostKeyChecking=no
    -o BatchMode=yes
    -o ConnectTimeout=10
    -o ServerAliveInterval=10
    -o ServerAliveCountMax=3
)

echo "=== [1/4] Preparing remote directories ==="
ssh "${SSH_OPTS[@]}" "$TARGET" "
set -e
mkdir -p /var/bb10-android7-root/aosp7/bin \
         /var/bb10-android7-root/aosp7/lib \
         /var/bb10-android7-root/aosp7/framework \
         /var/bb10-android7-root/aosp7/apks \
         /var/bb10-android7-root/aosp7/data \
         /var/bb10-android7-root/aosp7/logs \
         /var/bb10-android7-root/aosp7/tmp
if [ '$RECLONE' = '1' ] || [ ! -e /var/bb10-android7-root/system/bin/init ]; then
    /var/bb10-android7-root/bin/bb10-android-switch.sh clone-stock --mark-overlay
fi
"

echo "=== [2/4] Syncing AOSP 7.1.2 build.prop, launcher wrapper, and runtime ==="
scp "${SSH_OPTS[@]}" "$OUT/build.prop" "$TARGET:/var/bb10-android7-root/aosp7/build.prop"
if [ -f "$OUT/framework/aosp7-launcher.jar" ]; then
    scp "${SSH_OPTS[@]}" "$OUT/framework/aosp7-launcher.jar" "$TARGET:/var/bb10-android7-root/aosp7/framework/aosp7-launcher.jar"
fi
if [ -f "$REPO_ROOT/rooted/aosp7/launcher/aosp7-launch" ]; then
    scp "${SSH_OPTS[@]}" "$REPO_ROOT/rooted/aosp7/launcher/aosp7-launch" "$TARGET:/var/bb10-android7-root/aosp7/bin/aosp7-launch"
    scp "${SSH_OPTS[@]}" "$REPO_ROOT/rooted/aosp7/launcher/aosp7-launch" "$TARGET:/var/bb10-android7-root/system/bin/aosp7-launch"
fi

echo "=== [3/4] Wiring /system/aosp7 symlink & running /proc/boot/pathtrust ==="
ssh "${SSH_OPTS[@]}" "$TARGET" '
set -e
rm -f /var/bb10-android7-root/system/aosp7
ln -s /var/bb10-android7-root/aosp7 /var/bb10-android7-root/system/aosp7
chmod 755 /var/bb10-android7-root/aosp7/bin/* /var/bb10-android7-root/aosp7/lib/*.so 2>/dev/null || true
chmod 755 /var/bb10-android7-root/system/bin/aosp7-launch 2>/dev/null || true
for f in /var/bb10-android7-root/aosp7/bin/* /var/bb10-android7-root/aosp7/lib/*.so /var/bb10-android7-root/system/bin/aosp7-launch; do
    [ -f "$f" ] && [ ! -L "$f" ] && /proc/boot/pathtrust "$f" >/dev/null 2>&1 || true
done
'

echo "=== [4/4] Verifying bb10-android-switch status ==="
ssh "${SSH_OPTS[@]}" "$TARGET" '/var/bb10-android7-root/bin/bb10-android-switch.sh verify && /var/bb10-android7-root/bin/bb10-android-switch.sh status'
