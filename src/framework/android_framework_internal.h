#ifndef BB10_ANDROID_FRAMEWORK_INTERNAL_H
#define BB10_ANDROID_FRAMEWORK_INTERNAL_H

#include "android_runtime.h"

#ifdef BB10_FRAMEWORK_STANDALONE
/* Standalone build compat declarations matching exact M3 apk_reader.h & art_vm.h */
#define APK_MAX_PERMISSIONS 64
#define APK_MAX_ACTIVITIES  32

typedef struct apk_archive apk_archive_t;
typedef struct apk_resources apk_resources_t;

typedef struct {
    char name[256];
    char label[128];
    int is_launcher;
    int is_main;
} apk_activity_info_t;

typedef struct {
    char package_name[256];
    char version_name[64];
    int32_t version_code;
    int32_t min_sdk_version;
    int32_t target_sdk_version;
    char app_label[128];
    uint32_t app_label_res_id;
    char main_activity[256];
    size_t activity_count;
    apk_activity_info_t activities[APK_MAX_ACTIVITIES];
    size_t permission_count;
    char permissions[APK_MAX_PERMISSIONS][128];
    uint32_t icon_res_id;
    char icon_path[256];
} apk_manifest_t;

typedef struct art_vm art_vm_t;
typedef struct art_object art_object_t;

typedef enum {
    ART_VAL_VOID = 0,
    ART_VAL_INT,
    ART_VAL_LONG,
    ART_VAL_FLOAT,
    ART_VAL_DOUBLE,
    ART_VAL_OBJECT
} art_val_kind_t;

typedef struct {
    art_val_kind_t kind;
    union {
        int32_t i;
        int64_t j;
        float f;
        double d;
        art_object_t *l;
    } v;
} art_value_t;

#define ART_BRIDGE_HAS_CANVAS_V2 1

#define ART_PAINT_STYLE_FILL            0
#define ART_PAINT_STYLE_STROKE          1
#define ART_PAINT_STYLE_FILL_AND_STROKE 2

#define ART_PAINT_ALIGN_LEFT   0
#define ART_PAINT_ALIGN_CENTER 1
#define ART_PAINT_ALIGN_RIGHT  2

#define ART_PAINT_FLAG_AA          1
#define ART_PAINT_FLAG_FAKE_BOLD   2
#define ART_PAINT_FLAG_UNDERLINE   4
#define ART_PAINT_FLAG_STRIKE_THRU 8

typedef struct {
    uint32_t color;
    float stroke_width;
    float text_size;
    int style;
    int text_align;
    int flags;
} art_paint_state_t;

#define ART_PATH_OP_MOVE_TO  0
#define ART_PATH_OP_LINE_TO  1
#define ART_PATH_OP_QUAD_TO  2
#define ART_PATH_OP_CUBIC_TO 3
#define ART_PATH_OP_CLOSE    4

typedef struct {
    int op;
    float x1, y1, x2, y2, x3, y3;
} art_path_cmd_t;

typedef struct {
    float top;
    float ascent;
    float descent;
    float bottom;
    float leading;
} art_font_metrics_t;

