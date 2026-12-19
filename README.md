<p align="center">
  <img src="assets/icon.png" alt="bb10-android7 Logo" width="100" height="100" style="border-radius: 20px; box-shadow: 0 10px 30px rgba(0,168,223,0.3);">
</p>

<h1 align="center">bb10-android7</h1>

<p align="center">
  <strong>Native Android 7.1.2 (API 25) runtime and userspace compatibility layer for BlackBerry 10 (Passport <code>1440×1440</code>, Classic Q20 <code>720×720</code> &amp; BB10 Simulator <code>x86</code>).</strong><br>
  Runs standard <code>armeabi-v7a</code> / <code>x86</code> Android 7.1.2 native libraries, DEX/ART bytecode, and modern apps (such as Facebook Lite) <strong>natively on QNX</strong>—without modifying <code>/base</code> or emulating an ARM CPU.<br>
  <i>Powered by AOSP 7.1.2 (<code>android-7.1.2_r36</code>) cross-compiled for QNX ARMv7, Adreno 330 EGL/GLES2 &amp; Skia GPU rendering, static FFmpeg 6.1.2, a built-in Wi-Fi APK Bridge, and a clean-room M1–M5 Bionic ELF loader.</i>
</p>

<p align="center">
  <a href="https://github.com/vndangkhoa/bb10-android7/stargazers"><img src="https://img.shields.io/github/stars/vndangkhoa/bb10-android7?style=for-the-badge&logo=github&color=f59e0b" alt="GitHub Stars"></a>
  <a href="#-target-hardware"><img src="https://img.shields.io/badge/Platform-BlackBerry_10_%C2%B7_Passport_%26_Q20-0ea5e9?style=for-the-badge" alt="BlackBerry 10 Passport and Q20"></a>
  <a href="#%EF%B8%8F-architecture"><img src="https://img.shields.io/badge/Runtime-Android_7.1.2_%C2%B7_API_25-10b981?style=for-the-badge" alt="Android 7.1.2 API 25"></a>
  <a href="https://git.khoavo.myds.me/vndangkhoa/bb10-android7"><img src="https://img.shields.io/badge/Forgejo-Self--Hosted-FF5722?style=for-the-badge&logo=forgejo&logoColor=white" alt="Forgejo Mirror"></a>
  <a href="https://gitlab.khoavo.myds.me/vndangkhoa/bb10-android7"><img src="https://img.shields.io/badge/GitLab-Self--Hosted-FC6D26?style=for-the-badge&logo=gitlab&logoColor=white" alt="GitLab Mirror"></a>
  <a href="#-license"><img src="https://img.shields.io/badge/License-Apache--2.0-gray?style=for-the-badge" alt="License Apache-2.0"></a>
</p>

<p align="center">
  <a href="#-why-bb10-android7"><b>Why bb10-android7?</b></a> •
  <a href="#-comparison"><b>Comparison</b></a> •
  <a href="#%EF%B8%8F-architecture"><b>Architecture</b></a> •
  <a href="#-features--milestones"><b>Features</b></a> •
  <a href="#-quick-start"><b>Quick Start</b></a> •
  <a href="#-testing--deployment"><b>Testing</b></a> •
  <a href="#-repository-structure"><b>Structure</b></a> •
  <a href="#-credits--upstream-repositories"><b>Credits</b></a> •
  <a href="#-official-mirrors"><b>Mirrors</b></a> •
  <a href="#-star-history"><b>Star History</b></a>
</p>

---

## ⚡ Why bb10-android7?

BlackBerry 10's built-in Android Runtime is frozen at **Android 4.3 (API 18 / Dalvik)** inside a signed, read-only QNX `/base` partition. Modern APKs depend on API 21–25 framework classes, ART bytecode, contemporary TLS/crypto stacks, and updated native media/graphics libraries that cannot run on stock BB10.

**bb10-android7** provides two complementary, non-destructive paths to run Android 7.1.2 natively on QNX:

- **🚀 Rooted AOSP 7.1.2 Native Runtime (`rooted/`)**: Cross-compiles real AOSP 7.1.2 (`android-7.1.2_r36`) core libraries, `libart.so` (with on-device ARMv7 AOT `dex2oat` and single-VMA QNX ELF loading), `libandroid_runtime.so`, `framework.jar`, BoringSSL/Conscrypt, Skia GPU rendering (Adreno 330 EGL/GLES2), and static **FFmpeg 6.1.2** decoders directly for QNX ARMv7—hosted inside a BB10.3.3 dark OLED manager app with **Wi-Fi APK Bridge (`:8080`)**.
- **📦 Standalone Userspace `.bar` Compatibility Runtime (`src/`)**: Clean-room, zero-root-required native BB10 `.bar` package featuring an ARMv7/x86 Bionic `ET_DYN` ELF loader, 290+ Bionic→QNX shims, APK/AXML/ARSC parser, in-process DEX v035/v037 interpreter, JNI 1.6 bridge, GLES2 canvas, and bundled sample API 25 APKs.
- **🛡️ Non-Destructive Design**: Stock `/base` and `/apps/sys.android.*/native/system` are never overwritten on disk; rooted overlays use QNX kernel `pathmgr_symlink()` in memory (`clone-stock` / `arm` / `disarm`) and unsigned libraries register via `/proc/boot/pathtrust`.
- **📐 Square-Display First**: Tuned for **BlackBerry Passport (`1440×1440`)** and **Classic Q20 (`720×720`)** square displays with scaled BB10.3 Cascades UI, physical QWERTY capture, and centered full-height video presentation for Stories/Reels.

### 🎯 Target Hardware

- **BlackBerry Passport (`SQW100-1`)**: `1440×1440` square display, Snapdragon 801 (`armle-v7`), Adreno 330 GPU, 3 GB RAM, capacitive QWERTY keyboard, BlackBerry 10.3.3 (`QNX 8.0.0`).
- **BlackBerry Classic (`Q20`) / Z30**: Scaled `720×720` UI layout support on rooted BB10.3.3 devices.
- **BlackBerry 10.3.1 Simulator (`x86`) & Docker Emulator (`qemu-arm` + Mesa GLES2)**: Local development and verification without physical hardware.

---

## 📊 Comparison

| Capability | 🚀 **bb10-android7 (Rooted AOSP 7.1.2)** | 📦 **bb10-android7 (Standalone `.bar`)** | 📱 **Stock BB10 Runtime** | 🐢 **Full CPU Emulation** |
| :--- | :---: | :---: | :---: | :---: |
| **Android API Level** | **✅ Android 7.1.2 (API 25 / ART + AOT)** | **✅ API 25 DEX v035/v037 Interpreter** | ❌ Android 4.3 (API 18 / Dalvik) | ✅ Varies |
| **Execution Model** | **✅ Native ARMv7 on QNX** | **✅ Native ARMv7 / x86 on QNX** | ✅ Native on QNX | ❌ Emulated CPU (slow) |
| **GPU & Media** | **✅ Adreno 330 EGL/GLES2 + Skia + FFmpeg 6.1.2** | ⚠️ Software RGBA canvas + GLES2 quad | ⚠️ Legacy API 18 stack | ❌ Usually software |
| **Modifies `/base` on Disk?** | **✅ No (`pathmgr_symlink` / `/var`)** | **✅ No (pure sandbox `.bar`)** | N/A | N/A |
| **Wi-Fi APK Bridge** | **✅ Built-in (`http://<ip>:8080`)** | ➖ Drops into `shared/downloads/` | ❌ Manual sideload | ❌ Manual |
| **Root Required?** | ⚠️ Yes (AutoRoot / `uid=0`) | **✅ No (devMode `.bar`)** | No | No |

---

## 🏗️ Architecture

