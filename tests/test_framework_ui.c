#include "../src/render/gl_canvas.h"
#include "../src/framework/android_framework_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_click_count = 0;
static int g_looper_hits = 0;
static android_view_t *g_counter_tv = NULL;
static android_runtime_t *g_test_rt = NULL;

static void on_demo_btn_click(android_view_t *v, void *ud) {
    (void)v;
    (void)ud;
    g_click_count++;
    if (g_counter_tv) {
        char buf[64];
        snprintf(buf, sizeof(buf), "Clicks: %d (API 25 OK)", g_click_count);
        aview_set_text(g_counter_tv, buf);
    }
    if (g_test_rt) {
        afr_show_toast(g_test_rt, "Button clicked!", 0);
    }
}

static void on_looper_msg(void *ud, int what, int arg1, void *obj) {
    (void)ud;
    (void)obj;
    if (what == 42 && arg1 == 7) {
        g_looper_hits++;
    }
}

static void test_canvas_and_font(void) {
    canvas_t c;
    assert(canvas_init(&c, 320, 240) == 0);
    canvas_clear(&c, CANVAS_RGB(10, 20, 30));
    assert(canvas_get_pixel(&c, 0, 0) == CANVAS_RGB(10, 20, 30));
    uint32_t h0 = canvas_checksum(&c);

    /* Alpha blending */
    canvas_fill_rect(&c, 10, 10, 40, 40, CANVAS_COLOR(255, 0, 0, 128));
    uint32_t blended = canvas_get_pixel(&c, 20, 20);
    uint8_t r = (uint8_t)((blended >> 16) & 0xFFu);
    assert(r > 120 && r < 145);

    /* Clip stack */
    canvas_clip_push(&c, 50, 50, 30, 30);
    canvas_fill_rect(&c, 0, 0, 320, 240, CANVAS_RGB(0, 255, 0));
    assert(canvas_get_pixel(&c, 60, 60) == CANVAS_RGB(0, 255, 0));
    assert(canvas_get_pixel(&c, 5, 5) == CANVAS_RGB(10, 20, 30));
    canvas_clip_pop(&c);

    /* Shapes & text (including BB10 Cascades trapezoid, slanted edge, circle stroke, bold, UTF-8 bullet) */
    canvas_fill_round_rect(&c, 100, 20, 120, 48, 12, CANVAS_RGB(0, 146, 204));
    canvas_stroke_rect(&c, 100, 80, 120, 40, 2, CANVAS_RGB(255, 255, 255));
    canvas_draw_line(&c, 10, 200, 300, 220, 2, CANVAS_RGB(0, 168, 223));
    canvas_fill_circle(&c, 260, 160, 24, CANVAS_RGB(0, 146, 204));
    canvas_stroke_circle(&c, 260, 160, 28, 2, CANVAS_RGB(42, 42, 42));
    canvas_fill_trapezoid(&c, 180, 48, 0, 100, 0, 86, CANVAS_RGB(25, 25, 25));
    canvas_draw_slanted_edge(&c, 180, 48, 100, 86, 2, CANVAS_RGB(0, 146, 204));
    assert(canvas_get_pixel(&c, 20, 200) == CANVAS_RGB(25, 25, 25));

    int tw = 0, th = 0;
    canvas_measure_text("API 25 \xE2\x80\xA2 M2 OK", 2, &tw, &th);
    assert(tw == 14 * 8 * 2);
    assert(th == 16 * 2);
    canvas_draw_text_bold(&c, 16, 140, "BB10 \xE2\x80\xA2 API 25", 2, CANVAS_RGB(240, 240, 240));

    uint32_t h1 = canvas_checksum(&c);
    assert(h1 != h0);

    /* Verify self-contained PNG writer produces valid PNG signature */
    assert(canvas_write_png(&c, "/tmp/bb10_test_canvas.png") == 0);
    FILE *fp = fopen("/tmp/bb10_test_canvas.png", "rb");
    assert(fp != NULL);
    uint8_t sig[8] = {0};
    assert(fread(sig, 1, 8, fp) == 8);
    fclose(fp);
    assert(sig[0] == 137 && sig[1] == 'P' && sig[2] == 'N' && sig[3] == 'G');

    /* Headless presenter lifecycle */
    gl_presenter_t pres;
    assert(gl_presenter_init(&pres, 320, 240) == 0);
    assert(gl_presenter_present(&pres, &c) == 0);
    gl_presenter_destroy(&pres);

    canvas_destroy(&c);
    printf("[PASS] test_canvas_and_font (hash=0x%08x)\n", h1);
}

