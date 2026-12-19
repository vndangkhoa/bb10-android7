#!/bin/sh
# bb10-root-probe.sh - Non-destructive QNX BB10 system contract probe (run as root in Term49)
# Uses only QNX BB10 /bin/sh built-ins and standard /base/bin utilities (no id/which/head assumptions).

OUT_FILE="${1:-/accounts/1000/shared/downloads/bb10_root_probe.txt}"
SCRIPT_DIR=$(cd "$(dirname "$0")" 2>/dev/null && pwd)
PROBE_BIN=""

if [ -x "$SCRIPT_DIR/bb10-binder-probe" ]; then
    PROBE_BIN="$SCRIPT_DIR/bb10-binder-probe"
elif [ -x "/usr/local/bin/bb10-binder-probe" ]; then
    PROBE_BIN="/usr/local/bin/bb10-binder-probe"
fi

{
    echo "=== BB10 ROOTED SYSTEM PROBE ==="
    echo "PATH=$PATH"
    uname -a 2>&1
    cat /.rootfs.os.version 2>/dev/null || true

    echo ""
    echo "=== ROOT CHECK ==="
    if ls /system/bin >/dev/null 2>&1; then
        echo "ROOT_CHECK=OK (/system/bin readable)"
    else
        echo "ROOT_CHECK=UNPRIVILEGED (Permission denied on /system/bin - re-run as uid=0 root)"
    fi

    if [ -n "$PROBE_BIN" ]; then
        echo ""
        echo "=== NATIVE BINDER/SCREEN PROBE ==="
        "$PROBE_BIN" 2>&1
    fi

    echo ""
    echo "=== /system SYMLINK & STOCK RUNTIME PACKAGE ==="
    ls -la /system /apps/sys.android* 2>&1

    echo ""
    echo "=== MOUNTS ==="
    mount 2>&1

    echo ""
    echo "=== RUNNING ANDROID PROCESSES ==="
    pidin -F "%a %N %A" 2>&1 | grep -iE "android|zygote|dalvik|art|surface|binder|media|system_server|player|newdroid|runtime" || true

    echo ""
    echo "=== /system LAYOUT ==="
    ls -la /system/ /system/bin/ /system/framework/ 2>&1

    echo ""
    echo "=== /system/lib (first 120) ==="
    ls /system/lib/ 2>&1 | sed -n '1,120p'

    echo ""
    echo "=== CORE ANDROID ELF / LIBS CHECK ==="
    for f in /system/bin/app_process /system/bin/servicemanager /system/bin/surfaceflinger /system/lib/libbinder.so /system/lib/libdvm.so /system/lib/libandroid_runtime.so /system/lib/libc.so; do
        if [ -e "$f" ]; then
            echo "--- $f ---"
            if type readelf >/dev/null 2>&1; then
                readelf -h -d "$f" 2>/dev/null | grep -E "Machine|OS/ABI|NEEDED|SONAME|INTERP" || true
            else
                strings "$f" 2>/dev/null | grep -E '\.so(\.[0-9]+)?$|^/lib/' | sed -n '1,30p'
            fi
        fi
    done

    echo ""
    echo "=== STARTUP / PPS / BB10 PACKAGES (APK) ==="
    ls -la /pps/services/android* /etc/apk /base/scripts 2>&1
    cat /etc/apk/repositories 2>/dev/null || true
    if type apk >/dev/null 2>&1; then
        apk info 2>&1 | sed -n '1,60p'
    else
        echo "apk tool not installed"
    fi
} > "$OUT_FILE" 2>&1

echo "Saved probe report to: $OUT_FILE"
cat "$OUT_FILE" | sed -n '1,60p'
