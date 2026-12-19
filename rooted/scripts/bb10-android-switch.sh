#!/bin/sh
# bb10-android-switch.sh - Non-destructive BB10 rooted Android runtime switcher (newdroid-style)
# Never modifies /apps/sys.android.* or signed OS partitions on disk.
# Uses QNX pathmgr_symlink (bb10-pathmgr-link) so BB10's official launch-android.sh boots the overlay.

set -eu

RUNTIME_ROOT="${BB10_ANDROID7_ROOT:-/var/bb10-android7-root}"
STOCK_APP_NATIVE="${BB10_STOCK_NATIVE:-/apps/sys.android.gYABgKAOw1czN6neiAT72SGO.ns/native}"
STOCK_SYSTEM="${BB10_STOCK_SYSTEM:-$STOCK_APP_NATIVE/system}"
SCRIPT_DIR=$(cd "$(dirname "$0")" 2>/dev/null && pwd)
SYSTEM_LINK="/system"
DRY_RUN=0
MARK_OVERLAY=0
CMD=""

usage() {
    cat <<'EOF'
Usage: bb10-android-switch.sh [--dry-run] [--root-dir <path>] [--mark-overlay] <status|verify|clone-stock|arm|disarm|logs|uninstall>
EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        --root-dir)
            [ "$#" -ge 2 ] || { usage >&2; exit 2; }
            RUNTIME_ROOT="$2"
            shift 2
            ;;
        --mark-overlay)
            MARK_OVERLAY=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        status|verify|clone-stock|arm|disarm|logs|uninstall)
            CMD="$1"
            shift
            ;;
        *)
            echo "Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [ "$DRY_RUN" -eq 1 ]; then
    SYSTEM_LINK="$RUNTIME_ROOT/mock_system_link"
    mkdir -p "$RUNTIME_ROOT"
    if [ ! -e "$SYSTEM_LINK" ] && [ ! -L "$SYSTEM_LINK" ]; then
        mkdir -p "$RUNTIME_ROOT/mock_stock_system/bin" "$RUNTIME_ROOT/mock_stock_system/framework"
        touch "$RUNTIME_ROOT/mock_stock_system/bin/init" \
              "$RUNTIME_ROOT/mock_stock_system/bin/app_process" \
              "$RUNTIME_ROOT/mock_stock_system/framework/framework.jar" \
              "$RUNTIME_ROOT/mock_stock_system/build.cfg" \
              "$RUNTIME_ROOT/mock_stock_system/build.prop"
        ln -s "$RUNTIME_ROOT/mock_stock_system" "$SYSTEM_LINK"
    fi
    STOCK_SYSTEM="$RUNTIME_ROOT/mock_stock_system"
fi

if [ -z "$CMD" ]; then
    usage >&2
    exit 2
fi

STATE_DIR="$RUNTIME_ROOT/state"
LOG_DIR="$RUNTIME_ROOT/logs"
STAGE_SYSTEM="$RUNTIME_ROOT/system"
STAGE_DATA="$RUNTIME_ROOT/data"
STOCK_FILE="$STATE_DIR/stock_system_target"
ARMED_FILE="$STATE_DIR/armed"
LOG_FILE="$LOG_DIR/switch.log"

mkdir -p "$STATE_DIR" "$LOG_DIR"

PATHMGR_BIN=""
for cand in "$SCRIPT_DIR/bb10-pathmgr-link" "$RUNTIME_ROOT/bin/bb10-pathmgr-link" "/usr/local/bin/bb10-pathmgr-link"; do
    if [ -x "$cand" ]; then
        PATHMGR_BIN="$cand"
        break
    fi
done

log_msg() {
    TS=$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo 'time')
    echo "[$TS] $1" >> "$LOG_FILE"
    echo "$1"
}

check_root() {
    if [ "$DRY_RUN" -eq 1 ]; then
        return 0
    fi
    if ! ls /root >/dev/null 2>&1; then
        echo "ERROR: root privileges required (Permission denied on /root)." >&2
        return 1
    fi
    return 0
}

get_link_target() {
    ls -ld "$1" 2>/dev/null | sed -n 's/.* -> //p'
}

has_staged_rootfs() {
    [ -e "$STAGE_SYSTEM/bin/init" ] &&
    [ -e "$STAGE_SYSTEM/bin/app_process" ] &&
    [ -e "$STAGE_SYSTEM/framework/framework.jar" ] &&
    [ -e "$STAGE_SYSTEM/build.prop" ]
}

