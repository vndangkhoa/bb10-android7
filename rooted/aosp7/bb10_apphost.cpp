#include <jni.h>
#include <atomic>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

int bb10_apphost_main(int argc, char* const argv[]); // app_main.cpp main, renamed via -Dmain=

static std::atomic<int> g_launch(0);
static std::atomic<int> g_state(0); // 0=starting 1=preloaded/waiting 2=window created -1=exited/failed
static void* g_adopt_ctx = nullptr;
static void* g_adopt_win = nullptr;

static bool is_compact_memory_device() {
    const char* low_ram = getenv("AOSP7_LOW_RAM");
    if (low_ram && low_ram[0] == '1' && low_ram[1] == '\0') return true;
    if (low_ram && low_ram[0] == '0' && low_ram[1] == '\0') return false;
    const char* screen_w = getenv("AOSP7_SCREEN_W");
    if (screen_w && screen_w[0]) {
        int w = atoi(screen_w);
        if (w > 0 && w <= 720) return true;
    }
    return false;
}

static int parse_mb_suffix(const char* val) {
    if (!val || !val[0]) return -1;
    char* end = nullptr;
    long n = strtol(val, &end, 10);
    if (end == val || n <= 0) return -1;
    if (*end == 'm' || *end == 'M') {
        return (int)n;
    }
    if (*end == 'k' || *end == 'K') {
        return (int)(n / 1024);
    }
    return -1;
}

extern "C" __attribute__((visibility("default"))) void bb10_apphost_set_window(void* ctx, void* win) {
    g_adopt_ctx = ctx;
    g_adopt_win = win;
}

extern "C" __attribute__((visibility("default"))) int bb10_apphost_get_window(void** ctx, void** win) {
    if (!g_adopt_ctx || !g_adopt_win || !ctx || !win) return 0;
    *ctx = g_adopt_ctx;
    *win = g_adopt_win;
    return 1;
}

extern "C" __attribute__((visibility("default"))) void bb10_apphost_request_launch() {
    g_launch.store(1);
}

extern "C" __attribute__((visibility("default"))) int bb10_apphost_state() {
    return g_state.load();
}

extern "C" __attribute__((visibility("default"))) int bb10_apphost_run(int argc, char** argv) {
    int rc = 0;
    if (argc > 0 && argv && is_compact_memory_device()) {
        std::vector<std::string> owned;
        owned.reserve((size_t)argc + 8);
        owned.emplace_back(argv[0]);

        std::string chosen_xmx = "144m";
        std::string chosen_growth = "128m";
        bool inserted_extra = false;

        int i = 1;
        for (; i < argc; ++i) {
            const char* a = argv[i];
            if (!a) break;
            if (a[0] != '-') {
                owned.emplace_back("-XX:HeapMinFree=16m");
                owned.emplace_back("-XX:HeapMaxFree=32m");
                owned.emplace_back("-Xjitwarmupthreshold:500");
                inserted_extra = true;
                break;
            }
            if (strncmp(a, "-Xms", 4) == 0) {
                owned.emplace_back("-Xms48m");
            } else if (strncmp(a, "-Xmx", 4) == 0) {
                int mb = parse_mb_suffix(a + 4);
                if (mb > 0 && mb <= 144) {
                    chosen_xmx = a + 4;
                    owned.emplace_back(a);
                } else {
                    chosen_xmx = "144m";
                    owned.emplace_back("-Xmx144m");
                }
            } else if (strncmp(a, "-XX:HeapGrowthLimit=", 20) == 0) {
                int mb = parse_mb_suffix(a + 20);
                if (mb > 0 && mb <= 128) {
                    chosen_growth = a + 20;
                    owned.emplace_back(a);
                } else {
                    chosen_growth = "128m";
                    owned.emplace_back("-XX:HeapGrowthLimit=128m");
                }
            } else if (strncmp(a, "-XX:HeapTargetUtilization=", 26) == 0) {
                owned.emplace_back("-XX:HeapTargetUtilization=0.65");
            } else if (strncmp(a, "-Xjitthreshold:", 15) == 0) {
                owned.emplace_back("-Xjitthreshold:1000");
            } else if (strncmp(a, "-Xjitinitialsize:", 17) == 0) {
                owned.emplace_back("-Xjitinitialsize:2m");
            } else if (strncmp(a, "-Xjitmaxsize:", 13) == 0) {
                owned.emplace_back("-Xjitmaxsize:5m");
            } else if (strncmp(a, "-XX:HeapMinFree=", 16) == 0 ||
                       strncmp(a, "-XX:HeapMaxFree=", 16) == 0 ||
                       strcmp(a, "-XX:LowMemoryMode") == 0 ||
                       strncmp(a, "-Xjitwarmupthreshold:", 21) == 0) {
                continue;
            } else {
                owned.emplace_back(a);
            }
        }
        if (!inserted_extra) {
            owned.emplace_back("-XX:HeapMinFree=16m");
            owned.emplace_back("-XX:HeapMaxFree=32m");
            owned.emplace_back("-Xjitwarmupthreshold:500");
        }
        for (; i < argc; ++i) {
            if (argv[i]) owned.emplace_back(argv[i]);
        }

        std::vector<char*> new_argv;
        new_argv.reserve(owned.size() + 1);
        for (auto& s : owned) new_argv.push_back(const_cast<char*>(s.c_str()));
        new_argv.push_back(nullptr);

        fprintf(stderr,
                "BB10_APPHOST compact_mem=1 xms=48m xmx=%s growth=%s jit_thresh=1000 jit_max=5m\n",
                chosen_xmx.c_str(), chosen_growth.c_str());
        fflush(stderr);
        rc = bb10_apphost_main((int)owned.size(), new_argv.data());
    } else {
        rc = bb10_apphost_main(argc, argv);
    }
    fprintf(stderr, "BB10_APPHOST main returned rc=%d\n", rc);
    fflush(stderr);
    g_state.store(-1);
    return rc;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_org_bb10_aosp7_Aosp7ApkLauncher_nativeLaunchRequested(JNIEnv*, jclass) {
    return g_launch.load() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_org_bb10_aosp7_Aosp7ApkLauncher_nativeSetHostState(JNIEnv*, jclass, jint s) {
    g_state.store((int)s);
}