typedef struct art_framework_bridge {
    void *user_data;
    int (*invoke_method)(void *user_data, art_vm_t *vm, const char *class_desc,
                         const char *method_name, const char *method_sig,
                         art_object_t *this_obj, const art_value_t *args,
                         int arg_count, art_value_t *out_ret);
    void (*log_print)(void *user_data, int prio, const char *tag, const char *msg);
    void *(*view_create)(void *user_data, const char *view_type, art_object_t *java_view);
    void (*view_add_child)(void *user_data, void *parent_peer, void *child_peer);
    void (*view_remove_all)(void *user_data, void *parent_peer);
    void (*view_set_orientation)(void *user_data, void *layout_peer, int orientation);
    void (*view_set_padding)(void *user_data, void *view_peer, int left, int top, int right, int bottom);
    void (*view_set_background_color)(void *user_data, void *view_peer, uint32_t argb);
    void (*view_set_visibility)(void *user_data, void *view_peer, int visibility);
    void (*view_set_id)(void *user_data, void *view_peer, int32_t id);
    void *(*view_find_by_id)(void *user_data, void *root_peer, int32_t id);
    void (*view_set_on_click_listener)(void *user_data, void *view_peer,
                                       art_object_t *listener_obj, art_object_t *view_obj);
    void (*text_set_text)(void *user_data, void *view_peer, const char *text);
    const char *(*text_get_text)(void *user_data, void *view_peer);
    void (*text_set_hint)(void *user_data, void *view_peer, const char *hint);
    void (*text_set_text_size)(void *user_data, void *view_peer, float sp);
    void (*text_set_text_color)(void *user_data, void *view_peer, uint32_t argb);
    void (*activity_set_content_view)(void *user_data, art_object_t *activity_obj, void *root_view_peer);
    void (*activity_set_title)(void *user_data, art_object_t *activity_obj, const char *title);
    void (*activity_finish)(void *user_data, art_object_t *activity_obj);
    void (*activity_start_activity)(void *user_data, const char *target_class, const char *action);
    const char *(*context_get_package_name)(void *user_data);
    const char *(*context_get_files_dir)(void *user_data);
    void (*toast_show)(void *user_data, const char *text, int duration);
    const char *(*prefs_get_string)(void *user_data, const char *prefs_name,
                                    const char *key, const char *def_val);
    void (*prefs_put_string)(void *user_data, const char *prefs_name,
                             const char *key, const char *val);
    int32_t (*prefs_get_int)(void *user_data, const char *prefs_name,
                             const char *key, int32_t def_val);
    void (*prefs_put_int)(void *user_data, const char *prefs_name,
                          const char *key, int32_t val);
    void *(*audio_open)(void *user_data, int sample_rate, int channels, int encoding);
    int (*audio_write)(void *user_data, void *audio_peer, const void *pcm_data, int size_bytes);
    void (*audio_close)(void *user_data, void *audio_peer);
    int (*http_get)(void *user_data, const char *url,
                    char *resp_buf, size_t resp_buf_sz, int *out_status);
    int (*gms_is_available)(void *user_data);
    art_object_t *(*layout_inflate)(void *user_data, art_vm_t *vm,
                                    art_object_t *activity_obj, int32_t layout_res_id);
    art_object_t *(*view_get_java_obj)(void *user_data, void *view_peer);
    const char *(*res_get_string)(void *user_data, int32_t res_id);
    int (*res_get_color)(void *user_data, int32_t res_id, uint32_t *out_argb);
    float (*res_get_dimension)(void *user_data, int32_t res_id);
    void (*view_set_checked)(void *user_data, void *view_peer, int checked);
    int (*view_get_checked)(void *user_data, void *view_peer);
    void (*view_set_enabled)(void *user_data, void *view_peer, int enabled);
    void (*view_set_weight)(void *user_data, void *view_peer, float weight);
    void (*view_set_text_watcher)(void *user_data, void *view_peer, art_object_t *watcher_obj);
    void (*view_set_on_click_method)(void *user_data, void *view_peer,
                                     art_object_t *activity_obj, const char *method_name);
    void (*activity_get_display_size)(void *user_data, int *out_w, int *out_h, float *out_density);

    /* Surface / View Canvas V2 (#44 contract) */
    void (*surface_add_callback)(void *user_data, void *view_peer, art_object_t *holder_obj, art_object_t *cb_obj);
    void (*surface_remove_callback)(void *user_data, void *view_peer, art_object_t *cb_obj);
    void (*surface_get_size)(void *user_data, void *view_peer, int *out_w, int *out_h);
    void *(*surface_lock_canvas)(void *user_data, void *view_peer, int has_dirty, int l, int t, int r, int b);
    void (*surface_unlock_canvas_and_post)(void *user_data, void *view_peer, void *canvas_peer);
    void (*view_invalidate)(void *user_data, void *view_peer);
    void (*view_get_size)(void *user_data, void *view_peer, int *out_w, int *out_h);
    void (*view_set_on_touch_listener)(void *user_data, void *view_peer, art_object_t *listener_obj, art_object_t *view_obj);
    void (*view_set_on_key_listener)(void *user_data, void *view_peer, art_object_t *listener_obj, art_object_t *view_obj);
    void (*view_set_image_bitmap)(void *user_data, void *view_peer, void *bitmap_peer);

    /* Bitmap / BitmapFactory */
    void *(*bitmap_create)(void *user_data, int w, int h, int config);
    void *(*bitmap_decode_bytes)(void *user_data, const uint8_t *data, size_t len, int sample_size);
    void *(*bitmap_decode_resource)(void *user_data, int32_t res_id, int sample_size);
    void *(*bitmap_copy)(void *user_data, void *bmp, int is_mutable);
    void (*bitmap_recycle)(void *user_data, void *bmp);
    int (*bitmap_get_width)(void *user_data, void *bmp);
    int (*bitmap_get_height)(void *user_data, void *bmp);
    uint32_t (*bitmap_get_pixel)(void *user_data, void *bmp, int x, int y);
    void (*bitmap_set_pixel)(void *user_data, void *bmp, int x, int y, uint32_t argb);
    void (*bitmap_get_pixels)(void *user_data, void *bmp, int32_t *dst, int offset, int stride, int x, int y, int w, int h);
    void (*bitmap_set_pixels)(void *user_data, void *bmp, const int32_t *src, int offset, int stride, int x, int y, int w, int h);
    void (*bitmap_erase_color)(void *user_data, void *bmp, uint32_t argb);

    /* Canvas */
    void *(*canvas_create_for_bitmap)(void *user_data, void *bmp);
    void (*canvas_set_bitmap)(void *user_data, void *cnv, void *bmp);
    void (*canvas_destroy_peer)(void *user_data, void *cnv);
    int (*canvas_get_width)(void *user_data, void *cnv);
    int (*canvas_get_height)(void *user_data, void *cnv);
    int (*canvas_save)(void *user_data, void *cnv);
    void (*canvas_restore)(void *user_data, void *cnv);
    void (*canvas_restore_to_count)(void *user_data, void *cnv, int count);
    int (*canvas_get_save_count)(void *user_data, void *cnv);
    void (*canvas_translate)(void *user_data, void *cnv, float dx, float dy);
    void (*canvas_scale)(void *user_data, void *cnv, float sx, float sy, float px, float py);
    void (*canvas_rotate)(void *user_data, void *cnv, float deg, float px, float py);
    int (*canvas_clip_rect)(void *user_data, void *cnv, float l, float t, float r, float b);
    int (*canvas_get_clip_bounds)(void *user_data, void *cnv, int *l, int *t, int *r, int *b);
    void (*canvas_draw_color)(void *user_data, void *cnv, uint32_t argb, int mode);
    void (*canvas_draw_rect)(void *user_data, void *cnv, float l, float t, float r, float b, const art_paint_state_t *p);
    void (*canvas_draw_round_rect)(void *user_data, void *cnv, float l, float t, float r, float b, float rx, float ry, const art_paint_state_t *p);
    void (*canvas_draw_line)(void *user_data, void *cnv, float x0, float y0, float x1, float y1, const art_paint_state_t *p);
    void (*canvas_draw_circle)(void *user_data, void *cnv, float cx, float cy, float rad, const art_paint_state_t *p);
    void (*canvas_draw_oval)(void *user_data, void *cnv, float l, float t, float r, float b, const art_paint_state_t *p);
    void (*canvas_draw_arc)(void *user_data, void *cnv, float l, float t, float r, float b, float start_deg, float sweep_deg, int use_center, const art_paint_state_t *p);
    void (*canvas_draw_path)(void *user_data, void *cnv, const art_path_cmd_t *cmds, size_t n, const art_paint_state_t *p);
    void (*canvas_draw_text)(void *user_data, void *cnv, const char *utf8, size_t len, float x, float y, const art_paint_state_t *p);
    void (*canvas_draw_bitmap)(void *user_data, void *cnv, void *bmp, int has_src, int sl, int st, int sr, int sb, float dl, float dt, float dr, float db, const art_paint_state_t *p);

    /* Paint metrics */
    float (*paint_measure_text)(void *user_data, const art_paint_state_t *p, const char *utf8, size_t len);
    int (*paint_get_text_widths)(void *user_data, const art_paint_state_t *p, const char *utf8, size_t len, float *widths, int max_w);
    void (*paint_get_text_bounds)(void *user_data, const art_paint_state_t *p, const char *utf8, size_t len, int *l, int *t, int *r, int *b);
    void (*paint_get_font_metrics)(void *user_data, const art_paint_state_t *p, art_font_metrics_t *out_fm);
    int (*paint_break_text)(void *user_data, const art_paint_state_t *p, const char *utf8, size_t len, float max_w, float *out_w);
} art_framework_bridge_t;