static void test_prefs_looper_and_m5(void) {
    /* SharedPreferences persistence */
    android_prefs_store_t store;
    memset(&store, 0, sizeof(store));
    snprintf(store.prefs_dir, sizeof(store.prefs_dir), "/tmp/bb10_test_prefs");

    afr_prefs_put_string(&store, "com.bb10.test", "note", "Hello Passport");
    afr_prefs_put_int(&store, "com.bb10.test", "counter", 42);

    /* Reload from fresh store instance to prove INI disk persistence */
    android_prefs_store_t store2;
    memset(&store2, 0, sizeof(store2));
    snprintf(store2.prefs_dir, sizeof(store2.prefs_dir), "/tmp/bb10_test_prefs");
    assert(strcmp(afr_prefs_get_string(&store2, "com.bb10.test", "note", ""), "Hello Passport") == 0);
    assert(afr_prefs_get_int(&store2, "com.bb10.test", "counter", -1) == 42);

    /* Looper / Handler */
    android_looper_t looper;
    memset(&looper, 0, sizeof(looper));
    g_looper_hits = 0;
    assert(afr_looper_post(&looper, 42, 7, NULL, on_looper_msg, NULL, 5) == 0);
    assert(afr_looper_pump(&looper, 4) == 0);
    assert(g_looper_hits == 0);
    assert(afr_looper_pump(&looper, 5) == 1);
    assert(g_looper_hits == 1);

    /* M5 Bridges */
    assert(m5_gms_is_available(NULL) == 0);
    assert(strlen(m5_gms_get_stub_account()) > 0);
    assert(strlen(m5_gms_get_stub_gcm_token()) > 0);

    void *aud = m5_audio_open(NULL, 44100, 2, 2);
    assert(aud != NULL);
    uint8_t silence[256];
    memset(silence, 0, sizeof(silence));
    assert(m5_audio_write(NULL, aud, silence, (int)sizeof(silence)) == (int)sizeof(silence));
    m5_audio_close(NULL, aud);

    char plain[128];
    m5_webview_extract_text("<html><body><h1>Hello</h1><p>BB10  Android 7</p></body></html>",
                            plain, sizeof(plain));
    assert(strcmp(plain, "Hello BB10 Android 7") == 0);

    printf("[PASS] test_prefs_looper_and_m5\n");
}

