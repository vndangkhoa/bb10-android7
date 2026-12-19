#!/usr/bin/env bash
# Exercise the staged Passport runtime with a private copy of the current launcher.
set -euo pipefail
cd "$(dirname "$0")/../.."
install=false
standalone=false
startup_log=false
trace_lite=false
crash_map=false
diagnose=false
collect=false
if [[ ${1:-} == --crash-map ]]; then
    crash_map=true
    shift
elif [[ ${1:-} == --trace-lite ]]; then
    trace_lite=true
    shift
elif [[ ${1:-} == --startup-log ]]; then
    startup_log=true
    shift
elif [[ ${1:-} == --standalone ]]; then
    standalone=true
    shift
elif [[ ${1:-} == --install ]]; then
    install=true
    shift
elif [[ ${1:-} == --diagnose ]]; then
    diagnose=true
    shift
elif [[ ${1:-} == --collect ]]; then
    collect=true
    shift
fi
apk=simulator/apks/facebook-lite-539-arm.apk
if $install || $standalone; then
    tools=${ANDROID_BUILD_TOOLS:-$HOME/Android/Sdk/build-tools/37.0.0}
    "$tools/apksigner" verify --min-sdk-version 25 --max-sdk-version 25 "$apk"
    badging=$("$tools/aapt" dump badging "$apk")
    grep -E "^package: name='com.facebook.lite' .*versionName='539[.]" <<< "$badging"
fi
target=${1:-root@192.168.31.234}
key=${BB10_SSH_KEY:-/mnt/data/Projects/kv-bb/firmware/autoroot/id_rsa4x}
ssh_cmd=(ssh -F /dev/null -i "$key" -o IdentitiesOnly=yes -o BatchMode=yes
    -o StrictHostKeyChecking=yes -o ConnectTimeout=10 -o ServerAliveInterval=10
    -o ServerAliveCountMax=3 -o PubkeyAcceptedAlgorithms=+ssh-rsa
    -o HostKeyAlgorithms=+ssh-rsa -o Ciphers=aes128-ctr,aes256-ctr)
# Verify the Passport's USB connection against its previously recorded Wi-Fi key.
if [[ "$target" == root@169.254.0.1 ]]; then
    ssh_cmd+=(-o HostKeyAlias=192.168.31.234)
fi
base=/var/bb10-android7-root
root=$base/aosp7
umask 077
out=$(mktemp -d build/passport-lite.XXXXXXXX)
echo "Results in $out"
ssh_status=("${ssh_cmd[@]}" -v -E "$out/ssh.log" "$target")
ssh_cmd+=("$target")
if $trace_lite; then
    app=/accounts/1000/appdata/net.vndns.bb10android7.testDev_b10android7483c3a55
    # main.c consumes this one-shot marker before starting the runtime.
    "${ssh_status[@]}" "test -f '$app/data/trace_exc.txt' || (set -C; : > '$app/data/trace_exc.txt')" </dev/null
    echo "Open BB10 Android 7, tap Lite, then wait for the result."
    read -r -p "Press Enter here after Lite opens or shows an error. " reply
    "${ssh_status[@]}" "if test -f '$app/data/trace_exc.txt'; then
        echo 'Trace marker still present. Fully close BB10 Android 7 and reopen it.' >&2
        exit 1
    fi
    cat '$app/logs/log'" | awk '
        /\[ActivityMgr\] Launching .*com\.facebook\.lite/ { active=1 }
        active && /\[ART_NULL\]|\[ART_THROW\]|\[UNCAUGHT\]|\[ART\]|\[CompatInspector\]|\[ActivityMgr\]|SoLoader|QPLProvider/ { print }
        active && /\[CompatInspector\]|\[ActivityMgr\] com\.facebook\.lite running/ { active=0 }
    ' > "$out/lite-trace.log"
    echo "Saved $out/lite-trace.log"
    # Retain the first failure as well as the final Activity result.
    awk 'NR <= 80 || /\[ART_NULL\]/ {print}' "$out/lite-trace.log"
    if (( $(wc -l < "$out/lite-trace.log") > 80 )); then
        tail -n +81 "$out/lite-trace.log" | tail -n 20
    fi
    if grep -q '\[ActivityMgr\] com\.facebook\.lite running' "$out/lite-trace.log"; then
        exit 0
    fi
    if ! grep -Eq '\[ART_THROW\]|\[UNCAUGHT\]' "$out/lite-trace.log"; then
        echo "No Facebook Lite exception trace found." >&2
        exit 1
    fi
    exit 0
fi
if $crash_map; then
    core=/accounts/1000/appdata/net.vndns.bb10android7.testDev_b10android7483c3a55/logs/bb10-android7-host.core
    "${ssh_status[@]}" "cat '$core'" | python3 rooted/tests/passport_crash.py | tee "$out/crash-map.log"
    exit 0
fi
if $startup_log; then
    # The standalone BAR writes a fresh log on each launch, before BPS starts.
    "${ssh_status[@]}" 'sh -s' <<'DEVICE' > "$out/startup.log"