#else
#include "../apk/apk_reader.h"
#include "../dalvik_art/art_vm.h"
#ifndef ART_BRIDGE_HAS_CANVAS_V2
#define ART_PAINT_STYLE_FILL            0
#define ART_PAINT_STYLE_STROKE          1
#define ART_PAINT_STYLE_FILL_AND_STROKE 2

#define ART_PAINT_ALIGN_LEFT   0
#define ART_PAINT_ALIGN_CENTER 1
#define ART_PAINT_ALIGN_RIGHT  2

#define ART_PAINT_FLAG_AA          1
#define ART_PAINT_FLAG_FAKE_BOLD   2
#define ART_PAINT_FLAG_UNDERLINE   4
#define ART_PAINT_FLAG_STRIKE_THRU 8

typedef struct {
    uint32_t color;
    float stroke_width;
    float text_size;
    int style;
    int text_align;
    int flags;
} art_paint_state_t;

#define ART_PATH_OP_MOVE_TO  0
#define ART_PATH_OP_LINE_TO  1
#define ART_PATH_OP_QUAD_TO  2
#define ART_PATH_OP_CUBIC_TO 3
#define ART_PATH_OP_CLOSE    4

typedef struct {
    int op;
    float x1, y1, x2, y2, x3, y3;
} art_path_cmd_t;

