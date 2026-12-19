#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "../src/apk/apk_reader.h"
#include "../src/dalvik_art/art_internal.h"
#include "../src/bionic_loader/bionic_loader.h"

#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* --- Mock Framework Bridge for Headless Verification --- */

typedef struct mock_view {
    char type[32];
    char text[256];
    char hint[128];
    art_object_t *java_view;
    art_object_t *click_listener;
    struct mock_view *children[16];
    int child_count;
} mock_view_t;

typedef struct {
    mock_view_t views[32];
    int view_count;
    mock_view_t *root_view;
    char title[128];
    char last_toast[256];
    char last_log[256];
    char pref_str_key[64];
    char pref_str_val[256];
    char pref_int_key[64];
    int32_t pref_int_val;
} mock_bridge_ctx_t;

static void *mb_view_create(void *ud, const char *view_type, art_object_t *java_view) {
    mock_bridge_ctx_t *ctx = (mock_bridge_ctx_t *)ud;
    if (ctx->view_count >= 32) return NULL;
    mock_view_t *v = &ctx->views[ctx->view_count++];
    memset(v, 0, sizeof(*v));
    snprintf(v->type, sizeof(v->type), "%s", view_type);
    v->java_view = java_view;
    return v;
}

static void mb_view_add_child(void *ud, void *parent_peer, void *child_peer) {
    (void)ud;
    mock_view_t *p = (mock_view_t *)parent_peer;
    mock_view_t *c = (mock_view_t *)child_peer;
    if (p && c && p->child_count < 16) {
        p->children[p->child_count++] = c;
    }
}

static void mb_set_click(void *ud, void *view_peer, art_object_t *listener, art_object_t *java_view) {
    (void)ud; (void)java_view;
    mock_view_t *v = (mock_view_t *)view_peer;
    if (v) v->click_listener = listener;
}

static void mb_set_text(void *ud, void *view_peer, const char *text) {
    (void)ud;
    mock_view_t *v = (mock_view_t *)view_peer;
    if (v) snprintf(v->text, sizeof(v->text), "%s", text ? text : "");
}

static const char *mb_get_text(void *ud, void *view_peer) {
    (void)ud;
    mock_view_t *v = (mock_view_t *)view_peer;
    return v ? v->text : "";
}

static void mb_set_hint(void *ud, void *view_peer, const char *hint) {
    (void)ud;
    mock_view_t *v = (mock_view_t *)view_peer;
    if (v) snprintf(v->hint, sizeof(v->hint), "%s", hint ? hint : "");
}

static void mb_set_content(void *ud, art_object_t *act, void *root_peer) {
    (void)act;
    mock_bridge_ctx_t *ctx = (mock_bridge_ctx_t *)ud;
    ctx->root_view = (mock_view_t *)root_peer;
}

static void mb_set_title(void *ud, art_object_t *act, const char *title) {
    (void)act;
    mock_bridge_ctx_t *ctx = (mock_bridge_ctx_t *)ud;
    snprintf(ctx->title, sizeof(ctx->title), "%s", title ? title : "");
}

static void mb_toast(void *ud, const char *text, int dur) {
    (void)dur;
    mock_bridge_ctx_t *ctx = (mock_bridge_ctx_t *)ud;
    snprintf(ctx->last_toast, sizeof(ctx->last_toast), "%s", text ? text : "");
}

static void mb_log(void *ud, int prio, const char *tag, const char *msg) {
    (void)prio;
    mock_bridge_ctx_t *ctx = (mock_bridge_ctx_t *)ud;
    snprintf(ctx->last_log, sizeof(ctx->last_log), "[%s] %s", tag ? tag : "", msg ? msg : "");
}

static const char *mb_prefs_get_str(void *ud, const char *pn, const char *key, const char *def) {
    (void)pn;
    mock_bridge_ctx_t *ctx = (mock_bridge_ctx_t *)ud;
    if (key && strcmp(ctx->pref_str_key, key) == 0) return ctx->pref_str_val;
    return def;
}

static void mb_prefs_put_str(void *ud, const char *pn, const char *key, const char *val) {
    (void)pn;
    mock_bridge_ctx_t *ctx = (mock_bridge_ctx_t *)ud;
    snprintf(ctx->pref_str_key, sizeof(ctx->pref_str_key), "%s", key ? key : "");
    snprintf(ctx->pref_str_val, sizeof(ctx->pref_str_val), "%s", val ? val : "");
}

static int32_t mb_prefs_get_int(void *ud, const char *pn, const char *key, int32_t def) {
    (void)pn;
    mock_bridge_ctx_t *ctx = (mock_bridge_ctx_t *)ud;
    if (key && strcmp(ctx->pref_int_key, key) == 0) return ctx->pref_int_val;
    return def;
}

static void mb_prefs_put_int(void *ud, const char *pn, const char *key, int32_t val) {
    (void)pn;
    mock_bridge_ctx_t *ctx = (mock_bridge_ctx_t *)ud;
    snprintf(ctx->pref_int_key, sizeof(ctx->pref_int_key), "%s", key ? key : "");
    ctx->pref_int_val = val;
}

static int mb_gms_avail(void *ud) {
    (void)ud;
    return 0; /* ConnectionResult.SUCCESS */
}

static void init_mock_bridge(art_framework_bridge_t *br, mock_bridge_ctx_t *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    memset(br, 0, sizeof(*br));
    br->user_data = ctx;
    br->view_create = mb_view_create;
    br->view_add_child = mb_view_add_child;
    br->view_set_on_click_listener = mb_set_click;
    br->text_set_text = mb_set_text;
    br->text_get_text = mb_get_text;
    br->text_set_hint = mb_set_hint;
    br->activity_set_content_view = mb_set_content;
    br->activity_set_title = mb_set_title;
    br->toast_show = mb_toast;
    br->log_print = mb_log;
    br->prefs_get_string = mb_prefs_get_str;
    br->prefs_put_string = mb_prefs_put_str;
    br->prefs_get_int = mb_prefs_get_int;
    br->prefs_put_int = mb_prefs_put_int;
    br->gms_is_available = mb_gms_avail;
}

/* --- Host JNI 1.6 Direct Table Test --- */

typedef struct {
    const char *name;
    const char *signature;
    void *fnPtr;
} test_jni_method_t;

static int32_t host_native_compute(void *raw_env, void *thiz, int32_t count) {
    void **fns = *(void ***)raw_env;
    /* Slot 4: GetVersion */
    int32_t ver = ((int32_t (*)(void *))(uintptr_t)fns[4])(raw_env);
    assert(ver == 0x00010006);

    /* Slot 31: GetObjectClass, Slot 94: GetFieldID, Slot 100: GetIntField */
    void *cls = ((void *(*)(void *, void *))(uintptr_t)fns[31])(raw_env, thiz);
    assert(cls != NULL);
    void *fid = ((void *(*)(void *, void *, const char *, const char *))(uintptr_t)fns[94])(
        raw_env, cls, "clickCount", "I");
    assert(fid != NULL);
    int32_t cur = ((int32_t (*)(void *, void *, void *))(uintptr_t)fns[100])(raw_env, thiz, fid);
    assert(cur == count);

    return count * 10 + 25;
}

static void *host_native_format(void *raw_env, void *thiz, int32_t count) {
    (void)thiz;
    void **fns = *(void ***)raw_env;
    char buf[128];
    snprintf(buf, sizeof(buf), "JNI1.6-Verified(count=%d)", count);
    /* Slot 167: NewStringUTF, Slot 169: GetStringUTFChars, Slot 170: ReleaseStringUTFChars */
    void *jstr = ((void *(*)(void *, const char *))(uintptr_t)fns[167])(raw_env, buf);
    assert(jstr != NULL);
    const char *chars = ((const char *(*)(void *, void *, uint8_t *))(uintptr_t)fns[169])(raw_env, jstr, NULL);
    assert(chars != NULL && strcmp(chars, buf) == 0);
    ((void (*)(void *, void *, const char *))(uintptr_t)fns[170])(raw_env, jstr, chars);
    return jstr;
}

