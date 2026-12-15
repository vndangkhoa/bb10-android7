# bb10-android7

Clean-room, open-source **Android 7.1.2 (API 25)** userspace compatibility runtime for the **BlackBerry Passport** (`1440x1440`, Snapdragon 801 / `armle-v7`, BlackBerry 10.3.3), packaged as a standalone native BB10 `.bar` application.

## Why This Exists

BlackBerry 10's built-in Android Runtime is frozen at **Android 4.3 (API 18 / Dalvik)** inside a signed, read-only QNX `/base` partition. Rather than modifying `/base` or emulating an ARM CPU with QEMU, `bb10-android7` executes standard `armeabi-v7a` Android 7.1.2 libraries and ART bytecode **natively on QNX** using a clean-room userspace Bionic ELF loader and QNX shim layer (similar in spirit to `libhybris` + `android_translation_layer`).

## Target Hardware

- **Device:** BlackBerry Passport (`SQW100-1` / `1440x1440` square display, 3 GB RAM, Adreno 330 GPU, Snapdragon 801 `armle-v7`, capacitive QWERTY keyboard)
- **OS:** BlackBerry 10.3.3 (QNX Neutrino microkernel)

## 5-Milestone Roadmap

1. **Milestone 1 — BB10 NDK Toolchain + Native Passport Bring-Up** *(Current)*
   - Reproducible BB10 10.3.x NDK Docker build environment (`scripts/bbndk-run.sh`).
   - Native QNX `libscreen` + BPS + EGL/GLES2 Passport host app (`1440x1440`, touch + physical QWERTY event capture, persistent diagnostics log).
2. **Milestone 2 — Clean-Room Userspace ARMv7 Bionic ELF Loader & QNX Shims**
   - **M2a** *(Current)*: 32-bit ARM `ET_DYN` ELF loader (`bionic_dlopen`/`bionic_dlsym`/`bionic_dlclose`), SysV + GNU hash lookup, ARM relocations, `msync` icache flush, ABI-safe QNX `pthread_mutex`/`pthread_cond` handle wrappers, and self-test against a real Android NDK API 24/25 `armeabi-v7a` `.so` (`libguest_android7.so`).
   - **M2b**: Expanded Bionic libc/m/z/c++_shared, epoll-to-ionotify/poll, ashmem-style shared memory, and multi-library `DT_NEEDED` dependency graph loading.
3. **Milestone 3 — AOSP 7.1.2 ART Interpreter + OpenJDK 8 `libcore` + BoringSSL/Conscrypt**
   - Run `libart.so` in interpreter mode with `core-oj.jar`, `core-libart.jar`, `icu4j`, `okhttp`, and modern TLS 1.2/1.3.
4. **Milestone 4 — In-Process Android 7.1.2 Framework & Passport UI Bridge**
   - `AssetManager`, `Resources`, `ActivityManager`/`WindowManager`/`PackageManager` in-process (no kernel Binder required), Skia/GLES2 surface rendering, and Passport touch/capacitive-scroll/QWERTY input mapping.
5. **Milestone 5 — Real APK Compatibility**
   - Multi-dex, audio (`OpenSL ES`/`AudioTrack` -> QNX `snd_pcm`), WebView/OAuth, and microG/Play Services stubs.

## Build

Prerequisites:
- Docker (with access to the BB10 NDK image configured in `scripts/bbndk-run.sh`)
- Android NDK r22b (or compatible NDK with `armv7a-linux-androideabi24-clang`)
- Host `gcc`, `python3`, `readelf`, `unzip`

Run the full build and host verification suite:

```bash
./scripts/build.sh
```

Outputs in `dist/`:
- `dist/libguest_android7.so` — Real Android 7 (API 24) `armeabi-v7a` guest shared library
- `dist/libguest_android7_x86.so` — Real Android 7 (API 24) `x86` guest shared library
- `dist/bionic_loader_test` — Standalone QNX ARMv7 CLI test binary
- `dist/bb10-android7-host` — Native Passport `libscreen`/BPS/GLES2 binary
- `dist/bb10-android7-m1.bar` — Unsigned/devMode `.bar` package for BlackBerry Passport (`armle-v7`)
- `dist/bb10-android7-m1-x86.bar` — Unsigned/devMode `.bar` package for BlackBerry 10 Simulator (`x86`)

## Emulator Testing (No Hardware Required)

### Option 1: Built-in Docker Passport `.bar` Emulator (`qemu-arm` + Mesa GLES2)

```bash
python3 scripts/passport-emu.py setup
python3 scripts/passport-emu.py verify dist/bb10-android7-m1.bar
```

`verify` unpacks the `.bar`, checks every SHA-512 asset digest in `META-INF/MANIFEST.MF`, runs `libguest_android7.so` through the real ARMv7 Bionic loader under `qemu-arm`, and launches the GLES2 UI under headless `Xvfb` to capture `emulator-screenshots/m1_startup.png`, `emulator-screenshots/m1_touch_key.png`, and `emulator-screenshots/bb10-android7.log`.

To launch an interactive Passport window on your local X11 `DISPLAY` (click + type directly):

```bash
python3 scripts/passport-emu.py start --gui dist/bb10-android7-m1.bar
```

### Option 2: Official BlackBerry 10.3.1 Simulator (VMware Player / Workstation)

1. Download the **BlackBerry 10.3.1 Simulator** (`BlackBerry10Simulator-Installer-BB10_3_1-2558-Linux-201503060031.bin`, `.exe`, or `.dmg`) from [archive.lunar-project.org/BlackBerry 10/Simulators](https://archive.lunar-project.org/BlackBerry%2010/Simulators/) and boot it in VMware with 3D graphics acceleration enabled.
2. Deploy and launch the x86 `.bar` directly over the network:
   ```bash
   ./scripts/bb10-sim-deploy.sh <SIMULATOR_IP> dist/bb10-android7-m1-x86.bar
   ```

## Testing on BlackBerry Passport

### Option A: Rooted BB10 (`Term49` / SSH) — CLI Loader Test

Copy `dist/bionic_loader_test` and `dist/libguest_android7.so` to `/accounts/1000/shared/downloads/` on the Passport, then run in a root shell:

```sh
cp /accounts/1000/shared/downloads/bionic_loader_test /tmp/
cp /accounts/1000/shared/downloads/libguest_android7.so /tmp/
chmod 755 /tmp/bionic_loader_test
/tmp/bionic_loader_test /tmp/libguest_android7.so
```

### Option B: Installing `dist/bb10-android7-m1.bar`

- **Rooted BB10 10.3.3 (`Term49` / SSH):**
  ```sh
  cp /accounts/1000/shared/downloads/bb10-android7-m1.bar /tmp/
  chown root /tmp/bb10-android7-m1.bar
  . /base/scripts/sudtools.sh
  sud_install_package /tmp/bb10-android7-m1.bar
  ```
- **DBBT / Sachesi (with Development Mode enabled):**
  Connect the Passport over USB with **Settings > Security and Privacy > Development Mode** enabled and sideload `dist/bb10-android7-m1.bar`.

After launching **BB10 Android 7** on the Passport, touch the screen and press keys on the QWERTY keyboard (press `Q` or swipe up to exit). Diagnostics and keycodes are written to:
- `/accounts/1000/shared/misc/bb10-android7.log` (or sandbox `data/bb10-android7.log` if shared access is restricted).