typedef struct {
    float top;
    float ascent;
    float descent;
    float bottom;
    float leading;
} art_font_metrics_t;
#endif
#endif

/* --- Constants --- */
#define ANDROID_MAX_PACKAGES       32
#define ANDROID_MAX_ACTIVITIES     8
#define ANDROID_MAX_VIEW_CHILDREN  48
#define ANDROID_MAX_LOG_LINES      64
#define ANDROID_MAX_LOADED_DSOS    32
#define ANDROID_MAX_LOOPER_MSGS    64
#define ANDROID_MAX_PREF_ENTRIES   128
#define ANDROID_VIEW_TEXT_CAP      1024

/* View types */
typedef enum {
    AVIEW_BASE = 0,
    AVIEW_LINEAR_LAYOUT,
    AVIEW_FRAME_LAYOUT,
    AVIEW_RELATIVE_LAYOUT,
    AVIEW_TABLE_LAYOUT,
    AVIEW_TABLE_ROW,
    AVIEW_GRID_LAYOUT,
    AVIEW_SCROLL_VIEW,
    AVIEW_TEXT_VIEW,
    AVIEW_BUTTON,
    AVIEW_EDIT_TEXT,
    AVIEW_IMAGE_VIEW,
    AVIEW_CHECK_BOX,
    AVIEW_RADIO_BUTTON,
    AVIEW_SWITCH,
    AVIEW_PROGRESS_BAR,
    AVIEW_SPACE,
    AVIEW_SURFACE_VIEW,
    AVIEW_WEB_VIEW
} android_view_kind_t;

typedef enum {
    AVIEW_VISIBLE   = 0,
    AVIEW_INVISIBLE = 4,
    AVIEW_GONE      = 8
} android_visibility_t;

typedef enum {
    AORIENT_HORIZONTAL = 0,
    AORIENT_VERTICAL   = 1
} android_orientation_t;

#define ANDROID_MAX_SURFACE_CBS    8

typedef struct android_bitmap android_bitmap_t;
typedef struct android_canvas_ctx android_canvas_ctx_t;

typedef struct android_view android_view_t;
typedef void (*android_native_click_fn)(android_view_t *view, void *user_data);

struct android_view {
    android_view_kind_t kind;
    int32_t id;
    int visibility;
    int orientation; /* LinearLayout */

    /* Layout box in screen pixels */
    int x;
    int y;
    int w;
    int h;
    int measured_w;
    int measured_h;

    /* Padding in logical dp (scaled by ui_scale during layout) */
    int pad_l;
    int pad_t;
    int pad_r;
    int pad_b;
    int has_custom_padding;

    /* Styling */
    uint32_t bg_color;
    int has_bg_color;
    uint32_t text_color;
    int has_text_color;
    float text_size_sp;

    /* Text / EditText / CompoundButton */
    char text[ANDROID_VIEW_TEXT_CAP];
    char hint[256];
    int focused;
    int pressed;
    int checked;
    int enabled;
    float layout_weight;
    int scroll_y;
    int content_h;

    /* Tree links */
    android_view_t *parent;
    android_view_t *children[ANDROID_MAX_VIEW_CHILDREN];
    size_t child_count;

    /* Back-references to ART objects & callbacks */
    art_object_t *java_view_obj;
    art_object_t *click_listener_obj;
    art_object_t *click_view_obj;
    art_object_t *touch_listener_obj;
    art_object_t *touch_view_obj;
    art_object_t *key_listener_obj;
    art_object_t *key_view_obj;
    char on_click_method[96];
    art_object_t *on_click_activity_obj;
    art_object_t *text_watcher_obj;
    android_native_click_fn native_on_click;
    void *native_click_ud;

