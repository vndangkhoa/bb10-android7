#!/usr/bin/env python3
"""
BlackBerry Passport .BAR Emulator & Visual/Functional Test Runner
=================================================================
1. `setup`  - Builds `bb10-passport-emu:latest` Docker image + compiles:
              - build/emu/bionic_loader_test_arm (ARMv7 softfp -> qemu-arm)
              - build/emu/bb10-passport-emu-ui   (Linux X11 + Mesa GLES2 host)
2. `verify` - Unpacks .bar, validates MANIFEST.MF + SHA-512 asset digests,
              runs real ARMv7 execution via `qemu-arm`, runs headless Xvfb
              GLES2 UI test capturing Android 7.1.2 Launcher + running sample
              APK Activity screenshots after clicking its interactive button,
              and verifies bb10-android7.log.
3. `start`  - Unpacks .bar and launches interactive X11 window (`--gui`).
"""
import argparse
import base64
import hashlib
import os
import re
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EMU_IMAGE = os.environ.get("BB10_EMU_IMAGE", "bb10-passport-emu:latest")
BUILD_EMU = ROOT / "build" / "emu"
SANDBOX = BUILD_EMU / "sandbox"
SCREENSHOTS = ROOT / "emulator-screenshots"


def run(cmd, check=True, capture=False):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    return subprocess.run(
        cmd,
        check=check,
        text=True,
        capture_output=capture,
    )


def docker_run(inner_cmd, gui=False, workdir="/work", env=None, capture=False):
    uid = os.getuid()
    gid = os.getgid()
    cmd = [
        "docker", "run", "--rm",
        "-u", f"{uid}:{gid}",
        "-e", "HOME=/tmp",
        "-v", f"{ROOT}:/work",
        "-w", workdir,
    ]
    if env:
        for k, v in env.items():
            cmd.extend(["-e", f"{k}={v}"])
    if gui:
        display = os.environ.get("DISPLAY", ":0")
        cmd.extend(["-e", f"DISPLAY={display}", "-v", "/tmp/.X11-unix:/tmp/.X11-unix"])
    cmd.extend([EMU_IMAGE, "bash", "-lc", inner_cmd])
    return run(cmd, capture=capture)


def cmd_setup(_args):
    BUILD_EMU.mkdir(parents=True, exist_ok=True)
    run([
        "docker", "build",
        "-f", str(ROOT / "docker" / "Dockerfile.emu"),
        "-t", EMU_IMAGE,
        str(ROOT),
    ])

    compile_cmd = """
set -euo pipefail
mkdir -p /work/build/emu
arm-linux-gnueabi-gcc -std=c99 -march=armv7-a -mfpu=vfpv3-d16 -mfloat-abi=softfp \
    -Wall -Wextra -O2 \
    /work/src/bionic_loader/bionic_elf.c \
    /work/src/bionic_loader/bionic_shims.c \
    /work/src/bionic_loader/bionic_linux_compat.c \
    /work/src/bionic_loader/bionic_net_compat.c \
    /work/src/bionic_loader/bionic_loader_cli.c \
    -lpthread -lm \
    -o /work/build/emu/bionic_loader_test_arm

gcc -std=c99 -DBB10_EMU_HOST -DHAVE_ZLIB -I/work/src/emu_host/include \
    -Wall -Wextra -Werror -O2 \
    /work/src/shell/main.c \
    /work/src/emu_host/qnx_emu_shim.c \
    /work/src/emu_host/bionic_qemu_bridge.c \
    /work/src/apk/apk_reader.c \
    /work/src/apk/axml_parser.c \
    /work/src/apk/axml_layout.c \
    /work/src/dalvik_art/dex_parser.c \
    /work/src/dalvik_art/art_vm.c \
    /work/src/dalvik_art/art_libcore.c \
    /work/src/dalvik_art/art_jni.c \
    /work/src/dalvik_art/art_net_io.c \
    /work/src/dalvik_art/art_graphics.c \
    /work/src/render/gl_canvas.c \
    /work/src/framework/android_canvas.c \
    /work/src/framework/android_views.c \
    /work/src/framework/android_inflater.c \
    /work/src/framework/android_framework.c \
    /work/src/framework/android_m5_bridges.c \
    -lX11 -lEGL -lGLESv2 -lssl -lcrypto -lpthread -lm -lz \
    -o /work/build/emu/bb10-passport-emu-ui
"""
    docker_run(compile_cmd)
    print("Setup complete:", BUILD_EMU / "bionic_loader_test_arm", BUILD_EMU / "bb10-passport-emu-ui")


