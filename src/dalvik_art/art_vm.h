#ifndef BB10_ART_VM_H
#define BB10_ART_VM_H

#include "../apk/apk_reader.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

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

static inline art_value_t art_val_void(void) {
    art_value_t r;
    r.kind = ART_VAL_VOID;
    r.v.j = 0;
    return r;
}

static inline art_value_t art_val_int(int32_t x) {
    art_value_t r;
    r.kind = ART_VAL_INT;
    r.v.j = 0;
    r.v.i = x;
    return r;
}

static inline art_value_t art_val_long(int64_t x) {
    art_value_t r;
    r.kind = ART_VAL_LONG;
    r.v.j = x;
    return r;
}

static inline art_value_t art_val_float(float x) {
    art_value_t r;
    r.kind = ART_VAL_FLOAT;
    r.v.j = 0;
    r.v.f = x;
    return r;
}

static inline art_value_t art_val_double(double x) {
    art_value_t r;
    r.kind = ART_VAL_DOUBLE;
    r.v.d = x;
    return r;
}

static inline art_value_t art_val_obj(art_object_t *o) {
    art_value_t r;
    r.kind = ART_VAL_OBJECT;
    r.v.j = 0;
    r.v.l = o;
    return r;
}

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
    float top, ascent, descent, bottom, leading;
} art_font_metrics_t;

/**
 * Framework callback table implemented by src/framework/ so DEX bytecode calling
 * Android Framework APIs drives live native Views, Activities, Toasts, SharedPreferences,
 * AudioTrack, HttpURLConnection, and GoogleApiAvailability.
 *
 * Any callback may be left NULL; built-in libcore fallbacks remain functional headless.
 */
