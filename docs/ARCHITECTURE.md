# bb10-android7 Architecture

## Design Principle

Stock BlackBerry 10.3.3 runs on the **QNX Neutrino microkernel** (`armle-v7`) with a read-only, cryptographically signed system partition (`/base`) containing an outdated Android 4.3 (Dalvik) runtime. Because the bootloader is locked on retail Passports, `bb10-android7` operates strictly in **QNX userspace** as an independent native `.bar` application.

Unlike QEMU-based emulation, the Snapdragon 801 CPU in the Passport natively executes ARMv7-a instructions. Therefore, Android 7.1.2 `armeabi-v7a` ELF binaries and ART Java bytecode can execute at native CPU speed once Bionic's ELF format, ABI layouts, and Linux syscalls are bridged to QNX Neutrino.

---

## Layer Stack (Layers 0–5)

```text
+-------------------------------------------------------------------+
| Layer 5: App Compatibility (WebView/OAuth, Audio, microG stubs)   |
+-------------------------------------------------------------------+
| Layer 4: In-Process Android 7.1.2 Framework + Skia/GLES2 + Input  |
+-------------------------------------------------------------------+
| Layer 3: AOSP 7.1.2 ART Interpreter + libcore + BoringSSL/Conscrypt|
+-------------------------------------------------------------------+
| Layer 2: Userspace Bionic ELF Loader + ABI-Safe QNX Shim Layer    |
+-------------------------------------------------------------------+
| Layer 1: Native BB10 Host Shell (libscreen, BPS, EGL/GLES2)       |
+-------------------------------------------------------------------+
| Layer 0: QNX Neutrino 6.6 / BB10 10.3.3 Kernel & Hardware (APQ8074)|
+-------------------------------------------------------------------+
```

---

## Target Hardware Profile: BlackBerry Passport

- **SoC:** Qualcomm Snapdragon 801 (MSM8974AA / APQ8074), quad-core Krait 400 (`armle-v7`)
- **GPU:** Adreno 330 (OpenGL ES 2.0 / 3.0 via QNX `libEGL` + `libGLESv2`)
- **Display:** `1440 x 1440` square IPS (`RGBA8888`, ~453 DPI)
- **Memory:** 3 GB LPDDR3
- **Input:** Multi-touch screen + physical QWERTY keyboard with capacitive touch-scroll surface

---

## Layer 2: Userspace Bionic ELF Loader (`src/bionic_loader/`)

### ELF Loading & Relocations (`bionic_elf.c`)

Android native libraries (`armeabi-v7a`, `ET_DYN`) are loaded manually into QNX userspace rather than via QNX's `dlopen` (because QNX's dynamic linker expects QNX ELF ABIs and `libc.so.3`, whereas Android libraries import `libc.so`, `libm.so`, `liblog.so`, etc. and rely on Bionic's ABI):

1. Validate ELF32 little-endian `EM_ARM` `ET_DYN` header and program headers.
2. Compute the contiguous virtual memory span (`[min_vaddr, max_vaddr]` page-aligned to 4096 bytes) across all `PT_LOAD` segments.
3. Reserve a single contiguous mapping with `mmap(..., PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON, NOFD, 0)` so relative offsets between `PT_LOAD` segments remain invariant.
4. Copy `p_filesz` bytes per `PT_LOAD` segment and zero `p_memsz - p_filesz` BSS tail.
5. Parse `PT_DYNAMIC` entries: `DT_STRTAB`, `DT_SYMTAB`, `DT_HASH`, `DT_GNU_HASH`, `DT_REL`, `DT_RELSZ`, `DT_JMPREL`, `DT_PLTRELSZ`, `DT_INIT`, `DT_INIT_ARRAY`, `DT_INIT_ARRAYSZ`, `DT_FINI`, `DT_FINI_ARRAY`, `DT_FINI_ARRAYSZ`.
6. Apply ARM relocations:
   - `R_ARM_RELATIVE (23)`: `*loc += load_bias`
   - `R_ARM_GLOB_DAT (21)` / `R_ARM_JUMP_SLOT (22)`: resolve via internal defined symbol first, then `bionic_resolve_shim()`, then `0` if `STB_WEAK`.
   - `R_ARM_ABS32 (2)`: `*loc += sym_addr`
   - `R_ARM_COPY (20)`: copy symbol bytes when present.
7. Flush instruction cache (`msync(base, span, MS_INVALIDATE_ICACHE)` on QNX, plus `__builtin___clear_cache`) before running `DT_INIT` and `DT_INIT_ARRAY`.

### Critical QNX / Bionic ABI Deltas (`bionic_shims.c`)

Bionic and QNX libc share POSIX function names but have **incompatible struct layouts and constants**:

1. **`errno` (`__errno`):** Android NDK code calls `volatile int *__errno(void)`, whereas QNX defines `__get_errno_ptr()`. The shim bridges `__errno()` directly to QNX's per-thread `errno` pointer.
2. **`pthread_mutex_t` and `pthread_cond_t`:**
   - **Android Bionic (32-bit):** `sizeof(pthread_mutex_t) == 4` bytes (`PTHREAD_MUTEX_INITIALIZER == 0`), `sizeof(pthread_cond_t) == 4` bytes.
   - **QNX Neutrino:** `pthread_mutex_t` and `pthread_cond_t` are multi-word structs (`> 4` bytes).
   - **Solution:** Never pass an Android `pthread_mutex_t *` directly to QNX `pthread_mutex_*`. Maintain a thread-safe handle table keyed by the Android struct address (storing an allocated QNX `pthread_mutex_t *` inside or mapping the 4-byte slot to a handle table index) so static `PTHREAD_MUTEX_INITIALIZER` lazily initializes a real QNX mutex on first use without overflowing the guest's 4-byte allocation.
3. **`clock_gettime` clock IDs:** Android uses `CLOCK_REALTIME = 0`, `CLOCK_MONOTONIC = 1`, `CLOCK_PROCESS_CPUTIME_ID = 2`, `CLOCK_THREAD_CPUTIME_ID = 3`, `CLOCK_BOOTTIME = 7`. QNX uses different enum values for monotonic/realtime/cputime; the shim translates IDs explicitly.
4. **`FILE *` and `struct stat`:** Android `stdin`/`stdout`/`stderr` (`__sF` in older NDKs) and `struct stat` fields differ from QNX `FILE` and `struct stat`. All stdio/stat wrappers translate structures rather than forwarding pointers blindly.
5. **`epoll` / `eventfd` / `futex` (Milestone 2b+):** Mapped to QNX `poll()` / `ionotify()` / pipe pairs / `pthread_cond` wait queues.

---

## Why In-Process System Services (No Kernel Binder)

Stock Android relies on `/dev/binder` in the Linux kernel for IPC between apps and `system_server`. BlackBerry 10's QNX kernel has no `/dev/binder` driver. By hosting `ActivityManager`, `WindowManager`, `PackageManager`, `AssetManager`, and `SurfaceFlinger` bridges **in-process** inside the `.bar` runtime process (as `android_translation_layer` demonstrates on desktop Linux), Android framework calls become direct method/message dispatches on `Looper`/`Handler` threads without requiring any kernel driver.
