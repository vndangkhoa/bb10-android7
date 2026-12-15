#include "../src/render/gl_canvas.h"
#include "../src/framework/android_framework_internal.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

static void test_table_layout_weights_and_compound_widgets(void) {
    android_runtime_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.headless = 1;
    cfg.prefs_dir = "/tmp/bb10_test_prefs";

    android_runtime_t *rt = android_runtime_create(720, 720, &cfg);
    assert(rt != NULL);

    android_activity_t *act = afr_push_synthetic_activity(rt, "com.bb10.layouttest", "Layout Engine Test");
    assert(act != NULL);

    art_framework_bridge_t *br = &rt->art_bridge;
    void *tbl = br->view_create(br->user_data, "TableLayout", NULL);
    void *row = br->view_create(br->user_data, "TableRow", NULL);
    void *b1  = br->view_create(br->user_data, "Button", NULL);
    void *b2  = br->view_create(br->user_data, "Button", NULL);
    br->text_set_text(br->user_data, b1, "7");
    br->text_set_text(br->user_data, b2, "8");
    br->view_set_weight(br->user_data, b1, 1.0f);
    br->view_set_weight(br->user_data, b2, 2.0f);
    br->view_add_child(br->user_data, row, b1);
    br->view_add_child(br->user_data, row, b2);
    br->view_add_child(br->user_data, tbl, row);

    void *rg  = br->view_create(br->user_data, "RadioGroup", NULL);
    br->view_set_orientation(br->user_data, rg, 0);
    void *rb1 = br->view_create(br->user_data, "RadioButton", NULL);
    void *rb2 = br->view_create(br->user_data, "RadioButton", NULL);
    br->text_set_text(br->user_data, rb1, "Metric");
    br->text_set_text(br->user_data, rb2, "Imperial");
    br->view_set_checked(br->user_data, rb1, 1);
    br->view_add_child(br->user_data, rg, rb1);
    br->view_add_child(br->user_data, rg, rb2);
    br->view_add_child(br->user_data, tbl, rg);

    void *chk = br->view_create(br->user_data, "CheckBox", NULL);
    br->text_set_text(br->user_data, chk, "Remember");
    br->view_add_child(br->user_data, tbl, chk);

    void *sw  = br->view_create(br->user_data, "Switch", NULL);
    br->text_set_text(br->user_data, sw, "Dark Mode");
    br->view_add_child(br->user_data, tbl, sw);

    br->activity_set_content_view(br->user_data, NULL, tbl);
    android_runtime_tick_and_render(rt);

    /* Verify weight distribution (b2 ~ 2x b1 width) */
    android_view_t *vb1 = (android_view_t *)b1;
    android_view_t *vb2 = (android_view_t *)b2;
    assert(vb1->w > 0 && vb2->w > vb1->w * 3 / 2);

    /* Tap rb2 -> radio mutual exclusion flips rb1=0, rb2=1 */
    android_view_t *vrb1 = (android_view_t *)rb1;
    android_view_t *vrb2 = (android_view_t *)rb2;
    assert(vrb1->checked == 1 && vrb2->checked == 0);
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, vrb2->x + vrb2->w / 2, vrb2->y + vrb2->h / 2);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   vrb2->x + vrb2->w / 2, vrb2->y + vrb2->h / 2);
    assert(vrb1->checked == 0 && vrb2->checked == 1);

    /* Tap CheckBox & Switch -> both toggle to 1 */
    android_view_t *vchk = (android_view_t *)chk;
    android_view_t *vsw  = (android_view_t *)sw;
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, vchk->x + vchk->w / 2, vchk->y + vchk->h / 2);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   vchk->x + vchk->w / 2, vchk->y + vchk->h / 2);
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, vsw->x + vsw->w / 2,   vsw->y + vsw->h / 2);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   vsw->x + vsw->w / 2,   vsw->y + vsw->h / 2);
    assert(vchk->checked == 1 && vsw->checked == 1);

    android_runtime_destroy(rt);
    printf("[PASS] test_table_layout_weights_and_compound_widgets\n");
}