typedef struct art_framework_bridge {
    void *user_data;

    /* Optional catch-all hook checked before specific callbacks.
     * Return 1 if handled (filling *out_ret), 0 to fall through. */
    int (*invoke_method)(void *user_data,
                         art_vm_t *vm,
                         const char *class_desc,
                         const char *method_name,
                         const char *method_sig,
                         art_object_t *this_obj,
                         const art_value_t *args,
                         int arg_count,
                         art_value_t *out_ret);

    /* android.util.Log sink (prio: 2=V, 3=D, 4=I, 5=W, 6=E) */
    void (*log_print)(void *user_data, int prio, const char *tag, const char *msg);

    /* View creation: view_type is "LinearLayout", "FrameLayout", "ScrollView",
     * "TextView", "Button", "EditText", "SurfaceView", or "View".
     * Returns opaque native peer pointer stored on java_view via art_obj_set_peer(). */
    void *(*view_create)(void *user_data, const char *view_type, art_object_t *java_view);

    /* View hierarchy & styling */
    void (*view_add_child)(void *user_data, void *parent_peer, void *child_peer);
    void (*view_remove_all)(void *user_data, void *parent_peer);
    void (*view_set_orientation)(void *user_data, void *layout_peer, int orientation); /* 0=HORIZ, 1=VERT */
    void (*view_set_padding)(void *user_data, void *view_peer, int left, int top, int right, int bottom);
    void (*view_set_background_color)(void *user_data, void *view_peer, uint32_t argb);
    void (*view_set_visibility)(void *user_data, void *view_peer, int visibility); /* 0=VISIBLE, 4=INVIS, 8=GONE */
    void (*view_set_id)(void *user_data, void *view_peer, int32_t id);
    void *(*view_find_by_id)(void *user_data, void *root_peer, int32_t id);
    void (*view_set_on_click_listener)(void *user_data, void *view_peer,
                                       art_object_t *listener_obj, art_object_t *view_obj);

    /* TextView / Button / EditText */
    void (*text_set_text)(void *user_data, void *view_peer, const char *text);
    const char *(*text_get_text)(void *user_data, void *view_peer);
    void (*text_set_hint)(void *user_data, void *view_peer, const char *hint);
    void (*text_set_text_size)(void *user_data, void *view_peer, float sp);
    void (*text_set_text_color)(void *user_data, void *view_peer, uint32_t argb);

    /* Activity & Context */
    void (*activity_set_content_view)(void *user_data, art_object_t *activity_obj, void *root_view_peer);
    void (*activity_set_title)(void *user_data, art_object_t *activity_obj, const char *title);
    void (*activity_finish)(void *user_data, art_object_t *activity_obj);
    void (*activity_start_activity)(void *user_data, const char *target_class, const char *action);
    const char *(*context_get_package_name)(void *user_data);
    const char *(*context_get_files_dir)(void *user_data);

    /* Toast */
    void (*toast_show)(void *user_data, const char *text, int duration);

    /* SharedPreferences */
    const char *(*prefs_get_string)(void *user_data, const char *prefs_name,
                                    const char *key, const char *def_val);
    void (*prefs_put_string)(void *user_data, const char *prefs_name,
                             const char *key, const char *val);
    int32_t (*prefs_get_int)(void *user_data, const char *prefs_name,
                             const char *key, int32_t def_val);
    void (*prefs_put_int)(void *user_data, const char *prefs_name,
                          const char *key, int32_t val);

    /* Milestone 5 Bridges */
    void *(*audio_open)(void *user_data, int sample_rate, int channels, int encoding);
    int (*audio_write)(void *user_data, void *audio_peer, const void *pcm_data, int size_bytes);
    void (*audio_close)(void *user_data, void *audio_peer);

    int (*http_get)(void *user_data, const char *url,
                    char *resp_buf, size_t resp_buf_sz, int *out_status);
    int (*gms_is_available)(void *user_data); /* 0 = ConnectionResult.SUCCESS */

    /* Binary AXML LayoutInflater, Resources & Extended View Bridges */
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

    /* Canvas V2: SurfaceHolder / View / Bitmap / Canvas / Paint bridges */
    void (*surface_add_callback)(void *ud, void *view_peer,
                                 art_object_t *holder_obj, art_object_t *cb_obj);
    void (*surface_remove_callback)(void *ud, void *view_peer, art_object_t *cb_obj);
    void (*surface_get_size)(void *ud, void *view_peer, int *out_w, int *out_h);
    void *(*surface_lock_canvas)(void *ud, void *view_peer,
                                 int has_dirty, int l, int t, int r, int b);
    void (*surface_unlock_canvas_and_post)(void *ud, void *view_peer, void *canvas_peer);
    void (*view_invalidate)(void *ud, void *view_peer);
    void (*view_get_size)(void *ud, void *view_peer, int *out_w, int *out_h);
    void (*view_set_on_touch_listener)(void *ud, void *view_peer,
                                       art_object_t *listener_obj, art_object_t *view_obj);
    void (*view_set_on_key_listener)(void *ud, void *view_peer,
                                     art_object_t *listener_obj, art_object_t *view_obj);
    void (*view_set_image_bitmap)(void *ud, void *view_peer, void *bitmap_peer);

    /* Bitmap & BitmapFactory */
    void *(*bitmap_create)(void *ud, int w, int h, int config);
    void *(*bitmap_decode_bytes)(void *ud, const uint8_t *data, size_t len, int sample_size);
    void *(*bitmap_decode_resource)(void *ud, int32_t res_id, int sample_size);
    void *(*bitmap_copy)(void *ud, void *bmp, int is_mutable);
    void (*bitmap_recycle)(void *ud, void *bmp);
    int (*bitmap_get_width)(void *ud, void *bmp);
    int (*bitmap_get_height)(void *ud, void *bmp);
    uint32_t (*bitmap_get_pixel)(void *ud, void *bmp, int x, int y);
    void (*bitmap_set_pixel)(void *ud, void *bmp, int x, int y, uint32_t argb);
    void (*bitmap_get_pixels)(void *ud, void *bmp, int32_t *dst,
                              int offset, int stride, int x, int y, int w, int h);
    void (*bitmap_set_pixels)(void *ud, void *bmp, const int32_t *src,
                              int offset, int stride, int x, int y, int w, int h);
    void (*bitmap_erase_color)(void *ud, void *bmp, uint32_t argb);

    /* Canvas */
    void *(*canvas_create_for_bitmap)(void *ud, void *bmp);
    void (*canvas_set_bitmap)(void *ud, void *cnv, void *bmp);
    void (*canvas_destroy_peer)(void *ud, void *cnv);
    int (*canvas_get_width)(void *ud, void *cnv);
    int (*canvas_get_height)(void *ud, void *cnv);
    int (*canvas_save)(void *ud, void *cnv);
    void (*canvas_restore)(void *ud, void *cnv);
    void (*canvas_restore_to_count)(void *ud, void *cnv, int count);
    int (*canvas_get_save_count)(void *ud, void *cnv);
    void (*canvas_translate)(void *ud, void *cnv, float dx, float dy);
    void (*canvas_scale)(void *ud, void *cnv, float sx, float sy, float px, float py);
    void (*canvas_rotate)(void *ud, void *cnv, float deg, float px, float py);
    int (*canvas_clip_rect)(void *ud, void *cnv, float l, float t, float r, float b);
    int (*canvas_get_clip_bounds)(void *ud, void *cnv, int *l, int *t, int *r, int *b);
    void (*canvas_draw_color)(void *ud, void *cnv, uint32_t argb, int mode);
    void (*canvas_draw_rect)(void *ud, void *cnv,
                             float l, float t, float r, float b,
                             const art_paint_state_t *p);
    void (*canvas_draw_round_rect)(void *ud, void *cnv,
                                   float l, float t, float r, float b,
                                   float rx, float ry,
                                   const art_paint_state_t *p);
    void (*canvas_draw_line)(void *ud, void *cnv,
                             float x0, float y0, float x1, float y1,
                             const art_paint_state_t *p);
    void (*canvas_draw_circle)(void *ud, void *cnv,
                               float cx, float cy, float rad,
                               const art_paint_state_t *p);
    void (*canvas_draw_oval)(void *ud, void *cnv,
                             float l, float t, float r, float b,
                             const art_paint_state_t *p);
    void (*canvas_draw_arc)(void *ud, void *cnv,
                            float l, float t, float r, float b,
                            float start_deg, float sweep_deg, int use_center,
                            const art_paint_state_t *p);
    void (*canvas_draw_path)(void *ud, void *cnv,
                             const art_path_cmd_t *cmds, size_t n,
                             const art_paint_state_t *p);
    void (*canvas_draw_text)(void *ud, void *cnv,
                             const char *utf8, size_t len,
                             float x, float y,
                             const art_paint_state_t *p);
    void (*canvas_draw_bitmap)(void *ud, void *cnv, void *bmp,
                               int has_src, int sl, int st, int sr, int sb,
                               float dl, float dt, float dr, float db,
                               const art_paint_state_t *p);

    /* Paint metrics */
    float (*paint_measure_text)(void *ud, const art_paint_state_t *p,
                                const char *utf8, size_t len);
    int (*paint_get_text_widths)(void *ud, const art_paint_state_t *p,
                                 const char *utf8, size_t len,
                                 float *widths, int max_w);
    void (*paint_get_text_bounds)(void *ud, const art_paint_state_t *p,
                                  const char *utf8, size_t len,
                                  int *l, int *t, int *r, int *b);
    void (*paint_get_font_metrics)(void *ud, const art_paint_state_t *p,
                                   art_font_metrics_t *out_fm);
    int (*paint_break_text)(void *ud, const art_paint_state_t *p,
                            const char *utf8, size_t len,
                            float max_w, float *out_w);
} art_framework_bridge_t;

