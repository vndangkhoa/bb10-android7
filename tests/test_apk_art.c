#include "../src/apk/apk_reader.h"
#include "../src/dalvik_art/art_vm.h"
#include "../src/bionic_loader/bionic_loader.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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
    assert(strcmp(header->text, "Android 7.1.2 (API 25)") == 0);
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

static void test_optional_real_apks(void) {
    const char *dir = getenv("BB10_REAL_APK_DIR");
    if (!dir || !*dir) dir = "simulator/apks";
    char bmi_path[512], fblite_path[512], fb_path[512], ig_path[512];
    snprintf(bmi_path, sizeof(bmi_path), "%s/bmi-calculator.apk", dir);
    snprintf(fblite_path, sizeof(fblite_path), "%s/facebook-lite.apk", dir);
    snprintf(fb_path, sizeof(fb_path), "%s/facebook.apk", dir);
    snprintf(ig_path, sizeof(ig_path), "%s/instagram.apk", dir);

    if (!file_exists(bmi_path) && !file_exists(fblite_path) &&
        !file_exists(fb_path) && !file_exists(ig_path)) {
        printf("[4/4] Real-world APKs not present under '%s' — skipping optional real-APK check\n", dir);
        return;
    }
    printf("[4/4] Testing real-world production APKs under '%s'...\n", dir);
    if (file_exists(bmi_path)) {
        test_real_layout_apk(bmi_path, "com.github.characterdog.bmicalculator",
                             "BMI Calculator", "activity_main");
    }
    if (file_exists(fblite_path)) {
        test_real_layout_apk(fblite_path, "com.facebook.lite",
                             "Lite", "clientmain_activity");
    }
    if (file_exists(fb_path)) {
        test_real_production_apk(fb_path, "com.facebook.katana", "Facebook");
    }
    if (file_exists(ig_path)) {
        test_real_production_apk(ig_path, "com.instagram.android", "Instagram");
    }
}

int main(int argc, char **argv) {
    const char *demo_apk  = (argc > 1) ? argv[1] : "dist/sample-api25-app.apk";
    const char *notes_apk = (argc > 2) ? argv[2] : "dist/bb10-notes-api25.apk";

    test_demo_apk(demo_apk);
    test_notes_multidex_apk(notes_apk);
    test_libcore_and_vm_primitives();
    test_optional_real_apks();

    printf("=== test_apk_art: ALL TESTS PASSED ===\n");
    return 0;
}