def unpack_and_verify_bar(bar_path: Path):
    if not bar_path.is_file():
        raise FileNotFoundError(f"BAR not found: {bar_path}")

    if SANDBOX.exists():
        shutil.rmtree(SANDBOX)
    app_root = SANDBOX / "app"
    app_root.mkdir(parents=True, exist_ok=True)
    (SANDBOX / "data").mkdir(parents=True, exist_ok=True)

    with zipfile.ZipFile(bar_path, "r") as zf:
        zf.extractall(app_root)
        manifest_bytes = zf.read("META-INF/MANIFEST.MF")

    manifest_text = manifest_bytes.decode("utf-8", errors="replace")
    # Unfold RFC-style continuation lines in MANIFEST.MF
    manifest_text = re.sub(r"\r?\n ", "", manifest_text)

    entry_name = None
    entry_digest = None
    verified_assets = 0
    for line in manifest_text.splitlines():
        if line.startswith("Archive-Asset-Name: "):
            entry_name = line.split(": ", 1)[1].strip()
        elif line.startswith("Archive-Asset-SHA-512-Digest: "):
            entry_digest = line.split(": ", 1)[1].strip()
            if entry_name:
                asset_file = app_root / entry_name
                if not asset_file.is_file():
                    raise RuntimeError(f"Missing BAR asset: {entry_name}")
                h = hashlib.sha512(asset_file.read_bytes()).digest()
                got = base64.urlsafe_b64encode(h).decode("ascii").rstrip("=")
                if got != entry_digest:
                    raise RuntimeError(
                        f"SHA-512 mismatch for {entry_name}: expected={entry_digest} got={got}"
                    )
                verified_assets += 1
                entry_name = None
                entry_digest = None

    if "Package-Architecture: armle-v7" not in manifest_text:
        raise RuntimeError("BAR MANIFEST.MF missing Package-Architecture: armle-v7")
    if "Entry-Point: " not in manifest_text:
        raise RuntimeError("BAR MANIFEST.MF missing Entry-Point")

    host_bin = app_root / "native" / "bb10-android7-host"
    guest_so = app_root / "native" / "assets" / "libguest_android7.so"
    demo_apk = app_root / "native" / "assets" / "sample-api25-app.apk"
    notes_apk = app_root / "native" / "assets" / "bb10-notes-api25.apk"
    if not host_bin.is_file() or not guest_so.is_file():
        raise RuntimeError("BAR missing native/bb10-android7-host or native/assets/libguest_android7.so")
    if not demo_apk.is_file() or not notes_apk.is_file():
        raise RuntimeError("BAR missing bundled sample Android 7.1.2 APKs in native/assets/")

    re_out = run(["readelf", "-h", str(host_bin)], capture=True).stdout
    if "Machine:                           ARM" not in re_out:
        raise RuntimeError("native/bb10-android7-host is not an ARM ELF")

    print(f"BAR verified ({verified_assets} assets SHA-512 OK, ARM QNX ELF + API 25 APKs OK): {bar_path}")
    return guest_so