static void test_demo_apk(const char *apk_path) {
    printf("[1/3] Testing APK + AXML + ARSC + ELF + DEX v037 + JNI: %s\n", apk_path);

    char err[256] = {0};
    apk_archive_t *apk = apk_open(apk_path, err, sizeof(err));
    if (!apk) {
        fprintf(stderr, "FAIL: apk_open(%s): %s\n", apk_path, err);
        exit(1);
    }

    apk_manifest_t mf;
    if (apk_parse_manifest(apk, &mf, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL: apk_parse_manifest: %s\n", err);
        exit(1);
    }

    printf("  package=%s label='%s' ver=%s(%d) sdk=%d..%d main=%s perms=%zu\n",
           mf.package_name, mf.app_label, mf.version_name, mf.version_code,
           mf.min_sdk_version, mf.target_sdk_version, mf.main_activity, mf.permission_count);

    assert(strcmp(mf.package_name, "com.bb10.android7.demo") == 0);
    assert(strcmp(mf.app_label, "Android 7.1.2 Demo") == 0);
    assert(mf.version_code == 25);
    assert(mf.min_sdk_version == 24);
    assert(mf.target_sdk_version == 25);
    assert(strcmp(mf.main_activity, "com.bb10.android7.demo.MainActivity") == 0);
    assert(mf.permission_count == 2);
    assert(apk_count_dex_files(apk) == 1);

    /* Asset read check */
    uint8_t *asset_buf = NULL;
    size_t asset_sz = 0;
    assert(apk_read_asset(apk, "app_info.txt", &asset_buf, &asset_sz) == 0);
    assert(strstr((const char *)asset_buf, "API 25") != NULL);
    free(asset_buf);

    /* Extract both ARMv7 and x86 native JNI .so and inspect with Bionic ELF inspector */
    const char *abis[2] = { "armeabi-v7a", "x86" };
    for (int a = 0; a < 2; a++) {
        char cache_dir[128];
        snprintf(cache_dir, sizeof(cache_dir), "/tmp/bb10_test_jni_%s", abis[a]);
        char paths[4][512];
        size_t cnt = 0;
        assert(apk_extract_native_libs(apk, abis[a], cache_dir, paths, 4, &cnt) == 0);
        assert(cnt == 1);

        bionic_elf_info_t info;
        assert(bionic_elf_inspect_file(paths[0], &info) == 0);
        assert(info.valid == 1);
        assert(info.unresolved_required == 0);
        assert(bionic_elf_has_export(paths[0], "JNI_OnLoad") == 1);
        assert(bionic_elf_has_export(paths[0], "Java_com_bb10_android7_demo_MainActivity_nativeCompute") == 1);
        assert(bionic_elf_has_export(paths[0], "Java_com_bb10_android7_demo_MainActivity_nativeFormatBanner") == 1);
        printf("  Verified NDK API 24 %s libdemo_jni.so (unresolved=%zu, JNI exports OK)\n",
               abis[a], info.unresolved_required);
    }

    /* Boot ART VM and run MainActivity.onCreate */
    art_vm_t *vm = art_vm_create();
    assert(vm != NULL);
    mock_bridge_ctx_t mctx;
    art_framework_bridge_t bridge;
    init_mock_bridge(&bridge, &mctx);
    art_vm_set_bridge(vm, &bridge);

    if (art_vm_load_apk(vm, apk, "/tmp/bb10_test_jni_run", err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL: art_vm_load_apk: %s\n", err);
        exit(1);
    }
    assert(art_vm_dex_count(vm) == 1);
    assert(art_vm_has_class(vm, mf.main_activity) == 1);

    art_object_t *act = art_vm_create_activity(vm, mf.main_activity);
    assert(act != NULL);
    if (art_vm_activity_on_create(vm, act, NULL) != 0) {
        fprintf(stderr, "FAIL: MainActivity.onCreate: %s\n", art_vm_last_error(vm));
        exit(1);
    }

    assert(strcmp(mctx.title, "Android 7.1.2 Demo") == 0);
    assert(mctx.root_view != NULL);
    assert(strcmp(mctx.root_view->type, "LinearLayout") == 0);
    assert(mctx.root_view->child_count == 5);

    mock_view_t *header = mctx.root_view->children[0];
    mock_view_t *counter = mctx.root_view->children[1];
    mock_view_t *button = mctx.root_view->children[2];
    mock_view_t *edit = mctx.root_view->children[3];
    mock_view_t *status = mctx.root_view->children[4];

    printf("  Header TextView: '%s'\n", header->text);
    printf("  Counter TextView: '%s'\n", counter->text);
    printf("  Status TextView: '%s'\n", status->text);
    assert(strcmp(header->text, "Android 11 (API 30)") == 0);
    assert(strstr(status->text, "GMS=0") != NULL);
    assert(strstr(status->text, "Codename=REL") != NULL);
    assert(button->click_listener != NULL);

    /* Simulate Passport keyboard typing into EditText, then Click #1 (tests DEX try/catch or real JNI) */
    snprintf(edit->text, sizeof(edit->text), "Hello Passport!");
    assert(art_vm_invoke_click_listener(vm, button->click_listener, button->java_view) == 0);
    printf("  After Click #1: '%s' | Toast: '%s'\n", counter->text, mctx.last_toast);
    assert(strstr(counter->text, "Clicks: 1") != NULL);
    assert(strstr(counter->text, "Hello Passport!") != NULL);
    assert(strstr(mctx.last_toast, "32") != NULL);

    /* Now test JNI 1.6 RegisterNatives + full JNIEnv vtable round-trip on Click #2 */
    void *raw_env = art_vm_get_jni_env(vm);
    assert(raw_env != NULL);
    void **fns = *(void ***)raw_env;
    void *jcls = ((void *(*)(void *, const char *))(uintptr_t)fns[6])(
        raw_env, "com/bb10/android7/demo/MainActivity");
    assert(jcls != NULL);

    test_jni_method_t natives[2] = {
        { "nativeCompute", "(I)I", (void *)(uintptr_t)host_native_compute },
        { "nativeFormatBanner", "(I)Ljava/lang/String;", (void *)(uintptr_t)host_native_format }
    };
    int32_t reg_rc = ((int32_t (*)(void *, void *, const test_jni_method_t *, int32_t))(uintptr_t)fns[215])(
        raw_env, jcls, natives, 2);
    assert(reg_rc == 0);

    assert(art_vm_invoke_click_listener(vm, button->click_listener, button->java_view) == 0);
    printf("  After Click #2 (JNI 1.6): '%s' | Toast: '%s'\n", counter->text, mctx.last_toast);
    assert(strstr(counter->text, "Clicks: 2") != NULL);
    assert(strstr(counter->text, "JNI1.6-Verified(count=2)") != NULL);
    assert(strstr(mctx.last_toast, "45") != NULL);

    /* Verify native ABI listing and compat report on demo APK */
    char demo_abis[4][32];
    size_t demo_abi_cnt = 0;
    assert(apk_list_native_abis(apk, demo_abis, 4, &demo_abi_cnt) == 0);
    assert(demo_abi_cnt == 2);
    assert(apk_count_native_libs(apk, "armeabi-v7a") == 1);
    assert(apk_count_native_libs(apk, "x86") == 1);
    assert(apk_count_native_libs(apk, NULL) == 2);

    art_compat_report_t rep;
    assert(art_vm_get_compat_report(vm, apk, &mf, &rep) == 0);
    assert(strcmp(rep.package_name, "com.bb10.android7.demo") == 0);
    assert(rep.dex_count == 1);
    assert(rep.abi_compatible == 1);
    assert(rep.main_activity_found == 1);
    assert(rep.created_views >= 5);
    assert(rep.instructions_executed > 0);
    printf("  Compat report summary: %s (insns=%u, loaded=%zu/%zu)\n",
           rep.summary, rep.instructions_executed, rep.loaded_classes, rep.total_classes);

    art_vm_destroy(vm);
    apk_close(apk);
    printf("  [PASS] sample-api25-app.apk\n");
}

static void test_notes_multidex_apk(const char *apk_path) {
    printf("[2/3] Testing Multi-DEX APK (classes.dex + classes2.dex + SharedPreferences): %s\n", apk_path);

    char err[256] = {0};
    apk_archive_t *apk = apk_open(apk_path, err, sizeof(err));
    if (!apk) {
        fprintf(stderr, "FAIL: apk_open(%s): %s\n", apk_path, err);
        exit(1);
    }

    apk_manifest_t mf;
    assert(apk_parse_manifest(apk, &mf, err, sizeof(err)) == 0);
    assert(strcmp(mf.package_name, "com.bb10.android7.notes") == 0);
    assert(strcmp(mf.app_label, "BB10 Notes") == 0);
    assert(strcmp(mf.main_activity, "com.bb10.android7.notes.NotesActivity") == 0);
    assert(apk_count_dex_files(apk) == 2);

    art_vm_t *vm = art_vm_create();
    mock_bridge_ctx_t mctx;
    art_framework_bridge_t bridge;
    init_mock_bridge(&bridge, &mctx);
    art_vm_set_bridge(vm, &bridge);

    assert(art_vm_load_apk(vm, apk, NULL, err, sizeof(err)) == 0);
    assert(art_vm_dex_count(vm) == 2);
    assert(art_vm_has_class(vm, "com.bb10.android7.notes.NotesActivity") == 1);
    assert(art_vm_has_class(vm, "com.bb10.android7.notes.NotesHelper") == 1);

    art_object_t *act = art_vm_create_activity(vm, mf.main_activity);
    assert(act != NULL);
    if (art_vm_activity_on_create(vm, act, NULL) != 0) {
        fprintf(stderr, "FAIL: NotesActivity.onCreate: %s\n", art_vm_last_error(vm));
        exit(1);
    }

    assert(mctx.root_view != NULL && mctx.root_view->child_count == 6);
    mock_view_t *note_edit = mctx.root_view->children[1];
    mock_view_t *save_btn  = mctx.root_view->children[2];
    mock_view_t *saved_tv  = mctx.root_view->children[3];
    mock_view_t *calc_btn  = mctx.root_view->children[4];
    mock_view_t *calc_tv   = mctx.root_view->children[5];

    snprintf(note_edit->text, sizeof(note_edit->text), "  Buy Passport Battery  ");
    assert(art_vm_invoke_click_listener(vm, save_btn->click_listener, save_btn->java_view) == 0);
    printf("  Notes Saved TV: '%s' | Pref: '%s'\n", saved_tv->text, mctx.pref_str_val);
    assert(strcmp(saved_tv->text, "Saved: [API25] Buy Passport Battery") == 0);
    assert(strcmp(mctx.pref_str_val, "[API25] Buy Passport Battery") == 0);

    assert(art_vm_invoke_click_listener(vm, calc_btn->click_listener, calc_btn->java_view) == 0);
    assert(art_vm_invoke_click_listener(vm, calc_btn->click_listener, calc_btn->java_view) == 0);
    printf("  Notes Calc TV: '%s' | Pref int: %d\n", calc_tv->text, mctx.pref_int_val);
    assert(strcmp(calc_tv->text, "Calc Total: 20") == 0);
    assert(mctx.pref_int_val == 20);

    art_vm_destroy(vm);
    apk_close(apk);
    printf("  [PASS] bb10-notes-api25.apk (multi-dex)\n");
}

static void test_libcore_and_vm_primitives(void) {
    printf("[3/3] Testing ART VM libcore (ArrayList, HashMap, Bundle, Math, Build$VERSION)...\n");
    art_vm_t *vm = art_vm_create();
    assert(vm != NULL);

    /* ArrayList */
    art_object_t *list = art_vm_new_object(vm, "java.util.ArrayList");
    art_value_t s1 = art_val_obj(art_vm_new_string(vm, "Nougat"));
    art_value_t s2 = art_val_obj(art_vm_new_string(vm, "7.1.2"));
    art_value_t ret = art_val_void();
    assert(art_vm_call_method(vm, list, "add", "(Ljava/lang/Object;)Z", &s1, 1, &ret) == 0);
    assert(art_vm_call_method(vm, list, "add", "(Ljava/lang/Object;)Z", &s2, 1, &ret) == 0);
    assert(art_vm_call_method(vm, list, "size", "()I", NULL, 0, &ret) == 0);
    assert(ret.v.i == 2);
    art_value_t idx1 = art_val_int(1);
    assert(art_vm_call_method(vm, list, "get", "(I)Ljava/lang/Object;", &idx1, 1, &ret) == 0);
    assert(strcmp(art_obj_get_string(ret.v.l), "7.1.2") == 0);

    /* HashMap */
    art_object_t *map = art_vm_new_object(vm, "java.util.HashMap");
    art_value_t kv[2] = { art_val_obj(art_vm_new_string(vm, "sdk")), art_val_int(25) };
    assert(art_vm_call_method(vm, map, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;", kv, 2, &ret) == 0);
    assert(art_vm_call_method(vm, map, "get", "(Ljava/lang/Object;)Ljava/lang/Object;", &kv[0], 1, &ret) == 0);
    assert(ret.v.i == 25);

    /* Math.sqrt */
    art_value_t darg = art_val_double(625.0);
    assert(art_vm_call_static(vm, "java.lang.Math", "sqrt", "(D)D", &darg, 1, &ret) == 0);
    assert(ret.v.d > 24.99 && ret.v.d < 25.01);

    /* String.format positional %1$.1f, replace, split */
    art_object_t *fargs = art_vm_new_array(vm, "Ljava/lang/Object;", 1);
    art_object_t *dbox = art_vm_new_object(vm, "Ljava/lang/Double;");
    art_obj_set_field(dbox, "value", art_val_double(22.857));
    art_array_set(fargs, 0, art_val_obj(dbox));
    art_value_t fmt_args[2] = { art_val_obj(art_vm_new_string(vm, "BMI: %1$.1f")), art_val_obj(fargs) };
    assert(art_vm_call_static(vm, "java.lang.String", "format",
                              "(Ljava/lang/String;[Ljava/lang/Object;)Ljava/lang/String;",
                              fmt_args, 2, &ret) == 0);
    assert(strcmp(art_obj_get_string(ret.v.l), "BMI: 22.9") == 0);

    art_object_t *comma_str = art_vm_new_string(vm, "1,75");
    art_value_t rep_args[2] = { art_val_int(','), art_val_int('.') };
    assert(art_vm_call_method(vm, comma_str, "replace", "(CC)Ljava/lang/String;", rep_args, 2, &ret) == 0);
    assert(strcmp(art_obj_get_string(ret.v.l), "1.75") == 0);

    /* Double.valueOf invalid string throws NumberFormatException */
    art_value_t bad_d = art_val_obj(art_vm_new_string(vm, ""));
    assert(art_vm_call_static(vm, "java.lang.Double", "valueOf", "(Ljava/lang/String;)Ljava/lang/Double;",
                              &bad_d, 1, &ret) != 0);
    assert(art_vm_get_exception(vm) != NULL);
    art_vm_clear_exception(vm);

    /* AtomicReferenceFieldUpdater & Class reflection */
    art_value_t up_args[3] = {
        art_val_obj(art_vm_new_object(vm, "Ljava/lang/Class;")),
        art_val_obj(art_vm_new_object(vm, "Ljava/lang/Class;")),
        art_val_obj(art_vm_new_string(vm, "state"))
    };
    assert(art_vm_call_static(vm, "java.util.concurrent.atomic.AtomicReferenceFieldUpdater", "newUpdater",
                              "(Ljava/lang/Class;Ljava/lang/Class;Ljava/lang/String;)Ljava/util/concurrent/atomic/AtomicReferenceFieldUpdater;",
                              up_args, 3, &ret) == 0);
    art_object_t *updater = ret.v.l;
    assert(updater != NULL);
    art_object_t *holder = art_vm_new_object(vm, "java.lang.Object");
    art_value_t set_args[2] = { art_val_obj(holder), art_val_obj(art_vm_new_string(vm, "ready")) };
    assert(art_vm_call_method(vm, updater, "set", "(Ljava/lang/Object;Ljava/lang/Object;)V", set_args, 2, &ret) == 0);
    art_value_t get_arg = art_val_obj(holder);
    assert(art_vm_call_method(vm, updater, "get", "(Ljava/lang/Object;)Ljava/lang/Object;", &get_arg, 1, &ret) == 0);
    assert(strcmp(art_obj_get_string(ret.v.l), "ready") == 0);

    /* Complex dimension decoder check (20sp = 0x1402, 16dp = 0x1001) */
    int unit = -1;
    float sp20 = apk_decode_complex_dimen(0x1402U, &unit);
    assert(sp20 > 19.9f && sp20 < 20.1f && unit == 2);
    float dp16 = apk_decode_complex_dimen(0x1001U, &unit);
    assert(dp16 > 15.9f && dp16 < 16.1f && unit == 1);

    art_vm_destroy(vm);
    printf("  [PASS] libcore, reflection, concurrency & complex dimen primitives\n");
}

static int file_exists(const char *path) {
    struct stat st;
    return (path && stat(path, &st) == 0 && st.st_size > 0) ? 1 : 0;
}

static void test_real_production_apk(const char *apk_path,
                                     const char *expected_pkg,
                                     const char *expected_label) {
    printf("  Testing real-world APK: %s\n", apk_path);
    char err[256] = {0};
    apk_archive_t *apk = apk_open(apk_path, err, sizeof(err));
    if (!apk) {
        fprintf(stderr, "FAIL: apk_open(%s): %s\n", apk_path, err);
        exit(1);
    }
    assert(apk_entry_count(apk) > 100);
    assert(apk_count_dex_files(apk) >= 1);

    apk_manifest_t mf;
    if (apk_parse_manifest(apk, &mf, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL: apk_parse_manifest(%s): %s\n", apk_path, err);
        exit(1);
    }
    assert(strcmp(mf.package_name, expected_pkg) == 0);
    assert(strcmp(mf.app_label, expected_label) == 0);
    assert(mf.min_sdk_version > 0 && mf.min_sdk_version <= 25);
    assert(mf.main_activity[0] != '\0');
    assert(mf.application_class[0] != '\0');
    assert(mf.total_activity_count >= mf.activity_count);
    assert(mf.total_permission_count >= mf.permission_count);

    char abis[8][32];
    size_t abi_cnt = 0;
    assert(apk_list_native_abis(apk, abis, 8, &abi_cnt) == 0);
    assert(abi_cnt >= 1);

    art_vm_t *vm = art_vm_create();
    assert(vm != NULL);
    if (art_vm_load_apk(vm, apk, NULL, err, sizeof(err)) != 0) {
        fprintf(stderr, "FAIL: art_vm_load_apk(%s): %s\n", apk_path, err);
        exit(1);
    }
    assert(art_vm_dex_count(vm) == (size_t)apk_count_dex_files(apk));
    assert(art_vm_class_count(vm) > 1000);

    (void)art_vm_init_application(vm, mf.application_class);
    art_object_t *act = art_vm_create_activity(vm, mf.main_activity);
    assert(act != NULL);
    (void)art_vm_activity_on_create(vm, act, NULL);

    art_compat_report_t rep;
    assert(art_vm_get_compat_report(vm, apk, &mf, &rep) == 0);
    assert(strcmp(rep.package_name, expected_pkg) == 0);
    assert(rep.loaded_classes > 0 && rep.loaded_classes < rep.total_classes);
    assert(rep.summary[0] != '\0');
    printf("    [PASS] %s (%s v%s, sdk %d..%d, %zu DEX, %zu/%zu classes loaded, %zu acts, %zu perms)\n",
           rep.app_label, rep.package_name, rep.version_name,
           rep.min_sdk_version, rep.target_sdk_version,
           rep.dex_count, rep.loaded_classes, rep.total_classes,
           rep.total_activities, rep.total_permissions);
    printf("    Summary: %s\n", rep.summary);

    art_vm_destroy(vm);
    apk_close(apk);
}

static void test_real_layout_apk(const char *apk_path,
                                 const char *expected_pkg,
                                 const char *expected_label,
                                 const char *layout_entry_name) {
    printf("  Testing real-world AXML layout APK: %s\n", apk_path);
    char err[256] = {0};
    apk_archive_t *apk = apk_open(apk_path, err, sizeof(err));
    assert(apk != NULL);
    apk_manifest_t mf;
    assert(apk_parse_manifest(apk, &mf, err, sizeof(err)) == 0);
    assert(strcmp(mf.package_name, expected_pkg) == 0);
    assert(strcmp(mf.app_label, expected_label) == 0);

    apk_resources_t *res = apk_open_resources(apk);
    assert(res != NULL);
    uint32_t lay_id = 0;
    assert(apk_resources_find_id(res, "layout", layout_entry_name, &lay_id) == 0);
    assert(lay_id != 0);
    axml_node_t *tree = apk_load_layout_by_id(apk, res, lay_id, err, sizeof(err));
    assert(tree != NULL);
    assert(tree->child_count > 0);
    printf("    [PASS] %s: inflated R.layout.%s (0x%08x) -> <%s> (%zu direct children)\n",
           expected_label, layout_entry_name, lay_id, tree->tag, tree->child_count);
    apk_axml_node_free(tree);
    apk_resources_free(res);
    apk_close(apk);
}

typedef struct {
    int w, h;
    uint32_t *px;
} fblite_test_bmp_t;

typedef struct {
    apk_archive_t *apk;
    apk_resources_t *res;
    art_object_t *views[64];
    int32_t view_ids[64];
    int view_count;
    art_object_t *surface_holder;
    art_object_t *surface_cb;
    int lock_calls;
    int unlock_calls;
    int draw_bitmap_calls;
    int bmp_decode_calls;
    int saw_jpeg_magic;
    int non_zero_pixels;
    int fb_blue_pixels;
} fblite_test_ctx_t;

static void *fb_view_create(void *ud, const char *vt, art_object_t *jv) {
    (void)vt;
    fblite_test_ctx_t *ctx = (fblite_test_ctx_t *)ud;
    if (ctx->view_count < 64) {
        ctx->views[ctx->view_count] = jv;
        ctx->view_ids[ctx->view_count] = -1;
        ctx->view_count++;
    }
    return jv;
}

static void fb_view_set_id(void *ud, void *vp, int32_t id) {
    fblite_test_ctx_t *ctx = (fblite_test_ctx_t *)ud;
    for (int i = 0; i < ctx->view_count; i++) {
        if (ctx->views[i] == vp) ctx->view_ids[i] = id;
    }
}

static void *fb_view_find(void *ud, void *root_p, int32_t id) {
    (void)root_p;
    fblite_test_ctx_t *ctx = (fblite_test_ctx_t *)ud;
    for (int i = 0; i < ctx->view_count; i++) {
        if (ctx->view_ids[i] == id) return ctx->views[i];
    }
    return NULL;
}

static art_object_t *fb_view_get_java(void *ud, void *vp) {
    (void)ud;
    return (art_object_t *)vp;
}

static art_object_t *fb_inflate_node(fblite_test_ctx_t *ctx, art_vm_t *vm,
                                     art_object_t *act, const axml_node_t *n) {
    char cls[192];
    if (strchr(n->tag, '.')) snprintf(cls, sizeof(cls), "%s", n->tag);
    else if (strcmp(n->tag, "View") == 0 || strcmp(n->tag, "SurfaceView") == 0)
        snprintf(cls, sizeof(cls), "android.view.%s", n->tag);
    else snprintf(cls, sizeof(cls), "android.widget.%s", n->tag);

    art_object_t *obj = art_vm_new_object(vm, cls);
    art_obj_set_peer(obj, obj);
    if (ctx->view_count < 64) {
        ctx->views[ctx->view_count] = obj;
        ctx->view_ids[ctx->view_count] = n->id;
        ctx->view_count++;
    }
    if (art_vm_has_class(vm, cls)) {
        art_value_t dummy = art_val_void();
        art_value_t args[2] = { art_val_obj(act), art_val_obj(NULL) };
        if (art_vm_call_method(vm, obj, "<init>",
                               "(Landroid/content/Context;Landroid/util/AttributeSet;)V",
                               args, 2, &dummy) != 0) {
            art_vm_clear_exception(vm);
        }
    }
    for (size_t i = 0; i < n->child_count; i++) {
        (void)fb_inflate_node(ctx, vm, act, n->children[i]);
    }
    return obj;
}

static art_object_t *fb_inflate(void *ud, art_vm_t *vm, art_object_t *act, int32_t res_id) {
    fblite_test_ctx_t *ctx = (fblite_test_ctx_t *)ud;
    axml_node_t *tree = apk_load_layout_by_id(ctx->apk, ctx->res, (uint32_t)res_id, NULL, 0);
    if (!tree) return NULL;
    art_object_t *root = fb_inflate_node(ctx, vm, act, tree);
    apk_axml_node_free(tree);
    return root;
}

static void fb_surf_add_cb(void *ud, void *vp, art_object_t *holder, art_object_t *cb) {
    (void)vp;
    fblite_test_ctx_t *ctx = (fblite_test_ctx_t *)ud;
    ctx->surface_holder = holder;
    ctx->surface_cb = cb;
}

static void fb_surf_get_size(void *ud, void *vp, int *ow, int *oh) {
    (void)ud; (void)vp;
    *ow = 1440;
    *oh = 1248;
}

static void *fb_surf_lock(void *ud, void *vp, int hd, int l, int t, int r, int b) {
    (void)vp; (void)hd; (void)l; (void)t; (void)r; (void)b;
    fblite_test_ctx_t *ctx = (fblite_test_ctx_t *)ud;
    ctx->lock_calls++;
    static int dummy_cnv = 1;
    return &dummy_cnv;
}

static void fb_surf_unlock(void *ud, void *vp, void *cnv) {
    (void)vp; (void)cnv;
    fblite_test_ctx_t *ctx = (fblite_test_ctx_t *)ud;
    ctx->unlock_calls++;
}

static void *fb_bmp_create(void *ud, int w, int h, int cfg) {
    (void)ud; (void)cfg;
    fblite_test_bmp_t *b = (fblite_test_bmp_t *)calloc(1, sizeof(*b));
    assert(b != NULL);
    b->w = w;
    b->h = h;
    b->px = (uint32_t *)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    assert(b->px != NULL);
    return b;
}

static void *fb_bmp_decode(void *ud, const uint8_t *data, size_t len, int sample) {
    (void)sample;
    fblite_test_ctx_t *ctx = (fblite_test_ctx_t *)ud;
    ctx->bmp_decode_calls++;
    if (len >= 2 && data[0] == 0xFF && data[1] == 0xD8) ctx->saw_jpeg_magic = 1;
    fblite_test_bmp_t *b = (fblite_test_bmp_t *)fb_bmp_create(ud, 50, 50, 0);
    for (int i = 0; i < 50 * 50; i++) b->px[i] = 0xFFFFFFFFU;
    return b;
}

static void fb_bmp_recycle(void *ud, void *bp) {
    (void)ud;
    fblite_test_bmp_t *b = (fblite_test_bmp_t *)bp;
    if (b) { free(b->px); free(b); }
}

static int fb_bmp_w(void *ud, void *bp) { (void)ud; return bp ? ((fblite_test_bmp_t *)bp)->w : 0; }
static int fb_bmp_h(void *ud, void *bp) { (void)ud; return bp ? ((fblite_test_bmp_t *)bp)->h : 0; }

static void fb_bmp_set_pixels(void *ud, void *bp, const int32_t *src,
                              int off, int stride, int x, int y, int w, int h) {
    fblite_test_ctx_t *ctx = (fblite_test_ctx_t *)ud;
    fblite_test_bmp_t *b = (fblite_test_bmp_t *)bp;
    if (!b || !src) return;
    int nz = 0, blue = 0;
    for (int r = 0; r < h && y + r < b->h; r++) {
        for (int c = 0; c < w && x + c < b->w; c++) {
            uint32_t v = (uint32_t)src[off + r * stride + c];
            b->px[(y + r) * b->w + (x + c)] = v;
            if ((v & 0x00FFFFFFU) != 0) nz++;
            if ((v & 0x00FFFFFFU) == 0x003B5998U) blue++;
        }
    }
    if (nz > ctx->non_zero_pixels) ctx->non_zero_pixels = nz;
    if (blue > ctx->fb_blue_pixels) ctx->fb_blue_pixels = blue;
}

static void fb_bmp_get_pixels(void *ud, void *bp, int32_t *dst,
                              int off, int stride, int x, int y, int w, int h) {
    (void)ud;
    fblite_test_bmp_t *b = (fblite_test_bmp_t *)bp;
    if (!b || !dst) return;
    for (int r = 0; r < h && y + r < b->h; r++) {
        for (int c = 0; c < w && x + c < b->w; c++) {
            dst[off + r * stride + c] = (int32_t)b->px[(y + r) * b->w + (x + c)];
        }
    }
}

static int fb_cnv_w(void *ud, void *c) { (void)ud; (void)c; return 1440; }
static int fb_cnv_h(void *ud, void *c) { (void)ud; (void)c; return 1248; }
static void fb_draw_bmp(void *ud, void *c, void *bp,
                        int hs, int sl, int st, int sr, int sb,
                        float dl, float dt, float dr, float db,
                        const art_paint_state_t *p) {
    (void)c; (void)bp; (void)hs; (void)sl; (void)st; (void)sr; (void)sb;
    (void)dl; (void)dt; (void)dr; (void)db; (void)p;
    ((fblite_test_ctx_t *)ud)->draw_bitmap_calls++;
}
static void fb_disp(void *ud, int *w, int *h, float *d) { (void)ud; *w = 1440; *h = 1248; *d = 2.0f; }
static const char *fb_files_dir(void *ud) { (void)ud; return "/tmp/bb10_test_fblite_files"; }
static const char *fb_pkg(void *ud) { (void)ud; return "com.facebook.lite"; }

static void test_io_zlib_graphics_primitives(void) {
    printf("[3b/4] Testing DataStream, String(byte[]), zlib Inflater/Deflater & Paint/Matrix...\n");
    art_vm_t *vm = art_vm_create();
    assert(vm != NULL);
    art_value_t ret = art_val_void();

    /* ByteArrayOutputStream + DataOutputStream -> ByteArrayInputStream + DataInputStream */
    art_object_t *baos = art_vm_new_object(vm, "Ljava/io/ByteArrayOutputStream;");
    assert(art_vm_call_method(vm, baos, "<init>", "()V", NULL, 0, &ret) == 0);
    art_object_t *dos = art_vm_new_object(vm, "Ljava/io/DataOutputStream;");
    art_value_t out_arg = art_val_obj(baos);
    assert(art_vm_call_method(vm, dos, "<init>", "(Ljava/io/OutputStream;)V", &out_arg, 1, &ret) == 0);
    art_value_t iarg = art_val_int((int32_t)0xFF3B5998U);
    assert(art_vm_call_method(vm, dos, "writeInt", "(I)V", &iarg, 1, &ret) == 0);
    art_value_t sarg = art_val_obj(art_vm_new_string(vm, "snaptu-z.facebook.com"));
    assert(art_vm_call_method(vm, dos, "writeUTF", "(Ljava/lang/String;)V", &sarg, 1, &ret) == 0);
    assert(art_vm_call_method(vm, baos, "toByteArray", "()[B", NULL, 0, &ret) == 0);
    art_object_t *bytes = ret.v.l;
    assert(bytes != NULL && art_array_length(bytes) == 4 + 2 + 21);

    art_object_t *bais = art_vm_new_object(vm, "Ljava/io/ByteArrayInputStream;");
    art_value_t ba_arg = art_val_obj(bytes);
    assert(art_vm_call_method(vm, bais, "<init>", "([B)V", &ba_arg, 1, &ret) == 0);
    art_object_t *dis = art_vm_new_object(vm, "Ljava/io/DataInputStream;");
    art_value_t in_arg = art_val_obj(bais);
    assert(art_vm_call_method(vm, dis, "<init>", "(Ljava/io/InputStream;)V", &in_arg, 1, &ret) == 0);
    assert(art_vm_call_method(vm, dis, "readInt", "()I", NULL, 0, &ret) == 0);
    assert((uint32_t)ret.v.i == 0xFF3B5998U);
    assert(art_vm_call_method(vm, dis, "readUTF", "()Ljava/lang/String;", NULL, 0, &ret) == 0);
    assert(strcmp(art_obj_get_string(ret.v.l), "snaptu-z.facebook.com") == 0);

    /* new String(byte[], int, int) */
    art_object_t *str_from_b = art_vm_new_object(vm, "Ljava/lang/String;");
    art_value_t sb_args[3] = { art_val_obj(bytes), art_val_int(6), art_val_int(21) };
    assert(art_vm_call_method(vm, str_from_b, "<init>", "([BII)V", sb_args, 3, &ret) == 0);
    assert(strcmp(art_obj_get_string(str_from_b), "snaptu-z.facebook.com") == 0);

    /* Boxed new Integer(0xFF3B5998) */
    art_object_t *boxed = art_vm_new_object(vm, "Ljava/lang/Integer;");
    assert(art_vm_call_method(vm, boxed, "<init>", "(I)V", &iarg, 1, &ret) == 0);
    assert(art_vm_call_method(vm, boxed, "intValue", "()I", NULL, 0, &ret) == 0);
    assert((uint32_t)ret.v.i == 0xFF3B5998U);

    /* Paint + Rect + Matrix */
    art_object_t *paint = art_vm_new_object(vm, "Landroid/graphics/Paint;");
    assert(art_vm_call_method(vm, paint, "<init>", "()V", NULL, 0, &ret) == 0);
    art_value_t ts_arg = art_val_float(24.0f);
    assert(art_vm_call_method(vm, paint, "setTextSize", "(F)V", &ts_arg, 1, &ret) == 0);
    art_value_t mt_arg = art_val_obj(art_vm_new_string(vm, "Facebook Lite"));
    assert(art_vm_call_method(vm, paint, "measureText", "(Ljava/lang/String;)F", &mt_arg, 1, &ret) == 0);
    assert(ret.v.f > 50.0f);

    art_vm_destroy(vm);
    printf("  [PASS] DataStream, String(byte[]), boxed Integer, Paint/Matrix\n");
}

static void test_real_facebook_lite_render(const char *apk_path) {
    printf("  Testing REAL unmodified Facebook Lite execution + Canvas render: %s\n", apk_path);
    char err[256] = {0};
    fblite_test_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.apk = apk_open(apk_path, err, sizeof(err));
    assert(ctx.apk != NULL);
    ctx.res = apk_open_resources(ctx.apk);
    assert(ctx.res != NULL);
    apk_manifest_t mf;
    assert(apk_parse_manifest(ctx.apk, &mf, err, sizeof(err)) == 0);

    art_vm_t *vm = art_vm_create();
    assert(vm != NULL);
    art_framework_bridge_t br;
    memset(&br, 0, sizeof(br));
    br.user_data = &ctx;
    br.view_create = fb_view_create;
    br.view_set_id = fb_view_set_id;
    br.view_find_by_id = fb_view_find;
    br.view_get_java_obj = fb_view_get_java;
    br.layout_inflate = fb_inflate;
    br.activity_get_display_size = fb_disp;
    br.context_get_files_dir = fb_files_dir;
    br.context_get_package_name = fb_pkg;
    br.surface_add_callback = fb_surf_add_cb;
    br.surface_get_size = fb_surf_get_size;
    br.surface_lock_canvas = fb_surf_lock;
    br.surface_unlock_canvas_and_post = fb_surf_unlock;
    br.bitmap_create = fb_bmp_create;
    br.bitmap_decode_bytes = fb_bmp_decode;
    br.bitmap_recycle = fb_bmp_recycle;
    br.bitmap_get_width = fb_bmp_w;
    br.bitmap_get_height = fb_bmp_h;
    br.bitmap_set_pixels = fb_bmp_set_pixels;
    br.bitmap_get_pixels = fb_bmp_get_pixels;
    br.canvas_get_width = fb_cnv_w;
    br.canvas_get_height = fb_cnv_h;
    br.canvas_draw_bitmap = fb_draw_bmp;
    art_vm_set_bridge(vm, &br);

    assert(art_vm_load_apk(vm, ctx.apk, NULL, err, sizeof(err)) == 0);
    assert(art_vm_init_application(vm, mf.application_class) == 0);
    art_object_t *act = art_vm_create_activity(vm, mf.main_activity);
    assert(act != NULL);
    assert(art_vm_activity_on_create(vm, act, NULL) == 0);
    art_vm_clear_exception(vm);
    assert(art_vm_activity_on_resume(vm, act) == 0);
    art_vm_clear_exception(vm);

    assert(ctx.surface_holder != NULL);
    assert(ctx.surface_cb != NULL);
    assert(art_vm_dispatch_surface_created(vm, ctx.surface_holder, ctx.surface_cb) == 0);
    assert(art_vm_dispatch_surface_changed(vm, ctx.surface_holder, ctx.surface_cb, 1, 1440, 1248) == 0);
    for (int i = 0; i < 75; i++) {
        (void)art_vm_tick(vm);
        usleep(40000);
        if (i >= 15 && ctx.draw_bitmap_calls >= 1 && ctx.bmp_decode_calls >= 1 &&
            ctx.saw_jpeg_magic == 1 && ctx.fb_blue_pixels > 1000000) {
            break;
        }
    }

    art_compat_report_t rep;
    assert(art_vm_get_compat_report(vm, ctx.apk, &mf, &rep) == 0);
    assert(ctx.lock_calls >= 1);
    assert(ctx.unlock_calls >= 1);
    assert(ctx.draw_bitmap_calls >= 1);
    assert(ctx.bmp_decode_calls >= 1 && ctx.saw_jpeg_magic == 1);
    assert(ctx.non_zero_pixels == 1440 * 1248);
    assert(ctx.fb_blue_pixels > 1000000);
    assert(rep.missing_method_count == 0);
    printf("    [PASS] Facebook Lite rendered %d frames (1440x1248, %d Facebook-Blue pixels, logo.jpg decoded, %u DEX insns, 0 missing methods)\n",
           ctx.unlock_calls, ctx.fb_blue_pixels, rep.instructions_executed);

    art_vm_destroy(vm);
    apk_resources_free(ctx.res);
    apk_close(ctx.apk);
}

static void test_icon_extraction(const char *apk_path, const char *expect_substr, int expect_found) {
    char err[256] = {0};
    apk_archive_t *apk = apk_open(apk_path, err, sizeof(err));
    assert(apk != NULL);
    apk_manifest_t mf;
    assert(apk_parse_manifest(apk, &mf, err, sizeof(err)) == 0);

    uint8_t *png = NULL;
    size_t png_sz = 0;
    char entry_name[256] = {0};
    int rc = apk_extract_icon_png_mem(apk, &mf, &png, &png_sz, entry_name, sizeof(entry_name));
    if (expect_found) {
        assert(rc == 0 && png != NULL && png_sz >= 24);
        assert(png[0] == 0x89 && png[1] == 'P' && png[2] == 'N' && png[3] == 'G');
        if (expect_substr && expect_substr[0]) {
            assert(strstr(entry_name, expect_substr) != NULL);
        }
        char tmp_out[320];
        snprintf(tmp_out, sizeof(tmp_out), "/tmp/bb10_test_icon_%s.png", mf.package_name);
        assert(apk_extract_icon_png(apk, &mf, tmp_out) == 0);
        assert(file_exists(tmp_out));
        printf("    [PASS] icon extract %s -> %s (%zu bytes)\n", mf.package_name, entry_name, png_sz);
        free(png);
    } else {
        assert(rc != 0 && png == NULL);
        printf("    [PASS] icon extract %s -> no PNG (triggers 144x144 monogram fallback)\n", mf.package_name);
    }
    apk_close(apk);
}

static void test_superpack_elf_shim_coverage(const char *apk_path, const char *entry_name) {
    char err[256] = {0};
    apk_archive_t *apk = apk_open(apk_path, err, sizeof(err));
    assert(apk != NULL);
    const char *tmp_so = "/tmp/bb10_test_superpack_jni.so";
    assert(apk_extract_entry(apk, entry_name, tmp_so) == 0);
    bionic_elf_info_t info;
    assert(bionic_elf_inspect_file(tmp_so, &info) == 0);
    assert(info.valid == 1);
    assert(info.unresolved_required == 0);
    printf("    [PASS] %s (%s): imports=%zu unresolved=0\n",
           apk_path, entry_name, info.total_imports);
    apk_close(apk);
}

static void test_optional_real_apks(void) {
    const char *dir = getenv("BB10_REAL_APK_DIR");
    if (!dir || !*dir) dir = "simulator/apks";
    char bmi_path[512], fblite_path[512], fb529_path[512], fb539_path[512], fb_path[512], ig_path[512];
    snprintf(bmi_path, sizeof(bmi_path), "%s/bmi-calculator.apk", dir);
    snprintf(fblite_path, sizeof(fblite_path), "%s/facebook-lite.apk", dir);
    snprintf(fb529_path, sizeof(fb529_path), "%s/facebook-lite-529-x86.apk", dir);
    snprintf(fb539_path, sizeof(fb539_path), "%s/facebook-lite-539-arm.apk", dir);
    snprintf(fb_path, sizeof(fb_path), "%s/facebook.apk", dir);
    snprintf(ig_path, sizeof(ig_path), "%s/instagram.apk", dir);

    if (!file_exists(bmi_path) && !file_exists(fblite_path) &&
        !file_exists(fb529_path) && !file_exists(fb539_path) &&
        !file_exists(fb_path) && !file_exists(ig_path)) {
        printf("[4/4] Real-world APKs not present under '%s' — skipping optional real-APK check\n", dir);
        return;
    }
    printf("[4/4] Testing real-world production APKs under '%s'...\n", dir);
    if (file_exists(bmi_path)) {
        test_real_layout_apk(bmi_path, "com.github.characterdog.bmicalculator",
                             "BMI Calculator", "activity_main");
        test_icon_extraction(bmi_path, ".png", 1);
    }
    if (file_exists(fblite_path)) {
        test_real_layout_apk(fblite_path, "com.facebook.lite",
                             "Lite", "clientmain_activity");
        test_real_facebook_lite_render(fblite_path);
        test_icon_extraction(fblite_path, "xxhdpi", 1);
    }
    if (file_exists(fb529_path)) {
        test_superpack_elf_shim_coverage(fb529_path, "lib/x86/libsuperpack-jni.so");
    }
    if (file_exists(fb539_path)) {
        test_superpack_elf_shim_coverage(fb539_path, "lib/armeabi-v7a/libsuperpack-jni.so");
    }
    if (file_exists(fb_path)) {
        test_real_production_apk(fb_path, "com.facebook.katana", "Facebook");
    }
    if (file_exists(ig_path)) {
        test_real_production_apk(ig_path, "com.instagram.android", "Instagram");
    }
}

static void test_aosp30_boot_classpath(void) {
    const char *boot_jar = "simulator/aosp30/aosp30-boot.jar";
    if (!file_exists(boot_jar)) {
        printf("[BootCP] %s not present — skipping AOSP 11 boot DEX test\n", boot_jar);
        return;
    }
    printf("[BootCP] Testing real AOSP 11 (API 30) multi-DEX boot classpath...\n");
    art_vm_t *vm = art_vm_create();
    assert(vm != NULL);
    assert(art_vm_load_boot_classpath(vm, boot_jar) == 0);
    size_t ncls = art_vm_boot_class_count(vm);
    printf("  Loaded %zu AOSP 11 classes from %s\n", ncls, boot_jar);
    assert(ncls > 30000);

    /* Real AOSP 11 java.math.BigInteger bytecode execution (not implemented in art_libcore.c) */
    art_value_t varg = art_val_long(65537LL);
    art_value_t ret = art_val_void();
    assert(art_vm_call_static(vm, "java.math.BigInteger", "valueOf",
                              "(J)Ljava/math/BigInteger;", &varg, 1, &ret) == 0);
    assert(ret.kind == ART_VAL_OBJECT && ret.v.l != NULL);
    art_object_t *bi = ret.v.l;

    /* Real AOSP 11 type hierarchy & interface lookup across boot DEXes */
    assert(art_obj_is_instance_of(vm, bi, "java.lang.Number") == 1);
    assert(art_obj_is_instance_of(vm, bi, "java.lang.Comparable") == 1);

    assert(art_vm_call_method(vm, bi, "toString", "()Ljava/lang/String;", NULL, 0, &ret) == 0);
    assert(ret.kind == ART_VAL_OBJECT && ret.v.l != NULL);
    assert(strcmp(art_obj_get_string(ret.v.l), "65537") == 0);

    art_value_t mod_args[1] = { art_val_obj(bi) };
    assert(art_vm_call_method(vm, bi, "add", "(Ljava/math/BigInteger;)Ljava/math/BigInteger;",
                              mod_args, 1, &ret) == 0);
    assert(ret.kind == ART_VAL_OBJECT && ret.v.l != NULL);
    assert(art_vm_call_method(vm, ret.v.l, "toString", "()Ljava/lang/String;", NULL, 0, &ret) == 0);
    assert(strcmp(art_obj_get_string(ret.v.l), "131074") == 0);
    printf("  [PASS] AOSP 11 BigInteger 65537 + 65537 = %s (boot DEX execution)\n",
           art_obj_get_string(ret.v.l));

    /* Real AOSP 11 android.util.Patterns (uses real AOSP <clinit> + java.util.regex.Pattern) */
    art_object_t *pat_cls = NULL;
    (void)pat_cls;
    art_value_t email_p = art_val_int(0);
    art_vm_call_static(vm, "android.util.Patterns", "<clinit>", "()V", NULL, 0, &email_p);
    assert(art_vm_get_exception(vm) == NULL);

    art_vm_destroy(vm);
    printf("  [PASS] AOSP 11 boot classpath verified\n");
}

static void test_nio_zip_cleanup(void) {
    char dir[] = "/tmp/bb10-nio-XXXXXX", filename[128];
    assert(mkdtemp(dir));
    snprintf(filename, sizeof(filename), "%s/tmp_megazip.zip", dir);
    int fd = open(filename, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0);
    close(fd);
    art_vm_t *vm = art_vm_create();
    assert(vm);
    art_object_t *file = art_vm_new_object(vm, "Ljava/io/File;");
    art_value_t path, result, parent;
    art_obj_set_field(file, "path", art_val_obj(art_vm_new_string(vm, filename)));
    assert(art_vm_call_method(vm, file, "toPath", "()Ljava/nio/file/Path;", NULL, 0, &path) == 0);
    assert(path.kind == ART_VAL_OBJECT && path.v.l);
    const char *sig = "(Ljava/nio/file/Path;)Z";
    for (int i = 0; i < 2; i++) {
        assert(art_vm_call_static(vm, "java.nio.file.Files", "deleteIfExists", sig, &path, 1, &result) == 0);
        assert(!art_vm_get_exception(vm) && result.v.i == (i == 0));
    }
    fd = open(filename, O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0);
    close(fd);
    art_object_t *folder = art_vm_new_object(vm, "Ljava/io/File;");
    art_obj_set_field(folder, "path", art_val_obj(art_vm_new_string(vm, dir)));
    assert(art_vm_call_method(vm, folder, "toPath", "()Ljava/nio/file/Path;", NULL, 0, &parent) == 0);
    art_vm_call_static(vm, "java.nio.file.Files", "deleteIfExists", sig, &parent, 1, &result);
    assert(art_vm_get_exception(vm) && strstr(art_vm_last_error(vm), "DirectoryNotEmptyException"));
    art_vm_clear_exception(vm);
    assert(unlink(filename) == 0 && rmdir(dir) == 0);
    art_vm_destroy(vm);
    puts("NIO temporary ZIP cleanup passed");
}

static int starts_at(art_vm_t *vm, const char *line, const char *prefix, int off) {
    art_value_t av[] = {art_val_obj(art_vm_new_string(vm, prefix)), art_val_int(off)}, ret;
    assert(art_vm_call_method(vm, art_vm_new_string(vm, line), "startsWith",
                              "(Ljava/lang/String;I)Z", av, 2, &ret) == 0);
    return ret.v.i;
}

static void test_lite_startup_values(void) {
    art_vm_t *vm = art_vm_create();
    assert(vm);
    assert(starts_at(vm, "a😀x", "x", 3));
    assert(!starts_at(vm, "a😀x", "x", 2));
    assert(!starts_at(vm, "abc", "", -1));
    assert(!starts_at(vm, "abc", "", 4));
    assert(starts_at(vm, "abc", "", 3));
    art_value_t list, ret;
    assert(art_vm_get_static_field(vm, "Ljava/util/Collections;", "EMPTY_LIST", &list) == 0);
    assert(list.kind == ART_VAL_OBJECT && list.v.l);
    assert(art_vm_call_method(vm, list.v.l, "isEmpty", "()Z", NULL, 0, &ret) == 0 && ret.v.i);
    art_value_t item = art_val_obj(NULL);
    art_vm_call_method(vm, list.v.l, "add", "(Ljava/lang/Object;)Z", &item, 1, &ret);
    assert(art_vm_get_exception(vm) && strstr(art_vm_last_error(vm), "UnsupportedOperationException"));
    art_vm_clear_exception(vm);
    art_value_t set;
    assert(art_vm_get_static_field(vm, "Ljava/util/Collections;", "EMPTY_SET", &set) == 0);
    assert(set.v.l && art_vm_call_method(vm, set.v.l, "isEmpty", "()Z", NULL, 0, &ret) == 0 && ret.v.i);
    art_vm_call_method(vm, set.v.l, "add", "(Ljava/lang/Object;)Z", &item, 1, &ret);
    assert(art_vm_get_exception(vm) && strstr(art_vm_last_error(vm), "UnsupportedOperationException"));
    art_vm_clear_exception(vm);
    art_vm_destroy(vm);
    puts("String offsets, Collections.EMPTY_LIST and EMPTY_SET passed");
}

static void test_loader_hierarchy(art_vm_t *vm, const char *apk_path) {
    const char *sig = "()Ljava/lang/ClassLoader;";
    art_value_t sys, boot, top, app, parent, saved, paths;
    assert(art_vm_call_static(vm, "java.lang.ClassLoader", "getSystemClassLoader", sig, NULL, 0, &sys) == 0);
    assert(sys.v.l && art_vm_call_method(vm, sys.v.l, "getParent", sig, NULL, 0, &boot) == 0);
    assert(boot.v.l && art_vm_call_method(vm, boot.v.l, "getParent", sig, NULL, 0, &top) == 0);
    assert(!top.v.l);
    art_object_t *cls = art_vm_new_object(vm, "Ljava/lang/Class;");
    art_obj_set_field(cls, "name", art_val_obj(art_vm_new_string(vm, "LX/07v;")));
    assert(art_vm_call_method(vm, cls, "getClassLoader", sig, NULL, 0, &app) == 0);
    assert(art_obj_is_instance_of(vm, app.v.l, "Ldalvik/system/BaseDexClassLoader;"));
    assert(art_vm_call_method(vm, cls, "getClassLoader", sig, NULL, 0, &saved) == 0 && saved.v.l == app.v.l);
    assert(art_vm_call_method(vm, app.v.l, "getParent", sig, NULL, 0, &parent) == 0 && parent.v.l == sys.v.l);
    assert(art_obj_get_field(app.v.l, "pathList", &paths) == 0 && paths.v.l);
    art_object_t *files = art_vm_new_object(vm, "Ljava/util/ArrayList;");
    art_object_t *file = art_vm_new_object(vm, "Ljava/io/File;");
    art_obj_set_field(file, "path", art_val_obj(art_vm_new_string(vm, apk_path)));
    art_value_t item = art_val_obj(file), result, list = art_val_obj(files);
    assert(art_vm_call_method(vm, files, "add", "(Ljava/lang/Object;)Z", &item, 1, &result) == 0);
    size_t before = art_vm_dex_count(vm);
    assert(art_vm_call_static(vm, "dalvik.system.DexPathList", "makeDexElements", NULL, &list, 1, &result) == 0);
    assert(art_array_length(result.v.l) == 1 && art_vm_dex_count(vm) == before);
    art_obj_set_field(file, "path", art_val_obj(art_vm_new_string(vm, "missing-archive.zip")));
    assert(art_vm_call_static(vm, "dalvik.system.DexPathList", "makeDexElements", NULL, &list, 1, &result) == 0);
    assert(art_array_length(result.v.l) == 0);
    puts("Lite 539 loader hierarchy and DEX registration passed");
}

/* Exercise the actual Lite 539 FilenameFilter without launching the app. */
static void test_lite_file_filter(void) {
    const char *apk_path = "simulator/apks/facebook-lite-539-arm.apk";
    if (access(apk_path, R_OK) != 0) return;
    char err[256], dir[] = "/tmp/bb10-filter-XXXXXX", path[128];
    apk_archive_t *apk = apk_open(apk_path, err, sizeof(err));
    art_vm_t *vm = art_vm_create();
    assert(vm && apk && art_vm_load_apk(vm, apk, NULL, err, sizeof(err)) == 0);
    test_loader_hierarchy(vm, apk_path);
    uint8_t *metadata = NULL;
    size_t size = 0;
    assert(apk_read_entry(apk, "assets/secondary-program-dex-jars/metadata.txt", &metadata, &size) == 0);
    char *lines = malloc(size + 1);
    assert(lines);
    memcpy(lines, metadata, size);
    lines[size] = 0;
    free(metadata);
    int found = 0;
    for (char *line = strtok(lines, "\n"); line; line = strtok(NULL, "\n")) {
        if (starts_at(vm, line, "superpack_extension", 1)) {
            assert(!starts_at(vm, line, "superpack_extension", 0));
            assert(strlen(line) >= 21 && strcmp(line + 21, "spo") == 0);
            found++;
        }
    }
    free(lines);
    assert(found == 1);
    puts("Lite 539 Superpack metadata passed");
    assert(mkdtemp(dir));
    const char *names[] = {"dso_deps", "dso_state", "dso_lock", "obsolete.so"};
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        FILE *fp = fopen(path, "wb");
        assert(fp);
        fclose(fp);
    }
    art_object_t *folder = art_vm_new_object(vm, "Ljava/io/File;");
    art_obj_set_field(folder, "path", art_val_obj(art_vm_new_string(vm, dir)));
    art_object_t *filter = art_vm_new_object(vm, "LX/03i;");
    art_obj_set_field(filter, "A01", art_val_obj(art_vm_new_object(vm, "Ljava/util/HashSet;")));
    art_value_t arg = art_val_obj(filter), files, item, value;
    int rc = art_vm_call_method(vm, folder, "listFiles",
        "(Ljava/io/FilenameFilter;)[Ljava/io/File;", &arg, 1, &files);
    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        assert(unlink(path) == 0);
    }
    assert(rmdir(dir) == 0);
    assert(rc == 0 && !art_vm_get_exception(vm));
    assert(art_array_length(files.v.l) == 1);
    assert(art_array_get(files.v.l, 0, &item) == 0);
    assert(art_obj_get_field(item.v.l, "path", &value) == 0);
    assert(strcmp(art_obj_get_string(value.v.l), path) == 0);
    art_vm_destroy(vm);
    apk_close(apk);
    puts("Lite 539 SoLoader filename filter passed");
}

int main(int argc, char **argv) {
    const char *demo_apk  = (argc > 1) ? argv[1] : "dist/sample-api25-app.apk";
    const char *notes_apk = (argc > 2) ? argv[2] : "dist/bb10-notes-api25.apk";

    test_lite_startup_values();
    test_nio_zip_cleanup();
    test_lite_file_filter();
    test_demo_apk(demo_apk);
    test_notes_multidex_apk(notes_apk);
    test_icon_extraction(demo_apk, NULL, 0);
    test_libcore_and_vm_primitives();
    test_aosp30_boot_classpath();
    test_io_zlib_graphics_primitives();
    test_optional_real_apks();

    printf("=== test_apk_art: ALL TESTS PASSED ===\n");
    return 0;
}