static void test_views_launcher_keyboard_and_backstack(void) {
    android_runtime_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.headless = 1;
    cfg.m2a_ok = 1;
    cfg.m2b_ok = 1;
    cfg.shim_count = 142;
    cfg.m2a_detail = "guest_api=24 dt_needed=OK epoll=OK";
    cfg.prefs_dir = "/tmp/bb10_test_prefs";

    android_runtime_t *rt = android_runtime_create(720, 720, &cfg);
    assert(rt != NULL);
    g_test_rt = rt;
    android_runtime_add_loaded_dso(rt, "libguest_android7.so");
    android_runtime_add_loaded_dso(rt, "libdemo_jni.so");

    /* Populate synthetic packages (2 installed + 2 downloaded) to test edge-to-edge rows & scrolling */
    if (rt->package_count == 0) {
        rt->package_count = 4;
        snprintf(rt->packages[0].package_name, sizeof(rt->packages[0].package_name), "com.bb10.android7.demo");
        snprintf(rt->packages[0].label, sizeof(rt->packages[0].label), "Android 7.1.2 Demo");
        rt->packages[0].target_sdk = 25;
        rt->packages[0].dex_count = 1;
        snprintf(rt->packages[0].abi_summary, sizeof(rt->packages[0].abi_summary), "ARMv7+x86");
        rt->packages[0].accent_color = 0xFF0092CCu;

        snprintf(rt->packages[1].package_name, sizeof(rt->packages[1].package_name), "com.bb10.android7.notes");
        snprintf(rt->packages[1].label, sizeof(rt->packages[1].label), "BB10 Notes");
        rt->packages[1].target_sdk = 25;
        rt->packages[1].dex_count = 1;
        snprintf(rt->packages[1].abi_summary, sizeof(rt->packages[1].abi_summary), "Pure DEX");
        rt->packages[1].accent_color = 0xFF007AA8u;

        snprintf(rt->packages[2].package_name, sizeof(rt->packages[2].package_name), "com.facebook.katana");
        snprintf(rt->packages[2].label, sizeof(rt->packages[2].label), "Facebook");
        rt->packages[2].target_sdk = 25;
        rt->packages[2].dex_count = 12;
        rt->packages[2].from_downloads = 1;
        snprintf(rt->packages[2].abi_summary, sizeof(rt->packages[2].abi_summary), "ARMv7");
        rt->packages[2].accent_color = 0xFF1877F2u;

        snprintf(rt->packages[3].package_name, sizeof(rt->packages[3].package_name), "com.instagram.android");
        snprintf(rt->packages[3].label, sizeof(rt->packages[3].label), "Instagram");
        rt->packages[3].target_sdk = 25;
        rt->packages[3].dex_count = 8;
        rt->packages[3].from_downloads = 1;
        snprintf(rt->packages[3].abi_summary, sizeof(rt->packages[3].abi_summary), "ARMv7");
        rt->packages[3].accent_color = 0xFFE1306Cu;
    }

    /* Render BB10 Cascades Launcher at 720x720 and check pure #000000 OLED canvas & Row 0 center */
    android_runtime_tick_and_render(rt);
    uint32_t launcher_hash = canvas_checksum(android_runtime_get_canvas(rt));
    assert(launcher_hash != 0);
    assert(canvas_get_pixel(android_runtime_get_canvas(rt), 10, 600) == 0xFF000000u); /* Pure OLED black */
    assert(canvas_get_pixel(android_runtime_get_canvas(rt), 10, 10)  == 0xFF323232u); /* BB10 TitleBar */
    assert(canvas_get_pixel(android_runtime_get_canvas(rt), 360, 646) == 0xFF0092CCu); /* Protruding (( N7 )) circle */
    assert(canvas_write_png(android_runtime_get_canvas(rt), "/tmp/bb10_test_launcher_720.png") == 0);

    int cx = 0, cy = 0;
    assert(android_runtime_get_app_card_center(rt, 0, &cx, &cy) == 0);
    assert(cx == 360 && cy == 140);
    assert(aui_launcher_hit_card(rt, cx, cy) == 0);

    /* Open Left Tab Sidebar via slanted [ ≡ / ] button at (60, 688) */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 60, 688);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, 60, 688);
    assert(rt->drawer_mode == ADRAWER_LEFT);
    android_runtime_tick_and_render(rt);
    assert(canvas_write_png(android_runtime_get_canvas(rt), "/tmp/bb10_test_left_sidebar_720.png") == 0);

    /* Tap Downloads / APKs tab inside Left Sidebar at (128, 152) */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 128, 152);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, 128, 152);
    assert(rt->drawer_mode == ADRAWER_NONE);
    assert(rt->screen_mode == ASCREEN_DOWNLOADS);
    android_runtime_tick_and_render(rt);
    assert(canvas_write_png(android_runtime_get_canvas(rt), "/tmp/bb10_test_downloads_720.png") == 0);

    /* Open Right ActionSet Overflow Menu via [ ⋮ ] button at (664, 688) */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 664, 688);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, 664, 688);
    assert(rt->drawer_mode == ADRAWER_RIGHT);
    android_runtime_tick_and_render(rt);
    assert(canvas_write_png(android_runtime_get_canvas(rt), "/tmp/bb10_test_right_menu_720.png") == 0);

    /* Tap Diagnostics & Logs inside Right Menu at (583, 211) */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 583, 211);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, 583, 211);
    assert(rt->drawer_mode == ADRAWER_NONE);
    assert(rt->screen_mode == ASCREEN_DIAGNOSTICS);
    android_runtime_tick_and_render(rt);
    assert(canvas_write_png(android_runtime_get_canvas(rt), "/tmp/bb10_test_diag_720.png") == 0);

    /* Center elevated Signature (( N7 )) button returns to Launcher Home */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 360, 674);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, 360, 674);
    assert(rt->screen_mode == ASCREEN_LAUNCHER);

    /* Verify Auto-Hide ActionBar -> FloatingBackBtn when scrolling down a long list */
    for (size_t extra = rt->package_count; extra < 8; extra++) {
        snprintf(rt->packages[extra].package_name, sizeof(rt->packages[extra].package_name),
                 "com.example.app%zu", extra);
        snprintf(rt->packages[extra].label, sizeof(rt->packages[extra].label), "Extra App %zu", extra);
        rt->packages[extra].target_sdk = 25;
        rt->packages[extra].dex_count = 2;
        rt->packages[extra].from_downloads = 1;
        snprintf(rt->packages[extra].abi_summary, sizeof(rt->packages[extra].abi_summary), "ARMv7");
        rt->packages[extra].accent_color = 0xFF0092CCu;
    }
    size_t saved_pkg_count = rt->package_count;
    rt->package_count = 8;
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 360, 500);
    android_runtime_on_touch(rt, ANDROID_TOUCH_MOVE, 360, 420);
    android_runtime_on_touch(rt, ANDROID_TOUCH_MOVE, 360, 340);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   360, 340);
    assert(rt->launcher_scroll_y > 0);
    assert(rt->actionbar_hidden == 1);
    android_runtime_tick_and_render(rt);
    /* Right bottom corner should be pure OLED black (no full-width gray bar) */
    assert(canvas_get_pixel(android_runtime_get_canvas(rt), 660, 700) == 0xFF000000u);
    assert(canvas_write_png(android_runtime_get_canvas(rt), "/tmp/bb10_test_autohide_720.png") == 0);
    /* Tapping compact bottom-left FloatingBackBtn restores full ActionBar */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 64, 691);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, 64, 691);
    assert(rt->actionbar_hidden == 0);
    assert(rt->launcher_scroll_y == 0);
    rt->package_count = saved_pkg_count;

    /* Verify BB10-styled APK Compatibility Inspector View */
    android_activity_t *compat_act = afr_push_synthetic_activity(rt, "com.facebook.katana", "Facebook");
    assert(compat_act != NULL);
    compat_act->compat.is_compat_inspector = 1;
    snprintf(compat_act->class_name, sizeof(compat_act->class_name), "com.facebook.katana.LoginActivity");
    snprintf(compat_act->compat.version_name, sizeof(compat_act->compat.version_name), "198.0.0.53");
    compat_act->compat.version_code = 132004123;
    compat_act->compat.min_sdk = 21;
    compat_act->compat.target_sdk = 25;
    compat_act->compat.dex_count = 12;
    compat_act->compat.loaded_classes = 8420;
    compat_act->compat.permission_count = 38;
    compat_act->compat.so_count_arm = 19;
    snprintf(compat_act->compat.abi_summary, sizeof(compat_act->compat.abi_summary), "ARMv7");
    snprintf(compat_act->compat.launch_stage, sizeof(compat_act->compat.launch_stage), "Activity.onCreate (API Gap)");
    snprintf(compat_act->compat.runtime_error, sizeof(compat_act->compat.runtime_error),
             "Missing AOSP class android.support.v7.app.AppCompatActivity");
    android_runtime_tick_and_render(rt);
    assert(canvas_write_png(android_runtime_get_canvas(rt), "/tmp/bb10_test_compat_720.png") == 0);
    /* Slanted [ < Back / ] button pops Compatibility Inspector back to Launcher */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 60, 688);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, 60, 688);
    assert(android_runtime_activity_depth(rt) == 0);
    assert(rt->screen_mode == ASCREEN_LAUNCHER);

    /* Push an Activity and build a real View hierarchy using the art_framework_bridge_t callbacks */
    android_activity_t *act = afr_push_synthetic_activity(rt, "com.bb10.android7.demo", "Android 7.1.2 Demo");
    assert(act != NULL);
    assert(android_runtime_activity_depth(rt) == 1);

    art_framework_bridge_t *br = &rt->art_bridge;
    void *root = br->view_create(br->user_data, "LinearLayout", NULL);
    br->view_set_orientation(br->user_data, root, 1);

    void *hdr = br->view_create(br->user_data, "TextView", NULL);
    br->text_set_text(br->user_data, hdr, "Android 7.1.2 (API 25) on BlackBerry Passport");
    br->text_set_text_size(br->user_data, hdr, 20.0f);
    br->view_add_child(br->user_data, root, hdr);

    void *counter = br->view_create(br->user_data, "TextView", NULL);
    br->view_set_id(br->user_data, counter, 1001);
    br->text_set_text(br->user_data, counter, "Clicks: 0");
    br->view_add_child(br->user_data, root, counter);
    g_counter_tv = (android_view_t *)counter;

    void *btn = br->view_create(br->user_data, "Button", NULL);
    br->text_set_text(br->user_data, btn, "Increment & Compute");
    ((android_view_t *)btn)->native_on_click = on_demo_btn_click;
    br->view_add_child(br->user_data, root, btn);

    void *edit = br->view_create(br->user_data, "EditText", NULL);
    br->text_set_hint(br->user_data, edit, "Type Passport note...");
    br->view_add_child(br->user_data, root, edit);

    br->activity_set_content_view(br->user_data, NULL, root);
    assert(br->view_find_by_id(br->user_data, root, 1001) == counter);

    android_runtime_tick_and_render(rt);
    uint32_t act_hash_before = canvas_checksum(android_runtime_get_canvas(rt));
    assert(act_hash_before != launcher_hash);

    /* Tap the Button via touch hit-testing */
    android_view_t *btn_v = (android_view_t *)btn;
    int bx = btn_v->x + btn_v->w / 2;
    int by = btn_v->y + btn_v->h / 2;
    g_click_count = 0;
    android_runtime_on_touch(rt, 100 /* QNX MTOUCH_TOUCH */, bx, by);
    android_runtime_on_touch(rt, 102 /* QNX MTOUCH_RELEASE */, bx, by);
    assert(g_click_count == 1);
    assert(strstr(br->text_get_text(br->user_data, counter), "Clicks: 1") != NULL);
    assert(rt->toast.active == 1);

    /* Tap EditText to focus, then type on Passport QWERTY keyboard including 'q', Backspace, etc. */
    assert(android_runtime_is_text_input_active(rt) == 0);
    android_view_t *edit_v = (android_view_t *)edit;
    int ex = edit_v->x + edit_v->w / 2;
    int ey = edit_v->y + edit_v->h / 2;
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, ex, ey);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, ex, ey);
    assert(android_runtime_is_text_input_active(rt) == 1);

    const char *keys = "QNX!";
    for (const char *p = keys; *p; p++) {
        assert(android_runtime_on_key(rt, ANDROID_KEY_FLAG_DOWN, (unsigned char)*p) == 1);
    }
    assert(strcmp(br->text_get_text(br->user_data, edit), "QNX!") == 0);
    /* Backspace deletes '!' */
    assert(android_runtime_on_key(rt, ANDROID_KEY_FLAG_DOWN, 0x08) == 1);
    assert(strcmp(br->text_get_text(br->user_data, edit), "QNX") == 0);

    android_runtime_tick_and_render(rt);
    uint32_t act_hash_after = canvas_checksum(android_runtime_get_canvas(rt));
    assert(act_hash_after != act_hash_before);
    assert(canvas_write_png(android_runtime_get_canvas(rt), "/tmp/bb10_test_activity_720.png") == 0);

    /* Escape unfocuses EditText */
    assert(android_runtime_on_key(rt, ANDROID_KEY_FLAG_DOWN, 0x1B) == 1);
    assert(android_runtime_is_text_input_active(rt) == 0);
    /* Now 'Q' is NOT consumed so main.c can exit cleanly */
    assert(android_runtime_on_key(rt, ANDROID_KEY_FLAG_DOWN, 'Q') == 0);

    /* Back button in BB10 slanted ActionBar pops Activity back to Launcher */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 60, 688);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, 60, 688);
    assert(android_runtime_activity_depth(rt) == 0);
    assert(rt->screen_mode == ASCREEN_LAUNCHER);

    /* Verify 1440x1440 HiDPI scaling doubles coordinates cleanly */
    assert(android_runtime_resize(rt, 1440, 1440) == 0);
    assert(rt->ui_scale == 2);
    assert(android_runtime_get_app_card_center(rt, 0, &cx, &cy) == 0);
    assert(cx == 720 && cy == 280);
    android_runtime_tick_and_render(rt);
    assert(canvas_write_png(android_runtime_get_canvas(rt), "/tmp/bb10_test_launcher_1440.png") == 0);

    android_runtime_destroy(rt);
    g_test_rt = NULL;
    g_counter_tv = NULL;
    printf("[PASS] test_views_launcher_keyboard_and_backstack\n");
}

int main(void) {
    test_canvas_and_font();
    test_prefs_looper_and_m5();
    test_views_launcher_keyboard_and_backstack();
    printf("ALL FRAMEWORK UI TESTS PASSED\n");
    return 0;
}