trust_binary() {
    if [ "$DRY_RUN" -eq 0 ] && [ -x /proc/boot/pathtrust ] && [ -f "$1" ]; then
        /proc/boot/pathtrust "$1" >/dev/null 2>&1 || true
    fi
}

trust_stage_tree() {
    if [ "$DRY_RUN" -eq 1 ] || [ ! -x /proc/boot/pathtrust ]; then
        return 0
    fi
    log_msg "Registering staged binaries/libs with /proc/boot/pathtrust..."
    for f in "$STAGE_SYSTEM"/bin/* "$STAGE_SYSTEM"/xbin/* "$STAGE_SYSTEM"/lib/*.so "$STAGE_SYSTEM"/lib/*/*.so; do
        if [ -f "$f" ] && [ ! -L "$f" ]; then
            /proc/boot/pathtrust "$f" >/dev/null 2>&1 || true
        fi
    done
}

stop_android_userland() {
    if [ "$DRY_RUN" -eq 1 ]; then
        return 0
    fi
    if [ -x "$STOCK_APP_NATIVE/scripts/kill-android-core.sh" ]; then
        "$STOCK_APP_NATIVE/scripts/kill-android-core.sh" >/dev/null 2>&1 || true
    fi
    SLAY_BIN="slay"
    [ -x /base/bin/slay ] && SLAY_BIN="/base/bin/slay"
    "$SLAY_BIN" -fQ init app_process mediaserver drmserver installd keystore servicemanager binder android_resmgr lowmemorykiller epolld logd >/dev/null 2>&1 || true
    sleep 2
}

wait_for_android_ready() {
    if [ "$DRY_RUN" -eq 1 ]; then
        return 0
    fi
    i=0
    while [ "$i" -lt 45 ]; do
        PROCS=$(pidin -F "%a %N %A" 2>/dev/null || true)
        if echo "$PROCS" | grep -q "zygote" && echo "$PROCS" | grep -q "system_server"; then
            if grep -q 'state::running' /pps/services/android/status 2>/dev/null; then
                log_msg "Android runtime up (zygote+system_server+state::running)"
                return 0
            fi
        fi
        sleep 1
        i=$((i + 1))
    done
    return 1
}

cmd_verify() {
    check_root
    if [ "$DRY_RUN" -eq 0 ]; then
        [ -e /dev/binder ] || { echo "ERROR: /dev/binder missing" >&2; return 1; }
        [ -e /pps/services/android/status ] || [ -x "$STOCK_APP_NATIVE/scripts/launch-android.sh" ] || {
            echo "ERROR: BB10 android launcher scripts missing" >&2
            return 1
        }
        if [ -z "$PATHMGR_BIN" ]; then
            echo "ERROR: bb10-pathmgr-link binary not found alongside switch script" >&2
            return 1
        fi
    fi
    if ! has_staged_rootfs; then
        echo "ERROR: Replacement AOSP rootfs not staged in $STAGE_SYSTEM" >&2
        echo "Expected: system/bin/init, system/bin/app_process, system/framework/framework.jar, system/build.prop" >&2
        return 1
    fi
    log_msg "VERIFY_OK root=$RUNTIME_ROOT system_stage=$STAGE_SYSTEM"
}

cmd_clone_stock() {
    check_root
    if [ ! -d "$STOCK_SYSTEM/bin" ]; then
        echo "ERROR: Stock system directory not found: $STOCK_SYSTEM" >&2
        return 1
    fi
    rm -rf "$STAGE_SYSTEM"
    mkdir -p "$RUNTIME_ROOT"
    cp -R -p "$STOCK_SYSTEM" "$STAGE_SYSTEM"
    if [ -f "$STAGE_SYSTEM/build.cfg" ]; then
        rm -f "$STAGE_SYSTEM/build.prop"
        ln -s "$STAGE_SYSTEM/build.cfg" "$STAGE_SYSTEM/build.prop"
        if [ "$MARK_OVERLAY" -eq 1 ]; then
            if ! grep -q '^ro.bb10.android7.overlay=1$' "$STAGE_SYSTEM/build.cfg" 2>/dev/null; then
                {
                    echo ""
                    echo "ro.bb10.android7.overlay=1"
                } >> "$STAGE_SYSTEM/build.cfg"
            fi
        fi
    fi
    log_msg "CLONE_STOCK_OK $STOCK_SYSTEM -> $STAGE_SYSTEM (mark_overlay=$MARK_OVERLAY)"
}