```text
┌───────────────────────────────────────────────────────────────────────────────┐
│        BlackBerry Passport (1440×1440) / Classic Q20 (BB10.3.3 / QNX)         │
│    Physical QWERTY · Touch Input · /dev/screen (Adreno 330) · /dev/snd PCM    │
└──────────────────────────┬─────────────────────────────┬──────────────────────┘
                           │                             │
          Rooted AOSP 7.1.2 Runtime              Standalone .bar Runtime
                           ▼                             ▼
┌─────────────────────────────────────────┐   ┌─────────────────────────────────┐
│ bb10-android7-host (bb10_android7_bar.c)│   │ src/shell/main.c (Native .bar)  │
│ • BB10.3 Dark OLED Manager & Q20 scale  │   │ • BPS + libscreen + EGL/GLES2   │
│ • Built-in Wi-Fi APK Bridge (:8080)     │   │ • APK/AXML/ARSC parser          │
│ • One-time ARMv7 AOT (boot + prog-*.dex)│   │ • Clean-room Bionic ELF loader  │
├─────────────────────────────────────────┤   │ • 290+ Bionic -> QNX shims      │
│ AOSP 7.1.2 (android-7.1.2_r36) on QNX   │   │ • In-process DEX v035/v037 VM   │
│ • libart.so (SS GC, single-VMA loader)  │   │ • JNI 1.6 bridge & Launcher UI  │
│ • libandroid_runtime.so + framework.jar │   │ • AudioTrack / HTTP / microG    │
│ • Skia GPU + HarfBuzz + FreeType + ICU  │   └─────────────────────────────────┘
│ • BoringSSL + Conscrypt + OkHttp        │
│ • libmedia_jni.so + static FFmpeg 6.1.2 │
│ • libbb10_bionic_bridge / screen_bridge │
│ • rooted/qnx_compat/ + aosp7/patches/   │
└─────────────────────────────────────────┘
```

For the standalone clean-room architecture breakdown, see [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). For the non-destructive rooted switcher workflow, see [rooted/README.md](rooted/README.md).

---

## ✨ Features & Milestones

### Rooted AOSP 7.1.2 Native Runtime (`rooted/aosp7/`)

- **Native ART + On-Device AOT**: Real AOSP 7.1.2 `libart.so` (`dalvik.vm.gctype=SS`, single-VMA QNX ELF loader preventing QNX `vm_mapping` panics), `libart-compiler.so`, and `libdex2oat.so` compiling `boot.art`/`boot.oat`, launcher, APK, and dynamic `prog-*.dex` modules on device.
- **Hardware-Accelerated Graphics & Video**: QNX `libscreen` + Adreno 330 EGL/GLES2 Skia rendering (`libbb10screen_bridge.so`), `RenderNode` transform matrix support, software-layer stripping, `MediaCodec` backed by static **FFmpeg 6.1.2** (`h264`, `aac`, `mp3`, `opus`, `vp8`, `vp9`, `mpeg4`, `swscale`, `swresample`), QNX PCM audio output, and centered full-height Story/Reels playback.
- **Memory & Stability Hardening**: `WeakReference<View>` surface owner tracking with frame-bitmap cleanup on detach/release to prevent OOM retain cycles across Stories/Reels/tab switches, plus `ActivityManager` memory-class capping (`96 MB` / `128 MB`) alongside a `208 MB` ART heap.
- **BB10.3 Manager & Wi-Fi Bridge**: Dark OLED Q20/Passport-scaled manager UI (`bb10_android7_bar.c`) with preloading, Home Screen shortcut pinning, and a built-in HTTP **Wi-Fi Bridge (`:8080`)** for uploading `.apk` files directly from any browser on the same LAN.
- **Reproducible QNX Patch Set**: Tracked patches in [rooted/aosp7/patches](rooted/aosp7/patches) covering `art`, `libcore`, `frameworks/base`, `frameworks/native`, `external/skia`, and `system/core`, plus Bionic/Linux header shims in [rooted/qnx_compat](rooted/qnx_compat).

