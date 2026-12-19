#!/usr/bin/env bash
set -euo pipefail

# deploy-aosp7.sh - Full idempotent deploy of the AOSP 7.1.2 runtime & switcher
# to a rooted BlackBerry Passport (/var/bb10-android7-root) over SSH.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OUT="$REPO_ROOT/build/aosp7-out"
TARGET="${1:-root@192.168.31.234}"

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

STAGE_DIR="$(mktemp -d /tmp/aosp7-deploy-XXXXXX)"
trap 'rm -rf "$STAGE_DIR"' EXIT

echo "=== [1/6] Assembling AOSP 7.1.2 staging tree on host ==="
mkdir -p \
    "$STAGE_DIR/bin" \
    "$STAGE_DIR/lib" \
    "$STAGE_DIR/framework" \
    "$STAGE_DIR/etc" \
    "$STAGE_DIR/usr/icu" \
    "$STAGE_DIR/usr/share/zoneinfo" \
    "$STAGE_DIR/apks"

if [ -f "$OUT/stripped/app_process32" ]; then
    cp -a "$OUT/stripped/app_process32" "$STAGE_DIR/bin/app_process32"
else
    cp -a "$OUT/bin/app_process32" "$STAGE_DIR/bin/app_process32"
fi
cp -a "$OUT/bin/dalvikvm" "$STAGE_DIR/bin/dalvikvm"
cp -a "$REPO_ROOT/rooted/aosp7/launcher/aosp7-launch" "$STAGE_DIR/bin/aosp7-launch"

for f in "$OUT/deploy-lib/"*.so; do
    [ -e "$f" ] && cp -a "$f" "$STAGE_DIR/lib/"
done
for f in "$OUT/stripped/"*.so; do
    [ -e "$f" ] && cp -af "$f" "$STAGE_DIR/lib/"
done
for name in libEGL.so libEGL.so.1 libGLESv2.so libGLESv2.so.1 libscreen.so libscreen.so.1; do
    [ -e "$OUT/bb10-egl/$name" ] || [ -L "$OUT/bb10-egl/$name" ] && cp -af "$OUT/bb10-egl/$name" "$STAGE_DIR/lib/$name"
done

cp -a "$OUT/framework/"* "$STAGE_DIR/framework/"
cp -a "$OUT/etc/fonts.xml" "$STAGE_DIR/etc/"
cp -a "$OUT/etc/security" "$STAGE_DIR/etc/"
cp -a "$OUT/build.prop" "$STAGE_DIR/build.prop"

ICU_DAT="$REPO_ROOT/build/aosp7/external/icu/icu4c/source/data/out/icudt56l.dat"
if [ ! -f "$ICU_DAT" ]; then
    ICU_DAT="$REPO_ROOT/build/aosp7/external/icu/icu4c/source/stubdata/icudt56l.dat"
fi
cp -a "$ICU_DAT" "$STAGE_DIR/usr/icu/icudt56l.dat"

for apk in \
    "$REPO_ROOT/dist/bb10-notes-api25.apk" \
    "$REPO_ROOT/dist/sample-api25-app.apk" \
    "$REPO_ROOT/simulator/apks/facebook-lite-539-arm.apk"
do
    [ -f "$apk" ] && cp -a "$apk" "$STAGE_DIR/apks/"
done

echo "=== [2/6] Preparing directories & clearing busy binaries on $TARGET ==="
ssh "${SSH_OPTS[@]}" "$TARGET" '
set -e
mkdir -p /var/bb10-android7-root/bin \
         /var/bb10-android7-root/aosp7/bin \
         /var/bb10-android7-root/aosp7/lib \
         /var/bb10-android7-root/aosp7/framework \
         /var/bb10-android7-root/aosp7/etc \
         /var/bb10-android7-root/aosp7/usr/icu \
         /var/bb10-android7-root/aosp7/usr/share/zoneinfo \
         /var/bb10-android7-root/aosp7/apks \
         /var/bb10-android7-root/aosp7/data/tmp \
         /var/bb10-android7-root/aosp7/data/dalvik-cache/arm \
         /var/bb10-android7-root/aosp7/logs
rm -f /var/bb10-android7-root/aosp7/bin/* /var/bb10-android7-root/aosp7/lib/*.so*
'

echo "=== [3/6] Installing switcher & streaming AOSP 7.1.2 runtime tarball ==="
scp "${SSH_OPTS[@]}" \
    "$REPO_ROOT/rooted/scripts/bb10-android-switch.sh" \
    "$REPO_ROOT/rooted/scripts/bb10-root-probe.sh" \
    "$TARGET:/var/bb10-android7-root/bin/"
scp "${SSH_OPTS[@]}" "$REPO_ROOT/dist/rooted/bb10-pathmgr-link-armv7" \
    "$TARGET:/var/bb10-android7-root/bin/bb10-pathmgr-link"
scp "${SSH_OPTS[@]}" "$REPO_ROOT/dist/rooted/bb10-binder-probe-armv7" \
    "$TARGET:/var/bb10-android7-root/bin/bb10-binder-probe"
tar -cf - -C "$STAGE_DIR" . | ssh "${SSH_OPTS[@]}" "$TARGET" '
set -e
chmod 755 /var/bb10-android7-root/bin/*
tar -xf - -C /var/bb10-android7-root/aosp7
'

echo "=== [4/6] Linking stock read-only fonts & tzdata on Passport ==="
ssh "${SSH_OPTS[@]}" "$TARGET" '
set -e
STOCK_SYS=""
for d in /apps/sys.android.*/native/system; do
    if [ -d "$d" ]; then
        STOCK_SYS="$d"
        break
    fi
done
if [ -z "$STOCK_SYS" ] || [ ! -d "$STOCK_SYS" ]; then
    echo "ERROR: Could not locate stock /apps/sys.android.*/native/system" >&2
    exit 1
fi
rm -f /var/bb10-android7-root/aosp7/fonts
ln -s "$STOCK_SYS/fonts" /var/bb10-android7-root/aosp7/fonts
if [ -f "$STOCK_SYS/usr/share/zoneinfo/tzdata" ]; then
    rm -f /var/bb10-android7-root/aosp7/usr/share/zoneinfo/tzdata
    ln -s "$STOCK_SYS/usr/share/zoneinfo/tzdata" /var/bb10-android7-root/aosp7/usr/share/zoneinfo/tzdata
fi
'

echo "=== [5/6] Setting permissions & running /proc/boot/pathtrust ==="
ssh "${SSH_OPTS[@]}" "$TARGET" '
set -e
chmod 755 /var/bb10-android7-root/bin/* /var/bb10-android7-root/aosp7/bin/* /var/bb10-android7-root/aosp7/lib/*.so*
for f in /var/bb10-android7-root/bin/* /var/bb10-android7-root/aosp7/bin/* /var/bb10-android7-root/aosp7/lib/*.so*; do
    [ -f "$f" ] && [ ! -L "$f" ] && /proc/boot/pathtrust "$f" >/dev/null 2>&1 || true
done
'

echo "=== [6/6] Staging system overlay & verifying switcher state ==="
"$REPO_ROOT/rooted/aosp7/stage-system-overlay.sh" "$TARGET"