/* --- VM Lifecycle & Loading --- */

art_vm_t *art_vm_create(void);
void art_vm_destroy(art_vm_t *vm);

void art_vm_set_bridge(art_vm_t *vm, const art_framework_bridge_t *bridge);
void art_vm_set_native_lib_dir(art_vm_t *vm, const char *dir);

/* Load a DEX v035/v037 image into the VM (can be called repeatedly for multi-dex). */
int art_vm_load_dex(art_vm_t *vm, const uint8_t *dex_data, size_t dex_size,
                    char *errbuf, size_t errbuf_sz);

/* Convenience: loads all classes*.dex from apk and extracts native .so libs into native_cache_dir (if non-NULL). */
int art_vm_load_apk(art_vm_t *vm, const apk_archive_t *apk,
                    const char *native_cache_dir,
                    char *errbuf, size_t errbuf_sz);

/* Load AOSP multi-DEX boot classpath archive (classes.dex, classes2.dex, ...). */
int art_vm_load_boot_classpath(art_vm_t *vm, const char *jar_path);
size_t art_vm_boot_class_count(const art_vm_t *vm);

size_t art_vm_dex_count(const art_vm_t *vm);
size_t art_vm_class_count(const art_vm_t *vm);
int art_vm_has_class(const art_vm_t *vm, const char *class_name);