### Completed Standalone `.bar` Milestones (M1 – M5)

1. **M1 — BB10 NDK Toolchain & Native Passport Bring-Up**: Dockerized BB10 10.3.x NDK environment (`scripts/bbndk-run.sh`) and native `libscreen` + BPS + EGL/GLES2 host shell (`1440×1440`).
2. **M2 — Clean-Room Bionic ELF Loader & QNX Shims**: Multi-DSO `DT_NEEDED` 32-bit ARM/x86 `ET_DYN` loader (`bionic_dlopen`/`bionic_dlsym`/`bionic_dlclose`), SysV/GNU hash lookup, `msync` icache flush, and 290+ QNX shims (`epoll`, `eventfd`, `ashmem`, `pthread_rwlock`, `futex`/`syscall`, `bionic_net_compat`, `zlib`, C++ ABI).
3. **M3 — APK/AXML/ARSC Parser + DEX v035/v037 VM + JNI 1.6**: Multi-dex archive parser, binary `AXML` / `resources.arsc` reader, register-based interpreter (`RELEASE="7.1.2"`, `SDK_INT=25`), libcore hooks, and JNI 1.6 dispatch.
4. **M4 — In-Process Framework, GLES2 Canvas & Launcher UI**: HiDPI `8×16` bitmap font, RGBA8888 software canvas + GLES2 quad presenter, `PackageManager`, `ActivityManager`, `View` hierarchy, `SharedPreferences`, Passport QWERTY input, and diagnostics panel.
5. **M5 — Bridges & Sample API 25 APKs**: QNX `AudioTrack`, HTTP/1.1 `HttpURLConnection`, `WebView`, `microG` stubs, and bundled sample APKs (`sample-api25-app.apk` and `bb10-notes-api25.apk`).

---

## 🚀 Quick Start

### Prerequisites

- **Docker** (with access to the BB10 NDK image configured in `scripts/bbndk-run.sh`, default `novelprofessor/bbndk:latest`)
- **Android NDK r22b** (`armv7a-linux-androideabi24-clang` and `i686-linux-android24-clang`)
- **Android SDK** (`d8`, `aapt`, `aidl`) and **OpenJDK 8+** (`javac`) — for building AOSP 7.1.2 JARs
- **Host LLVM/Clang** (for `rooted/toolchain/qnx-armv7-clang++.sh` C++14 cross-compilation)
- **Host tools**: `gcc`, `python3`, `readelf`, `unzip`, `curl`, `tar`, `zlib` dev headers

### Option A: Build the Standalone `.bar` & Run Unit Tests

Runs the sample APK generator, host unit tests (`host_elf_test`, `test_m2b_loader`, `test_apk_art`, `test_framework_ui`), QNX ARMv7 + x86 cross-compilation, and `.bar` packaging:

```bash
./scripts/build.sh
```

Outputs in `dist/`:
- `dist/bb10-android7-m1.bar` / `dist/bb10-android7.bar` — Passport (`armle-v7`) devMode `.bar`
- `dist/bb10-android7-m1-x86.bar` — BB10 Simulator (`x86`) devMode `.bar`
- `dist/bb10-android7-host` & `dist/bb10-android7-host-x86` — Native host binaries
- `dist/sample-api25-app.apk` & `dist/bb10-notes-api25.apk` — Bundled API 25 sample APKs
- `dist/libguest_android7*.so`, `dist/libdep_*.so`, `dist/bionic_loader_test` — Loader test binaries

### Option B: Build the Rooted AOSP 7.1.2 Runtime (`rooted/`)