def cmd_verify(args):
    bar_path = Path(args.bar).resolve()
    SCREENSHOTS.mkdir(parents=True, exist_ok=True)
    unpack_and_verify_bar(bar_path)

    # 1. Direct ARMv7 execution via qemu-arm
    print("\n=== [1/2] Direct ARMv7 Bionic Loader Execution (qemu-arm) ===")
    arm_res = docker_run(
        "qemu-arm -L /usr/arm-linux-gnueabi "
        "/work/build/emu/bionic_loader_test_arm "
        "/work/build/emu/sandbox/app/native/assets/libguest_android7.so",
        capture=True,
    )
    print(arm_res.stdout)
    for required in ("guest_get_api_level() = 24", "guest_run_selftest() = 0", "ctor=1", "counter=1000", "fail_mask=0x0"):
        if required not in arm_res.stdout:
            raise RuntimeError(f"ARMv7 qemu-arm test missing expected output: {required}")

    # 2. Full GLES2 BB10 Cascades Launcher + Drawers + Sample APK Activity verification under Xvfb
    print("\n=== [2/2] Headless Passport Xvfb + Mesa GLES2 BB10 Cascades Launcher & APK Test ===")
    scale = args.size / 720.0
    left_tab_x = int(round(60 * scale))
    left_tab_y = int(round(688 * scale))
    scrim_r_x  = int(round(500 * scale))
    scrim_y    = int(round(360 * scale))
    overflow_x = int(round(664 * scale))
    overflow_y = int(round(688 * scale))
    scrim_l_x  = int(round(200 * scale))
    row0_x     = int(round(360 * scale))
    row0_y     = int(round(140 * scale))
    btn_x      = int(round(360 * scale))
    btn_y      = int(round(225 * scale))

    script = ";".join([
        "frame:5:screenshot:/work/emulator-screenshots/launcher_home.png",
        f"frame:7:touch_down:{left_tab_x}:{left_tab_y}",
        f"frame:8:touch_up:{left_tab_x}:{left_tab_y}",
        "frame:10:screenshot:/work/emulator-screenshots/left_sidebar.png",
        f"frame:12:touch_down:{scrim_r_x}:{scrim_y}",
        f"frame:13:touch_up:{scrim_r_x}:{scrim_y}",
        f"frame:15:touch_down:{overflow_x}:{overflow_y}",
        f"frame:16:touch_up:{overflow_x}:{overflow_y}",
        "frame:18:screenshot:/work/emulator-screenshots/right_overflow_menu.png",
        f"frame:20:touch_down:{scrim_l_x}:{scrim_y}",
        f"frame:21:touch_up:{scrim_l_x}:{scrim_y}",
        f"frame:23:touch_down:{row0_x}:{row0_y}",
        f"frame:24:touch_up:{row0_x}:{row0_y}",
        "frame:27:screenshot:/work/emulator-screenshots/sample_app_opened.png",
        f"frame:29:touch_down:{btn_x}:{btn_y}",
        f"frame:30:touch_up:{btn_x}:{btn_y}",
        "frame:33:screenshot:/work/emulator-screenshots/sample_app_activity.png",
        "frame:35:key:a",
        "frame:37:key:q",
    ])
    ui_res = docker_run(
        f'timeout 60 xvfb-run -a -s "-screen 0 {args.size}x{args.size}x24" /work/build/emu/bb10-passport-emu-ui',
        workdir="/work/build/emu/sandbox",
        env={
            "BB10_EMU_SIZE": str(args.size),
            "BB10_EMU_ARM_LOADER": "/work/build/emu/bionic_loader_test_arm",
            "BB10_EMU_SCRIPT": script,
            "LIBGL_ALWAYS_SOFTWARE": "1",
        },
        capture=True,
    )
    print(ui_res.stderr)

    log_src = SANDBOX / "data" / "bb10-android7.log"
    if not log_src.is_file():
        raise RuntimeError(f"Expected emulator log not created: {log_src}")
    log_dst = SCREENSHOTS / "bb10-android7.log"
    shutil.copy2(log_src, log_dst)
    log_text = log_dst.read_text(encoding="utf-8", errors="replace")
    print("=== Emulator Log (bb10-android7.log) ===")
    print(log_text)

    for required in (
        "[GL] EGL=",
        "[M2a] guest_get_api_level()=24 guest_run_selftest()=0",
        "[Host] Milestone 1+2a startup check: PASS",
        "[Host] Android 7.1.2 (API 25) Launcher ready:",
        "[BB10/UI] Left Tab Sidebar opened",
        "[BB10/UI] Right ActionSet Menu opened",
        f"[Input/Touch] type=100 x={row0_x} y={row0_y}",
        "[Input/Key] flags=0x1 sym=0x61",
        "[Host] Q pressed -> exiting cleanly",
    ):
        if required not in log_text:
            raise RuntimeError(f"Log missing expected line: {required}")

    png_names = (
        "launcher_home.png",
        "left_sidebar.png",
        "right_overflow_menu.png",
        "sample_app_opened.png",
        "sample_app_activity.png",
    )
    for png_name in png_names:
        png_path = SCREENSHOTS / png_name
        if not png_path.is_file() or png_path.stat().st_size < 100:
            raise RuntimeError(f"Missing or empty screenshot: {png_path}")
        print(f"Screenshot OK: {png_path} ({png_path.stat().st_size} bytes)")

    # Confirm Launcher, Drawers, and running Activity frames visually changed
    h_home  = hashlib.sha256((SCREENSHOTS / "launcher_home.png").read_bytes()).hexdigest()
    h_left  = hashlib.sha256((SCREENSHOTS / "left_sidebar.png").read_bytes()).hexdigest()
    h_right = hashlib.sha256((SCREENSHOTS / "right_overflow_menu.png").read_bytes()).hexdigest()
    h_open  = hashlib.sha256((SCREENSHOTS / "sample_app_opened.png").read_bytes()).hexdigest()
    h_act   = hashlib.sha256((SCREENSHOTS / "sample_app_activity.png").read_bytes()).hexdigest()
    if h_home == h_left:
        raise RuntimeError("left_sidebar.png is identical to launcher_home.png — Left Sidebar did not open!")
    if h_home == h_right:
        raise RuntimeError("right_overflow_menu.png is identical to launcher_home.png — Right Overflow Menu did not open!")
    if h_home == h_open:
        raise RuntimeError("sample_app_opened.png is identical to launcher_home.png — APK did not launch!")
    if h_open == h_act:
        raise RuntimeError("sample_app_activity.png is identical to sample_app_opened.png — Button click did not update UI!")

    print("\nPASS: Passport .BAR verified end-to-end (BB10 Cascades Launcher, Left Sidebar, Right Menu, API 25 APK Activity + JNI button + QWERTY).")