/* --- Heap Objects, Strings, Arrays & Peers --- */

art_object_t *art_vm_new_string(art_vm_t *vm, const char *utf8);
const char *art_obj_get_string(const art_object_t *obj);
const char *art_obj_get_class_desc(const art_object_t *obj);

art_object_t *art_vm_new_object(art_vm_t *vm, const char *class_name);
void art_obj_set_peer(art_object_t *obj, void *peer);
void *art_obj_get_peer(const art_object_t *obj);

int art_obj_set_field(art_object_t *obj, const char *name, art_value_t val);
int art_obj_get_field(const art_object_t *obj, const char *name, art_value_t *out_val);
int art_obj_is_instance_of(art_vm_t *vm, const art_object_t *obj, const char *class_name);

art_object_t *art_vm_new_array(art_vm_t *vm, const char *elem_desc, int32_t length);
int32_t art_array_length(const art_object_t *arr);
int art_array_get(const art_object_t *arr, int32_t idx, art_value_t *out_val);
int art_array_set(art_object_t *arr, int32_t idx, art_value_t val);

/* --- Method Invocation & Activity Lifecycle --- */

/* class_name accepts "com.pkg.Foo" or "Lcom/pkg/Foo;".
 * method_sig accepts DEX/JNI signature e.g. "(II)I" or NULL for first match by name. */
int art_vm_call_static(art_vm_t *vm,
                       const char *class_name,
                       const char *method_name,
                       const char *method_sig,
                       const art_value_t *args,
                       int arg_count,
                       art_value_t *out_ret);

int art_vm_call_method(art_vm_t *vm,
                       art_object_t *this_obj,
                       const char *method_name,
                       const char *method_sig,
                       const art_value_t *args,
                       int arg_count,
                       art_value_t *out_ret);

art_object_t *art_vm_create_activity(art_vm_t *vm, const char *activity_class_name);
int art_vm_activity_on_create(art_vm_t *vm, art_object_t *activity_obj, art_object_t *bundle_obj);
int art_vm_activity_on_resume(art_vm_t *vm, art_object_t *activity_obj);
int art_vm_activity_on_pause(art_vm_t *vm, art_object_t *activity_obj);
int art_vm_activity_on_destroy(art_vm_t *vm, art_object_t *activity_obj);
int art_vm_invoke_click_listener(art_vm_t *vm, art_object_t *listener_obj, art_object_t *view_obj);

/* --- SurfaceHolder, View Draw, Input & Looper Dispatch --- */