```bash
# 1. Verify QNX/Clang toolchain wrapper and build the rooted switcher bundle
./rooted/toolchain/verify-toolchain.sh
./rooted/scripts/build-rooted-bundle.sh
./rooted/tests/test_rooted_kit.sh

# 2. Fetch the 26 targeted AOSP 7.1.2 (android-7.1.2_r36) repos into build/aosp7/
./rooted/aosp7/fetch-aosp7.sh

# 3. Apply QNX patches from rooted/aosp7/patches/ to build/aosp7/<repo>
#    (art_qnx.patch, libcore_qnx.patch, frameworks_base_qnx.patch,
#     frameworks_native_qnx.patch, external_skia_qnx.patch, system_core_qnx.patch)

# 4. Cross-compile core stack, ART, FFmpeg 6.1.2, graphics/UI, Java JARs & bridges
./rooted/aosp7/build-ffmpeg-qnx.sh
./rooted/aosp7/build-core.sh
./rooted/aosp7/build-libcore-deps.sh
./rooted/aosp7/build-libcore-native.sh
./rooted/aosp7/build-conscrypt-native.sh
./rooted/aosp7/build-art.sh
./rooted/aosp7/build-art-compiler.sh
./rooted/aosp7/build-dex2oat.sh
./rooted/aosp7/build-graphics-deps.sh
./rooted/aosp7/build-framework-deps.sh
./rooted/aosp7/build-ui-servers-deps.sh
./rooted/aosp7/build-bootclasspath.sh
./rooted/aosp7/build-bootclasspath-ext.sh
./rooted/aosp7/build-framework-jar.sh
./rooted/aosp7/build-services-jar.sh
./rooted/aosp7/build-app-process.sh
./rooted/aosp7/build-apphost.sh
./rooted/aosp7/build-bionic-bridge.sh
./rooted/aosp7/build-media-jni-stub.sh
./rooted/aosp7/build-screen-bridge.sh
./rooted/aosp7/launcher/build-launcher.sh
```

> **Tip:** Deploy staged artifacts to a rooted Passport over SSH with `./rooted/aosp7/deploy-aosp7.sh`. Never overwrite `/var/bb10-android7-root/aosp7/bin/app_process32` directly over SSH (BB10 `pathtrust`).

### Running Your Own `.apk` Files

- **Wi-Fi Bridge (Rooted Manager)**: Open **BB10 Android 7 → Wi-Fi Bridge** and visit `http://<device-ip>:8080` from any browser on the same LAN to upload or manage `.apk` files.
- **Downloads Folder**: Drop any `.apk` into `/accounts/1000/shared/downloads/` (also scans `data/apks/` and `app/native/assets/`).
- **Navigation**: In standalone mode, use `< Back`, `o Home`, `i Info`, press `Q` (outside text fields), or swipe up to exit.

---

## 🧪 Testing & Deployment

### Option 1: Docker Passport `.bar` Emulator (`qemu-arm` + Mesa GLES2)

```bash
python3 scripts/passport-emu.py setup
python3 scripts/passport-emu.py verify dist/bb10-android7-m1.bar
```

`verify` unpacks the `.bar`, checks every SHA-512 digest in `META-INF/MANIFEST.MF`, executes `libguest_android7.so` through the ARMv7 Bionic loader under `qemu-arm`, and renders the GLES2 Launcher under headless `Xvfb`—saving screenshots to `emulator-screenshots/`.

Interactive GUI mode on your local X11 `DISPLAY`:

```bash
python3 scripts/passport-emu.py start --gui dist/bb10-android7-m1.bar
```

### Option 2: BlackBerry 10.3.1 Simulator (`x86`)

```bash
./scripts/bb10-sim-deploy.sh <SIMULATOR_IP> dist/bb10-android7-m1-x86.bar
```

### Option 3: Physical BlackBerry Passport (`10.3.3`)

- **Rooted BB10 (`Term49` / SSH):**
  ```sh
  cp /accounts/1000/shared/downloads/bb10-android7-m1.bar /tmp/
  chown root /tmp/bb10-android7-m1.bar
  . /base/scripts/sudtools.sh
  sud_install_package /tmp/bb10-android7-m1.bar
  ```
