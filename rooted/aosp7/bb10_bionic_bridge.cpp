#include "bionic_loader.h"

#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/bitmap.h>
#include <android/looper.h>
#include <nativebridge/native_bridge.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <libgen.h>
#include <mutex>
#include <string>
#include <sys/link.h>
#include <unistd.h>

extern "C" __attribute__((visibility("hidden")))
void __aeabi_memset(void* dest, size_t n, int c) {
    volatile unsigned char* p = static_cast<volatile unsigned char*>(dest);
    unsigned char v = static_cast<unsigned char>(c);
    while (n--) {
        *p++ = v;
    }
}

namespace {

std::once_flag g_init_once;
std::mutex g_bridge_mutex;

void bb10_bionic_log_sink(int prio, const char* tag, const char* msg) {
    __android_log_write(prio, tag ? tag : "BionicGuest", msg ? msg : "");
}

/*
 * Android ARMv7 32-bit guest NDK code expects 32-bit off_t (int32_t) in
 * AAsset_openFileDescriptor / seek / getLength / getRemainingLength, whereas QNX
 * host compilation may define 64-bit off_t. Wrap explicitly via *64 AOSP APIs.
 */
extern "C" {

static int bb10_AAsset_openFileDescriptor(AAsset* asset, int32_t* outStart, int32_t* outLength) {
    off64_t s64 = 0;
    off64_t l64 = 0;
    int fd = AAsset_openFileDescriptor64(asset, &s64, &l64);
    if (outStart) *outStart = static_cast<int32_t>(s64);
    if (outLength) *outLength = static_cast<int32_t>(l64);
    return fd;
}

static int32_t bb10_AAsset_seek(AAsset* asset, int32_t offset, int whence) {
    return static_cast<int32_t>(AAsset_seek64(asset, static_cast<off64_t>(offset), whence));
}

static int32_t bb10_AAsset_getLength(AAsset* asset) {
    return static_cast<int32_t>(AAsset_getLength64(asset));
}

static int32_t bb10_AAsset_getRemainingLength(AAsset* asset) {
    return static_cast<int32_t>(AAsset_getRemainingLength64(asset));
}

}  // extern "C"

static void RegisterAndroidNdkSymbols() {
    bionic_register_symbol("ALooper_prepare", reinterpret_cast<void*>(&ALooper_prepare));
    bionic_register_symbol("ALooper_acquire", reinterpret_cast<void*>(&ALooper_acquire));
    bionic_register_symbol("ALooper_release", reinterpret_cast<void*>(&ALooper_release));
    bionic_register_symbol("ALooper_addFd", reinterpret_cast<void*>(&ALooper_addFd));
    bionic_register_symbol("ALooper_removeFd", reinterpret_cast<void*>(&ALooper_removeFd));
    bionic_register_symbol("ALooper_wake", reinterpret_cast<void*>(&ALooper_wake));
    bionic_register_symbol("ALooper_pollOnce", reinterpret_cast<void*>(&ALooper_pollOnce));
    bionic_register_symbol("AndroidBitmap_getInfo", reinterpret_cast<void*>(&AndroidBitmap_getInfo));
    bionic_register_symbol("AndroidBitmap_lockPixels", reinterpret_cast<void*>(&AndroidBitmap_lockPixels));
    bionic_register_symbol("AndroidBitmap_unlockPixels", reinterpret_cast<void*>(&AndroidBitmap_unlockPixels));
    bionic_register_symbol("AAssetManager_fromJava", reinterpret_cast<void*>(&AAssetManager_fromJava));
    bionic_register_symbol("AAssetManager_open", reinterpret_cast<void*>(&AAssetManager_open));
    bionic_register_symbol("AAssetManager_openDir", reinterpret_cast<void*>(&AAssetManager_openDir));

    bionic_register_symbol("AAssetDir_getNextFileName", reinterpret_cast<void*>(&AAssetDir_getNextFileName));
    bionic_register_symbol("AAssetDir_rewind", reinterpret_cast<void*>(&AAssetDir_rewind));
    bionic_register_symbol("AAssetDir_close", reinterpret_cast<void*>(&AAssetDir_close));

    bionic_register_symbol("AAsset_read", reinterpret_cast<void*>(&AAsset_read));
    bionic_register_symbol("AAsset_close", reinterpret_cast<void*>(&AAsset_close));
    bionic_register_symbol("AAsset_getBuffer", reinterpret_cast<void*>(&AAsset_getBuffer));
    bionic_register_symbol("AAsset_isAllocated", reinterpret_cast<void*>(&AAsset_isAllocated));

    bionic_register_symbol("AAsset_seek", reinterpret_cast<void*>(&bb10_AAsset_seek));
    bionic_register_symbol("AAsset_seek64", reinterpret_cast<void*>(&AAsset_seek64));
    bionic_register_symbol("AAsset_getLength", reinterpret_cast<void*>(&bb10_AAsset_getLength));
    bionic_register_symbol("AAsset_getLength64", reinterpret_cast<void*>(&AAsset_getLength64));
    bionic_register_symbol("AAsset_getRemainingLength", reinterpret_cast<void*>(&bb10_AAsset_getRemainingLength));
    bionic_register_symbol("AAsset_getRemainingLength64", reinterpret_cast<void*>(&AAsset_getRemainingLength64));
    bionic_register_symbol("AAsset_openFileDescriptor", reinterpret_cast<void*>(&bb10_AAsset_openFileDescriptor));
    bionic_register_symbol("AAsset_openFileDescriptor64", reinterpret_cast<void*>(&AAsset_openFileDescriptor64));
}

static int HostMapCb(const struct dl_phdr_info* raw_info, size_t /*size*/, void* data) {
    const std::dl_phdr_info* info = reinterpret_cast<const std::dl_phdr_info*>(raw_info);
    const char* phase = static_cast<const char*>(data);
    unsigned long lo = ~0UL;
    unsigned long hi = 0;
    if (info->dlpi_phdr != nullptr) {
        for (Elf32_Half i = 0; i < info->dlpi_phnum; i++) {
            const Elf32_Phdr& ph = info->dlpi_phdr[i];
            if (ph.p_type != PT_LOAD) {
                continue;
            }
            unsigned long seg_lo = static_cast<unsigned long>(info->dlpi_addr + ph.p_vaddr);
            unsigned long seg_hi = seg_lo + static_cast<unsigned long>(ph.p_memsz);
            if (seg_lo < lo) lo = seg_lo;
            if (seg_hi > hi) hi = seg_hi;
        }
    }
    if (lo == ~0UL) {
        lo = static_cast<unsigned long>(info->dlpi_addr);
    }
    std::fprintf(stderr, "HOSTMAP phase=%s base=0x%08lx end=0x%08lx addr=0x%08lx name=%s\n",
                 phase ? phase : "", lo, hi,
                 static_cast<unsigned long>(info->dlpi_addr),
                 (info->dlpi_name && info->dlpi_name[0]) ? info->dlpi_name : "<main>");
    return 0;
}

static void DumpHostMap(const char* phase) {
    Dl_info self_info;
    std::memset(&self_info, 0, sizeof(self_info));
    if (dladdr(reinterpret_cast<void*>(&DumpHostMap), &self_info) != 0) {
        std::fprintf(stderr, "HOSTMAP_SELF phase=%s fbase=0x%08lx fname=%s\n",
                     phase ? phase : "",
                     static_cast<unsigned long>(reinterpret_cast<uintptr_t>(self_info.dli_fbase)),
                     self_info.dli_fname ? self_info.dli_fname : "<unknown>");
    }
    dl_iterate_phdr(HostMapCb, const_cast<char*>(phase));
    std::fflush(stderr);
}

static bool BridgeInitialize(const android::NativeBridgeRuntimeCallbacks* /*runtime_cbs*/,
                             const char* private_dir,
                             const char* instruction_set) {
    std::call_once(g_init_once, []() {
        bionic_set_log_sink(bb10_bionic_log_sink);
        RegisterAndroidNdkSymbols();
        std::fprintf(stderr, "BIONIC_BRIDGE_INIT_OK shims=%zu\n", bionic_shim_count());
        DumpHostMap("init");
        std::fflush(stderr);
    });
    (void)private_dir;
    (void)instruction_set;
    return true;
}

static bool BridgeIsSupported(const char* libpath) {
    if (libpath == nullptr || *libpath == '\0') {
        return false;
    }
    int fd = ::open(libpath, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    uint8_t hdr[20];
    ssize_t n = ::read(fd, hdr, sizeof(hdr));
    ::close(fd);
    if (n < 20) {
        return false;
    }
    // Check ELF32 little-endian ARM ET_DYN
    if (hdr[0] != 0x7f || hdr[1] != 'E' || hdr[2] != 'L' || hdr[3] != 'F') {
        return false;
    }
    if (hdr[4] != 1 /* ELFCLASS32 */ || hdr[5] != 1 /* ELFDATA2LSB */) {
        return false;
    }
    uint16_t e_type = static_cast<uint16_t>(hdr[16] | (hdr[17] << 8));
    uint16_t e_machine = static_cast<uint16_t>(hdr[18] | (hdr[19] << 8));
    bool ok = (e_type == 3 /* ET_DYN */ && e_machine == 40 /* EM_ARM */);
    return ok;
}

// Chromium probes a temporary pbuffer even when the WebView itself uses
// software drawing. Keep Android native windows out of the QNX EGL API.
static bool RegisterWebViewGraphics() {
    static void* egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_NOLOAD);
    static void* gles = dlopen("libGLESv2.so.1", RTLD_LAZY | RTLD_NOLOAD);
    static const char* const names[] = {
        "eglGetProcAddress", "eglGetError", "eglQueryString", "eglGetCurrentContext",
        "eglGetCurrentDisplay", "eglGetCurrentSurface", "eglGetDisplay", "eglInitialize",
        "eglChooseConfig", "eglCreateContext", "eglCreatePbufferSurface", "eglMakeCurrent",
        "eglDestroySurface", "eglDestroyContext", "glGetString", "glGetIntegerv"
    };
    for (const char* name : names) {
        void* handle = name[0] == 'e' ? egl : gles;
        void* proc = handle ? dlsym(handle, name) : nullptr;
        if (!proc || bionic_register_symbol(name, proc) != 0) {
            std::fprintf(stderr, "WEBVIEW_GRAPHICS_UNAVAILABLE %s\n", name);
            return false;
        }
    }
    std::fprintf(stderr, "WEBVIEW_GRAPHICS_READY\n");
    return true;
}

static void* BridgeLoadLibrary(const char* libpath, int /*flag*/) {
    if (libpath == nullptr) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_bridge_mutex);
    static std::atomic<bool> dumped_first_load{false};
    if (!dumped_first_load.exchange(true)) {
        DumpHostMap("first-load");
    }
    std::string dir_str(libpath);
    size_t slash = dir_str.find_last_of('/');
    if (slash != std::string::npos && slash > 0) {
        std::string parent = dir_str.substr(0, slash);
        bionic_add_search_path(parent.c_str());
    }
    if (dir_str.substr(slash == std::string::npos ? 0 : slash + 1) == "libwebviewchromium.so"
            && !RegisterWebViewGraphics()) return nullptr;
    char errbuf[512];
    errbuf[0] = '\0';
    bionic_handle_t* handle = bionic_dlopen(libpath, errbuf, sizeof(errbuf));
    if (!handle) {
        std::fprintf(stderr, "BIONIC_BRIDGE_LOAD_ERR path=%s err=%s\n",
                     libpath, errbuf[0] ? errbuf : "unknown");
        std::fflush(stderr);
        return nullptr;
    }
    std::fprintf(stderr, "BIONIC_BRIDGE_LOAD_OK path=%s handle=%p loaded=%zu\n",
                 libpath, static_cast<void*>(handle), bionic_loaded_count());
    std::fflush(stderr);
    return static_cast<void*>(handle);
}

static void* BridgeGetTrampoline(void* handle, const char* name,
                                 const char* /*shorty*/, uint32_t /*len*/) {
    if (!handle || !name) {
        return nullptr;
    }
    std::lock_guard<std::mutex> lock(g_bridge_mutex);
    void* sym = bionic_dlsym(static_cast<bionic_handle_t*>(handle), name);
    return sym;
}

static const android::NativeBridgeRuntimeValues* BridgeGetAppEnv(const char* /*instruction_set*/) {
    return nullptr;
}

static bool BridgeIsCompatibleWith(uint32_t bridge_version) {
    return bridge_version >= 1 && bridge_version <= 2;
}

static android::NativeBridgeSignalHandlerFn BridgeGetSignalHandler(int /*signal*/) {
    return nullptr;
}

}  // namespace

extern "C" __attribute__((visibility("default")))
android::NativeBridgeCallbacks NativeBridgeItf = {
    2,
    BridgeInitialize,
    BridgeLoadLibrary,
    BridgeGetTrampoline,
    BridgeIsSupported,
    BridgeGetAppEnv,
    BridgeIsCompatibleWith,
    BridgeGetSignalHandler,
};