    /* ImageView bitmap peer (non-owning or recycled by Bitmap.recycle) */
    android_bitmap_t *image_bitmap;

    /* SurfaceView / custom View RGBA8888 backing buffer & SurfaceHolder state */
    canvas_t surface_buf;
    int surface_initialized;
    int surface_has_content;
    int surface_locked;
    int surface_created_sent;
    int surface_last_w;
    int surface_last_h;
    int needs_draw;
    art_object_t *surface_holder_obj;
    art_object_t *surface_callbacks[ANDROID_MAX_SURFACE_CBS];
    size_t surface_callback_count;
    android_canvas_ctx_t *surface_canvas_ctx;

    /* SurfaceView optional native draw callback */
    void (*surface_draw_fn)(canvas_t *c, const android_view_t *v, void *ud);
    void *surface_ud;
};

/* Package catalog entry */
typedef struct {
    char apk_path[512];
    char package_name[256];
    char label[128];
    char main_activity[256];
    char version_name[64];
    int32_t version_code;
    int32_t min_sdk;
    int32_t target_sdk;
    int dex_count;
    int permission_count;
    int so_count_arm;
    int so_count_x86;
    int so_count_arm64;
    char abi_summary[64];
    uint32_t file_size_kb;
    int from_downloads;
    uint32_t accent_color;
    int is_synthetic;
} android_package_info_t;

/* Compatibility Inspector diagnostics for real-world APKs */
typedef struct {
    int is_compat_inspector;
    char version_name[64];
    int32_t version_code;
    int32_t min_sdk;
    int32_t target_sdk;
    int dex_count;
    size_t total_classes;
    size_t loaded_classes;
    uint32_t instructions_executed;
    int permission_count;
    int so_count_arm;
    int so_count_x86;
    int so_count_arm64;
    char abi_summary[96];
    char launch_stage[64];
    char runtime_error[512];
    char missing_details[768];
    int scroll_y;
} android_compat_info_t;

/* Activity instance on the back-stack */
typedef struct {
    char package_name[256];
    char class_name[256];
    char title[128];
    char apk_path[512];
    int active;
    int paused;
    int finishing;

    apk_archive_t *apk;
    apk_resources_t *resources;
    art_vm_t *vm;
    art_object_t *java_activity;

    android_view_t *root_view;
    android_view_t *focused_view;
    android_view_t *pressed_view;

    android_compat_info_t compat;

    /* Track all allocated views owned by this activity for clean teardown */
    android_view_t **owned_views;
    size_t owned_count;
    size_t owned_cap;

    /* Track active touch target view (especially SurfaceView drag sequences) */
    android_view_t *touch_target_view;
} android_activity_t;

/* In-process Looper / Handler message queue */
typedef void (*android_looper_cb)(void *user_data, int what, int arg1, void *obj);

typedef struct {
    int what;
    int arg1;
    void *obj;
    android_looper_cb cb;
    void *user_data;
    uint64_t deliver_frame;
} android_looper_msg_t;

typedef struct {
    android_looper_msg_t items[ANDROID_MAX_LOOPER_MSGS];
    size_t count;
} android_looper_t;

/* SharedPreferences key-value store */
typedef struct {
    char key[128];
    char value[512];
} android_pref_entry_t;

typedef struct {
    char prefs_dir[256];
    char loaded_file[512];
    android_pref_entry_t entries[ANDROID_MAX_PREF_ENTRIES];
    size_t count;
    char tmp_ret[512];
} android_prefs_store_t;

/* Toast state */
typedef struct {
    int active;
    char text[256];
    unsigned int expire_frame;
} android_toast_t;

/* Screen mode */
typedef enum {
    ASCREEN_LAUNCHER = 0,
    ASCREEN_DOWNLOADS,
    ASCREEN_DIAGNOSTICS,
    ASCREEN_ACTIVITY
} android_screen_mode_t;

/* BB10 Cascades overlay drawer state */
typedef enum {
    ADRAWER_NONE = 0,
    ADRAWER_LEFT,   /* Left Tab Sidebar (#F5141414) */
    ADRAWER_RIGHT   /* Right ActionSet Overflow Menu (#F5141414) */
} android_drawer_mode_t;