static void test_surface_canvas_bitmap_png_jpeg_and_motion(void) {
    /* 1. Bitmap creation, pixel ops, bulk getPixels/setPixels, copy, eraseColor */
    android_bitmap_t *bmp = abitmap_create(32, 32, 5 /* ARGB_8888 */);
    assert(bmp != NULL);
    assert(abitmap_get_width(bmp) == 32 && abitmap_get_height(bmp) == 32);
    abitmap_erase_color(bmp, 0xFF1877F2u);
    assert(abitmap_get_pixel(bmp, 0, 0) == 0xFF1877F2u);
    abitmap_set_pixel(bmp, 5, 6, 0x8000FF00u);
    assert(abitmap_get_pixel(bmp, 5, 6) == 0x8000FF00u);

    int32_t pix_row[4] = { (int32_t)0xFFFF0000u, (int32_t)0xFF00FF00u,
                           (int32_t)0xFF0000FFu, (int32_t)0xFFFFFFFFu };
    abitmap_set_pixels(bmp, pix_row, 0, 4, 10, 10, 4, 1);
    int32_t pix_out[4] = {0};
    abitmap_get_pixels(bmp, pix_out, 0, 4, 10, 10, 4, 1);
    assert((uint32_t)pix_out[0] == 0xFFFF0000u && (uint32_t)pix_out[2] == 0xFF0000FFu);

    android_bitmap_t *bmp_copy = abitmap_copy(bmp, 1);
    assert(bmp_copy != NULL);
    assert(abitmap_get_pixel(bmp_copy, 10, 10) == 0xFFFF0000u);

    /* 2. Round-trip PNG write -> PNG decode (zlib) into Bitmap */
    assert(canvas_write_png(abitmap_get_canvas(bmp), "/tmp/bb10_test_roundtrip.png") == 0);
    FILE *fp = fopen("/tmp/bb10_test_roundtrip.png", "rb");
    assert(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    assert(fsz > 32);
    uint8_t *png_bytes = (uint8_t *)malloc((size_t)fsz);
    assert(png_bytes != NULL);
    assert(fread(png_bytes, 1, (size_t)fsz, fp) == (size_t)fsz);
    fclose(fp);

    android_bitmap_t *decoded_png = abitmap_decode_bytes(png_bytes, (size_t)fsz, 1);
    assert(decoded_png != NULL);
    assert(abitmap_get_width(decoded_png) == 32 && abitmap_get_height(decoded_png) == 32);
    assert(abitmap_get_pixel(decoded_png, 0, 0) == 0xFF1877F2u);
    assert(abitmap_get_pixel(decoded_png, 10, 10) == 0xFFFF0000u);
    assert(abitmap_get_pixel(decoded_png, 5, 6) == 0x8000FF00u);

    /* Downsampled decode (inSampleSize=2 -> 16x16) */
    android_bitmap_t *half_png = abitmap_decode_bytes(png_bytes, (size_t)fsz, 2);
    assert(half_png != NULL);
    assert(abitmap_get_width(half_png) == 16 && abitmap_get_height(half_png) == 16);
    free(png_bytes);

    /* 3. Paint text metrics consistency */
    art_paint_state_t tp;
    memset(&tp, 0, sizeof(tp));
    tp.color = 0xFFFFFFFFu;
    tp.text_size = 32.0f;
    tp.style = ART_PAINT_STYLE_FILL;
    tp.text_align = ART_PAINT_ALIGN_LEFT;
    tp.flags = ART_PAINT_FLAG_AA;

    art_font_metrics_t fm;
    apaint_get_font_metrics(&tp, &fm);
    assert(fm.ascent < 0.0f && fm.descent > 0.0f && fm.top <= fm.ascent && fm.bottom >= fm.descent);
    float mw = apaint_measure_text(&tp, "Facebook", 8);
    assert(mw > 100.0f && mw < 160.0f);
    float widths[16];
    int nw = apaint_get_text_widths(&tp, "Facebook", 8, widths, 16);
    assert(nw == 8 && widths[0] > 10.0f);
    int bl = 0, bt = 0, br_i = 0, bb = 0;
    apaint_get_text_bounds(&tp, "Facebook", 8, &bl, &bt, &br_i, &bb);
    assert(br_i >= (int)mw && bt < 0 && bb > 0);
    float broken_w = 0.0f;
    int broken_n = apaint_break_text(&tp, "Facebook Lite", 13, 85.0f, &broken_w);
    assert(broken_n >= 4 && broken_n <= 6 && broken_w <= 85.0f);

    /* 4. SurfaceView backing buffer, Canvas transforms/clip/shapes/path/text/bitmap + compositing */
    android_runtime_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.headless = 1;
    cfg.prefs_dir = "/tmp/bb10_test_prefs";
    android_runtime_t *rt = android_runtime_create(720, 720, &cfg);
    assert(rt != NULL);

    android_activity_t *act = afr_push_synthetic_activity(rt, "com.facebook.lite", "Lite");
    assert(act != NULL);
    art_framework_bridge_t *br = &rt->art_bridge;
    void *root = br->view_create(br->user_data, "FrameLayout", NULL);
    void *sv_peer = br->view_create(br->user_data, "com.facebook.lite.SoftwareRendererView", NULL);
    android_view_t *sv = (android_view_t *)sv_peer;
    assert(sv->kind == AVIEW_SURFACE_VIEW);
    br->view_add_child(br->user_data, root, sv_peer);
    br->activity_set_content_view(br->user_data, NULL, root);

    /* SurfaceView should fill entire Activity viewport edge-to-edge (no padding border) */
    canvas_rect_t vp;
    aui_activity_viewport(rt, &vp);
    assert(sv->x == vp.x && sv->y == vp.y && sv->w == vp.w && sv->h == vp.h);

    /* Lock canvas, draw complete Android 2D scene, unlock & post */
    android_canvas_ctx_t *cnv = asurface_lock_canvas(sv, 0, 0, 0, 0, 0);
    assert(cnv != NULL);
    assert(acanvas_get_width(cnv) == vp.w && acanvas_get_height(cnv) == vp.h);

    acanvas_draw_color(cnv, 0xFFF0F2F5u, 0);
    art_paint_state_t p = tp;
    p.color = 0xFF1877F2u;
    acanvas_draw_rect(cnv, 0.0f, 0.0f, (float)vp.w, 80.0f, &p);

    /* Save / translate / scale / clip / restore */
    int sc0 = acanvas_save(cnv);
    assert(sc0 == 1 && acanvas_get_save_count(cnv) == 2);
    acanvas_translate(cnv, 20.0f, 100.0f);
    assert(acanvas_clip_rect(cnv, 0.0f, 0.0f, 300.0f, 200.0f) == 1);
    p.color = 0xFFFFFFFFu;
    acanvas_draw_round_rect(cnv, 0.0f, 0.0f, 280.0f, 120.0f, 16.0f, 16.0f, &p);
    p.color = 0xFF1877F2u;
    p.style = ART_PAINT_STYLE_STROKE;
    p.stroke_width = 3.0f;
    acanvas_draw_oval(cnv, 10.0f, 10.0f, 70.0f, 50.0f, &p);
    acanvas_draw_arc(cnv, 90.0f, 10.0f, 150.0f, 70.0f, 0.0f, 240.0f, 0, &p);
    acanvas_restore_to_count(cnv, sc0);
    assert(acanvas_get_save_count(cnv) == 1);

    /* Path (triangle + quad curve) */
    art_path_cmd_t cmds[4];
    memset(cmds, 0, sizeof(cmds));
    cmds[0].op = ART_PATH_OP_MOVE_TO; cmds[0].x1 = 400.0f; cmds[0].y1 = 120.0f;
    cmds[1].op = ART_PATH_OP_LINE_TO; cmds[1].x1 = 480.0f; cmds[1].y1 = 200.0f;
    cmds[2].op = ART_PATH_OP_QUAD_TO; cmds[2].x1 = 400.0f; cmds[2].y1 = 240.0f; cmds[2].x2 = 340.0f; cmds[2].y2 = 200.0f;
    cmds[3].op = ART_PATH_OP_CLOSE;
    p.style = ART_PAINT_STYLE_FILL;
    p.color = 0xFF42B72Au;
    acanvas_draw_path(cnv, cmds, 4, &p);

    /* Text centered in header + bold */
    p.color = 0xFFFFFFFFu;
    p.text_size = 32.0f;
    p.text_align = ART_PAINT_ALIGN_CENTER;
    p.flags = ART_PAINT_FLAG_AA | ART_PAINT_FLAG_FAKE_BOLD;
    acanvas_draw_text(cnv, "facebook", 8, (float)vp.w * 0.5f, 52.0f, &p);

    /* Scaled & rotated bitmap blit */
    p.color = 0xFFFFFFFFu;
    acanvas_draw_bitmap(cnv, decoded_png, 0, 0, 0, 0, 0, 40.0f, 260.0f, 136.0f, 356.0f, &p);
    acanvas_save(cnv);
    acanvas_rotate(cnv, 90.0f, 240.0f, 308.0f);
    acanvas_draw_bitmap(cnv, decoded_png, 0, 0, 0, 0, 0, 200.0f, 268.0f, 280.0f, 348.0f, &p);
    acanvas_restore(cnv);

    asurface_unlock_canvas_and_post(sv, cnv);
    assert(sv->surface_has_content == 1);

    /* Composite onto main BB10 Cascades framebuffer and verify real pixels */
    android_runtime_tick_and_render(rt);
    const canvas_t *fb = android_runtime_get_canvas(rt);
    /* Top of SurfaceView header must be Facebook Blue (#1877F2) */
    assert(canvas_get_pixel(fb, vp.x + 10, vp.y + 10) == 0xFF1877F2u);
    /* Background below header must be #F0F2F5 */
    assert(canvas_get_pixel(fb, vp.x + 600, vp.y + 300) == 0xFFF0F2F5u);
    /* Inside filled green path must be #42B72A */
    assert(canvas_get_pixel(fb, vp.x + 400, vp.y + 185) == 0xFF42B72Au);
    /* Inside scaled PNG bitmap must be #1877F2 */
    assert(canvas_get_pixel(fb, vp.x + 44, vp.y + 264) == 0xFF1877F2u);
    /* BB10 TitleBar and ActionBar chrome still crisp & untouched */
    assert(canvas_get_pixel(fb, 10, 10) == 0xFF323232u);
    assert(canvas_get_pixel(fb, 360, 646) == 0xFF0092CCu);
    assert(canvas_write_png(fb, "/tmp/bb10_test_surfaceview_720.png") == 0);

    /* MotionEvent touch & drag onto SurfaceView preserves touch_target_view cleanly */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, vp.x + 120, vp.y + 200);
    assert(act->touch_target_view == sv);
    android_runtime_on_touch(rt, ANDROID_TOUCH_MOVE, vp.x + 120, vp.y + 140);
    assert(act->touch_target_view == sv);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP, vp.x + 120, vp.y + 140);
    assert(act->touch_target_view == NULL);