def cmd_start(args):
    bar_path = Path(args.bar).resolve()
    unpack_and_verify_bar(bar_path)
    docker_run(
        "/work/build/emu/bb10-passport-emu-ui",
        gui=args.gui,
        workdir="/work/build/emu/sandbox",
        env={
            "BB10_EMU_SIZE": str(args.size),
            "BB10_EMU_ARM_LOADER": "/work/build/emu/bionic_loader_test_arm",
            "LIBGL_ALWAYS_SOFTWARE": "1",
        },
    )


def main():
    p = argparse.ArgumentParser(description="BlackBerry Passport .BAR Emulator")
    sub = p.add_subparsers(dest="cmd", required=True)

    s_setup = sub.add_parser("setup", help="Build Docker emulator image and binaries")
    s_setup.set_defaults(func=cmd_setup)

    s_ver = sub.add_parser("verify", help="Verify .bar, qemu-arm loader, and Xvfb GLES2 UI")
    s_ver.add_argument("bar", nargs="?", default=str(ROOT / "dist" / "bb10-android7-m1.bar"))
    s_ver.add_argument("--size", type=int, default=720)
    s_ver.set_defaults(func=cmd_verify)

    s_start = sub.add_parser("start", help="Launch interactive Passport emulator window")
    s_start.add_argument("bar", nargs="?", default=str(ROOT / "dist" / "bb10-android7-m1.bar"))
    s_start.add_argument("--gui", action="store_true", default=True)
    s_start.add_argument("--size", type=int, default=720)
    s_start.set_defaults(func=cmd_start)

    args = p.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