- **DBBT / Sachesi (Development Mode):** Connect over USB with **Settings → Security and Privacy → Development Mode** enabled and sideload `dist/bb10-android7-m1.bar`.

Runtime logs are written to `/var/bb10-android7-root/aosp7/logs/bar_launch.log` (rooted AOSP 7.1.2 host) and `/accounts/1000/shared/misc/bb10-android7.log` or `data/bb10-android7.log` (standalone `.bar`).

---

## 📁 Repository Structure

```text
bb10-android7/
├── assets/                   # App icon & BB10 asset index
├── bar-descriptor.xml        # Passport (armle-v7) BAR package descriptor
├── bar-descriptor-x86.xml    # BB10 Simulator (x86) BAR package descriptor
├── docker/
│   └── Dockerfile.emu        # Debian Bookworm + qemu-arm + Mesa GLES2 + Xvfb emulator image
├── docs/
│   └── ARCHITECTURE.md       # Clean-room userspace runtime architecture notes
├── rooted/
│   ├── README.md             # Non-destructive overlay & rooted switcher guide
│   ├── aosp7/                # AOSP 7.1.2 fetch/build/deploy scripts & native bridges
│   │   ├── bar/              # BB10.3 Dark OLED Manager UI + Wi-Fi Bridge (:8080)
│   │   ├── compat/           # Apache Commons Codec Hex / DecoderException shims
│   │   ├── launcher/         # Aosp7ApkLauncher, Aosp7HostContext, QnxScreenBridge
│   │   └── patches/          # Refreshed QNX patches for AOSP 7.1.2 repositories
│   ├── packaging/APKBUILD    # Packaging metadata for the rooted switcher kit
│   ├── qnx_compat/           # Linux/Bionic compatibility headers & stubs for QNX
│   ├── scripts/              # Root probe, pathmgr overlay switch & bundle builder
│   ├── tests/                # Rooted kit & Passport smoke tests
│   └── toolchain/            # Host Clang -> BBNDK QNX ARMv7 cross-compile wrappers
├── scripts/                  # build.sh, bbndk-run.sh, passport-emu.py, deploy helpers
├── src/
│   ├── apk/                  # ZIP/APK, binary AXML & resources.arsc parsers
│   ├── bionic_loader/        # ARMv7/x86 ET_DYN Bionic loader, QNX & net compat shims
│   ├── dalvik_art/           # DEX v035/v037 VM, libcore hooks, JNI 1.6, net/IO, graphics
│   ├── framework/            # Android 7.1.2 Views, Canvas, Launcher UI & M5 bridges
│   ├── render/               # 8x16 bitmap font & GLES2 textured quad presenter
│   └── shell/                # Native BB10 libscreen/BPS host entry point
└── tests/                    # Host unit tests & net_compat_probe
```

---

## 🙏 Credits & Upstream Repositories

This project is built on the shoulders of the open-source Android, media, compiler, and BlackBerry 10 communities. Every upstream repository referenced by our build scripts keeps its own original license.

### AOSP 7.1.2 (`android-7.1.2_r36`) — 26 Repositories