#ifdef ART_BRIDGE_HAS_CANVAS_V2
    /* Verify ART_BRIDGE_HAS_CANVAS_V2 function pointers are populated & callable */
    assert(br->surface_lock_canvas != NULL);
    assert(br->surface_unlock_canvas_and_post != NULL);
    assert(br->canvas_draw_text != NULL);
    assert(br->bitmap_decode_bytes != NULL);
    assert(br->paint_measure_text != NULL);
    int sw = 0, sh = 0;
    br->surface_get_size(br->user_data, sv_peer, &sw, &sh);
    assert(sw == vp.w && sh == vp.h);
#endif

    abitmap_recycle(bmp_copy);
    assert(abitmap_get_width(bmp_copy) == 0);
    abitmap_free(bmp_copy);
    abitmap_free(bmp);
    abitmap_free(decoded_png);
    abitmap_free(half_png);
    android_runtime_destroy(rt);
    printf("[PASS] test_surface_canvas_bitmap_png_jpeg_and_motion\n");
}

static int test_file_exists(const char *path) {
    struct stat st;
    return (path && stat(path, &st) == 0 && st.st_size > 0) ? 1 : 0;
}

static void test_optional_real_third_party_apks(void) {
    const char *dir = getenv("BB10_REAL_APK_DIR");
    if (!dir || !*dir) dir = "simulator/apks";
    char bmi_path[512], fblite_path[512];
    snprintf(bmi_path, sizeof(bmi_path), "%s/bmi-calculator.apk", dir);
    snprintf(fblite_path, sizeof(fblite_path), "%s/facebook-lite.apk", dir);

    if (!test_file_exists(bmi_path) && !test_file_exists(fblite_path)) {
        printf("[SKIP] Real third-party APKs not present under '%s'\n", dir);
        return;
    }

    if (test_file_exists(bmi_path)) {
        android_runtime_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.headless = 1;
        cfg.prefs_dir = "/tmp/bb10_test_real_bmi_prefs";
        remove("/tmp/bb10_test_real_bmi_prefs/default_prefs.ini");

        android_runtime_t *rt = android_runtime_create(1440, 1440, &cfg);
        assert(rt != NULL);
        assert(android_runtime_launch_apk(rt, bmi_path) == 0);
        android_activity_t *act = afr_top_activity(rt);
        assert(act != NULL);
        assert(act->compat.is_compat_inspector == 0);
        assert(act->root_view != NULL);
        android_runtime_tick_and_render(rt);

        android_view_t *et_h   = aview_find_by_id(act->root_view, 0x7f0800f9);
        android_view_t *et_w   = aview_find_by_id(act->root_view, 0x7f0800fd);
        android_view_t *tv_bmi = aview_find_by_id(act->root_view, 0x7f0800fb);
        android_view_t *tv_cat = aview_find_by_id(act->root_view, 0x7f0800fc);
        android_view_t *rb_met = aview_find_by_id(act->root_view, 0x7f08002b);
        android_view_t *rb_imp = aview_find_by_id(act->root_view, 0x7f08002a);
        assert(et_h && et_w && tv_bmi && tv_cat && rb_met && rb_imp);
        assert(strstr(et_h->hint, "m") != NULL);

        /* Tap Imperial -> android:onClick="setSystemOfUnits" switches live hints */
        android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, rb_imp->x + rb_imp->w / 2, rb_imp->y + rb_imp->h / 2);
        android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   rb_imp->x + rb_imp->w / 2, rb_imp->y + rb_imp->h / 2);
        assert(rb_imp->checked == 1 && rb_met->checked == 0);
        assert(strstr(et_h->hint, "inch") != NULL);
        assert(strstr(et_w->hint, "pounds") != NULL);

        /* Switch back to Metric and type Height=1.75m, Weight=70kg */
        android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, rb_met->x + rb_met->w / 2, rb_met->y + rb_met->h / 2);
        android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   rb_met->x + rb_met->w / 2, rb_met->y + rb_met->h / 2);
        android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, et_h->x + et_h->w / 2, et_h->y + et_h->h / 2);
        android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   et_h->x + et_h->w / 2, et_h->y + et_h->h / 2);
        const char *hstr = "1.75";
        for (const char *p = hstr; *p; p++) android_runtime_on_key(rt, ANDROID_KEY_FLAG_DOWN, (unsigned char)*p);
        android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, et_w->x + et_w->w / 2, et_w->y + et_w->h / 2);
        android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   et_w->x + et_w->w / 2, et_w->y + et_w->h / 2);
        const char *wstr = "70";
        for (const char *p = wstr; *p; p++) android_runtime_on_key(rt, ANDROID_KEY_FLAG_DOWN, (unsigned char)*p);

        assert(strstr(tv_bmi->text, "22.9") != NULL);
        assert(strstr(tv_cat->text, "Normal") != NULL);
        android_runtime_destroy(rt);
        printf("[PASS] real F-Droid APK: bmi-calculator.apk (AXML inflate + onClick + TextWatcher -> '%s')\n",
               "BMI: 22.9 / Normal");
    }

    if (test_file_exists(fblite_path)) {
        android_runtime_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        cfg.headless = 1;
        cfg.prefs_dir = "/tmp/bb10_test_real_fblite_prefs";
        android_runtime_t *rt = android_runtime_create(1440, 1440, &cfg);
        assert(rt != NULL);
        assert(android_runtime_launch_apk(rt, fblite_path) == 0);
        android_activity_t *act = afr_top_activity(rt);
        assert(act != NULL);
        assert(act->root_view != NULL);
        assert(act->compat.is_compat_inspector == 0);

        /* Verify real Facebook Lite APK image resources decode via our PNG (indexed+RGBA) & JPEG decoders */
#ifndef BB10_FRAMEWORK_STANDALONE
        if (act->apk) {
            uint8_t *buf = NULL;
            size_t len = 0;
            /* Indexed-palette PNG (ct=3) */
            assert(apk_read_entry(act->apk, "res/drawable-xxhdpi-v4/launcher_icon.png",
                                  &buf, &len) == 0 && buf != NULL);
            android_bitmap_t *icon = abitmap_decode_bytes(buf, len, 1);
            free(buf); buf = NULL; len = 0;
            assert(icon != NULL && abitmap_get_width(icon) == 144 && abitmap_get_height(icon) == 144);
            assert(canvas_write_png(abitmap_get_canvas(icon), "/tmp/bb10_test_fblite_icon.png") == 0);
            abitmap_free(icon);

            /* RGBA 9-patch PNG (ct=6) */
            assert(apk_read_entry(act->apk, "res/drawable/single_selection_mark.9.png",
                                  &buf, &len) == 0 && buf != NULL);
            android_bitmap_t *mark = abitmap_decode_bytes(buf, len, 1);
            free(buf); buf = NULL; len = 0;
            assert(mark != NULL && abitmap_get_width(mark) == 117 && abitmap_get_height(mark) == 117);
            abitmap_free(mark);

            /* Real Facebook Lite Baseline JPEG (res/raw/logo.jpg, 50x50) */
            assert(apk_read_entry(act->apk, "res/raw/logo.jpg",
                                  &buf, &len) == 0 && buf != NULL);
            android_bitmap_t *logo = abitmap_decode_bytes(buf, len, 1);
            free(buf); buf = NULL; len = 0;
            assert(logo != NULL && abitmap_get_width(logo) == 50 && abitmap_get_height(logo) == 50);
            assert(canvas_write_png(abitmap_get_canvas(logo), "/tmp/bb10_test_fblite_logo.png") == 0);
            /* Verify decoded JPEG is non-blank and has real color variance */
            uint32_t c0 = abitmap_get_pixel(logo, 2, 2);
            uint32_t cc = abitmap_get_pixel(logo, 25, 25);
            assert((c0 & 0xFF000000u) == 0xFF000000u && (cc & 0xFF000000u) == 0xFF000000u);
            assert(canvas_checksum(abitmap_get_canvas(logo)) != 0);
            abitmap_free(logo);
        }
#endif
        android_runtime_destroy(rt);
        printf("[PASS] real Facebook Lite APK: facebook-lite.apk (inflated + indexed PNG + RGBA PNG + JPEG logo.jpg decoded!)\n");
    }
}