/* BB10 Cascades Bottom ActionBar hit slots */
typedef enum {
    ABAR_NONE          = -1,
    ABAR_LEFT_SLANT    = 0,  /* [ ≡ / ] on root tabs, [ < Back / ] in Activity */
    ABAR_RESCAN        = 1,  /* Left On-Bar Action: Rescan */
    ABAR_SIGNATURE     = 2,  /* Elevated Circular Signature Button (( N7 )) */
    ABAR_LOGS          = 3,  /* Right On-Bar Action: Logs */
    ABAR_OVERFLOW      = 4,  /* Right Overflow Button [ ⋮ ] */
    ABAR_FLOATING_BACK = 5   /* Compact bottom-left FloatingBackBtn (when auto-hidden) */
} android_actionbar_slot_t;

/* Main runtime structure */
struct android_runtime {
    int width;
    int height;
    int ui_scale; /* 1 for 720p, 2 for 1440p */
    int headless;
    unsigned int frame;
    int wants_exit;

    canvas_t canvas;
    gl_presenter_t presenter;

    android_screen_mode_t screen_mode;
    android_screen_mode_t prev_screen_mode;
    android_drawer_mode_t drawer_mode;
    int drawer_pressed_item;
    int standalone_app_mode; /* 1 when launched directly from a Home Screen icon/URI */

    /* BB10 Cascades ActionBar auto-hide & top 3dp loading indicator */
    int actionbar_hidden;
    int scroll_accum_dy;
    unsigned int loading_frames;

    /* PackageManager */
    android_package_info_t packages[ANDROID_MAX_PACKAGES];
    size_t package_count;
    char extra_apk_dirs[4][256];
    size_t extra_apk_dir_count;
    int launcher_pressed_card;
    int launcher_pressed_pin_card;
    int launcher_scroll_y;
    int downloads_scroll_y;
    int nav_pressed_idx; /* android_actionbar_slot_t */

    /* Touch tracking for tap & scroll */
    int touch_down;
    int touch_start_x;
    int touch_start_y;
    int touch_last_x;
    int touch_last_y;
    int touch_dragged;

    /* ActivityManager back-stack */
    android_activity_t activities[ANDROID_MAX_ACTIVITIES];
    size_t activity_count;

    /* Looper & SharedPreferences & Toast */
    android_looper_t looper;
    android_prefs_store_t prefs;
    android_toast_t toast;
    char native_cache_dir[256];
    char files_dir[256];
    char installed_dir[256];
    char icons_dir[256];
    char installed_registry_path[288];

    /* Diagnostics & Log Ring Buffer */
    int diag_m2a_ok;
    int diag_m2b_ok;
    size_t diag_shim_count;
    char diag_m2a_detail[256];
    char loaded_dsos[ANDROID_MAX_LOADED_DSOS][96];
    size_t loaded_dso_count;
    char log_lines[ANDROID_MAX_LOG_LINES][160];
    size_t log_head;
    size_t log_count;
    int diag_scroll_y;

    /* External log sink & BB10 Home Screen shortcut hook */
    android_runtime_log_fn log_fn;
    void *log_user_data;
    android_pin_homescreen_fn pin_to_homescreen;
    void *pin_user_data;

    /* M5 bridge stats */
    int m5_audio_hw_available;
    size_t m5_audio_bytes_written;
    size_t m5_http_requests;
    int m5_gms_calls;

    /* ART framework bridge table */
    art_framework_bridge_t art_bridge;
};

/* --- View Subsystem API (src/framework/android_views.c) --- */
android_view_t *aview_create(android_view_kind_t kind);
android_view_t *aview_create_by_name(const char *type_name);
void aview_free(android_view_t *v);
void aview_add_child(android_view_t *parent, android_view_t *child);
void aview_remove_all_children(android_view_t *parent);
android_view_t *aview_find_by_id(android_view_t *root, int32_t id);
void aview_set_text(android_view_t *v, const char *text);
const char *aview_get_text(const android_view_t *v);
void aview_set_hint(android_view_t *v, const char *hint);

void aview_layout_tree(android_view_t *root, int x, int y, int w, int h, int ui_scale);
void aview_render_tree(canvas_t *c, const android_view_t *root, int ui_scale, unsigned int frame);
android_view_t *aview_hit_test(android_view_t *root, int px, int py);
android_view_t *aview_find_scroll_ancestor(android_view_t *v);
int aview_handle_key(android_view_t *focused, int flags, int sym);