int art_vm_dispatch_surface_created(art_vm_t *vm, art_object_t *holder_obj, art_object_t *cb_obj);
int art_vm_dispatch_surface_changed(art_vm_t *vm, art_object_t *holder_obj, art_object_t *cb_obj,
                                    int fmt, int w, int h);
int art_vm_dispatch_surface_destroyed(art_vm_t *vm, art_object_t *holder_obj, art_object_t *cb_obj);
int art_vm_dispatch_view_draw(art_vm_t *vm, art_object_t *view_obj, void *canvas_peer);
int art_vm_dispatch_touch(art_vm_t *vm, art_object_t *view_obj, art_object_t *listener_obj,
                          int action, float x, float y, int64_t time_ms);
int art_vm_dispatch_key(art_vm_t *vm, art_object_t *activity_obj, art_object_t *view_obj,
                        art_object_t *listener_obj, int action, int keycode, int unicode_char);
int art_vm_tick(art_vm_t *vm);

/* --- JNI 1.6 Support --- */

void *art_vm_get_jni_env(art_vm_t *vm);
int art_vm_load_native_library(art_vm_t *vm, const char *lib_name);
int art_vm_register_native_fn(art_vm_t *vm,
                              const char *class_name,
                              const char *method_name,
                              const char *method_sig,
                              void *fn_ptr);

/* --- Diagnostics, Compatibility Report & Exceptions --- */

#define ART_COMPAT_MAX_ITEMS 16
#define ART_COMPAT_MAX_ABIS  8

typedef struct {
    /* Parsed APK & DEX metadata */
    char package_name[256];
    char app_label[128];
    char version_name[64];
    int32_t version_code;
    int32_t min_sdk_version;
    int32_t target_sdk_version;
    char application_class[256];
    char main_activity[256];
    char main_activity_alias[256];
    size_t dex_count;
    size_t total_classes;
    size_t loaded_classes;
    size_t total_activities;
    size_t total_permissions;

    /* Native library / ABI diagnostics */
    char host_abi[32];
    char apk_abis[ART_COMPAT_MAX_ABIS][32];
    size_t apk_abi_count;
    size_t host_abi_lib_count;
    size_t total_native_lib_count;
    int abi_compatible;           /* 1 if APK has no native libs or matches host_abi */
    int has_secondary_dex_assets; /* 1 if APK uses compressed secondary DEX containers */

    /* Lifecycle & execution diagnostics */
    int app_class_found;
    int main_activity_found;
    int app_on_create_rc;
    int activity_on_create_rc;
    int created_views;
    uint32_t instructions_executed;

    /* Deduplicated missing / unimplemented items encountered at runtime */
    size_t missing_method_count;
    size_t total_missing_methods;
    char missing_methods[ART_COMPAT_MAX_ITEMS][192];

    size_t missing_class_count;
    size_t total_missing_classes;
    char missing_classes[ART_COMPAT_MAX_ITEMS][192];

    size_t missing_native_count;
    size_t total_missing_natives;
    char missing_natives[ART_COMPAT_MAX_ITEMS][192];

    char last_exception[256];
    char last_error[512];
    char summary[512];
} art_compat_report_t;

/* Optionally instantiates and runs Application.onCreate() if app_class_name exists in DEX. */
int art_vm_init_application(art_vm_t *vm, const char *app_class_name);

/* Populates out_report with parsed APK metadata and structured VM runtime diagnostics.
 * apk and manifest may be NULL to use data cached during art_vm_load_apk(). */
int art_vm_get_compat_report(const art_vm_t *vm,
                             const apk_archive_t *apk,
                             const apk_manifest_t *manifest,
                             art_compat_report_t *out_report);

const char *art_vm_last_error(const art_vm_t *vm);
art_object_t *art_vm_get_exception(const art_vm_t *vm);
void art_vm_clear_exception(art_vm_t *vm);

#ifdef __cplusplus
}
#endif

#endif /* BB10_ART_VM_H */