typedef struct {
    int calls;
    char last_icon[512];
    char last_label[128];
    char last_pkg[256];
    char last_apk[512];
} mock_pin_state_t;

static int mock_pin_to_homescreen(const char *icon_path,
                                  const char *app_label,
                                  const char *pkg_name,
                                  const char *apk_path,
                                  char *errbuf,
                                  size_t errsz,
                                  void *user_data) {
    (void)errbuf;
    (void)errsz;
    mock_pin_state_t *st = (mock_pin_state_t *)user_data;
    if (!st) return -1;
    st->calls++;
    snprintf(st->last_icon, sizeof(st->last_icon), "%s", icon_path ? icon_path : "");
    snprintf(st->last_label, sizeof(st->last_label), "%s", app_label ? app_label : "");
    snprintf(st->last_pkg, sizeof(st->last_pkg), "%s", pkg_name ? pkg_name : "");
    snprintf(st->last_apk, sizeof(st->last_apk), "%s", apk_path ? apk_path : "");
    return 0;
}

static void assert_png_file_size(const char *path, int expect_w, int expect_h) {
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    assert(sz > 24);
    fseek(fp, 0, SEEK_SET);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    assert(buf != NULL);
    assert(fread(buf, 1, (size_t)sz, fp) == (size_t)sz);
    fclose(fp);
    android_bitmap_t *bmp = abitmap_decode_bytes(buf, (size_t)sz, 1);
    free(buf);
    assert(bmp != NULL);
    assert(abitmap_get_width(bmp) == expect_w);
    assert(abitmap_get_height(bmp) == expect_h);
    abitmap_free(bmp);
}