cmd_status() {
    sys_target=$(get_link_target "$SYSTEM_LINK" || true)
    overlay_target=$(get_link_target "$STOCK_SYSTEM" || true)
    echo "Runtime root : $RUNTIME_ROOT"
    echo "Dry-run mode : $DRY_RUN"
    echo "System link  : $SYSTEM_LINK -> ${sys_target:-none}"
    echo "Overlay link : $STOCK_SYSTEM -> ${overlay_target:-none (stock dir)}"
    if [ -f "$ARMED_FILE" ]; then
        echo "State        : ARMED (stock backup: $(cat "$STOCK_FILE" 2>/dev/null || echo 'unknown'))"
    else
        echo "State        : STOCK"
    fi
    if has_staged_rootfs; then
        echo "Staged AOSP  : READY ($STAGE_SYSTEM)"
    else
        echo "Staged AOSP  : MISSING ($STAGE_SYSTEM)"
    fi
}

cmd_arm() {
    cmd_verify
    if [ -f "$ARMED_FILE" ]; then
        log_msg "Already armed."
        return 0
    fi
    if [ "$DRY_RUN" -eq 1 ]; then
        cur_target=$(get_link_target "$SYSTEM_LINK" || true)
        [ -n "$cur_target" ] || { echo "ERROR: $SYSTEM_LINK is not a symlink" >&2; return 1; }
        echo "$cur_target" > "$STOCK_FILE"
        rm -f "$SYSTEM_LINK"
        ln -s "$STAGE_SYSTEM" "$SYSTEM_LINK"
        echo "armed" > "$ARMED_FILE"
        log_msg "ARMED: saved stock=$cur_target, switched $SYSTEM_LINK -> $STAGE_SYSTEM"
        return 0
    fi

    trust_binary "$PATHMGR_BIN"
    trust_stage_tree
    echo "$STOCK_SYSTEM" > "$STOCK_FILE"
    mkdir -p "$STAGE_DATA"
    stop_android_userland
    "$PATHMGR_BIN" set "$STAGE_SYSTEM" "$STOCK_SYSTEM" >> "$LOG_FILE" 2>&1
    echo "armed" > "$ARMED_FILE"
    "$STOCK_APP_NATIVE/scripts/launch-android.sh" >/dev/null 2>&1 || true
    if ! wait_for_android_ready; then
        log_msg "ERROR: Timed out waiting for staged Android runtime; rolling back to stock!"
        cmd_disarm
        return 1
    fi
    log_msg "ARMED: overlay $STOCK_SYSTEM -> $STAGE_SYSTEM active"
}

cmd_disarm() {
    check_root
    if [ "$DRY_RUN" -eq 1 ]; then
        if [ ! -f "$STOCK_FILE" ]; then
            log_msg "DISARM: no stock backup recorded ($STOCK_FILE); assuming stock."
            rm -f "$ARMED_FILE"
            return 0
        fi
        stock_target=$(cat "$STOCK_FILE")
        rm -f "$SYSTEM_LINK"
        ln -s "$stock_target" "$SYSTEM_LINK"
        rm -f "$ARMED_FILE"
        log_msg "DISARMED: restored $SYSTEM_LINK -> $stock_target"
        return 0
    fi

    stop_android_userland
    if [ -n "$PATHMGR_BIN" ]; then
        trust_binary "$PATHMGR_BIN"
        "$PATHMGR_BIN" unset "$STOCK_SYSTEM" >> "$LOG_FILE" 2>&1 || true
    fi
    rm -f "$ARMED_FILE"
    "$STOCK_APP_NATIVE/scripts/launch-android.sh" >/dev/null 2>&1 || true
    wait_for_android_ready || log_msg "WARN: stock Android did not reach state::running within 45s"
    log_msg "DISARMED: restored stock $STOCK_SYSTEM"
}

cmd_logs() {
    if [ -f "$LOG_FILE" ]; then
        cat "$LOG_FILE"
    else
        echo "(no logs yet at $LOG_FILE)"
    fi
}

cmd_uninstall() {
    cmd_disarm
    rm -rf "$STATE_DIR" "$LOG_DIR" "$STAGE_SYSTEM" "$STAGE_DATA"
    if [ "$DRY_RUN" -eq 1 ]; then
        rm -rf "$RUNTIME_ROOT/mock_stock_system" "$RUNTIME_ROOT/mock_system_link"
    fi
    echo "UNINSTALLED $RUNTIME_ROOT"
}

case "$CMD" in
    status) cmd_status ;;
    verify) cmd_verify ;;
    clone-stock) cmd_clone_stock ;;
    arm) cmd_arm ;;
    disarm) cmd_disarm ;;
    logs) cmd_logs ;;
    uninstall) cmd_uninstall ;;
esac
