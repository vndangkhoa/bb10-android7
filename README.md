# bb10-android7

Clean-room, open-source **Android 7.1.2 (API 25)** userspace compatibility runtime for the **BlackBerry Passport** (`1440x1440`, Snapdragon 801 / `armle-v7`, BlackBerry 10.3.3) and **BlackBerry 10 Simulator** (`x86`), packaged as a standalone native BB10 `.bar` application.

## Why This Exists

BlackBerry 10's built-in Android Runtime is frozen at **Android 4.3 (API 18 / Dalvik)** inside a signed, read-only QNX `/base` partition. Rather than modifying `/base` or emulating an ARM CPU with QEMU, `bb10-android7` executes standard `armeabi-v7a` / `x86` Android 7.1.2 native libraries and DEX/ART bytecode **natively on QNX** using a clean-room userspace Bionic ELF loader, QNX shim layer, in-process Dalvik/ART bytecode interpreter, JNI 1.6 bridge, and GLES2-rendered Android 7.1.2 Framework & Launcher UI.

## Target Hardware

- **Device:** BlackBerry Passport (`SQW100-1` / `1440x1440` square display, 3 GB RAM, Adreno 330 GPU, Snapdragon 801 `armle-v7`, capacitive QWERTY keyboard)
- **OS:** BlackBerry 10.3.3 (QNX Neutrino microkernel) & BlackBerry 10.3.1 Simulator (`x86`)

## Completed Milestones (M1 – M5)

1. **Milestone 1 — BB10 NDK Toolchain + Native Passport Bring-Up** *(Complete)*
   - Reproducible BB10 10.3.x NDK Docker build environment (`scripts/bbndk-run.sh`).
   - Native QNX `libscreen` + BPS + EGL/GLES2 Passport host app (`1440x1440`, touch + physical QWERTY event capture, persistent diagnostics log).
2. **Milestone 2 — Clean-Room Userspace ARMv7/x86 Bionic ELF Loader & QNX Shims** *(Complete)*
   - **M2a**: 32-bit ARM & x86 `ET_DYN` ELF loader (`bionic_dlopen`/`bionic_dlsym`/`bionic_dlclose`), SysV + GNU hash lookup, relocations, `msync` icache flush, ABI-safe QNX `pthread_mutex`/`pthread_cond` handle wrappers, and startup self-test against `libguest_android7.so`.
   - **M2b**: Recursive, cycle-safe multi-DSO `DT_NEEDED` dependency loader with refcounted module registry, `bionic_add_search_path`, `bionic_register_symbol`, `bionic_dlerror`, and 290+ Bionic->QNX shims including `poll()`-backed `epoll_*`, pipe-backed `eventfd*`, mmap-backed `ashmem` (`/dev/ashmem`), `pthread_rwlock_*`, `futex`/`syscall`, `bionic_stat32_t`, `zlib`, and C++ ABI (`__cxa_*`, `operator new/delete`).
3. **Milestone 3 — APK/AXML/ARSC Parser + Android 7.1.2 ART Bytecode Interpreter + JNI 1.6** *(Complete)*
   - Portable ZIP/APK archive reader (`src/apk/apk_reader.c`), binary AndroidManifest `AXML` (`0x00080003`) & `resources.arsc` (`0x000C0002`) parser (`src/apk/axml_parser.c`), multi-dex (`classes.dex`, `classes2.dex`, …) & native ABI extraction.
   - Register-based DEX v035/v037 (API 25) bytecode interpreter (`src/dalvik_art/`), `android.os.Build$VERSION` (`RELEASE="7.1.2"`, `SDK_INT=25`), `java.lang.*`/`java.util.*` libcore hooks, and JNI 1.6 `JNIEnv` dispatch (`Java_*` via `bionic_dlsym`, `JNI_OnLoad`, `RegisterNatives`).
4. **Milestone 4 — In-Process Android 7.1.2 Framework, GLES2 Canvas & Passport Launcher UI** *(Complete)*
   - Crisp HiDPI 8x16 bitmap font (`src/render/font_8x16.h`), software RGBA8888 2D canvas, and GLES2 ES 1.00 textured quad presenter (`src/render/gl_canvas.c`) compatible with Adreno 330, BB10 Simulator Mesa 9.1.2, and Docker Mesa.
   - In-process `PackageManager`, `ActivityManager` back-stack (`onCreate`/`onResume`/`onPause`/`onDestroy`), `View` hierarchy (`LinearLayout`, `FrameLayout`, `ScrollView`, `TextView`, `Button`, `EditText`, `SurfaceView`, `WebView`), `Looper`/`Handler`, `Toast`, `SharedPreferences`, Passport QWERTY input, Material/Nougat dark Launcher UI, persistent Android Nav Bar (`Back` / `Home` / `Info`), and live Runtime Diagnostics panel (`src/framework/`).