/* BB10 Cascades Shell, Lists, Drawers, Compat Inspector & Hit-Testing (android_views.c) */
void aui_render_frame(android_runtime_t *rt);
int aui_launcher_card_rect(const android_runtime_t *rt, size_t idx, canvas_rect_t *out);
int aui_launcher_hit_card(const android_runtime_t *rt, int x, int y);
int aui_launcher_pin_rect(const android_runtime_t *rt, size_t idx, canvas_rect_t *out);
int aui_launcher_hit_pin(const android_runtime_t *rt, int x, int y);
int aui_downloads_row_rect(const android_runtime_t *rt, size_t idx, canvas_rect_t *out);
int aui_downloads_hit_row(const android_runtime_t *rt, int x, int y);
int aui_downloads_pin_rect(const android_runtime_t *rt, size_t idx, canvas_rect_t *out);
int aui_downloads_hit_pin(const android_runtime_t *rt, int x, int y);
int aui_actionbar_hit(const android_runtime_t *rt, int x, int y);
int aui_left_drawer_hit(const android_runtime_t *rt, int x, int y);
int aui_right_drawer_hit(const android_runtime_t *rt, int x, int y);
int aui_launcher_max_scroll(const android_runtime_t *rt);
int aui_downloads_max_scroll(const android_runtime_t *rt);
int aui_compat_max_scroll(const android_runtime_t *rt);
int aui_diag_max_scroll(const android_runtime_t *rt);
int aui_is_borderless_activity(const android_runtime_t *rt);
void aui_activity_viewport(const android_runtime_t *rt, canvas_rect_t *out);

/* --- Framework Internal Helpers (src/framework/android_framework.c) --- */
void afr_show_toast(android_runtime_t *rt, const char *text, int duration);
int afr_looper_post(android_looper_t *looper, int what, int arg1, void *obj,
                    android_looper_cb cb, void *ud, uint64_t deliver_frame);
size_t afr_looper_pump(android_looper_t *looper, uint64_t current_frame);
const char *afr_prefs_get_string(android_prefs_store_t *store, const char *pkg,
                                 const char *key, const char *def_val);
void afr_prefs_put_string(android_prefs_store_t *store, const char *pkg,
                          const char *key, const char *val);
int32_t afr_prefs_get_int(android_prefs_store_t *store, const char *pkg,
                          const char *key, int32_t def_val);
void afr_prefs_put_int(android_prefs_store_t *store, const char *pkg,
                       const char *key, int32_t val);
void afr_init_art_bridge(android_runtime_t *rt);
android_activity_t *afr_top_activity(android_runtime_t *rt);
android_activity_t *afr_push_synthetic_activity(android_runtime_t *rt,
                                                const char *pkg,
                                                const char *title);
void afr_pop_activity(android_runtime_t *rt);
void afr_dispatch_view_click(android_runtime_t *rt, android_view_t *v);
void afr_track_activity_view(android_activity_t *act, android_view_t *v);

/* --- Binary AXML LayoutInflater (src/framework/android_inflater.c) --- */
art_object_t *android_inflater_inflate(android_runtime_t *rt,
                                       art_vm_t *vm,
                                       art_object_t *activity_obj,
                                       int32_t layout_res_id);
android_view_t *android_inflater_inflate_native_only(android_runtime_t *rt,
                                                     const apk_archive_t *apk,
                                                     const apk_resources_t *res,
                                                     int32_t layout_res_id);

/* --- Android 2D Graphics Engine (src/framework/android_canvas.c) --- */
android_bitmap_t *abitmap_create(int w, int h, int config);
android_bitmap_t *abitmap_decode_bytes(const uint8_t *data, size_t len, int sample_size);
android_bitmap_t *abitmap_copy(const android_bitmap_t *src, int is_mutable);
void abitmap_recycle(android_bitmap_t *bmp);
void abitmap_free(android_bitmap_t *bmp);
int abitmap_get_width(const android_bitmap_t *bmp);
int abitmap_get_height(const android_bitmap_t *bmp);
const canvas_t *abitmap_get_canvas(const android_bitmap_t *bmp);
uint32_t abitmap_get_pixel(const android_bitmap_t *bmp, int x, int y);
void abitmap_set_pixel(android_bitmap_t *bmp, int x, int y, uint32_t argb);
void abitmap_get_pixels(const android_bitmap_t *bmp, int32_t *dst, int offset, int stride,
                        int x, int y, int w, int h);
void abitmap_set_pixels(android_bitmap_t *bmp, const int32_t *src, int offset, int stride,
                        int x, int y, int w, int h);
void abitmap_erase_color(android_bitmap_t *bmp, uint32_t argb);