Cloned from [`https://android.googlesource.com`](https://android.googlesource.com) via [rooted/aosp7/fetch-aosp7.sh](rooted/aosp7/fetch-aosp7.sh):

| Category | Repositories | License |
| :--- | :--- | :--- |
| **Core OS & Runtime** | [`platform/system/core`](https://android.googlesource.com/platform/system/core/+/refs/tags/android-7.1.2_r36) · [`platform/libnativehelper`](https://android.googlesource.com/platform/libnativehelper/+/refs/tags/android-7.1.2_r36) · [`platform/art`](https://android.googlesource.com/platform/art/+/refs/tags/android-7.1.2_r36) · [`platform/libcore`](https://android.googlesource.com/platform/libcore/+/refs/tags/android-7.1.2_r36) · [`platform/hardware/libhardware`](https://android.googlesource.com/platform/hardware/libhardware/+/refs/tags/android-7.1.2_r36) | Apache-2.0 / GPLv2 (ClassPath Exception in OpenJDK parts) |
| **Framework, UI & Graphics** | [`platform/frameworks/base`](https://android.googlesource.com/platform/frameworks/base/+/refs/tags/android-7.1.2_r36) · [`platform/frameworks/native`](https://android.googlesource.com/platform/frameworks/native/+/refs/tags/android-7.1.2_r36) · [`platform/frameworks/minikin`](https://android.googlesource.com/platform/frameworks/minikin/+/refs/tags/android-7.1.2_r36) · [`platform/external/skia`](https://android.googlesource.com/platform/external/skia/+/refs/tags/android-7.1.2_r36) · [`platform/external/freetype`](https://android.googlesource.com/platform/external/freetype/+/refs/tags/android-7.1.2_r36) · [`platform/external/harfbuzz_ng`](https://android.googlesource.com/platform/external/harfbuzz_ng/+/refs/tags/android-7.1.2_r36) | Apache-2.0 / BSD-3-Clause / FTL / MIT |
| **Image Codecs** | [`platform/external/libpng`](https://android.googlesource.com/platform/external/libpng/+/refs/tags/android-7.1.2_r36) · [`platform/external/libjpeg-turbo`](https://android.googlesource.com/platform/external/libjpeg-turbo/+/refs/tags/android-7.1.2_r36) · [`platform/external/webp`](https://android.googlesource.com/platform/external/webp/+/refs/tags/android-7.1.2_r36) · [`platform/external/giflib`](https://android.googlesource.com/platform/external/giflib/+/refs/tags/android-7.1.2_r36) | libpng / IJG+BSD / BSD-3-Clause / MIT |
| **TLS, Crypto & Networking** | [`platform/external/boringssl`](https://android.googlesource.com/platform/external/boringssl/+/refs/tags/android-7.1.2_r36) · [`platform/external/conscrypt`](https://android.googlesource.com/platform/external/conscrypt/+/refs/tags/android-7.1.2_r36) · [`platform/external/okhttp`](https://android.googlesource.com/platform/external/okhttp/+/refs/tags/android-7.1.2_r36) · [`platform/external/bouncycastle`](https://android.googlesource.com/platform/external/bouncycastle/+/refs/tags/android-7.1.2_r36) | OpenSSL+ISC / Apache-2.0 / MIT |
| **Core Libs, XML, DB & Memory** | [`platform/external/icu`](https://android.googlesource.com/platform/external/icu/+/refs/tags/android-7.1.2_r36) · [`platform/external/expat`](https://android.googlesource.com/platform/external/expat/+/refs/tags/android-7.1.2_r36) · [`platform/external/apache-xml`](https://android.googlesource.com/platform/external/apache-xml/+/refs/tags/android-7.1.2_r36) · [`platform/external/sqlite`](https://android.googlesource.com/platform/external/sqlite/+/refs/tags/android-7.1.2_r36) · [`platform/external/lz4`](https://android.googlesource.com/platform/external/lz4/+/refs/tags/android-7.1.2_r36) · [`platform/external/dlmalloc`](https://android.googlesource.com/platform/external/dlmalloc/+/refs/tags/android-7.1.2_r36) · [`platform/external/fdlibm`](https://android.googlesource.com/platform/external/fdlibm/+/refs/tags/android-7.1.2_r36) | Unicode / MIT / Apache-2.0 / Public Domain / BSD-2-Clause |

### Media, Toolchains, Emulation & Compatibility Dependencies

| Project / Artifact | Used In | Purpose |
| :--- | :--- | :--- |
| [**FFmpeg 6.1.2**](https://ffmpeg.org/releases/ffmpeg-6.1.2.tar.xz) | [build-ffmpeg-qnx.sh](rooted/aosp7/build-ffmpeg-qnx.sh) | Static QNX ARMv7 `libavcodec`, `libswscale`, `libswresample`, and `libavutil` decoders (`h264`, `aac`, `mp3`, `opus`, `vp8`, `vp9`, `mpeg4`) |
| [**Robolectric `android-all` 11**](https://repo1.maven.org/maven2/org/robolectric/android-all/11-robolectric-6757853/android-all-11-robolectric-6757853.jar) | [build-aosp-boot-dex.sh](scripts/build-aosp-boot-dex.sh) | Optional boot DEX build helper for standalone experimentation |
| [**`novelprofessor/bbndk`**](https://hub.docker.com/r/novelprofessor/bbndk) | [bbndk-run.sh](scripts/bbndk-run.sh) | Containerized BlackBerry 10 Native SDK (`10.3.1`) cross-compiler & `blackberry-nativepackager` |
| **Android SDK & NDK r22b** | [build.sh](scripts/build.sh), `rooted/aosp7/build-*.sh` | `d8`, `aapt`, `aidl`, and NDK Clang targets for sample APKs and Bionic guest test libraries |
| **LLVM / Clang & OpenJDK** | [qnx-armv7-clang++.sh](rooted/toolchain/qnx-armv7-clang++.sh) | Host C++14 cross-compilation frontend targeting QNX ARMv7 and `javac` compilation |
| **Debian Bookworm · QEMU User · Mesa · Xvfb** | [Dockerfile.emu](docker/Dockerfile.emu) | Headless/GUI Passport `.bar` emulator (`qemu-arm` + software GLES2) |
| **OpenSSL & zlib** | [Dockerfile.emu](docker/Dockerfile.emu), `scripts/build.sh` | Host/target TLS and archive compression development libraries |
| **Apache Commons Codec (API compat)** | [rooted/aosp7/compat](rooted/aosp7/compat) | Clean minimal `Hex` and `DecoderException` compatibility classes |

### BlackBerry 10 Community & Companion Projects

- **`newdroid` concept**: Inspired the non-destructive QNX overlay approach documented in [rooted/README.md](rooted/README.md).
- **BlackBerry 10 AutoRoot**: Rooted QNX `10.3.3.3216` SSH/overlay workflow (`deploy-aosp7.sh` / `stage-system-overlay.sh`).
- [**`vndangkhoa/kv-bb`**](https://github.com/vndangkhoa/kv-bb): Companion BlackBerry 10 app ecosystem and AutoRoot firmware/tooling workspace.

---

## 🌟 Official Mirrors

| Platform | URL |
| :--- | :--- |
| **GitHub** | [`https://github.com/vndangkhoa/bb10-android7`](https://github.com/vndangkhoa/bb10-android7) |
| **Forgejo (Self-Hosted)** | [`https://git.khoavo.myds.me/vndangkhoa/bb10-android7`](https://git.khoavo.myds.me/vndangkhoa/bb10-android7) |
| **GitLab (Self-Hosted)** | [`https://gitlab.khoavo.myds.me/vndangkhoa/bb10-android7`](https://gitlab.khoavo.myds.me/vndangkhoa/bb10-android7) |

---

## ⭐ Star History

<p align="center">
  <a href="https://star-history.com/#vndangkhoa/bb10-android7&Date">
    <img src="https://api.star-history.com/svg?repos=vndangkhoa/bb10-android7&type=Date" alt="bb10-android7 Star History" width="75%">
  </a>
</p>

---

## 📄 License

The rooted switcher packaging metadata in [rooted/packaging/APKBUILD](rooted/packaging/APKBUILD) specifies **Apache-2.0**. All upstream AOSP 7.1.2 repositories, FFmpeg, and third-party dependencies retain their respective licenses as credited above.

Developed with ❤️ by **Khoa Vo ([@vndangkhoa](https://github.com/vndangkhoa))**.