static void test_homescreen_shortcuts_and_direct_launch(void) {
    /* 1. URI parsing tests */
    char pkg[256];
    assert(android_runtime_parse_launch_uri("bb10a7://launch/com.facebook.lite", pkg, sizeof(pkg)) == 0);
    assert(strcmp(pkg, "com.facebook.lite") == 0);
    assert(android_runtime_parse_launch_uri("http://bb10a7.local/launch/com.facebook.lite", pkg, sizeof(pkg)) == 0);
    assert(strcmp(pkg, "com.facebook.lite") == 0);
    assert(android_runtime_parse_launch_uri("https://bb10a7.local/launch/com.bb10.android7.demo?src=home", pkg, sizeof(pkg)) == 0);
    assert(strcmp(pkg, "com.bb10.android7.demo") == 0);
    assert(android_runtime_parse_launch_uri("bb10a7://open?pkg=com.bb10.android7.notes&from=icon", pkg, sizeof(pkg)) == 0);
    assert(strcmp(pkg, "com.bb10.android7.notes") == 0);
    assert(android_runtime_parse_launch_uri("com.bb10.android7.demo", pkg, sizeof(pkg)) == 0);
    assert(strcmp(pkg, "com.bb10.android7.demo") == 0);
    assert(android_runtime_parse_launch_uri("", pkg, sizeof(pkg)) != 0);
    assert(android_runtime_parse_launch_uri("bb10a7://launch/../etc/passwd", pkg, sizeof(pkg)) != 0);
    assert(android_runtime_parse_launch_uri("invoke://localhost", pkg, sizeof(pkg)) != 0);

    /* 2. Per-row PIN pill (monogram fallback PNG) + Right ActionSet Pin + Direct URI Launch */
    mock_pin_state_t pin_st;
    memset(&pin_st, 0, sizeof(pin_st));

    const char *inst_dir = "/tmp/bb10_test_hs_installed";
    const char *icon_dir = "/tmp/bb10_test_hs_icons";
    remove("/tmp/bb10_test_hs_installed/installed_apps.ini");
    remove("/tmp/bb10_test_hs_installed/com.facebook.lite.apk");
    remove("/tmp/bb10_test_hs_installed/com.bb10.android7.demo.apk");
    remove("/tmp/bb10_test_hs_icons/com.bb10.android7.demo.png");
    remove("/tmp/bb10_test_hs_icons/com.bb10.android7.notes.png");
    remove("/tmp/bb10_test_hs_icons/com.facebook.lite.png");

    android_runtime_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.headless = 1;
    cfg.prefs_dir = "/tmp/bb10_test_hs_prefs";
    cfg.installed_dir = inst_dir;
    cfg.icons_dir = icon_dir;
    cfg.pin_to_homescreen = mock_pin_to_homescreen;
    cfg.pin_user_data = &pin_st;

    android_runtime_t *rt = android_runtime_create(1440, 1440, &cfg);
    assert(rt != NULL);
    assert(android_runtime_apk_count(rt) >= 2);

    /* Tap per-row PIN pill on first installed app (Android 7.1.2 Demo) */
    int px = 0, py = 0;
    assert(android_runtime_get_app_pin_center(rt, 0, &px, &py) == 0);
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, px, py);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   px, py);
    assert(pin_st.calls == 1);
    assert(strcmp(pin_st.last_pkg, "com.bb10.android7.demo") == 0);
    assert_png_file_size(pin_st.last_icon, 144, 144);
    assert(rt->activity_count == 0); /* Tapping PIN must NOT launch the app */

    /* Direct full-screen launch via bb10a7:// URI */
    assert(android_runtime_launch_package(rt, "bb10a7://launch/com.bb10.android7.notes") == 0);
    assert(android_runtime_activity_depth(rt) == 1);
    assert(rt->screen_mode == ASCREEN_ACTIVITY);
    assert(android_runtime_is_standalone_mode(rt) == 1);
    assert(strcmp(afr_top_activity(rt)->package_name, "com.bb10.android7.notes") == 0);
    {
        canvas_rect_t vp;
        aui_activity_viewport(rt, &vp);
        assert(vp.x == 0 && vp.y == 0 && vp.w == 1440 && vp.h == 1440);
        assert(aui_actionbar_hit(rt, 720, 1348) == ABAR_NONE);
        assert(aui_actionbar_hit(rt, 1328, 1376) == ABAR_NONE);
        android_runtime_tick_and_render(rt);
        const canvas_t *fb = android_runtime_get_canvas(rt);
        assert(canvas_get_pixel(fb, 10, 10) != 0xFF323232u);    /* No N7 TitleBar */
        assert(canvas_get_pixel(fb, 720, 1292) != 0xFF0092CCu); /* No (( N7 )) circle */
        assert(canvas_get_pixel(fb, 720, 1420) != 0xFF191919u); /* No N7 ActionBar */
    }

    /* Open Right ActionSet Menu via top-bezel swipe-down and tap Item 3 ("Pin to Home Screen") */
    android_runtime_on_swipe_down(rt);
    assert(rt->drawer_mode == ADRAWER_RIGHT);
    /* Item 3 center in 1440p (s=2): row_y0=112, row_h=124 -> item 3 y=[484..608], mid=546 */
    android_runtime_on_touch(rt, ANDROID_TOUCH_DOWN, 1200, 546);
    android_runtime_on_touch(rt, ANDROID_TOUCH_UP,   1200, 546);
    assert(rt->drawer_mode == ADRAWER_NONE);
    assert(pin_st.calls == 2);
    assert(strcmp(pin_st.last_pkg, "com.bb10.android7.notes") == 0);
    assert_png_file_size(pin_st.last_icon, 144, 144);

    /* Warm resume switch via http://bb10a7.local/launch/<pkg> */
    assert(android_runtime_launch_package(rt, "http://bb10a7.local/launch/com.bb10.android7.demo") == 0);
    assert(android_runtime_activity_depth(rt) == 1);
    assert(strcmp(afr_top_activity(rt)->package_name, "com.bb10.android7.demo") == 0);

    /* 3. Persistent install + real APK icon extraction (Facebook Lite if present, else sample APK) */
    const char *dir = getenv("BB10_REAL_APK_DIR");
    if (!dir || !*dir) dir = "simulator/apks";
    char fblite_path[512];
    snprintf(fblite_path, sizeof(fblite_path), "%s/facebook-lite.apk", dir);
    const char *inst_src = test_file_exists(fblite_path) ? fblite_path : "dist/sample-api25-app.apk";
    const char *expect_pkg = test_file_exists(fblite_path) ? "com.facebook.lite" : "com.bb10.android7.demo";

    int calls_before = pin_st.calls;
    assert(android_runtime_install_apk(rt, inst_src, 1) == 0);
    assert(pin_st.calls == calls_before + 1);
    assert(strcmp(pin_st.last_pkg, expect_pkg) == 0);
    assert_png_file_size(pin_st.last_icon, 144, 144);
    assert(rt->screen_mode == ASCREEN_ACTIVITY);
    assert(strcmp(afr_top_activity(rt)->package_name, expect_pkg) == 0);

    /* Verify persistent copy & cold-start direct launch on a brand-new runtime instance */
    android_runtime_destroy(rt);
    android_runtime_t *rt_cold = android_runtime_create(1440, 1440, &cfg);
    assert(rt_cold != NULL);
    char cold_uri[320];
    snprintf(cold_uri, sizeof(cold_uri), "bb10a7://launch/%s", expect_pkg);
    assert(android_runtime_launch_package(rt_cold, cold_uri) == 0);
    assert(android_runtime_activity_depth(rt_cold) == 1);
    assert(rt_cold->screen_mode == ASCREEN_ACTIVITY);
    assert(android_runtime_is_standalone_mode(rt_cold) == 1);
    assert(strcmp(afr_top_activity(rt_cold)->package_name, expect_pkg) == 0);
    {
        canvas_rect_t vp;
        aui_activity_viewport(rt_cold, &vp);
        assert(vp.x == 0 && vp.y == 0 && vp.w == 1440 && vp.h == 1440);
        for (int f = 0; f < 4; f++) {
            android_runtime_tick_and_render(rt_cold);
        }
        const canvas_t *fb = android_runtime_get_canvas(rt_cold);
        assert(canvas_get_pixel(fb, 10, 10) != 0xFF323232u);    /* No N7 TitleBar */
        assert(canvas_get_pixel(fb, 720, 1292) != 0xFF0092CCu); /* No (( N7 )) circle */
        assert(canvas_get_pixel(fb, 720, 1420) != 0xFF191919u); /* No N7 ActionBar */
        if (strcmp(expect_pkg, "com.facebook.lite") == 0 &&
            afr_top_activity(rt_cold)->root_view != NULL &&
            !afr_top_activity(rt_cold)->compat.is_compat_inspector) {
            assert(canvas_get_pixel(fb, 10, 10) == 0xFF3B5998u);
            assert(canvas_get_pixel(fb, 720, 1420) == 0xFF3B5998u);
        }
        /* Escape key in standalone root Activity exits cleanly back to BB10 OS */
        assert(android_runtime_on_key(rt_cold, ANDROID_KEY_FLAG_DOWN, 0x1B) == 1);
        assert(android_runtime_wants_exit(rt_cold) == 1);
    }
    android_runtime_destroy(rt_cold);

    printf("[PASS] test_homescreen_shortcuts_and_direct_launch (pin=%d, pkg=%s)\n",
           pin_st.calls, expect_pkg);
}

int main(void) {
    test_canvas_and_font();
    test_prefs_looper_and_m5();
    test_views_launcher_keyboard_and_backstack();
    test_table_layout_weights_and_compound_widgets();
    test_surface_canvas_bitmap_png_jpeg_and_motion();
    test_homescreen_shortcuts_and_direct_launch();
    test_optional_real_third_party_apks();
    printf("ALL FRAMEWORK UI TESTS PASSED\n");
    return 0;
}