date
found=0
for file in /accounts/1000/shared/misc/bb10-android7.log \
            /accounts/1000/appdata/net.vndns.bb10android7.*/data/bb10-android7.log \
            /accounts/1000/appdata/net.vndns.bb10android7.*/logs/log \
            /tmp/bb10-android7.log; do
    if [ -f "$file" ] && [ -r "$file" ]; then
        ls -l "$file"
        tail -n 120 "$file"
        found=1
    fi
done
if [ "$found" = 0 ]; then echo "No readable standalone startup log"; fi
if command -v sloginfo >/dev/null 2>&1; then
    echo "Matching system events:"
    sloginfo | grep -i -E 'bb10-android7-host|net[.]vndns[.]bb10android7|testDev_b10android7483c3a55' | tail -n 50
fi
DEVICE
    echo "Saved $out/startup.log"
    tail -n 20 "$out/startup.log"
    exit 0
fi
if $standalone; then
    downloads=/accounts/1000/shared/downloads
    destination=$downloads/facebook-lite-539-arm.apk
    partial=$downloads/.${out##*/}.part
    # Publish only a complete verified file, so Rescan never sees a partial APK.
    if ! "${ssh_cmd[@]}" "test -f '$destination'"; then
        trap '"${ssh_cmd[@]}" "rm -f \"$partial\""' EXIT
        "${ssh_cmd[@]}" "cat > '$partial'" < "$apk"
        "${ssh_cmd[@]}" "cat '$partial'" | cmp "$apk" -
        "${ssh_cmd[@]}" "chmod 644 '$partial' && test ! -e '$destination' && mv '$partial' '$destination'"
        trap - EXIT
    fi
    if ! "${ssh_cmd[@]}" "cat '$destination'" | cmp "$apk" -; then
        echo "Could not verify $destination. Check the existing file on the phone." >&2
        exit 1
    fi
    echo "Verified $destination. In BB10 Android 7, tap Rescan and select Facebook Lite."
    exit 0
fi
if $collect; then
    # Read only the relevant system messages and the previous on-device capture.
    "${ssh_status[@]}" 'sh -s' <<'DEVICE' | tee "$out/runtime-events.log"
if command -v sloginfo >/dev/null 2>&1; then
    sloginfo | grep -i -E 'app_process32|bb10-android7-root|libandroid_runtime|libart[.]so' | tail -80
else
    echo "sloginfo unavailable in this SSH shell"
fi
DEVICE
    for file in fblite_539_m8.log fblite_539_frame.png; do
        if "${ssh_cmd[@]}" "cat '$root/logs/$file'" > "$out/$file.part" && [[ -s "$out/$file.part" ]]; then
            mv "$out/$file.part" "$out/$file"
            echo "Previous run: $out/$file"
        else
            rm -f "$out/$file.part"
            echo "Could not retrieve $file" >&2
        fi
    done
    exit 0
fi
if $diagnose; then
    # Check the login's actual access without running the switcher or modifying the phone.
    "${ssh_status[@]}" 'sh -s' 2>&1 <<'DEVICE' | tee "$out/access.log"
if command -v id >/dev/null 2>&1; then
    id
else
    echo "id unavailable in this SSH shell"
fi
base=/var/bb10-android7-root
for path in "$base" "$base/bin" "$base/bin/bb10-android-switch.sh" \
            "$base/aosp7/bin/app_process32" "$base/aosp7/data/tmp" "$base/aosp7/apks"; do
    ls -ld "$path" || continue
    if [ -r "$path" ]; then echo "  readable"; fi
    if [ -x "$path" ]; then echo "  executable or searchable"; fi
    if [ -d "$path" ] && [ -w "$path" ]; then echo "  writable"; fi
done
if ( : < "$base/bin/bb10-android-switch.sh" ); then
    echo "Status script opened for reading"
else
    echo "Status script could not be opened for reading"
    exit 1
fi
DEVICE
    exit 0
fi
check_status() {
    # Match cmd_status and has_staged_rootfs without invoking the switcher.
    "${ssh_status[@]}" "sh -s '$base'" <<'DEVICE' 2>&1 | tee -a "$out/status.log"
base=$1
if [ ! -d "$base/state" ] || [ ! -r "$base/state" ] || [ ! -x "$base/state" ]; then
    echo "Cannot verify runtime state in $base/state"
    exit 1
fi
if [ -e "$base/state/armed" ] || [ -L "$base/state/armed" ]; then
    echo "State        : ARMED"
    exit 1
fi
echo "State        : STOCK"
for file in bin/init bin/app_process framework/framework.jar build.prop; do
    if [ ! -e "$base/system/$file" ]; then
        echo "Staged AOSP  : MISSING or inaccessible ($base/system/$file)"
        exit 1
    fi
done
echo "Staged AOSP  : READY"
DEVICE
}
check_status
run_test() {
    local name=$1 command=$2 result=0
    echo "Running $name"
    "${ssh_cmd[@]}" "export AOSP7_ROOT='$root'
        $command" > "$out/$name.log" 2>&1 || result=$?
    echo "$name exit $result"
    if (( result != 0 )); then
        tail -30 "$out/$name.log"
        if grep -Fq 'app_process32: Operation not permitted' "$out/$name.log"; then
            echo "BB10 denied execution of app_process32 before $name started." >&2
            local binary=build/aosp7-out/stripped/app_process32
            if [[ ! -f "$binary" ]]; then
                binary=build/aosp7-out/bin/app_process32
            fi
            if "${ssh_cmd[@]}" "cat '$root/bin/app_process32'" > "$out/app_process32" && [[ -f "$binary" ]]; then
                if cmp -s "$binary" "$out/app_process32"; then
                    echo "Device runtime matches $binary byte for byte."
                else
                    echo "Device runtime differs from $binary."
                fi
                sha256sum "$binary" "$out/app_process32"
            else
                echo "Could not compare the device and host runtime binaries."
            fi | tee "$out/runtime-check.log"
        fi
        return "$result"
    fi
}
sed -e "s|^export CLASSPATH=.*|export CLASSPATH='$root/framework/aosp7_bionic_test.jar'|" \
    -e 's/--nice-name=aosp7_apk org.bb10.aosp7.Aosp7ApkLauncher/Aosp7BionicBridgeTest/' \
    rooted/aosp7/launcher/aosp7-launch | run_test bridge "sh -s '$root/apks/sample-api25-app.apk'"
grep -F ALL_AOSP7_BIONIC_BRIDGE_OK "$out/bridge.log"
remote=$root/data/tmp/${out##*/}
"${ssh_cmd[@]}" "mkdir '$remote'"
cleanup() {
    # BB10 lacks rmdir. Only remove the private directory created by this run.
    [[ "$remote" == "$root/data/tmp/passport-lite."???????? ]] || return 1
    "${ssh_cmd[@]}" "rm -rf '$remote'" || echo "Check temporary files in $remote" >&2
}
trap cleanup EXIT
"${ssh_cmd[@]}" "cat > '$remote/launcher.jar'" < build/aosp7-out/framework/aosp7-launcher.jar
# Reuse the production bootclasspath and VM options for both the bridge and APK tests.
sed "s|^export CLASSPATH=.*|export CLASSPATH='$remote/launcher.jar'|" rooted/aosp7/launcher/aosp7-launch > "$out/launch"
run_test notes "sh -s '$root/apks/bb10-notes-api25.apk' --wait-ms 2000 --screenshot '$remote/notes.png'" < "$out/launch"
grep -F 'APK_LAUNCH_OK pkg=com.bb10.android7.notes' "$out/notes.log"
grep -E 'FRAME_RENDER_OK .*screenPostRc=0' "$out/notes.log"
"${ssh_cmd[@]}" "cat '$remote/notes.png'" > "$out/notes.png"
lite_path=$remote/lite.apk
"${ssh_cmd[@]}" "cat > '$lite_path'" < "$apk"
"${ssh_cmd[@]}" "cat '$lite_path'" | cmp "$apk" -
if $install; then
    # Publish the verified APK on the same filesystem. Keep any different build intact.
    installed=$root/apks/facebook-lite-539-arm.apk
    "${ssh_cmd[@]}" "set -e
        mkdir -p '$root/apks'
        if [ ! -f '$installed' ]; then
            chmod 644 '$lite_path'
            mv '$lite_path' '$installed'
        fi"
    if ! "${ssh_cmd[@]}" "cat '$installed'" | cmp "$apk" -; then
        echo "Could not verify the installed APK at $installed" >&2
        exit 1
    fi
    lite_path=$installed
    echo "Verified installed APK at $lite_path"
fi
run_test lite "sh -s '$lite_path' --wait-ms 90000 --capture-ms 5000 --screenshot '$remote/lite.png'" < "$out/launch"
"${ssh_cmd[@]}" "cat '$remote/lite.png'" > "$out/lite.png"
check_status
"${ssh_cmd[@]}" 'pidin -F "%a %n"' > "$out/processes.log"
if grep -F app_process32 "$out/processes.log"; then
    echo "app_process32 still running" >&2
    exit 1
fi
grep -F 'APK_LAUNCH_OK pkg=com.facebook.lite' "$out/lite.log"
grep -E 'FRAME_RENDER_OK tag=FINAL .*screenPostRc=0' "$out/lite.log"
python3 - "$out" <<'PY'
from pathlib import Path
import sys
from PIL import Image
for name in ('notes.png', 'lite.png'):
    path = Path(sys.argv[1]) / name
    with Image.open(path) as frame:
        extrema = frame.convert('RGB').getextrema()
        if all(low == high for low, high in extrema):
            sys.exit(f'Blank frame: {path}')
        print(f'Inspect {path} for the expected UI')
PY