5. **Milestone 5 — Real APK Bridges & Sample Android 7.1.2 APKs** *(Complete)*
   - `AudioTrack` -> QNX `/dev/snd/pcmPreferredp` (with silent fallback), `HttpURLConnection` HTTP/1.1 + `WebView` bridge, and `microG`/`GoogleApiAvailability` stubs (`src/framework/android_m5_bridges.c`).
   - Bundled real Android 7.1.2 (API 25) sample APKs built via `scripts/build-sample-apk.py`:
     - `sample-api25-app.apk` (**Android 7.1.2 Demo**, `com.bb10.android7.demo`) — real AXML, `resources.arsc`, DEX v037 `MainActivity`, interactive counter `Button` + native JNI `libdemo_jni.so` (`armeabi-v7a` & `x86`), and Passport QWERTY `EditText`.
     - `bb10-notes-api25.apk` (**BB10 Notes**, `com.bb10.android7.notes`) — interactive Android 7.1.2 note pad / scratchpad app with `SharedPreferences` persistence.

## Running Your Own `.apk` Files

`PackageManager` automatically scans the following directories on launch:
- `/accounts/1000/shared/downloads/` *(drop any `.apk` here on your BlackBerry Passport or BB10 Simulator!)*
- `data/apks/` (app sandbox)
- `app/native/assets/` (bundled sample APKs)

Tap any discovered APK card in the **Android 7.1.2 App Launcher** to launch its `Activity`. Use the bottom Android Navigation Bar (`< Back`, `o Home`, `i Info`) to return to the Launcher or inspect live Bionic loader diagnostics and runtime logs. Press `Q` (when not typing in an `EditText`) or swipe up to exit.

## Build & Unit Tests

Prerequisites:
- Docker (with access to the BB10 NDK image configured in `scripts/bbndk-run.sh`)
- Android NDK r22b (`armv7a-linux-androideabi24-clang` and `i686-linux-android24-clang`)
- Host `gcc`, `python3`, `readelf`, `unzip`, `zlib` dev headers

Run the full build, sample APK generator, all host unit tests (`host_elf_test`, `test_m2b_loader`, `test_apk_art`, `test_framework_ui`), QNX ARMv7 + x86 cross-compilation, and `.bar` packaging:

```bash
./scripts/build.sh
```

Outputs in `dist/`:
- `dist/libguest_android7.so` & `dist/libguest_android7_x86.so` — Android 7 (API 24) guest self-test libraries
- `dist/libdep_math.so` & `dist/libdep_app.so` (+ `_x86.so`) — Multi-DSO `DT_NEEDED` M2b guest test libraries
- `dist/sample-api25-app.apk` & `dist/bb10-notes-api25.apk` — Bundled Android 7.1.2 (API 25) sample APKs
- `dist/bionic_loader_test` — Standalone QNX ARMv7 CLI loader test binary
- `dist/bb10-android7-host` & `dist/bb10-android7-host-x86` — Native Passport / Simulator binaries
- `dist/bb10-android7-m1.bar` (and `dist/bb10-android7.bar`) — devMode `.bar` package for BlackBerry Passport (`armle-v7`)
- `dist/bb10-android7-m1-x86.bar` — devMode `.bar` package for BlackBerry 10 Simulator (`x86`)

## Emulator Testing (No Hardware Required)

### Option 1: Built-in Docker Passport `.bar` Emulator (`qemu-arm` + Mesa GLES2)

```bash
python3 scripts/passport-emu.py setup
python3 scripts/passport-emu.py verify dist/bb10-android7-m1.bar
```

`verify` unpacks the `.bar`, validates every SHA-512 asset digest in `META-INF/MANIFEST.MF`, runs `libguest_android7.so` through the real ARMv7 Bionic loader under `qemu-arm`, and launches the full GLES2 Android 7.1.2 Launcher under headless `Xvfb`—capturing:
- `emulator-screenshots/launcher_home.png` (Android 7.1.2 Launcher showing discovered APKs)
- `emulator-screenshots/sample_app_activity.png` (live running `Android 7.1.2 Demo` Activity after launching & clicking its interactive button)
- `emulator-screenshots/bb10-android7.log`

To launch an interactive Passport window on your local X11 `DISPLAY` (click + type directly):

```bash
python3 scripts/passport-emu.py start --gui dist/bb10-android7-m1.bar
```

### Option 2: Official BlackBerry 10.3.1 Simulator (`x86`)

Deploy and launch the x86 `.bar` directly over the network:

```bash
./scripts/bb10-sim-deploy.sh <SIMULATOR_IP> dist/bb10-android7-m1-x86.bar
```

## Testing on BlackBerry Passport

- **Rooted BB10 10.3.3 (`Term49` / SSH):**
  ```sh
  cp /accounts/1000/shared/downloads/bb10-android7-m1.bar /tmp/
  chown root /tmp/bb10-android7-m1.bar
  . /base/scripts/sudtools.sh
  sud_install_package /tmp/bb10-android7-m1.bar
  ```
- **DBBT / Sachesi (Development Mode enabled):**
  Connect the Passport over USB with **Settings > Security and Privacy > Development Mode** enabled and sideload `dist/bb10-android7-m1.bar`.

Diagnostics and runtime logs are written to `/accounts/1000/shared/misc/bb10-android7.log` (or sandbox `data/bb10-android7.log`).
