#include <jni.h>
#include <atomic>
#include <stdio.h>

int bb10_apphost_main(int argc, char* const argv[]); // app_main.cpp main, renamed via -Dmain=

static std::atomic<int> g_launch(0);
static std::atomic<int> g_state(0); // 0=starting 1=preloaded/waiting 2=window created -1=exited/failed
static void* g_adopt_ctx = nullptr;
static void* g_adopt_win = nullptr;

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
    int rc = bb10_apphost_main(argc, argv);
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