android_canvas_ctx_t *acanvas_create_for_surface(canvas_t *backing);
android_canvas_ctx_t *acanvas_create_for_bitmap(android_bitmap_t *bmp);
void acanvas_set_bitmap(android_canvas_ctx_t *ctx, android_bitmap_t *bmp);
void acanvas_rebind_surface(android_canvas_ctx_t *ctx, canvas_t *backing);
void acanvas_destroy(android_canvas_ctx_t *ctx);
int acanvas_get_width(const android_canvas_ctx_t *ctx);
int acanvas_get_height(const android_canvas_ctx_t *ctx);
int acanvas_save(android_canvas_ctx_t *ctx);
void acanvas_restore(android_canvas_ctx_t *ctx);
void acanvas_restore_to_count(android_canvas_ctx_t *ctx, int count);
int acanvas_get_save_count(const android_canvas_ctx_t *ctx);
void acanvas_translate(android_canvas_ctx_t *ctx, float dx, float dy);
void acanvas_scale(android_canvas_ctx_t *ctx, float sx, float sy, float px, float py);
void acanvas_rotate(android_canvas_ctx_t *ctx, float deg, float px, float py);
int acanvas_clip_rect(android_canvas_ctx_t *ctx, float l, float t, float r, float b);
int acanvas_get_clip_bounds(const android_canvas_ctx_t *ctx, int *l, int *t, int *r, int *b);
void acanvas_draw_color(android_canvas_ctx_t *ctx, uint32_t argb, int mode);
void acanvas_draw_rect(android_canvas_ctx_t *ctx, float l, float t, float r, float b,
                       const art_paint_state_t *p);
void acanvas_draw_round_rect(android_canvas_ctx_t *ctx, float l, float t, float r, float b,
                             float rx, float ry, const art_paint_state_t *p);
void acanvas_draw_line(android_canvas_ctx_t *ctx, float x0, float y0, float x1, float y1,
                       const art_paint_state_t *p);
void acanvas_draw_circle(android_canvas_ctx_t *ctx, float cx, float cy, float rad,
                         const art_paint_state_t *p);
void acanvas_draw_oval(android_canvas_ctx_t *ctx, float l, float t, float r, float b,
                       const art_paint_state_t *p);
void acanvas_draw_arc(android_canvas_ctx_t *ctx, float l, float t, float r, float b,
                      float start_deg, float sweep_deg, int use_center,
                      const art_paint_state_t *p);
void acanvas_draw_path(android_canvas_ctx_t *ctx, const art_path_cmd_t *cmds, size_t n,
                       const art_paint_state_t *p);
void acanvas_draw_text(android_canvas_ctx_t *ctx, const char *utf8, size_t len,
                       float x, float y, const art_paint_state_t *p);
void acanvas_draw_bitmap(android_canvas_ctx_t *ctx, const android_bitmap_t *bmp,
                         int has_src, int sl, int st, int sr, int sb,
                         float dl, float dt, float dr, float db,
                         const art_paint_state_t *p);

float apaint_measure_text(const art_paint_state_t *p, const char *utf8, size_t len);
int apaint_get_text_widths(const art_paint_state_t *p, const char *utf8, size_t len,
                           float *widths, int max_w);
void apaint_get_text_bounds(const art_paint_state_t *p, const char *utf8, size_t len,
                            int *l, int *t, int *r, int *b);
void apaint_get_font_metrics(const art_paint_state_t *p, art_font_metrics_t *out_fm);
int apaint_break_text(const art_paint_state_t *p, const char *utf8, size_t len,
                      float max_w, float *out_w);

/* SurfaceView buffer management helpers (android_canvas.c) */
int asurface_ensure_buffer(android_view_t *v, int w, int h);
android_canvas_ctx_t *asurface_lock_canvas(android_view_t *v, int has_dirty,
                                           int l, int t, int r, int b);
void asurface_unlock_canvas_and_post(android_view_t *v, android_canvas_ctx_t *ctx);

/* --- Milestone 5 Bridges (src/framework/android_m5_bridges.c) --- */
void *m5_audio_open(void *user_data, int sample_rate, int channels, int encoding);
int m5_audio_write(void *user_data, void *audio_peer, const void *pcm_data, int size_bytes);
void m5_audio_close(void *user_data, void *audio_peer);

int m5_http_get(void *user_data, const char *url,
                char *resp_buf, size_t resp_buf_sz, int *out_status);
int m5_webview_extract_text(const char *html, char *out_text, size_t out_sz);

int m5_gms_is_available(void *user_data);
const char *m5_gms_get_stub_account(void);
const char *m5_gms_get_stub_gcm_token(void);

#endif /* BB10_ANDROID_FRAMEWORK_INTERNAL_H */
