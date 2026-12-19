#if !defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "android_framework_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* =========================================================================
 * Helpers: Directory Creation & Path Sanitization
 * ========================================================================= */

static void ensure_dir_recursive(const char *path) {
    if (!path || !*path) return;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
    (void)mkdir(tmp, 0755);
}

static void sanitize_filename(const char *in, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    if (!in || !*in) {
        snprintf(out, out_sz, "default");
        return;
    }
    size_t pos = 0;
    for (const char *p = in; *p && pos + 1 < out_sz; p++) {
        unsigned char c = (unsigned char)*p;
        if (isalnum(c) || c == '.' || c == '_' || c == '-') {
            out[pos++] = (char)c;
        } else {
            out[pos++] = '_';
        }
    }
    out[pos] = '\0';
}

static int ends_with_ci(const char *str, const char *suffix) {
    if (!str || !suffix) return 0;
    size_t slen = strlen(str);
    size_t suflen = strlen(suffix);
    if (slen < suflen) return 0;
    const char *p = str + (slen - suflen);
    for (size_t i = 0; i < suflen; i++) {
        if (tolower((unsigned char)p[i]) != tolower((unsigned char)suffix[i])) return 0;
    }
    return 1;
}

static int str_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static uint32_t accent_color_for_package(const char *pkg) {
    static const uint32_t k_palette[6] = {
        0xFF0092CCu, /* BB10 Sky Blue */
        0xFF007AA8u, /* Deep Sky Blue */
        0xFF00897Bu, /* Teal */
        0xFF3949ABu, /* Indigo */
        0xFF8E24AAu, /* Purple */
        0xFF2E7D32u  /* Forest Green */
    };
    if (!pkg || !*pkg) return k_palette[0];
    if (str_contains_ci(pkg, "facebook"))  return 0xFF1877F2u; /* Facebook Blue */
    if (str_contains_ci(pkg, "instagram")) return 0xFFE1306Cu; /* Instagram Magenta */
    if (strcmp(pkg, "com.bb10.android7.demo") == 0)  return 0xFF0092CCu; /* BB10 Sky Blue */
    if (strcmp(pkg, "com.bb10.android7.notes") == 0) return 0xFF007AA8u; /* Deep Sky Blue */
    uint32_t h = 2166136261u;
    for (const char *p = pkg; *p; p++) {
        h ^= (unsigned char)*p;
        h *= 16777619u;
    }
    return k_palette[h % 6u];
}

/* =========================================================================
 * Logging & Diagnostics
 * ========================================================================= */

void android_runtime_log_line(android_runtime_t *rt, const char *line) {
    if (!rt || !line) return;
    snprintf(rt->log_lines[rt->log_head], sizeof(rt->log_lines[0]), "%s", line);
    rt->log_head = (rt->log_head + 1u) % ANDROID_MAX_LOG_LINES;
    if (rt->log_count < ANDROID_MAX_LOG_LINES) rt->log_count++;

    if (rt->log_fn) {
        rt->log_fn(line, rt->log_user_data);
    }
}

void android_runtime_log(android_runtime_t *rt, const char *fmt, ...) {
    if (!rt || !fmt) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    android_runtime_log_line(rt, buf);
}

void android_runtime_set_diag(android_runtime_t *rt,
                              int m2a_ok,
                              int m2b_ok,
                              size_t shim_count,
                              const char *m2a_detail) {
    if (!rt) return;
    rt->diag_m2a_ok = m2a_ok;
    rt->diag_m2b_ok = m2b_ok;
    rt->diag_shim_count = shim_count;
    if (m2a_detail) {
        snprintf(rt->diag_m2a_detail, sizeof(rt->diag_m2a_detail), "%s", m2a_detail);
    }
}

void android_runtime_add_loaded_dso(android_runtime_t *rt, const char *dso_name) {
    if (!rt || !dso_name || !*dso_name) return;
    for (size_t i = 0; i < rt->loaded_dso_count; i++) {
        if (strcmp(rt->loaded_dsos[i], dso_name) == 0) return;
    }
    if (rt->loaded_dso_count < ANDROID_MAX_LOADED_DSOS) {
        snprintf(rt->loaded_dsos[rt->loaded_dso_count],
                 sizeof(rt->loaded_dsos[0]), "%s", dso_name);
        rt->loaded_dso_count++;
    }
}

/* =========================================================================
 * Toast & In-Process Looper / Handler
 * ========================================================================= */

void afr_show_toast(android_runtime_t *rt, const char *text, int duration) {
    if (!rt || !text) return;
    snprintf(rt->toast.text, sizeof(rt->toast.text), "%s", text);
    rt->toast.active = 1;
    unsigned int frames = (duration > 0) ? 210u : 120u;
    rt->toast.expire_frame = rt->frame + frames;
    android_runtime_log(rt, "[Toast] %s", text);
}

int afr_looper_post(android_looper_t *looper, int what, int arg1, void *obj,
                    android_looper_cb cb, void *ud, uint64_t deliver_frame) {
    if (!looper || !cb || looper->count >= ANDROID_MAX_LOOPER_MSGS) return -1;
    android_looper_msg_t *m = &looper->items[looper->count++];
    m->what = what;
    m->arg1 = arg1;
    m->obj = obj;
    m->cb = cb;
    m->user_data = ud;
    m->deliver_frame = deliver_frame;
    return 0;
}

size_t afr_looper_pump(android_looper_t *looper, uint64_t current_frame) {
    if (!looper || looper->count == 0) return 0;
    size_t dispatched = 0;
    size_t i = 0;
    while (i < looper->count) {
        if (looper->items[i].deliver_frame <= current_frame) {
            android_looper_msg_t msg = looper->items[i];
            /* Remove before invoking so callbacks may post new messages safely */
            for (size_t j = i + 1; j < looper->count; j++) {
                looper->items[j - 1] = looper->items[j];
            }
            looper->count--;
            if (msg.cb) {
                msg.cb(msg.user_data, msg.what, msg.arg1, msg.obj);
            }
            dispatched++;
        } else {
            i++;
        }
    }
    return dispatched;
}

/* =========================================================================
 * SharedPreferences (INI persistence in data/prefs/<pkg>.ini)
 * ========================================================================= */

static void prefs_path_for(const android_prefs_store_t *store, const char *pkg,
                           char *out, size_t out_sz) {
    char safe[160];
    sanitize_filename(pkg && *pkg ? pkg : "default", safe, sizeof(safe));
    snprintf(out, out_sz, "%s/%s.ini",
             store->prefs_dir[0] ? store->prefs_dir : "data/prefs", safe);
}

static void prefs_load(android_prefs_store_t *store, const char *pkg) {
    if (!store) return;
    char path[512];
    prefs_path_for(store, pkg, path, sizeof(path));
    if (strcmp(store->loaded_file, path) == 0) return;

    store->count = 0;
    snprintf(store->loaded_file, sizeof(store->loaded_file), "%s", path);

    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[700];
    while (fgets(line, sizeof(line), fp) && store->count < ANDROID_MAX_PREF_ENTRIES) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == '#' || line[0] == '[') continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        snprintf(store->entries[store->count].key,
                 sizeof(store->entries[0].key), "%s", line);
        snprintf(store->entries[store->count].value,
                 sizeof(store->entries[0].value), "%s", eq + 1);
        store->count++;
    }
    fclose(fp);
}

static void prefs_save(android_prefs_store_t *store) {
    if (!store || !store->loaded_file[0]) return;
    ensure_dir_recursive(store->prefs_dir[0] ? store->prefs_dir : "data/prefs");
    FILE *fp = fopen(store->loaded_file, "w");
    if (!fp) return;
    for (size_t i = 0; i < store->count; i++) {
        fprintf(fp, "%s=%s\n", store->entries[i].key, store->entries[i].value);
    }
    fclose(fp);
}

const char *afr_prefs_get_string(android_prefs_store_t *store, const char *pkg,
                                 const char *key, const char *def_val) {
    if (!store || !key) return def_val ? def_val : "";
    prefs_load(store, pkg);
    for (size_t i = 0; i < store->count; i++) {
        if (strcmp(store->entries[i].key, key) == 0) {
            snprintf(store->tmp_ret, sizeof(store->tmp_ret), "%s", store->entries[i].value);
            return store->tmp_ret;
        }
    }
    return def_val ? def_val : "";
}

void afr_prefs_put_string(android_prefs_store_t *store, const char *pkg,
                          const char *key, const char *val) {
    if (!store) return;
    prefs_load(store, pkg);
    if (!key) {
        /* Clear all keys in this preferences scope */
        store->count = 0;
        prefs_save(store);
        return;
    }
    if (!val) {
        /* Remove key from this preferences scope */
        for (size_t i = 0; i < store->count; i++) {
            if (strcmp(store->entries[i].key, key) == 0) {
                for (size_t j = i + 1; j < store->count; j++) {
                    store->entries[j - 1] = store->entries[j];
                }
                store->count--;
                prefs_save(store);
                return;
            }
        }
        return;
    }
    for (size_t i = 0; i < store->count; i++) {
        if (strcmp(store->entries[i].key, key) == 0) {
            snprintf(store->entries[i].value, sizeof(store->entries[0].value), "%s", val);
            prefs_save(store);
            return;
        }
    }
    if (store->count < ANDROID_MAX_PREF_ENTRIES) {
        snprintf(store->entries[store->count].key, sizeof(store->entries[0].key), "%s", key);
        snprintf(store->entries[store->count].value, sizeof(store->entries[0].value), "%s", val);
        store->count++;
        prefs_save(store);
    }
}

int32_t afr_prefs_get_int(android_prefs_store_t *store, const char *pkg,
                          const char *key, int32_t def_val) {
    const char *s = afr_prefs_get_string(store, pkg, key, NULL);
    if (!s || !*s) return def_val;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (end == s) return def_val;
    return (int32_t)v;
}

void afr_prefs_put_int(android_prefs_store_t *store, const char *pkg,
                       const char *key, int32_t val) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%ld", (long)val);
    afr_prefs_put_string(store, pkg, key, buf);
}

/* =========================================================================
 * Activity Ownership Helpers
 * ========================================================================= */

android_activity_t *afr_top_activity(android_runtime_t *rt) {
    if (!rt || rt->activity_count == 0) return NULL;
    return &rt->activities[rt->activity_count - 1u];
}

void afr_track_activity_view(android_activity_t *act, android_view_t *v) {
    if (!act || !v) return;
    if (act->owned_count >= act->owned_cap) {
        size_t next_cap = act->owned_cap == 0 ? 32u : act->owned_cap * 2u;
        android_view_t **arr = (android_view_t **)realloc(
            act->owned_views, next_cap * sizeof(*arr));
        if (!arr) return;
        act->owned_views = arr;
        act->owned_cap = next_cap;
    }
    act->owned_views[act->owned_count++] = v;
}

static void activity_track_view(android_activity_t *act, android_view_t *v) {
    afr_track_activity_view(act, v);
}

#ifndef BB10_FRAMEWORK_STANDALONE
static void afr_notify_surface_destroyed_all(android_activity_t *act) {
#ifdef ART_BRIDGE_HAS_CANVAS_V2
    if (!act || !act->vm) return;
    for (size_t i = 0; i < act->owned_count; i++) {
        android_view_t *v = act->owned_views[i];
        if (!v || !v->surface_created_sent || !v->surface_holder_obj) continue;
        for (size_t c = 0; c < v->surface_callback_count; c++) {
            if (v->surface_callbacks[c]) {
                (void)art_vm_dispatch_surface_destroyed(act->vm, v->surface_holder_obj,
                                                        v->surface_callbacks[c]);
                art_vm_clear_exception(act->vm);
            }
        }
        v->surface_created_sent = 0;
    }
#else
    (void)act;
#endif
}
#endif

static void afr_sync_activity_surfaces(android_runtime_t *rt, android_activity_t *act) {
    (void)rt;
    if (!act) return;
    for (size_t i = 0; i < act->owned_count; i++) {
        android_view_t *v = act->owned_views[i];
        if (!v) continue;
        if (v->kind == AVIEW_SURFACE_VIEW && v->w > 0 && v->h > 0) {
            (void)asurface_ensure_buffer(v, v->w, v->h);
        }
#if !defined(BB10_FRAMEWORK_STANDALONE) && defined(ART_BRIDGE_HAS_CANVAS_V2)
        if (!act->vm || v->surface_callback_count == 0 || !v->surface_holder_obj) continue;
        if (v->w <= 0 || v->h <= 0) continue;
        if (!v->surface_created_sent) {
            v->surface_created_sent = 1;
            v->surface_last_w = v->w;
            v->surface_last_h = v->h;
            for (size_t c = 0; c < v->surface_callback_count; c++) {
                art_object_t *cb = v->surface_callbacks[c];
                if (!cb) continue;
                (void)art_vm_dispatch_surface_created(act->vm, v->surface_holder_obj, cb);
                art_vm_clear_exception(act->vm);
                (void)art_vm_dispatch_surface_changed(act->vm, v->surface_holder_obj, cb,
                                                      1 /* RGBA_8888 */, v->w, v->h);
                art_vm_clear_exception(act->vm);
            }
        } else if (v->surface_last_w != v->w || v->surface_last_h != v->h) {
            v->surface_last_w = v->w;
            v->surface_last_h = v->h;
            for (size_t c = 0; c < v->surface_callback_count; c++) {
                art_object_t *cb = v->surface_callbacks[c];
                if (!cb) continue;
                (void)art_vm_dispatch_surface_changed(act->vm, v->surface_holder_obj, cb,
                                                      1 /* RGBA_8888 */, v->w, v->h);
                art_vm_clear_exception(act->vm);
            }
        }
#endif
    }
}

static void afr_pump_view_draws(android_runtime_t *rt, android_activity_t *act) {
    (void)rt;
    if (!act) return;
#if !defined(BB10_FRAMEWORK_STANDALONE) && defined(ART_BRIDGE_HAS_CANVAS_V2)
    if (!act->vm) return;
    for (size_t i = 0; i < act->owned_count; i++) {
        android_view_t *v = act->owned_views[i];
        if (!v || !v->needs_draw || v->visibility != AVIEW_VISIBLE) continue;
        if (v->w <= 0 || v->h <= 0 || !v->java_view_obj) continue;
        v->needs_draw = 0;
        android_canvas_ctx_t *ctx = asurface_lock_canvas(v, 0, 0, 0, 0, 0);
        if (!ctx) continue;
        if (v->has_bg_color) {
            acanvas_draw_color(ctx, v->bg_color, 2 /* SRC */);
        } else if (v->surface_callback_count == 0 && !v->surface_holder_obj) {
            acanvas_draw_color(ctx, 0x00000000u, 1 /* CLEAR */);
        }
        int rc = art_vm_dispatch_view_draw(act->vm, v->java_view_obj, ctx);
        art_vm_clear_exception(act->vm);
        if (rc == 0) {
            asurface_unlock_canvas_and_post(v, ctx);
            if (rt) rt->canvas.dirty = 1;
            if (getenv("ART_TRACE_EXC")) {
                static int s_pump_log = 0;
                if (s_pump_log < 25) {
                    s_pump_log++;
                    size_t non_black = 0, non_zero = 0, non_zero_alpha = 0;
                    uint8_t cr = 0, cg = 0, cb = 0, ca = 0;
                    if (v->surface_initialized && v->surface_buf.pixels) {
                        size_t n = (size_t)v->surface_buf.width * (size_t)v->surface_buf.height;
                        const uint8_t *px = v->surface_buf.pixels;
                        for (size_t k = 0; k < n; k++) {
                            uint8_t r = px[k * 4 + 0];
                            uint8_t g = px[k * 4 + 1];
                            uint8_t b = px[k * 4 + 2];
                            uint8_t a = px[k * 4 + 3];
                            if (r || g || b || a) non_zero++;
                            if (r || g || b) non_black++;
                            if (a) non_zero_alpha++;
                        }
                        if (v->surface_buf.width > 0 && v->surface_buf.height > 0) {
                            size_t mid_k = ((size_t)(v->surface_buf.height / 2) * (size_t)v->surface_buf.width) +
                                           (size_t)(v->surface_buf.width / 2);
                            cr = px[mid_k * 4 + 0];
                            cg = px[mid_k * 4 + 1];
                            cb = px[mid_k * 4 + 2];
                            ca = px[mid_k * 4 + 3];
                        }
                    }
                    fprintf(stderr, "[ART_PUMP] id=0x%x kind=%d (%d,%d %dx%d) ch=%zu bg=%d/0x%08x nz=%zu nb=%zu nza=%zu mid=(%u,%u,%u,%u)\n",
                            v->id, (int)v->kind, v->x, v->y, v->w, v->h,
                            v->child_count, v->has_bg_color, v->bg_color, non_zero, non_black,
                            non_zero_alpha, cr, cg, cb, ca);
                }
            }
        } else {
            v->surface_locked = 0;
        }
    }
#endif
}

static void activity_cleanup(android_activity_t *act) {
    if (!act) return;
#ifndef BB10_FRAMEWORK_STANDALONE
    afr_notify_surface_destroyed_all(act);
    if (act->vm && act->java_activity) {
        if (!act->paused) {
            (void)art_vm_activity_on_pause(act->vm, act->java_activity);
            act->paused = 1;
        }
        (void)art_vm_activity_on_destroy(act->vm, act->java_activity);
    }
    if (act->vm) {
        art_vm_destroy(act->vm);
        act->vm = NULL;
    }
    if (act->resources) {
        apk_resources_free(act->resources);
        act->resources = NULL;
    }
    if (act->apk) {
        apk_close(act->apk);
        act->apk = NULL;
    }
#endif
    for (size_t i = 0; i < act->owned_count; i++) {
        aview_free(act->owned_views[i]);
    }
    free(act->owned_views);
    memset(act, 0, sizeof(*act));
}

android_activity_t *afr_push_synthetic_activity(android_runtime_t *rt,
                                                const char *pkg,
                                                const char *title) {
    if (!rt || rt->activity_count >= ANDROID_MAX_ACTIVITIES) return NULL;
    android_activity_t *prev = afr_top_activity(rt);
    if (prev && !prev->paused) {
        prev->paused = 1;
#ifndef BB10_FRAMEWORK_STANDALONE
        if (prev->vm && prev->java_activity) {
            (void)art_vm_activity_on_pause(prev->vm, prev->java_activity);
        }
#endif
    }

    android_activity_t *act = &rt->activities[rt->activity_count++];
    memset(act, 0, sizeof(*act));
    act->active = 1;
    snprintf(act->package_name, sizeof(act->package_name), "%s",
             pkg ? pkg : "com.bb10.synthetic");
    snprintf(act->title, sizeof(act->title), "%s",
             title ? title : "Android Activity");
    rt->screen_mode = ASCREEN_ACTIVITY;
    rt->drawer_mode = ADRAWER_NONE;
    rt->actionbar_hidden = 0;
    rt->scroll_accum_dy = 0;
    return act;
}

void afr_pop_activity(android_runtime_t *rt) {
    if (!rt || rt->activity_count == 0) return;
    android_activity_t *top = &rt->activities[rt->activity_count - 1u];
    android_runtime_log(rt, "[ActivityMgr] Closing %s", top->package_name);
    activity_cleanup(top);
    rt->activity_count--;

    rt->drawer_mode = ADRAWER_NONE;
    rt->actionbar_hidden = 0;
    rt->scroll_accum_dy = 0;

    if (rt->activity_count > 0) {
        android_activity_t *next = afr_top_activity(rt);
        next->paused = 0;
#ifndef BB10_FRAMEWORK_STANDALONE
        if (next->vm && next->java_activity) {
            (void)art_vm_activity_on_resume(next->vm, next->java_activity);
        }
#endif
        rt->screen_mode = ASCREEN_ACTIVITY;
    } else {
        rt->screen_mode = ASCREEN_LAUNCHER;
        rt->standalone_app_mode = 0;
    }
}

/* =========================================================================
 * ART Framework Bridge Implementation (art_framework_bridge_t)
 * ========================================================================= */

static void br_log_print(void *ud, int prio, const char *tag, const char *msg) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    const char *p = "I";
    if (prio == 2) p = "V";
    else if (prio == 3) p = "D";
    else if (prio == 5) p = "W";
    else if (prio >= 6) p = "E";
    android_runtime_log(rt, "[ART/%s/%s] %s", p, tag ? tag : "App", msg ? msg : "");
}

static void *br_view_create(void *ud, const char *view_type, art_object_t *java_view) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *v = aview_create_by_name(view_type);
    if (!v) return NULL;
    v->java_view_obj = java_view;
    android_activity_t *act = afr_top_activity(rt);
    if (act) {
        activity_track_view(act, v);
    }
    return v;
}

static void br_view_add_child(void *ud, void *parent_peer, void *child_peer) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *parent = (android_view_t *)parent_peer;
    android_view_t *child = (android_view_t *)child_peer;
    aview_add_child(parent, child);
    if (rt && child && child->kind == AVIEW_SURFACE_VIEW) {
        android_activity_t *act = afr_top_activity(rt);
        if (act && act->root_view) {
            canvas_rect_t vp;
            aui_activity_viewport(rt, &vp);
            aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
            afr_sync_activity_surfaces(rt, act);
        }
    }
}

static void br_view_remove_all(void *ud, void *parent_peer) {
    (void)ud;
    aview_remove_all_children((android_view_t *)parent_peer);
}

static void br_view_set_orientation(void *ud, void *layout_peer, int orientation) {
    (void)ud;
    android_view_t *v = (android_view_t *)layout_peer;
    if (v) v->orientation = (orientation == 0) ? AORIENT_HORIZONTAL : AORIENT_VERTICAL;
}

static void br_view_set_padding(void *ud, void *view_peer, int l, int t, int r, int b) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    v->pad_l = l;
    v->pad_t = t;
    v->pad_r = r;
    v->pad_b = b;
    v->has_custom_padding = 1;
}

static void br_view_set_background_color(void *ud, void *view_peer, uint32_t argb) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    v->bg_color = argb;
    v->has_bg_color = 1;
}

static void br_view_set_visibility(void *ud, void *view_peer, int visibility) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (v) v->visibility = visibility;
}

static void br_view_set_id(void *ud, void *view_peer, int32_t id) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (v) v->id = id;
}

static void *br_view_find_by_id(void *ud, void *root_peer, int32_t id) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *root = (android_view_t *)root_peer;
    if (!root) {
        android_activity_t *act = afr_top_activity(rt);
        if (act) root = act->root_view;
    }
    return aview_find_by_id(root, id);
}

static void br_view_set_on_click_listener(void *ud, void *view_peer,
                                          art_object_t *listener_obj,
                                          art_object_t *view_obj) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    v->click_listener_obj = listener_obj;
    v->click_view_obj = view_obj ? view_obj : v->java_view_obj;
}

static void br_text_set_text(void *ud, void *view_peer, const char *text) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    if (v->kind == AVIEW_WEB_VIEW && text && strchr(text, '<')) {
        char plain[ANDROID_VIEW_TEXT_CAP];
        m5_webview_extract_text(text, plain, sizeof(plain));
        aview_set_text(v, plain);
    } else {
        aview_set_text(v, text);
    }
}

static const char *br_text_get_text(void *ud, void *view_peer) {
    (void)ud;
    return aview_get_text((const android_view_t *)view_peer);
}

static void br_text_set_hint(void *ud, void *view_peer, const char *hint) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    aview_set_hint(v, hint);
    /* Propagate TextInputLayout.setHint() down to child EditText / AutoCompleteTextView */
    if (v->kind != AVIEW_EDIT_TEXT) {
        for (size_t i = 0; i < v->child_count; i++) {
            if (v->children[i] && v->children[i]->kind == AVIEW_EDIT_TEXT) {
                aview_set_hint(v->children[i], hint);
            }
        }
    }
}

static void br_text_set_text_size(void *ud, void *view_peer, float sp) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (v && sp > 0.0f) v->text_size_sp = sp;
}

static void br_text_set_text_color(void *ud, void *view_peer, uint32_t argb) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    v->text_color = argb;
    v->has_text_color = 1;
}

static void br_activity_set_content_view(void *ud, art_object_t *activity_obj, void *root_view_peer) {
    (void)activity_obj;
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_activity_t *act = afr_top_activity(rt);
    if (!act) return;
    act->root_view = (android_view_t *)root_view_peer;
    if (act->root_view) {
        canvas_rect_t vp;
        aui_activity_viewport(rt, &vp);
        aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
        afr_sync_activity_surfaces(rt, act);
    }
}

static void br_activity_set_title(void *ud, art_object_t *activity_obj, const char *title) {
    (void)activity_obj;
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_activity_t *act = afr_top_activity(rt);
    if (act && title) {
        snprintf(act->title, sizeof(act->title), "%s", title);
    }
}

static void deferred_finish_cb(void *ud, int what, int arg1, void *obj) {
    (void)what; (void)arg1; (void)obj;
    android_runtime_t *rt = (android_runtime_t *)ud;
    afr_pop_activity(rt);
}

static void br_activity_finish(void *ud, art_object_t *activity_obj) {
    (void)activity_obj;
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_activity_t *act = afr_top_activity(rt);
    if (!act || act->finishing) return;
    act->finishing = 1;
    afr_looper_post(&rt->looper, 1, 0, NULL, deferred_finish_cb, rt, rt->frame);
}

static void deferred_start_pkg_cb(void *ud, int what, int arg1, void *obj) {
    (void)what; (void)arg1;
    android_runtime_t *rt = (android_runtime_t *)ud;
    char *target = (char *)obj;
    if (!target) return;
    for (size_t i = 0; i < rt->package_count; i++) {
        if (strcmp(rt->packages[i].package_name, target) == 0 ||
            strcmp(rt->packages[i].main_activity, target) == 0) {
            (void)android_runtime_launch_apk(rt, rt->packages[i].apk_path);
            break;
        }
    }
    free(target);
}

static void br_activity_start_activity(void *ud, const char *target_class, const char *action) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_runtime_log(rt, "[Intent] startActivity target=%s action=%s",
                        target_class ? target_class : "(null)",
                        action ? action : "(null)");
    if (target_class && *target_class) {
        size_t n = strlen(target_class) + 1u;
        char *copy = (char *)malloc(n);
        if (copy) {
            memcpy(copy, target_class, n);
            if (afr_looper_post(&rt->looper, 2, 0, copy, deferred_start_pkg_cb, rt, rt->frame) != 0) {
                free(copy);
            }
        }
    }
}

static const char *br_context_get_package_name(void *ud) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_activity_t *act = afr_top_activity(rt);
    return (act && act->package_name[0]) ? act->package_name : "com.bb10.android7";
}

static const char *br_context_get_files_dir(void *ud) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    return rt && rt->files_dir[0] ? rt->files_dir : "data/files";
}

static void br_toast_show(void *ud, const char *text, int duration) {
    afr_show_toast((android_runtime_t *)ud, text, duration);
}

static const char *prefs_scope_name(android_runtime_t *rt, const char *prefs_name) {
    if (prefs_name && *prefs_name) return prefs_name;
    return br_context_get_package_name(rt);
}

static const char *br_prefs_get_string(void *ud, const char *prefs_name,
                                       const char *key, const char *def_val) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    return afr_prefs_get_string(&rt->prefs, prefs_scope_name(rt, prefs_name), key, def_val);
}

static void br_prefs_put_string(void *ud, const char *prefs_name,
                                const char *key, const char *val) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    afr_prefs_put_string(&rt->prefs, prefs_scope_name(rt, prefs_name), key, val);
}

static int32_t br_prefs_get_int(void *ud, const char *prefs_name,
                                const char *key, int32_t def_val) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    return afr_prefs_get_int(&rt->prefs, prefs_scope_name(rt, prefs_name), key, def_val);
}

static void br_prefs_put_int(void *ud, const char *prefs_name,
                             const char *key, int32_t val) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    afr_prefs_put_int(&rt->prefs, prefs_scope_name(rt, prefs_name), key, val);
}

static art_object_t *br_layout_inflate(void *ud, art_vm_t *vm,
                                       art_object_t *activity_obj, int32_t layout_res_id) {
    return android_inflater_inflate((android_runtime_t *)ud, vm, activity_obj, layout_res_id);
}

static art_object_t *br_view_get_java_obj(void *ud, void *view_peer) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    return v ? v->java_view_obj : NULL;
}

static const char *br_res_get_string(void *ud, int32_t res_id) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_activity_t *act = afr_top_activity(rt);
    if (!act) return NULL;
#ifndef BB10_FRAMEWORK_STANDALONE
    if (!act->resources && act->apk) {
        act->resources = apk_open_resources(act->apk);
    }
    if (act->resources) {
        return apk_resources_get_string(act->resources, (uint32_t)res_id);
    }
#else
    (void)res_id;
#endif
    return NULL;
}

static int br_res_get_color(void *ud, int32_t res_id, uint32_t *out_argb) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_activity_t *act = afr_top_activity(rt);
    if (!act || !out_argb) return -1;
#ifndef BB10_FRAMEWORK_STANDALONE
    if (!act->resources && act->apk) {
        act->resources = apk_open_resources(act->apk);
    }
    if (act->resources) {
        return apk_resources_get_color(act->resources, (uint32_t)res_id, out_argb);
    }
#else
    (void)res_id;
#endif
    return -1;
}

static float br_res_get_dimension(void *ud, int32_t res_id) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_activity_t *act = afr_top_activity(rt);
    if (!act) return 0.0f;
#ifndef BB10_FRAMEWORK_STANDALONE
    if (!act->resources && act->apk) {
        act->resources = apk_open_resources(act->apk);
    }
    if (act->resources) {
        return apk_resources_get_dimension(act->resources, (uint32_t)res_id,
                                           (float)(rt->ui_scale > 0 ? rt->ui_scale : 1));
    }
#else
    (void)res_id;
#endif
    return 0.0f;
}

static void br_view_set_checked(void *ud, void *view_peer, int checked) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    v->checked = checked ? 1 : 0;
    if (v->kind == AVIEW_RADIO_BUTTON && v->checked && v->parent) {
        for (size_t i = 0; i < v->parent->child_count; i++) {
            android_view_t *sib = v->parent->children[i];
            if (sib && sib != v && sib->kind == AVIEW_RADIO_BUTTON) {
                sib->checked = 0;
            }
        }
    }
}

static int br_view_get_checked(void *ud, void *view_peer) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    return v ? v->checked : 0;
}

static void br_view_set_enabled(void *ud, void *view_peer, int enabled) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (v) v->enabled = enabled ? 1 : 0;
}

static void br_view_set_weight(void *ud, void *view_peer, float weight) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (v) v->layout_weight = weight;
}

static void br_view_set_text_watcher(void *ud, void *view_peer, art_object_t *watcher_obj) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (v) v->text_watcher_obj = watcher_obj;
}

static void br_view_set_on_click_method(void *ud, void *view_peer,
                                        art_object_t *activity_obj, const char *method_name) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v || !method_name) return;
    snprintf(v->on_click_method, sizeof(v->on_click_method), "%s", method_name);
    v->on_click_activity_obj = activity_obj;
}

static void br_activity_get_display_size(void *ud, int *out_w, int *out_h, float *out_density) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    if (out_w) *out_w = rt ? rt->width : 720;
    if (out_h) *out_h = rt ? rt->height : 720;
    if (out_density) *out_density = rt ? (float)(rt->ui_scale > 0 ? rt->ui_scale : 1) : 1.0f;
}

#ifdef ART_BRIDGE_HAS_CANVAS_V2
/* --- SurfaceHolder / View / Bitmap / Canvas / Paint Bridge Callbacks (#44) --- */

static void br_surface_add_callback(void *ud, void *view_peer,
                                    art_object_t *holder_obj, art_object_t *cb_obj) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v || !cb_obj) return;
    if (holder_obj) v->surface_holder_obj = holder_obj;
    int exists = 0;
    for (size_t i = 0; i < v->surface_callback_count; i++) {
        if (v->surface_callbacks[i] == cb_obj) {
            exists = 1;
            break;
        }
    }
    if (!exists && v->surface_callback_count < ANDROID_MAX_SURFACE_CBS) {
        v->surface_callbacks[v->surface_callback_count++] = cb_obj;
    }
    if (v->w <= 0 || v->h <= 0) {
        android_activity_t *act = afr_top_activity(rt);
        if (act && act->root_view) {
            canvas_rect_t vp;
            aui_activity_viewport(rt, &vp);
            aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
        }
    }
    int sw = v->w;
    int sh = v->h;
    if ((sw <= 0 || sh <= 0) && rt) {
        canvas_rect_t vp;
        aui_activity_viewport(rt, &vp);
        sw = (vp.w > 0) ? vp.w : (rt->width > 0 ? rt->width : 720);
        sh = (vp.h > 0) ? vp.h : (rt->height > 0 ? rt->height : 720);
    }
    if (sw > 0 && sh > 0 && v->surface_holder_obj) {
        (void)asurface_ensure_buffer(v, sw, sh);
#ifndef BB10_FRAMEWORK_STANDALONE
        android_activity_t *act = afr_top_activity(rt);
        if (act && act->vm) {
            v->surface_created_sent = 1;
            v->surface_last_w = sw;
            v->surface_last_h = sh;
            if (getenv("ART_TRACE_EXC")) {
                fprintf(stderr, "[ART_SURFACE] addCallback -> surfaceCreated/Changed %dx%d\n", sw, sh);
            }
            (void)art_vm_dispatch_surface_created(act->vm, v->surface_holder_obj, cb_obj);
            art_vm_clear_exception(act->vm);
            (void)art_vm_dispatch_surface_changed(act->vm, v->surface_holder_obj, cb_obj,
                                                  1 /* RGBA_8888 */, sw, sh);
            art_vm_clear_exception(act->vm);
        }
#endif
    }
}

static void br_surface_remove_callback(void *ud, void *view_peer, art_object_t *cb_obj) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v || !cb_obj) return;
    for (size_t i = 0; i < v->surface_callback_count; i++) {
        if (v->surface_callbacks[i] == cb_obj) {
            for (size_t j = i + 1; j < v->surface_callback_count; j++) {
                v->surface_callbacks[j - 1] = v->surface_callbacks[j];
            }
            v->surface_callback_count--;
            break;
        }
    }
}

static void br_surface_get_size(void *ud, void *view_peer, int *out_w, int *out_h) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *v = (android_view_t *)view_peer;
    int w = 0, h = 0;
    if (v && v->w > 0 && v->h > 0) {
        w = v->w;
        h = v->h;
    } else if (v && v->surface_initialized && v->surface_buf.width > 0 && v->surface_buf.height > 0) {
        w = v->surface_buf.width;
        h = v->surface_buf.height;
    } else if (rt) {
        canvas_rect_t vp;
        aui_activity_viewport(rt, &vp);
        w = vp.w;
        h = vp.h;
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

static void *br_surface_lock_canvas(void *ud, void *view_peer,
                                    int has_dirty, int l, int t, int r, int b) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return NULL;
    if (v->w <= 0 || v->h <= 0) {
        canvas_rect_t vp;
        aui_activity_viewport(rt, &vp);
        if (vp.w > 0 && vp.h > 0) {
            v->w = vp.w;
            v->h = vp.h;
        }
    }
    return asurface_lock_canvas(v, has_dirty, l, t, r, b);
}

static void br_surface_unlock_canvas_and_post(void *ud, void *view_peer, void *canvas_peer) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *v = (android_view_t *)view_peer;
    asurface_unlock_canvas_and_post(v, (android_canvas_ctx_t *)canvas_peer);
    if (rt) {
        rt->canvas.dirty = 1;
    }
}

static void br_view_invalidate(void *ud, void *view_peer) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (v) v->needs_draw = 1;
    if (rt) rt->canvas.dirty = 1;
}

static void br_view_get_size(void *ud, void *view_peer, int *out_w, int *out_h) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *v = (android_view_t *)view_peer;
    int w = 0, h = 0;
    if (v) {
        w = v->w > 0 ? v->w : v->measured_w;
        h = v->h > 0 ? v->h : v->measured_h;
        if ((w <= 0 || h <= 0) && v->kind == AVIEW_SURFACE_VIEW && rt) {
            canvas_rect_t vp;
            aui_activity_viewport(rt, &vp);
            w = vp.w;
            h = vp.h;
        }
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

static void br_view_set_on_touch_listener(void *ud, void *view_peer,
                                          art_object_t *listener_obj, art_object_t *view_obj) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    v->touch_listener_obj = listener_obj;
    v->touch_view_obj = view_obj ? view_obj : v->java_view_obj;
}

static void br_view_set_on_key_listener(void *ud, void *view_peer,
                                        art_object_t *listener_obj, art_object_t *view_obj) {
    (void)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    v->key_listener_obj = listener_obj;
    v->key_view_obj = view_obj ? view_obj : v->java_view_obj;
}

static void br_view_set_image_bitmap(void *ud, void *view_peer, void *bitmap_peer) {
    android_runtime_t *rt = (android_runtime_t *)ud;
    android_view_t *v = (android_view_t *)view_peer;
    if (!v) return;
    v->image_bitmap = (android_bitmap_t *)bitmap_peer;
    if (rt) rt->canvas.dirty = 1;
}

static void *br_bitmap_create(void *ud, int w, int h, int config) {
    (void)ud;
    return abitmap_create(w, h, config);
}

static void *br_bitmap_decode_bytes(void *ud, const uint8_t *data, size_t len, int sample_size) {
    (void)ud;
    return abitmap_decode_bytes(data, len, sample_size);
}

static void *br_bitmap_decode_resource(void *ud, int32_t res_id, int sample_size) {
    android_runtime_t *rt = (android_runtime_t *)ud;
#ifndef BB10_FRAMEWORK_STANDALONE
    android_activity_t *act = afr_top_activity(rt);
    if (!act || !act->apk) return NULL;
    if (!act->resources) {
        act->resources = apk_open_resources(act->apk);
    }
    if (!act->resources) return NULL;
    const char *path = apk_resources_get_string(act->resources, (uint32_t)res_id);
    if (!path || !*path) return NULL;
    uint8_t *buf = NULL;
    size_t len = 0;
    if (apk_read_entry(act->apk, path, &buf, &len) != 0 || !buf) {
        return NULL;
    }
    android_bitmap_t *bmp = abitmap_decode_bytes(buf, len, sample_size);
    free(buf);
    return bmp;
#else
    (void)rt; (void)res_id; (void)sample_size;
    return NULL;
#endif
}

static void *br_bitmap_copy(void *ud, void *bmp, int is_mutable) {
    (void)ud;
    return abitmap_copy((const android_bitmap_t *)bmp, is_mutable);
}

static void br_bitmap_recycle(void *ud, void *bmp) {
    (void)ud;
    abitmap_recycle((android_bitmap_t *)bmp);
}

static int br_bitmap_get_width(void *ud, void *bmp) {
    (void)ud;
    return abitmap_get_width((const android_bitmap_t *)bmp);
}

static int br_bitmap_get_height(void *ud, void *bmp) {
    (void)ud;
    return abitmap_get_height((const android_bitmap_t *)bmp);
}

static uint32_t br_bitmap_get_pixel(void *ud, void *bmp, int x, int y) {
    (void)ud;
    return abitmap_get_pixel((const android_bitmap_t *)bmp, x, y);
}

static void br_bitmap_set_pixel(void *ud, void *bmp, int x, int y, uint32_t argb) {
    (void)ud;
    abitmap_set_pixel((android_bitmap_t *)bmp, x, y, argb);
}

static void br_bitmap_get_pixels(void *ud, void *bmp, int32_t *dst, int offset, int stride,
                                 int x, int y, int w, int h) {
    (void)ud;
    abitmap_get_pixels((const android_bitmap_t *)bmp, dst, offset, stride, x, y, w, h);
}

static void br_bitmap_set_pixels(void *ud, void *bmp, const int32_t *src, int offset, int stride,
                                 int x, int y, int w, int h) {
    (void)ud;
    abitmap_set_pixels((android_bitmap_t *)bmp, src, offset, stride, x, y, w, h);
}

static void br_bitmap_erase_color(void *ud, void *bmp, uint32_t argb) {
    (void)ud;
    abitmap_erase_color((android_bitmap_t *)bmp, argb);
}

static void *br_canvas_create_for_bitmap(void *ud, void *bmp) {
    (void)ud;
    return acanvas_create_for_bitmap((android_bitmap_t *)bmp);
}

static void br_canvas_set_bitmap(void *ud, void *cnv, void *bmp) {
    (void)ud;
    acanvas_set_bitmap((android_canvas_ctx_t *)cnv, (android_bitmap_t *)bmp);
}

static void br_canvas_destroy_peer(void *ud, void *cnv) {
    (void)ud;
    acanvas_destroy((android_canvas_ctx_t *)cnv);
}

static int br_canvas_get_width(void *ud, void *cnv) {
    (void)ud;
    return acanvas_get_width((const android_canvas_ctx_t *)cnv);
}

static int br_canvas_get_height(void *ud, void *cnv) {
    (void)ud;
    return acanvas_get_height((const android_canvas_ctx_t *)cnv);
}

static int br_canvas_save(void *ud, void *cnv) {
    (void)ud;
    return acanvas_save((android_canvas_ctx_t *)cnv);
}

static void br_canvas_restore(void *ud, void *cnv) {
    (void)ud;
    acanvas_restore((android_canvas_ctx_t *)cnv);
}

static void br_canvas_restore_to_count(void *ud, void *cnv, int count) {
    (void)ud;
    acanvas_restore_to_count((android_canvas_ctx_t *)cnv, count);
}

static int br_canvas_get_save_count(void *ud, void *cnv) {
    (void)ud;
    return acanvas_get_save_count((const android_canvas_ctx_t *)cnv);
}

static void br_canvas_translate(void *ud, void *cnv, float dx, float dy) {
    (void)ud;
    acanvas_translate((android_canvas_ctx_t *)cnv, dx, dy);
}

static void br_canvas_scale(void *ud, void *cnv, float sx, float sy, float px, float py) {
    (void)ud;
    acanvas_scale((android_canvas_ctx_t *)cnv, sx, sy, px, py);
}

static void br_canvas_rotate(void *ud, void *cnv, float deg, float px, float py) {
    (void)ud;
    acanvas_rotate((android_canvas_ctx_t *)cnv, deg, px, py);
}

static int br_canvas_clip_rect(void *ud, void *cnv, float l, float t, float r, float b) {
    (void)ud;
    return acanvas_clip_rect((android_canvas_ctx_t *)cnv, l, t, r, b);
}

static int br_canvas_get_clip_bounds(void *ud, void *cnv, int *l, int *t, int *r, int *b) {
    (void)ud;
    return acanvas_get_clip_bounds((const android_canvas_ctx_t *)cnv, l, t, r, b);
}

static void br_canvas_draw_color(void *ud, void *cnv, uint32_t argb, int mode) {
    (void)ud;
    acanvas_draw_color((android_canvas_ctx_t *)cnv, argb, mode);
}

static void br_canvas_draw_rect(void *ud, void *cnv, float l, float t, float r, float b,
                                const art_paint_state_t *p) {
    (void)ud;
    acanvas_draw_rect((android_canvas_ctx_t *)cnv, l, t, r, b, p);
}

static void br_canvas_draw_round_rect(void *ud, void *cnv, float l, float t, float r, float b,
                                      float rx, float ry, const art_paint_state_t *p) {
    (void)ud;
    acanvas_draw_round_rect((android_canvas_ctx_t *)cnv, l, t, r, b, rx, ry, p);
}

static void br_canvas_draw_line(void *ud, void *cnv, float x0, float y0, float x1, float y1,
                                const art_paint_state_t *p) {
    (void)ud;
    acanvas_draw_line((android_canvas_ctx_t *)cnv, x0, y0, x1, y1, p);
}

static void br_canvas_draw_circle(void *ud, void *cnv, float cx, float cy, float rad,
                                  const art_paint_state_t *p) {
    (void)ud;
    acanvas_draw_circle((android_canvas_ctx_t *)cnv, cx, cy, rad, p);
}

static void br_canvas_draw_oval(void *ud, void *cnv, float l, float t, float r, float b,
                                const art_paint_state_t *p) {
    (void)ud;
    acanvas_draw_oval((android_canvas_ctx_t *)cnv, l, t, r, b, p);
}

static void br_canvas_draw_arc(void *ud, void *cnv, float l, float t, float r, float b,
                               float start_deg, float sweep_deg, int use_center,
                               const art_paint_state_t *p) {
    (void)ud;
    acanvas_draw_arc((android_canvas_ctx_t *)cnv, l, t, r, b, start_deg, sweep_deg, use_center, p);
}

static void br_canvas_draw_path(void *ud, void *cnv, const art_path_cmd_t *cmds, size_t n,
                                const art_paint_state_t *p) {
    (void)ud;
    acanvas_draw_path((android_canvas_ctx_t *)cnv, cmds, n, p);
}

static void br_canvas_draw_text(void *ud, void *cnv, const char *utf8, size_t len,
                                float x, float y, const art_paint_state_t *p) {
    (void)ud;
    acanvas_draw_text((android_canvas_ctx_t *)cnv, utf8, len, x, y, p);
}

static void br_canvas_draw_bitmap(void *ud, void *cnv, void *bmp, int has_src,
                                  int sl, int st, int sr, int sb,
                                  float dl, float dt, float dr, float db,
                                  const art_paint_state_t *p) {
    (void)ud;
    acanvas_draw_bitmap((android_canvas_ctx_t *)cnv, (const android_bitmap_t *)bmp,
                        has_src, sl, st, sr, sb, dl, dt, dr, db, p);
}

static float br_paint_measure_text(void *ud, const art_paint_state_t *p,
                                   const char *utf8, size_t len) {
    (void)ud;
    return apaint_measure_text(p, utf8, len);
}

static int br_paint_get_text_widths(void *ud, const art_paint_state_t *p,
                                    const char *utf8, size_t len, float *widths, int max_w) {
    (void)ud;
    return apaint_get_text_widths(p, utf8, len, widths, max_w);
}

static void br_paint_get_text_bounds(void *ud, const art_paint_state_t *p,
                                     const char *utf8, size_t len,
                                     int *l, int *t, int *r, int *b) {
    (void)ud;
    apaint_get_text_bounds(p, utf8, len, l, t, r, b);
}

static void br_paint_get_font_metrics(void *ud, const art_paint_state_t *p,
                                      art_font_metrics_t *out_fm) {
    (void)ud;
    apaint_get_font_metrics(p, out_fm);
}

static int br_paint_break_text(void *ud, const art_paint_state_t *p,
                               const char *utf8, size_t len, float max_w, float *out_w) {
    (void)ud;
    return apaint_break_text(p, utf8, len, max_w, out_w);
}
#endif /* ART_BRIDGE_HAS_CANVAS_V2 */

void afr_init_art_bridge(android_runtime_t *rt) {
    if (!rt) return;
    memset(&rt->art_bridge, 0, sizeof(rt->art_bridge));
    rt->art_bridge.user_data                 = rt;
    rt->art_bridge.log_print                 = br_log_print;
    rt->art_bridge.view_create               = br_view_create;
    rt->art_bridge.view_add_child            = br_view_add_child;
    rt->art_bridge.view_remove_all           = br_view_remove_all;
    rt->art_bridge.view_set_orientation      = br_view_set_orientation;
    rt->art_bridge.view_set_padding          = br_view_set_padding;
    rt->art_bridge.view_set_background_color = br_view_set_background_color;
    rt->art_bridge.view_set_visibility       = br_view_set_visibility;
    rt->art_bridge.view_set_id               = br_view_set_id;
    rt->art_bridge.view_find_by_id           = br_view_find_by_id;
    rt->art_bridge.view_set_on_click_listener = br_view_set_on_click_listener;
    rt->art_bridge.text_set_text             = br_text_set_text;
    rt->art_bridge.text_get_text             = br_text_get_text;
    rt->art_bridge.text_set_hint             = br_text_set_hint;
    rt->art_bridge.text_set_text_size        = br_text_set_text_size;
    rt->art_bridge.text_set_text_color       = br_text_set_text_color;
    rt->art_bridge.activity_set_content_view = br_activity_set_content_view;
    rt->art_bridge.activity_set_title        = br_activity_set_title;
    rt->art_bridge.activity_finish           = br_activity_finish;
    rt->art_bridge.activity_start_activity   = br_activity_start_activity;
    rt->art_bridge.context_get_package_name  = br_context_get_package_name;
    rt->art_bridge.context_get_files_dir     = br_context_get_files_dir;
    rt->art_bridge.toast_show                = br_toast_show;
    rt->art_bridge.prefs_get_string          = br_prefs_get_string;
    rt->art_bridge.prefs_put_string          = br_prefs_put_string;
    rt->art_bridge.prefs_get_int             = br_prefs_get_int;
    rt->art_bridge.prefs_put_int             = br_prefs_put_int;
    rt->art_bridge.audio_open                = m5_audio_open;
    rt->art_bridge.audio_write               = m5_audio_write;
    rt->art_bridge.audio_close               = m5_audio_close;
    rt->art_bridge.http_get                  = m5_http_get;
    rt->art_bridge.gms_is_available          = m5_gms_is_available;
    rt->art_bridge.layout_inflate            = br_layout_inflate;
    rt->art_bridge.view_get_java_obj         = br_view_get_java_obj;
    rt->art_bridge.res_get_string            = br_res_get_string;
    rt->art_bridge.res_get_color             = br_res_get_color;
    rt->art_bridge.res_get_dimension         = br_res_get_dimension;
    rt->art_bridge.view_set_checked          = br_view_set_checked;
    rt->art_bridge.view_get_checked          = br_view_get_checked;
    rt->art_bridge.view_set_enabled          = br_view_set_enabled;
    rt->art_bridge.view_set_weight           = br_view_set_weight;
    rt->art_bridge.view_set_text_watcher     = br_view_set_text_watcher;
    rt->art_bridge.view_set_on_click_method  = br_view_set_on_click_method;
    rt->art_bridge.activity_get_display_size = br_activity_get_display_size;
#ifdef ART_BRIDGE_HAS_CANVAS_V2
    rt->art_bridge.surface_add_callback           = br_surface_add_callback;
    rt->art_bridge.surface_remove_callback        = br_surface_remove_callback;
    rt->art_bridge.surface_get_size               = br_surface_get_size;
    rt->art_bridge.surface_lock_canvas            = br_surface_lock_canvas;
    rt->art_bridge.surface_unlock_canvas_and_post = br_surface_unlock_canvas_and_post;
    rt->art_bridge.view_invalidate                = br_view_invalidate;
    rt->art_bridge.view_get_size                  = br_view_get_size;
    rt->art_bridge.view_set_on_touch_listener     = br_view_set_on_touch_listener;
    rt->art_bridge.view_set_on_key_listener       = br_view_set_on_key_listener;
    rt->art_bridge.view_set_image_bitmap          = br_view_set_image_bitmap;
    rt->art_bridge.bitmap_create                  = br_bitmap_create;
    rt->art_bridge.bitmap_decode_bytes            = br_bitmap_decode_bytes;
    rt->art_bridge.bitmap_decode_resource         = br_bitmap_decode_resource;
    rt->art_bridge.bitmap_copy                    = br_bitmap_copy;
    rt->art_bridge.bitmap_recycle                 = br_bitmap_recycle;
    rt->art_bridge.bitmap_get_width               = br_bitmap_get_width;
    rt->art_bridge.bitmap_get_height              = br_bitmap_get_height;
    rt->art_bridge.bitmap_get_pixel               = br_bitmap_get_pixel;
    rt->art_bridge.bitmap_set_pixel               = br_bitmap_set_pixel;
    rt->art_bridge.bitmap_get_pixels              = br_bitmap_get_pixels;
    rt->art_bridge.bitmap_set_pixels              = br_bitmap_set_pixels;
    rt->art_bridge.bitmap_erase_color             = br_bitmap_erase_color;
    rt->art_bridge.canvas_create_for_bitmap       = br_canvas_create_for_bitmap;
    rt->art_bridge.canvas_set_bitmap              = br_canvas_set_bitmap;
    rt->art_bridge.canvas_destroy_peer            = br_canvas_destroy_peer;
    rt->art_bridge.canvas_get_width               = br_canvas_get_width;
    rt->art_bridge.canvas_get_height              = br_canvas_get_height;
    rt->art_bridge.canvas_save                    = br_canvas_save;
    rt->art_bridge.canvas_restore                 = br_canvas_restore;
    rt->art_bridge.canvas_restore_to_count        = br_canvas_restore_to_count;
    rt->art_bridge.canvas_get_save_count          = br_canvas_get_save_count;
    rt->art_bridge.canvas_translate               = br_canvas_translate;
    rt->art_bridge.canvas_scale                   = br_canvas_scale;
    rt->art_bridge.canvas_rotate                  = br_canvas_rotate;
    rt->art_bridge.canvas_clip_rect               = br_canvas_clip_rect;
    rt->art_bridge.canvas_get_clip_bounds         = br_canvas_get_clip_bounds;
    rt->art_bridge.canvas_draw_color              = br_canvas_draw_color;
    rt->art_bridge.canvas_draw_rect               = br_canvas_draw_rect;
    rt->art_bridge.canvas_draw_round_rect         = br_canvas_draw_round_rect;
    rt->art_bridge.canvas_draw_line               = br_canvas_draw_line;
    rt->art_bridge.canvas_draw_circle             = br_canvas_draw_circle;
    rt->art_bridge.canvas_draw_oval               = br_canvas_draw_oval;
    rt->art_bridge.canvas_draw_arc                = br_canvas_draw_arc;
    rt->art_bridge.canvas_draw_path               = br_canvas_draw_path;
    rt->art_bridge.canvas_draw_text               = br_canvas_draw_text;
    rt->art_bridge.canvas_draw_bitmap             = br_canvas_draw_bitmap;
    rt->art_bridge.paint_measure_text             = br_paint_measure_text;
    rt->art_bridge.paint_get_text_widths          = br_paint_get_text_widths;
    rt->art_bridge.paint_get_text_bounds          = br_paint_get_text_bounds;
    rt->art_bridge.paint_get_font_metrics         = br_paint_get_font_metrics;
    rt->art_bridge.paint_break_text               = br_paint_break_text;
#endif
}

/* =========================================================================
 * PackageManager: Directory Scanner & Deterministic Catalog
 * ========================================================================= */

static int pkg_priority(const char *pkg) {
    if (!pkg) return 100;
    if (strcmp(pkg, "com.bb10.android7.demo") == 0) return 0;
    if (strcmp(pkg, "com.bb10.android7.notes") == 0) return 1;
    if (str_contains_ci(pkg, "facebook.lite")) return 2;
    if (str_contains_ci(pkg, "facebook")) return 5;
    if (str_contains_ci(pkg, "instagram")) return 6;
    return 10;
}

static int compare_packages(const void *a, const void *b) {
    const android_package_info_t *pa = (const android_package_info_t *)a;
    const android_package_info_t *pb = (const android_package_info_t *)b;
    if (pa->from_downloads != pb->from_downloads) {
        return pa->from_downloads - pb->from_downloads;
    }
    int prio_a = pkg_priority(pa->package_name);
    int prio_b = pkg_priority(pb->package_name);
    if (prio_a != prio_b) return prio_a - prio_b;
    return strcmp(pa->label, pb->label);
}

static int catalog_has_package(const android_runtime_t *rt, const char *pkg_name) {
    for (size_t i = 0; i < rt->package_count; i++) {
        if (strcmp(rt->packages[i].package_name, pkg_name) == 0) return 1;
    }
    return 0;
}

#ifndef BB10_FRAMEWORK_STANDALONE
static void format_abi_summary(int so_arm, int so_x86, int so_arm64,
                               char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    size_t pos = 0;
    if (so_arm > 0) {
        pos += (size_t)snprintf(out + pos, out_sz - pos, "ARMv7");
    }
    if (so_x86 > 0) {
        pos += (size_t)snprintf(out + pos, out_sz - pos, "%sx86", pos > 0 ? "+" : "");
    }
    if (so_arm64 > 0) {
        pos += (size_t)snprintf(out + pos, out_sz - pos, "%sARM64", pos > 0 ? "+" : "");
    }
    if (pos == 0) {
        snprintf(out, out_sz, "Pure DEX");
    }
}

static void inspect_apk_binary_stats(const apk_archive_t *apk,
                                     int *out_dex,
                                     int *out_arm,
                                     int *out_x86,
                                     int *out_arm64,
                                     char *abi_out,
                                     size_t abi_sz) {
    int dex = apk_count_dex_files(apk);
    int arm = 0, x86 = 0, arm64 = 0;
    size_t n = apk_entry_count(apk);
    for (size_t i = 0; i < n; i++) {
        const apk_entry_t *e = apk_entry_at(apk, i);
        if (!e) continue;
        if (strncmp(e->name, "lib/", 4) != 0) continue;
        if (!ends_with_ci(e->name, ".so")) continue;
        if (strncmp(e->name, "lib/armeabi-v7a/", 16) == 0 ||
            strncmp(e->name, "lib/armeabi/", 12) == 0) {
            arm++;
        } else if (strncmp(e->name, "lib/x86/", 8) == 0 ||
                   strncmp(e->name, "lib/x86_64/", 11) == 0) {
            x86++;
        } else if (strncmp(e->name, "lib/arm64-v8a/", 14) == 0) {
            arm64++;
        }
    }
    if (out_dex) *out_dex = dex > 0 ? dex : 1;
    if (out_arm) *out_arm = arm;
    if (out_x86) *out_x86 = x86;
    if (out_arm64) *out_arm64 = arm64;
    format_abi_summary(arm, x86, arm64, abi_out, abi_sz);
}
#endif

static void scan_single_apk_file(android_runtime_t *rt, const char *full_path,
                                 const char *display_name, int is_dl_dir) {
    if (!rt || !full_path || !*full_path || rt->package_count >= ANDROID_MAX_PACKAGES) return;
    const char *base = display_name;
    if (!base || !*base) {
        const char *sl = strrchr(full_path, '/');
        base = sl ? (sl + 1) : full_path;
    }

    apk_manifest_t man;
    memset(&man, 0, sizeof(man));
    char err[256] = {0};
    int dex_cnt = 1;
    int so_arm = 0, so_x86 = 0, so_arm64 = 0;
    char abi_summary[64] = "Pure DEX";

#ifndef BB10_FRAMEWORK_STANDALONE
    apk_archive_t *apk = apk_open(full_path, err, sizeof(err));
    if (!apk) {
        android_runtime_log(rt, "[PkgMgr] Skipped %s (%s)", base, err);
        return;
    }
    if (apk_parse_manifest(apk, &man, err, sizeof(err)) != 0) {
        android_runtime_log(rt, "[PkgMgr] Skipped %s (%s)", base, err);
        apk_close(apk);
        return;
    }
    inspect_apk_binary_stats(apk, &dex_cnt, &so_arm, &so_x86, &so_arm64,
                             abi_summary, sizeof(abi_summary));
    apk_close(apk);
#else
    (void)err;
    snprintf(man.package_name, sizeof(man.package_name), "apk.%.240s", base);
    snprintf(man.app_label, sizeof(man.app_label), "%.127s", base);
    man.target_sdk_version = 25;
    man.min_sdk_version = 24;
#endif
    const char *pkg_id = man.package_name[0] ? man.package_name : base;
    if (catalog_has_package(rt, pkg_id)) return;

    struct stat st;
    uint32_t size_kb = 0;
    if (stat(full_path, &st) == 0 && st.st_size > 0) {
        size_kb = (uint32_t)((st.st_size + 1023) / 1024);
    }

    android_package_info_t *info = &rt->packages[rt->package_count++];
    memset(info, 0, sizeof(*info));
    snprintf(info->apk_path, sizeof(info->apk_path), "%s", full_path);
    snprintf(info->package_name, sizeof(info->package_name), "%s", pkg_id);
    snprintf(info->label, sizeof(info->label), "%.127s",
             man.app_label[0] ? man.app_label : pkg_id);
    snprintf(info->main_activity, sizeof(info->main_activity), "%s", man.main_activity);
    snprintf(info->version_name, sizeof(info->version_name), "%s",
             man.version_name[0] ? man.version_name : "1.0");
    info->version_code = man.version_code;
    info->min_sdk = man.min_sdk_version > 0 ? man.min_sdk_version : 24;
    info->target_sdk = man.target_sdk_version > 0 ? man.target_sdk_version : 25;
    info->dex_count = dex_cnt;
    info->permission_count = (int)man.permission_count;
    info->so_count_arm = so_arm;
    info->so_count_x86 = so_x86;
    info->so_count_arm64 = so_arm64;
    snprintf(info->abi_summary, sizeof(info->abi_summary), "%s", abi_summary);
    info->file_size_kb = size_kb;
    info->from_downloads = is_dl_dir;
    info->accent_color = accent_color_for_package(info->package_name);

    android_runtime_log(rt, "[PkgMgr] Found %s (%s, API %d, %d DEX, %s)",
                        info->label, info->package_name, info->target_sdk,
                        info->dex_count, info->abi_summary);
}

static void scan_apk_directory(android_runtime_t *rt, const char *dir_path) {
    if (!rt || !dir_path || !*dir_path) return;
    DIR *dir = opendir(dir_path);
    if (!dir) return;

    int is_dl_dir = str_contains_ci(dir_path, "downloads");
    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL && rt->package_count < ANDROID_MAX_PACKAGES) {
        if (ent->d_name[0] == '.') continue;
        if (!ends_with_ci(ent->d_name, ".apk")) continue;

        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, ent->d_name);
        scan_single_apk_file(rt, full_path, ent->d_name, is_dl_dir);
    }
    closedir(dir);
}

static void scan_installed_registry(android_runtime_t *rt) {
    if (!rt || !rt->installed_registry_path[0]) return;
    FILE *fp = fopen(rt->installed_registry_path, "r");
    if (!fp) return;
    char line[768];
    while (fgets(line, sizeof(line), fp) != NULL && rt->package_count < ANDROID_MAX_PACKAGES) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0 || line[0] == '#') continue;
        char *eq = strchr(line, '=');
        if (!eq || eq == line || eq[1] == '\0') continue;
        const char *apk_path = eq + 1;
        struct stat st;
        if (stat(apk_path, &st) == 0 && st.st_size > 0) {
            scan_single_apk_file(rt, apk_path, NULL, 0);
        }
    }
    fclose(fp);
}

size_t android_runtime_scan_apks(android_runtime_t *rt) {
    if (!rt) return 0;
    rt->loading_frames = 24u;
    rt->package_count = 0;

    /* 1. Persistently installed APKs & registry always come first (from_downloads = 0) */
    if (rt->installed_dir[0]) {
        scan_apk_directory(rt, rt->installed_dir);
    }
    scan_installed_registry(rt);

    for (size_t i = 0; i < rt->extra_apk_dir_count; i++) {
        scan_apk_directory(rt, rt->extra_apk_dirs[i]);
    }

    static const char *k_default_dirs[] = {
        "/accounts/1000/shared/downloads",
        "data/apks",
        "app/native/assets",
        "assets",
        "dist"
    };
    for (size_t i = 0; i < sizeof(k_default_dirs) / sizeof(k_default_dirs[0]); i++) {
        scan_apk_directory(rt, k_default_dirs[i]);
    }

    if (rt->package_count > 1) {
        qsort(rt->packages, rt->package_count, sizeof(rt->packages[0]), compare_packages);
    }
    return rt->package_count;
}

/* =========================================================================
 * Persistent APK Install, PNG Icon Extraction & BB10 Home Screen Shortcuts
 * ========================================================================= */

static int copy_file_binary(const char *src_path, const char *dst_path) {
    if (!src_path || !dst_path || !*src_path || !*dst_path) return -1;
    if (strcmp(src_path, dst_path) == 0) return 0;

    FILE *in = fopen(src_path, "rb");
    if (!in) return -1;
    FILE *out = fopen(dst_path, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }

    uint8_t buf[32768];
    int ok = 1;
    for (;;) {
        size_t n = fread(buf, 1, sizeof(buf), in);
        if (n > 0 && fwrite(buf, 1, n, out) != n) {
            ok = 0;
            break;
        }
        if (n < sizeof(buf)) {
            if (ferror(in)) ok = 0;
            break;
        }
    }
    fclose(in);
    fclose(out);
    if (!ok) {
        (void)remove(dst_path);
        return -1;
    }
    (void)chmod(dst_path, 0644);
    return 0;
}

static void register_installed_app_ini(android_runtime_t *rt,
                                       const char *pkg_name,
                                       const char *apk_path) {
    if (!rt || !pkg_name || !*pkg_name || !apk_path || !*apk_path) return;
    if (!rt->installed_registry_path[0]) return;

    const char *slash = strrchr(rt->installed_registry_path, '/');
    if (slash && slash > rt->installed_registry_path) {
        char parent[512];
        size_t plen = (size_t)(slash - rt->installed_registry_path);
        if (plen < sizeof(parent)) {
            memcpy(parent, rt->installed_registry_path, plen);
            parent[plen] = '\0';
            ensure_dir_recursive(parent);
        }
    }

    typedef struct {
        char pkg[256];
        char path[512];
    } reg_row_t;
    reg_row_t rows[ANDROID_MAX_PACKAGES];
    size_t count = 0;
    int updated = 0;

    FILE *fp = fopen(rt->installed_registry_path, "r");
    if (fp) {
        char line[768];
        while (fgets(line, sizeof(line), fp) != NULL && count < ANDROID_MAX_PACKAGES) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
                line[--len] = '\0';
            }
            char *eq = strchr(line, '=');
            if (!eq || eq == line || eq[1] == '\0') continue;
            *eq = '\0';
            if (strcmp(line, pkg_name) == 0) {
                snprintf(rows[count].pkg, sizeof(rows[count].pkg), "%s", pkg_name);
                snprintf(rows[count].path, sizeof(rows[count].path), "%s", apk_path);
                updated = 1;
            } else {
                snprintf(rows[count].pkg, sizeof(rows[count].pkg), "%s", line);
                snprintf(rows[count].path, sizeof(rows[count].path), "%s", eq + 1);
            }
            count++;
        }
        fclose(fp);
    }

    if (!updated && count < ANDROID_MAX_PACKAGES) {
        snprintf(rows[count].pkg, sizeof(rows[count].pkg), "%s", pkg_name);
        snprintf(rows[count].path, sizeof(rows[count].path), "%s", apk_path);
        count++;
    }

    fp = fopen(rt->installed_registry_path, "w");
    if (!fp) return;
    for (size_t i = 0; i < count; i++) {
        fprintf(fp, "%s=%s\n", rows[i].pkg, rows[i].path);
    }
    fclose(fp);
}

static void make_icon_monogram(const char *pkg_name, const char *label, char out[3]) {
    out[0] = 'A';
    out[1] = '7';
    out[2] = '\0';
    if (pkg_name && strstr(pkg_name, "facebook") != NULL) {
        out[0] = 'f';
        out[1] = '\0';
        return;
    }
    if (pkg_name && strstr(pkg_name, "instagram") != NULL) {
        out[0] = 'I';
        out[1] = 'G';
        out[2] = '\0';
        return;
    }
    if (pkg_name && strcmp(pkg_name, "com.bb10.android7.demo") == 0) {
        out[0] = 'N';
        out[1] = '7';
        out[2] = '\0';
        return;
    }
    const char *src = (label && *label) ? label : (pkg_name ? pkg_name : "A7");
    int n = 0;
    int word_start = 1;
    for (const char *p = src; *p && n < 2; p++) {
        if (*p == ' ' || *p == '.' || *p == '_' || *p == '-') {
            word_start = 1;
        } else if (word_start && isalnum((unsigned char)*p)) {
            out[n++] = (char)toupper((unsigned char)*p);
            word_start = 0;
        }
    }
    if (n == 1 && src[1] && isalnum((unsigned char)src[1])) {
        out[1] = (char)toupper((unsigned char)src[1]);
        n = 2;
    }
    if (n > 0) out[n] = '\0';
}

static int afr_generate_monogram_icon_png(const char *pkg_name,
                                          const char *label,
                                          uint32_t accent_color,
                                          const char *out_png_path) {
    if (!out_png_path || !*out_png_path) return -1;

    const char *slash = strrchr(out_png_path, '/');
    if (slash && slash > out_png_path) {
        char parent[512];
        size_t plen = (size_t)(slash - out_png_path);
        if (plen < sizeof(parent)) {
            memcpy(parent, out_png_path, plen);
            parent[plen] = '\0';
            ensure_dir_recursive(parent);
        }
    }

    canvas_t icon;
    if (canvas_init(&icon, 144, 144) != 0) return -1;
    canvas_clear_rgba(&icon, 0x00000000u);

    uint32_t bg = (accent_color & 0x00FFFFFFu) ? accent_color : 0xFF0092CCu;
    canvas_fill_round_rect(&icon, 4, 4, 136, 136, 26, bg);
    canvas_stroke_round_rect(&icon, 4, 4, 136, 136, 26, 3, 0x44FFFFFFu);
    canvas_fill_rect(&icon, 44, 118, 56, 5, 0xCCFFFFFFu);

    char glyph[3];
    make_icon_monogram(pkg_name, label, glyph);
    int scale = (glyph[1] == '\0') ? 5 : 4;
    int tw = 0, th = 0;
    canvas_measure_text(glyph, scale, &tw, &th);
    canvas_draw_text_bold(&icon, (144 - tw) / 2, (132 - th) / 2, glyph, scale, 0xFFFFFFFFu);

    int rc = canvas_write_png(&icon, out_png_path);
    canvas_destroy(&icon);
    if (rc == 0) {
        (void)chmod(out_png_path, 0644);
    }
    return rc;
}

static int afr_prepare_app_icon_png(android_runtime_t *rt,
                                    const char *pkg_name,
                                    const char *label,
                                    const char *apk_path,
                                    char *out_icon_path,
                                    size_t out_icon_sz) {
    if (!rt || !pkg_name || !*pkg_name || !out_icon_path || out_icon_sz == 0) return -1;
    out_icon_path[0] = '\0';

    char pkg_safe[160];
    sanitize_filename(pkg_name, pkg_safe, sizeof(pkg_safe));

    const char *dir_candidates[3];
    size_t dir_count = 0;
    if (rt->icons_dir[0]) {
        dir_candidates[dir_count++] = rt->icons_dir;
    } else {
#ifdef __QNXNTO__
        dir_candidates[dir_count++] = "/accounts/1000/shared/misc/bb10a7_icons";
#endif
        dir_candidates[dir_count++] = "data/icons";
    }

    for (size_t i = 0; i < dir_count; i++) {
        ensure_dir_recursive(dir_candidates[i]);
        (void)chmod(dir_candidates[i], 0755);

        char cand[512];
        snprintf(cand, sizeof(cand), "%s/%s.png", dir_candidates[i], pkg_safe);

        int extracted = 0;
#ifndef BB10_FRAMEWORK_STANDALONE
        if (apk_path && *apk_path) {
            char err[128] = {0};
            apk_archive_t *apk = apk_open(apk_path, err, sizeof(err));
            if (apk) {
                apk_manifest_t man;
                memset(&man, 0, sizeof(man));
                (void)apk_parse_manifest(apk, &man, err, sizeof(err));
                if (apk_extract_icon_png(apk, &man, cand) == 0) {
                    extracted = 1;
                    android_runtime_log(rt, "[HomeScreen] Extracted APK PNG icon -> %s", cand);
                }
                apk_close(apk);
            }
        }
#else
        (void)apk_path;
#endif
        if (!extracted) {
            if (afr_generate_monogram_icon_png(pkg_name, label,
                                               accent_color_for_package(pkg_name), cand) == 0) {
                extracted = 1;
                android_runtime_log(rt, "[HomeScreen] Generated 144x144 monogram PNG -> %s", cand);
            }
        }

        if (extracted) {
            snprintf(out_icon_path, out_icon_sz, "%s", cand);
            return 0;
        }
    }
    return -1;
}

static const android_package_info_t *find_package_in_catalog(const android_runtime_t *rt,
                                                             const char *pkg_or_apk) {
    if (!rt || !pkg_or_apk || !*pkg_or_apk) return NULL;
    for (size_t i = 0; i < rt->package_count; i++) {
        if (strcmp(rt->packages[i].package_name, pkg_or_apk) == 0 ||
            strcmp(rt->packages[i].apk_path, pkg_or_apk) == 0) {
            return &rt->packages[i];
        }
    }
    for (size_t i = 0; i < rt->package_count; i++) {
        size_t plen = strlen(rt->packages[i].package_name);
        if (plen == strlen(pkg_or_apk)) {
            int eq = 1;
            for (size_t k = 0; k < plen; k++) {
                if (tolower((unsigned char)rt->packages[i].package_name[k]) !=
                    tolower((unsigned char)pkg_or_apk[k])) {
                    eq = 0;
                    break;
                }
            }
            if (eq) return &rt->packages[i];
        }
    }
    return NULL;
}

int android_runtime_pin_package(android_runtime_t *rt, const char *pkg_or_apk_path) {
    if (!rt || !pkg_or_apk_path || !*pkg_or_apk_path) return -1;

    char pkg_name[256] = {0};
    char label[128] = {0};
    char apk_path[512] = {0};

    const android_package_info_t *info = find_package_in_catalog(rt, pkg_or_apk_path);
    if (info) {
        snprintf(pkg_name, sizeof(pkg_name), "%s", info->package_name);
        snprintf(label, sizeof(label), "%.127s", info->label[0] ? info->label : info->package_name);
        snprintf(apk_path, sizeof(apk_path), "%s", info->apk_path);
    } else if (ends_with_ci(pkg_or_apk_path, ".apk")) {
        snprintf(apk_path, sizeof(apk_path), "%s", pkg_or_apk_path);
#ifndef BB10_FRAMEWORK_STANDALONE
        apk_manifest_t man;
        char err[128] = {0};
        if (apk_inspect_file(apk_path, &man, err, sizeof(err)) == 0) {
            snprintf(pkg_name, sizeof(pkg_name), "%s", man.package_name);
            snprintf(label, sizeof(label), "%.127s",
                     man.app_label[0] ? man.app_label : man.package_name);
        }
#endif
    } else {
        snprintf(pkg_name, sizeof(pkg_name), "%.255s", pkg_or_apk_path);
        snprintf(label, sizeof(label), "%.127s", pkg_or_apk_path);
    }

    if (!pkg_name[0]) {
        afr_show_toast(rt, "Cannot pin: unknown package", 0);
        return -2;
    }

    char icon_path[512] = {0};
    if (afr_prepare_app_icon_png(rt, pkg_name, label, apk_path,
                                 icon_path, sizeof(icon_path)) != 0) {
        android_runtime_log(rt, "[HomeScreen] Failed to write icon PNG for %s", pkg_name);
        afr_show_toast(rt, "Failed to generate app icon", 0);
        return -3;
    }

    if (rt->pin_to_homescreen) {
        char perr[256] = {0};
        int rc = rt->pin_to_homescreen(icon_path, label, pkg_name, apk_path,
                                       perr, sizeof(perr), rt->pin_user_data);
        if (rc == 0) {
            char msg[192];
            snprintf(msg, sizeof(msg), "Added %s to BB10 Home Screen", label);
            android_runtime_log(rt, "[HomeScreen] Pinned '%s' (%s) icon='%s'",
                                label, pkg_name, icon_path);
            afr_show_toast(rt, msg, 1);
            return 0;
        }
        char msg[256];
        snprintf(msg, sizeof(msg), "Pin failed: %.240s", perr[0] ? perr : "BB10 navigator error");
        android_runtime_log(rt, "[HomeScreen] Pin FAILED for '%s' (%s): %s",
                            label, pkg_name, perr[0] ? perr : "unknown");
        afr_show_toast(rt, msg, 1);
        return -4;
    }

    char msg[192];
    snprintf(msg, sizeof(msg), "Added %s to BB10 Home Screen", label);
    android_runtime_log(rt, "[HomeScreen] Prepared shortcut for '%s' (%s) icon='%s'",
                        label, pkg_name, icon_path);
    afr_show_toast(rt, msg, 0);
    return 0;
}

int android_runtime_install_apk(android_runtime_t *rt, const char *apk_path, int launch_after) {
    if (!rt || !apk_path || !*apk_path) return -1;

    char pkg_name[256] = {0};
    char label[128] = {0};

#ifndef BB10_FRAMEWORK_STANDALONE
    apk_manifest_t man;
    memset(&man, 0, sizeof(man));
    char err[256] = {0};
    if (apk_inspect_file(apk_path, &man, err, sizeof(err)) != 0) {
        android_runtime_log(rt, "[Install] Failed to inspect %s: %s", apk_path, err);
        afr_show_toast(rt, "Install failed: invalid APK", 0);
        return -2;
    }
    snprintf(pkg_name, sizeof(pkg_name), "%s", man.package_name);
    snprintf(label, sizeof(label), "%.127s",
             man.app_label[0] ? man.app_label : man.package_name);
#else
    const char *sl = strrchr(apk_path, '/');
    const char *base = sl ? (sl + 1) : apk_path;
    snprintf(pkg_name, sizeof(pkg_name), "apk.%.240s", base);
    snprintf(label, sizeof(label), "%.127s", base);
#endif

    if (!pkg_name[0]) {
        snprintf(pkg_name, sizeof(pkg_name), "unknown.apk");
    }
    if (!label[0]) {
        snprintf(label, sizeof(label), "%.127s", pkg_name);
    }

    char pkg_safe[160];
    sanitize_filename(pkg_name, pkg_safe, sizeof(pkg_safe));

    const char *inst_dir = rt->installed_dir[0] ? rt->installed_dir : "data/installed";
    ensure_dir_recursive(inst_dir);

    char persistent_path[512];
    snprintf(persistent_path, sizeof(persistent_path), "%s/%s.apk", inst_dir, pkg_safe);

    const char *final_apk_path = apk_path;
    if (copy_file_binary(apk_path, persistent_path) == 0) {
        final_apk_path = persistent_path;
        android_runtime_log(rt, "[Install] Copied %s -> %s", apk_path, persistent_path);
    } else {
        android_runtime_log(rt, "[Install] Copy to %s failed; registering original %s",
                            persistent_path, apk_path);
    }

    register_installed_app_ini(rt, pkg_name, final_apk_path);
    (void)android_runtime_scan_apks(rt);

    /* Extract/generate real PNG icon and register BB10 Home Screen shortcut */
    (void)android_runtime_pin_package(rt, pkg_name);

    if (launch_after) {
        return android_runtime_launch_apk(rt, final_apk_path);
    }
    return 0;
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static void percent_decode_copy(const char *src, size_t src_len, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0) return;
    size_t o = 0;
    for (size_t i = 0; i < src_len && o + 1 < dst_sz; i++) {
        if (src[i] == '%' && i + 2 < src_len) {
            int hi = hex_nibble(src[i + 1]);
            int lo = hex_nibble(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[o++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        dst[o++] = src[i];
    }
    dst[o] = '\0';
}

int android_runtime_parse_launch_uri(const char *pkg_or_uri, char *out_pkg, size_t out_sz) {
    if (!pkg_or_uri || !out_pkg || out_sz == 0) return -1;
    out_pkg[0] = '\0';

    while (*pkg_or_uri && isspace((unsigned char)*pkg_or_uri)) pkg_or_uri++;
    if (!*pkg_or_uri) return -1;

    /* 1. Check query parameter ?pkg=<pkg> or &pkg=<pkg> */
    const char *q = strchr(pkg_or_uri, '?');
    if (q) {
        const char *p = q + 1;
        while (*p) {
            if (strncmp(p, "pkg=", 4) == 0) {
                const char *val = p + 4;
                const char *end = val;
                while (*end && *end != '&' && *end != '#' && *end != '/') end++;
                if (end > val) {
                    percent_decode_copy(val, (size_t)(end - val), out_pkg, out_sz);
                    return (out_pkg[0] && strstr(out_pkg, "..") == NULL) ? 0 : -1;
                }
            }
            const char *amp = strchr(p, '&');
            if (!amp) break;
            p = amp + 1;
        }
    }

    /* 2. Check URI with scheme:// */
    const char *scheme_sep = strstr(pkg_or_uri, "://");
    const char *start = pkg_or_uri;
    if (scheme_sep) {
        /* Reject BB10 OS internal invocation bootstrap URIs (e.g. "invoke://localhost") */
        if (strncmp(pkg_or_uri, "invoke://", 9) == 0) {
            return -1;
        }
        const char *after_scheme = scheme_sep + 3;
        if (strncmp(after_scheme, "launch/", 7) == 0) {
            start = after_scheme + 7;
        } else {
            const char *launch_seg = strstr(after_scheme, "/launch/");
            if (launch_seg) {
                start = launch_seg + 8;
            } else {
                /* Fallback: bb10a7://<pkg> or http://host/<pkg> */
                const char *slash = strchr(after_scheme, '/');
                if (slash && slash[1] != '\0' && slash[1] != '?' && slash[1] != '#') {
                    start = slash + 1;
                } else {
                    start = after_scheme;
                }
            }
        }
    }

    const char *end = start;
    while (*end && *end != '?' && *end != '#' && *end != '/' && !isspace((unsigned char)*end)) {
        end++;
    }
    if (end <= start) return -1;

    percent_decode_copy(start, (size_t)(end - start), out_pkg, out_sz);
    if (!out_pkg[0] || strstr(out_pkg, "..") != NULL) {
        out_pkg[0] = '\0';
        return -1;
    }
    return 0;
}

int android_runtime_launch_package(android_runtime_t *rt, const char *pkg_or_uri) {
    if (!rt || !pkg_or_uri || !*pkg_or_uri) return -1;

    /* Direct .apk file path (no URI scheme) */
    if (strstr(pkg_or_uri, "://") == NULL && ends_with_ci(pkg_or_uri, ".apk")) {
        return android_runtime_launch_apk(rt, pkg_or_uri);
    }

    char pkg[256];
    if (android_runtime_parse_launch_uri(pkg_or_uri, pkg, sizeof(pkg)) != 0) {
        android_runtime_log(rt, "[Invoke] Invalid launch URI/package: '%s'", pkg_or_uri);
        afr_show_toast(rt, "Invalid app launch URI", 0);
        return -2;
    }

    android_runtime_log(rt, "[Invoke] Direct launch requested for '%s' (raw='%s')",
                        pkg, pkg_or_uri);

    /* Warm resume: if requested package is already the top running Activity, bring it forward */
    android_activity_t *top = afr_top_activity(rt);
    if (top && strcmp(top->package_name, pkg) == 0) {
        rt->standalone_app_mode = 1;
        rt->drawer_mode = ADRAWER_NONE;
        rt->actionbar_hidden = 0;
        rt->scroll_accum_dy = 0;
        rt->screen_mode = ASCREEN_ACTIVITY;
        if (top->paused) {
            top->paused = 0;
#ifndef BB10_FRAMEWORK_STANDALONE
            if (top->vm && top->java_activity) {
                (void)art_vm_activity_on_resume(top->vm, top->java_activity);
            }
#endif
        }
        if (top->root_view) {
            canvas_rect_t vp;
            aui_activity_viewport(rt, &vp);
            aview_layout_tree(top->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
            afr_sync_activity_surfaces(rt, top);
        }
        android_runtime_log(rt, "[Invoke] Resumed running Activity for %s (borderless %dx%d)",
                            pkg, rt->width, rt->height);
        return 0;
    }

    const android_package_info_t *info = find_package_in_catalog(rt, pkg);
    if (!info) {
        (void)android_runtime_scan_apks(rt);
        info = find_package_in_catalog(rt, pkg);
    }

    char target_apk[512] = {0};
    if (info) {
        snprintf(target_apk, sizeof(target_apk), "%s", info->apk_path);
    } else {
        /* Last-resort direct check in installed_dir */
        char pkg_safe[160];
        sanitize_filename(pkg, pkg_safe, sizeof(pkg_safe));
        char cand[512];
        snprintf(cand, sizeof(cand), "%s/%s.apk",
                 rt->installed_dir[0] ? rt->installed_dir : "data/installed", pkg_safe);
        struct stat st;
        if (stat(cand, &st) == 0 && st.st_size > 0) {
            snprintf(target_apk, sizeof(target_apk), "%s", cand);
        }
    }

    if (!target_apk[0]) {
        char msg[192];
        snprintf(msg, sizeof(msg), "App not found: %.160s", pkg);
        android_runtime_log(rt, "[Invoke] Package not found: %s", pkg);
        afr_show_toast(rt, msg, 0);
        return -3;
    }

    /* Cleanly pop any other open Activities so invoked app runs cleanly full-screen */
    while (rt->activity_count > 0) {
        afr_pop_activity(rt);
    }

    rt->standalone_app_mode = 1;
    int launch_rc = android_runtime_launch_apk(rt, target_apk);
    if (launch_rc != 0) {
        rt->standalone_app_mode = 0;
        return launch_rc;
    }
    android_runtime_log(rt, "[Invoke] Running %s in borderless full-screen standalone mode (%dx%d)",
                        pkg, rt->width, rt->height);
    return 0;
}

/* =========================================================================
 * Clear SharedPreferences & Cache (Right ActionSet Destructive Action)
 * ========================================================================= */

static void afr_clear_prefs_and_cache(android_runtime_t *rt) {
    if (!rt) return;
    rt->prefs.count = 0;
    rt->prefs.loaded_file[0] = '\0';
    const char *dir_path = rt->prefs.prefs_dir[0] ? rt->prefs.prefs_dir : "data/prefs";
    DIR *dir = opendir(dir_path);
    int removed = 0;
    if (dir) {
        struct dirent *ent = NULL;
        while ((ent = readdir(dir)) != NULL) {
            if (ent->d_name[0] == '.') continue;
            if (ends_with_ci(ent->d_name, ".ini")) {
                char p[512];
                snprintf(p, sizeof(p), "%s/%s", dir_path, ent->d_name);
                if (remove(p) == 0) removed++;
            }
        }
        closedir(dir);
    }
    android_runtime_log(rt, "[ActionSet] Cleared prefs & cache (%d pref file(s) removed)", removed);
    afr_show_toast(rt, "Cleared Prefs & Cache", 0);
}

/* =========================================================================
 * Launching Real Android 7.1.2 APKs via APK Reader + ART VM
 * Falls back cleanly to BB10 APK Compatibility Inspector if a huge
 * production APK hits unimplemented AOSP APIs or attaches no Views.
 * ========================================================================= */

#ifndef BB10_FRAMEWORK_STANDALONE
static void capture_recent_launch_logs(const android_runtime_t *rt,
                                       size_t log_count_before,
                                       char *out,
                                       size_t out_sz) {
    if (!rt || !out || out_sz == 0) return;
    out[0] = '\0';
    size_t added = (rt->log_count > log_count_before) ? (rt->log_count - log_count_before) : 0;
    if (added == 0) return;
    if (added > 6u) added = 6u;
    size_t pos = 0;
    for (size_t i = 0; i < added && pos + 2u < out_sz; i++) {
        size_t idx = (rt->log_head + ANDROID_MAX_LOG_LINES - added + i) % ANDROID_MAX_LOG_LINES;
        const char *line = rt->log_lines[idx];
        int w = snprintf(out + pos, out_sz - pos, "%s%s", i > 0 ? "\n" : "", line);
        if (w <= 0) break;
        if ((size_t)w >= out_sz - pos) {
            pos = out_sz - 1u;
            break;
        }
        pos += (size_t)w;
    }
}
#endif

#if !defined(BB10_FRAMEWORK_STANDALONE) && defined(ART_COMPAT_MAX_ITEMS)
static void append_diag_fmt(char *dst, size_t dst_sz, size_t *pos, const char *fmt, ...) {
    if (!dst || !pos || *pos + 1u >= dst_sz) return;
    va_list ap;
    va_start(ap, fmt);
    int w = vsnprintf(dst + *pos, dst_sz - *pos, fmt, ap);
    va_end(ap);
    if (w > 0) {
        if ((size_t)w >= dst_sz - *pos) {
            *pos = dst_sz - 1u;
        } else {
            *pos += (size_t)w;
        }
    }
}

static void populate_compat_from_art_report(android_activity_t *act,
                                            const art_vm_t *vm,
                                            const apk_archive_t *apk,
                                            const apk_manifest_t *man) {
    if (!act || !vm) return;
    art_compat_report_t rep;
    memset(&rep, 0, sizeof(rep));
    if (art_vm_get_compat_report(vm, apk, man, &rep) != 0) return;

    if (rep.dex_count > 0) act->compat.dex_count = (int)rep.dex_count;
    if (rep.total_classes > 0) act->compat.total_classes = rep.total_classes;
    if (rep.loaded_classes > 0) act->compat.loaded_classes = rep.loaded_classes;
    act->compat.instructions_executed = rep.instructions_executed;
    if (rep.total_permissions > 0) act->compat.permission_count = (int)rep.total_permissions;
    if (rep.summary[0]) {
        snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error), "%s", rep.summary);
    } else if (rep.last_error[0] && !act->compat.runtime_error[0]) {
        snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error), "%s", rep.last_error);
    }

    char det[768];
    size_t pos = 0;
    det[0] = '\0';
    if (rep.has_secondary_dex_assets) {
        append_diag_fmt(det, sizeof(det), &pos,
                        "Secondary DEX container (Superpack/XZ) in assets/\n");
    }
    if (!rep.abi_compatible && rep.host_abi[0]) {
        append_diag_fmt(det, sizeof(det), &pos,
                        "ABI mismatch: host=%s, APK lacks %s .so libs\n",
                        rep.host_abi, rep.host_abi);
    }
    if (rep.missing_method_count > 0) {
        append_diag_fmt(det, sizeof(det), &pos,
                        "Missing AOSP methods (%zu): ", rep.total_missing_methods);
        for (size_t i = 0; i < rep.missing_method_count && i < 6u; i++) {
            append_diag_fmt(det, sizeof(det), &pos, "%s%s", i ? ", " : "", rep.missing_methods[i]);
        }
        append_diag_fmt(det, sizeof(det), &pos, "\n");
    }
    if (rep.missing_class_count > 0) {
        append_diag_fmt(det, sizeof(det), &pos,
                        "Missing classes (%zu): ", rep.total_missing_classes);
        for (size_t i = 0; i < rep.missing_class_count && i < 4u; i++) {
            append_diag_fmt(det, sizeof(det), &pos, "%s%s", i ? ", " : "", rep.missing_classes[i]);
        }
        append_diag_fmt(det, sizeof(det), &pos, "\n");
    }
    if (rep.missing_native_count > 0) {
        append_diag_fmt(det, sizeof(det), &pos,
                        "Missing native libs (%zu): ", rep.total_missing_natives);
        for (size_t i = 0; i < rep.missing_native_count && i < 4u; i++) {
            append_diag_fmt(det, sizeof(det), &pos, "%s%s", i ? ", " : "", rep.missing_natives[i]);
        }
    }
    if (det[0]) {
        snprintf(act->compat.missing_details, sizeof(act->compat.missing_details), "%s", det);
    }
}
#endif

int android_runtime_launch_apk(android_runtime_t *rt, const char *apk_path) {
    if (!rt || !apk_path || !*apk_path) return -1;
    if (rt->activity_count >= ANDROID_MAX_ACTIVITIES) {
        afr_show_toast(rt, "Activity stack full", 0);
        return -2;
    }

    rt->loading_frames = 24u;
    rt->drawer_mode = ADRAWER_NONE;
    rt->actionbar_hidden = 0;
    rt->scroll_accum_dy = 0;

#ifdef BB10_FRAMEWORK_STANDALONE
    android_runtime_log(rt, "[Framework] Standalone launch stub for %s", apk_path);
    android_activity_t *act = afr_push_synthetic_activity(rt, "com.bb10.standalone", apk_path);
    return act ? 0 : -1;
#else
    char err[256] = {0};
    apk_archive_t *apk = apk_open(apk_path, err, sizeof(err));
    if (!apk) {
        android_runtime_log(rt, "[APK] Failed to open %s: %s", apk_path, err);
        afr_show_toast(rt, "Failed to open APK", 0);
        return -3;
    }

    apk_manifest_t man;
    memset(&man, 0, sizeof(man));
    if (apk_parse_manifest(apk, &man, err, sizeof(err)) != 0) {
        android_runtime_log(rt, "[APK] Manifest parse error: %s", err);
        apk_close(apk);
        afr_show_toast(rt, "Invalid AndroidManifest.xml", 0);
        return -4;
    }

    int dex_cnt = 1, so_arm = 0, so_x86 = 0, so_arm64 = 0;
    char abi_summary[96] = "Pure DEX";
    inspect_apk_binary_stats(apk, &dex_cnt, &so_arm, &so_x86, &so_arm64,
                             abi_summary, sizeof(abi_summary));

    /* Pause current top activity before pushing new one */
    android_activity_t *prev = afr_top_activity(rt);
    if (prev && !prev->paused) {
        prev->paused = 1;
        if (prev->vm && prev->java_activity) {
            (void)art_vm_activity_on_pause(prev->vm, prev->java_activity);
        }
    }

    android_activity_t *act = &rt->activities[rt->activity_count++];
    memset(act, 0, sizeof(*act));
    act->active = 1;
    act->apk = apk;
    act->resources = apk_open_resources(apk);
    snprintf(act->apk_path, sizeof(act->apk_path), "%s", apk_path);
    snprintf(act->package_name, sizeof(act->package_name), "%s",
             man.package_name[0] ? man.package_name : "unknown.package");
    const char *main_cls = man.main_activity;
    if (!main_cls[0] && man.activity_count > 0) {
        main_cls = man.activities[0].name;
    }
    snprintf(act->class_name, sizeof(act->class_name), "%s", main_cls ? main_cls : "");
    snprintf(act->title, sizeof(act->title), "%.127s",
             man.app_label[0] ? man.app_label : act->package_name);

    /* Populate parsed APK metadata for Compatibility Inspector */
    snprintf(act->compat.version_name, sizeof(act->compat.version_name), "%s",
             man.version_name[0] ? man.version_name : "1.0");
    act->compat.version_code = man.version_code;
    act->compat.min_sdk = man.min_sdk_version > 0 ? man.min_sdk_version : 21;
    act->compat.target_sdk = man.target_sdk_version > 0 ? man.target_sdk_version : 25;
    act->compat.dex_count = dex_cnt;
    act->compat.permission_count = (int)man.permission_count;
    act->compat.so_count_arm = so_arm;
    act->compat.so_count_x86 = so_x86;
    act->compat.so_count_arm64 = so_arm64;
    snprintf(act->compat.abi_summary, sizeof(act->compat.abi_summary), "%s", abi_summary);

    rt->screen_mode = ASCREEN_ACTIVITY;
    size_t log_before = rt->log_count;

    art_vm_t *vm = art_vm_create();
    if (!vm) {
        act->compat.is_compat_inspector = 1;
        snprintf(act->compat.launch_stage, sizeof(act->compat.launch_stage), "ART VM Init");
        snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error),
                 "Failed to allocate ART VM instance");
        android_runtime_log(rt, "[CompatInspector] %s: %s", act->package_name, act->compat.runtime_error);
        return 0;
    }
    act->vm = vm;
    art_vm_set_bridge(vm, &rt->art_bridge);

    char pkg_safe[160];
    sanitize_filename(act->package_name, pkg_safe, sizeof(pkg_safe));
    char cache_dir[512];
    snprintf(cache_dir, sizeof(cache_dir), "%s/%s",
             rt->native_cache_dir[0] ? rt->native_cache_dir : "data/native_cache",
             pkg_safe);
    ensure_dir_recursive(cache_dir);

    android_runtime_log(rt, "[ActivityMgr] Launching %s (%s, %d DEX, %s)",
                        act->title, main_cls && *main_cls ? main_cls : "(no main)",
                        dex_cnt, abi_summary);

    if (art_vm_load_apk(vm, apk, cache_dir, err, sizeof(err)) != 0) {
        android_runtime_log(rt, "[ART] Load error for %s: %s", act->package_name, err);
        act->compat.is_compat_inspector = 1;
        act->compat.loaded_classes = art_vm_class_count(vm);
        snprintf(act->compat.launch_stage, sizeof(act->compat.launch_stage), "DEX / Native Load");
        snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error), "%s",
                 err[0] ? err : (art_vm_last_error(vm) ? art_vm_last_error(vm) : "DEX/APK load error"));
        capture_recent_launch_logs(rt, log_before, act->compat.missing_details,
                                   sizeof(act->compat.missing_details));
        android_runtime_log(rt, "[CompatInspector] Showing inspector for %s (%s)",
                            act->package_name, act->compat.launch_stage);
        return 0;
    }

    act->compat.loaded_classes = art_vm_class_count(vm);
    if (art_vm_dex_count(vm) > 0) {
        act->compat.dex_count = (int)art_vm_dex_count(vm);
    }

#ifdef ART_COMPAT_MAX_ITEMS
    if (man.application_class[0]) {
        android_runtime_log(rt, "[ART] Initializing Application %s", man.application_class);
        (void)art_vm_init_application(vm, man.application_class);
    }
#endif

    if (!main_cls || !*main_cls) {
        act->compat.is_compat_inspector = 1;
        snprintf(act->compat.launch_stage, sizeof(act->compat.launch_stage), "Manifest Main Activity");
        snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error),
                 "No LAUNCHER/MAIN Activity declared in AndroidManifest.xml");
        capture_recent_launch_logs(rt, log_before, act->compat.missing_details,
                                   sizeof(act->compat.missing_details));
#ifdef ART_COMPAT_MAX_ITEMS
        populate_compat_from_art_report(act, vm, apk, &man);
#endif
        return 0;
    }

    act->java_activity = art_vm_create_activity(vm, main_cls);
    if (!act->java_activity) {
        const char *vm_err = art_vm_last_error(vm);
        android_runtime_log(rt, "[ART] Failed to create Activity %s: %s",
                            main_cls, vm_err ? vm_err : "class not found");
        act->compat.is_compat_inspector = 1;
        snprintf(act->compat.launch_stage, sizeof(act->compat.launch_stage), "Activity Instantiation");
        snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error),
                 "Could not instantiate %s: %s",
                 main_cls, (vm_err && *vm_err) ? vm_err : "unimplemented superclass or class not found");
        capture_recent_launch_logs(rt, log_before, act->compat.missing_details,
                                   sizeof(act->compat.missing_details));
#ifdef ART_COMPAT_MAX_ITEMS
        populate_compat_from_art_report(act, vm, apk, &man);
#endif
        android_runtime_log(rt, "[CompatInspector] Showing inspector for %s (%s)",
                            act->package_name, act->compat.launch_stage);
        return 0;
    }

    int oc_rc = art_vm_activity_on_create(vm, act->java_activity, NULL);
    if (oc_rc != 0) {
        /* The VM owns the object. Retire it from further lifecycle dispatch. */
        act->java_activity = NULL;
        const char *vm_err = art_vm_last_error(vm);
        android_runtime_log(rt, "[ART] onCreate error: %s", vm_err ? vm_err : "(unknown)");
        if (vm_err && *vm_err) {
            snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error), "%s", vm_err);
        }
    } else if (art_vm_activity_on_resume(vm, act->java_activity) != 0) {
        const char *vm_err = art_vm_last_error(vm);
        android_runtime_log(rt, "[ART] onResume error: %s", vm_err ? vm_err : "(unknown)");
        if (!act->compat.runtime_error[0] && vm_err && *vm_err) {
            snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error), "%s", vm_err);
        }
    }

    if (oc_rc == 0 && act->root_view) {
        canvas_rect_t vp;
        aui_activity_viewport(rt, &vp);
        aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
        afr_sync_activity_surfaces(rt, act);
        afr_pump_view_draws(rt, act);
        android_runtime_log(rt, "[ActivityMgr] %s running (DEX=%zu classes=%zu)",
                            act->package_name, art_vm_dex_count(vm), art_vm_class_count(vm));
    } else {
        /* APK loaded & ran onCreate, but attached no views (e.g. unimplemented AppCompat/Window APIs) */
        act->compat.is_compat_inspector = 1;
        snprintf(act->compat.launch_stage, sizeof(act->compat.launch_stage),
                 oc_rc != 0 ? "Activity.onCreate (API Gap)" : "Activity.onCreate (No View)");
        if (!act->compat.runtime_error[0]) {
            const char *vm_err = art_vm_last_error(vm);
            if (vm_err && *vm_err) {
                snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error), "%s", vm_err);
            } else {
                snprintf(act->compat.runtime_error, sizeof(act->compat.runtime_error),
                         "Activity.onCreate finished without attaching a native View hierarchy "
                         "(requires additional AOSP AppCompat/Window/LayoutInflater framework APIs).");
            }
        }
        capture_recent_launch_logs(rt, log_before, act->compat.missing_details,
                                   sizeof(act->compat.missing_details));
#ifdef ART_COMPAT_MAX_ITEMS
        populate_compat_from_art_report(act, vm, apk, &man);
#endif
        android_runtime_log(rt, "[CompatInspector] %s (%s, DEX=%d, classes=%zu, ABI=%s)",
                            act->package_name, act->compat.launch_stage,
                            act->compat.dex_count, act->compat.loaded_classes,
                            act->compat.abi_summary);
    }

    return 0;
#endif
}

/* =========================================================================
 * Click Dispatch, Touch Input & Keyboard Input
 * ========================================================================= */

void afr_dispatch_view_click(android_runtime_t *rt, android_view_t *v) {
    if (!rt || !v) return;
    /* Walk up to find nearest clickable view */
    android_view_t *cur = v;
    while (cur && !cur->click_listener_obj && !cur->native_on_click &&
           !cur->on_click_method[0] &&
           cur->kind != AVIEW_RADIO_BUTTON &&
           cur->kind != AVIEW_CHECK_BOX &&
           cur->kind != AVIEW_SWITCH) {
        cur = cur->parent;
    }
    if (!cur || !cur->enabled) return;

    /* Handle compound-button state transitions before dispatching listeners */
    if (cur->kind == AVIEW_RADIO_BUTTON) {
        br_view_set_checked(rt, cur, 1);
    } else if (cur->kind == AVIEW_CHECK_BOX || cur->kind == AVIEW_SWITCH) {
        cur->checked = !cur->checked;
    }

    if (cur->native_on_click) {
        cur->native_on_click(cur, cur->native_click_ud);
    }
#ifndef BB10_FRAMEWORK_STANDALONE
    android_activity_t *act = afr_top_activity(rt);
    if (act && act->vm) {
        art_object_t *view_arg = cur->click_view_obj ? cur->click_view_obj : cur->java_view_obj;
        if (cur->click_listener_obj) {
            int rc = art_vm_invoke_click_listener(act->vm, cur->click_listener_obj, view_arg);
            if (rc != 0) {
                android_runtime_log(rt, "[ART] onClick error: %s", art_vm_last_error(act->vm));
                art_vm_clear_exception(act->vm);
            }
        }
        if (cur->on_click_method[0]) {
            art_object_t *target = cur->on_click_activity_obj ? cur->on_click_activity_obj : act->java_activity;
            if (target) {
                art_value_t arg = art_val_obj(view_arg);
                art_value_t ret = art_val_void();
                int rc = art_vm_call_method(act->vm, target, cur->on_click_method,
                                            "(Landroid/view/View;)V", &arg, 1, &ret);
                if (rc != 0) {
                    android_runtime_log(rt, "[ART] xml android:onClick=%s error: %s",
                                        cur->on_click_method, art_vm_last_error(act->vm));
                    art_vm_clear_exception(act->vm);
                }
            }
        }
        if (act->root_view) {
            canvas_rect_t vp;
            aui_activity_viewport(rt, &vp);
            aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
        }
    }
#endif
}

static void unfocus_activity_edit(android_activity_t *act) {
    if (act && act->focused_view) {
        act->focused_view->focused = 0;
        act->focused_view = NULL;
    }
}

static void switch_root_tab(android_runtime_t *rt, android_screen_mode_t tab) {
    if (!rt) return;
    android_activity_t *act = afr_top_activity(rt);
    unfocus_activity_edit(act);
    if (rt->screen_mode != tab) {
        rt->prev_screen_mode = rt->screen_mode;
    }
    rt->screen_mode = tab;
    rt->standalone_app_mode = 0;
    rt->drawer_mode = ADRAWER_NONE;
    rt->actionbar_hidden = 0;
    rt->scroll_accum_dy = 0;
}

static void trigger_rescan_apks(android_runtime_t *rt) {
    if (!rt) return;
    size_t n = android_runtime_scan_apks(rt);
    char msg[64];
    snprintf(msg, sizeof(msg), "Scanned %zu Android APK(s)", n);
    afr_show_toast(rt, msg, 0);
}

static void handle_back_priority(android_runtime_t *rt) {
    if (!rt) return;
    /* Priority per BB10 spec: Restore ActionBar -> Close Drawer -> Pop Activity -> Return to Apps Home -> Scroll top */
    rt->actionbar_hidden = 0;
    rt->scroll_accum_dy = 0;

    if (rt->drawer_mode != ADRAWER_NONE) {
        rt->drawer_mode = ADRAWER_NONE;
        return;
    }
    if (rt->screen_mode == ASCREEN_ACTIVITY && rt->activity_count > 0) {
        afr_pop_activity(rt);
        return;
    }
    if (rt->screen_mode == ASCREEN_DIAGNOSTICS || rt->screen_mode == ASCREEN_DOWNLOADS) {
        switch_root_tab(rt, ASCREEN_LAUNCHER);
        return;
    }
    if (rt->launcher_scroll_y > 0) {
        rt->launcher_scroll_y = 0;
        return;
    }
    afr_show_toast(rt, "BB10 Android 7 Home (Q to exit)", 0);
}

static void handle_actionbar_slot(android_runtime_t *rt, int slot) {
    if (!rt) return;
    switch (slot) {
        case ABAR_LEFT_SLANT:
            rt->actionbar_hidden = 0;
            rt->scroll_accum_dy = 0;
            if (rt->screen_mode == ASCREEN_ACTIVITY && rt->activity_count > 0) {
                afr_pop_activity(rt);
            } else {
                rt->drawer_mode = (rt->drawer_mode == ADRAWER_LEFT) ? ADRAWER_NONE : ADRAWER_LEFT;
                android_runtime_log(rt, "[BB10/UI] Left Tab Sidebar %s",
                                    rt->drawer_mode == ADRAWER_LEFT ? "opened" : "closed");
            }
            break;
        case ABAR_RESCAN:
            rt->drawer_mode = ADRAWER_NONE;
            trigger_rescan_apks(rt);
            break;
        case ABAR_SIGNATURE:
            /* Center elevated (( N7 )) circle: return to Apps Home */
            rt->drawer_mode = ADRAWER_NONE;
            rt->actionbar_hidden = 0;
            rt->scroll_accum_dy = 0;
            if (rt->screen_mode == ASCREEN_ACTIVITY && rt->activity_count > 0) {
                /* Keep stack or return home cleanly */
                android_activity_t *act = afr_top_activity(rt);
                unfocus_activity_edit(act);
                rt->screen_mode = ASCREEN_LAUNCHER;
            } else if (rt->screen_mode != ASCREEN_LAUNCHER) {
                switch_root_tab(rt, ASCREEN_LAUNCHER);
            } else {
                rt->launcher_scroll_y = 0;
                afr_show_toast(rt, "BB10 Android 7.1.2 (API 25)", 0);
            }
            break;
        case ABAR_LOGS:
            if (rt->screen_mode == ASCREEN_DIAGNOSTICS) {
                switch_root_tab(rt, ASCREEN_LAUNCHER);
            } else {
                switch_root_tab(rt, ASCREEN_DIAGNOSTICS);
            }
            break;
        case ABAR_OVERFLOW:
            rt->actionbar_hidden = 0;
            rt->scroll_accum_dy = 0;
            rt->drawer_mode = (rt->drawer_mode == ADRAWER_RIGHT) ? ADRAWER_NONE : ADRAWER_RIGHT;
            android_runtime_log(rt, "[BB10/UI] Right ActionSet Menu %s",
                                rt->drawer_mode == ADRAWER_RIGHT ? "opened" : "closed");
            break;
        case ABAR_FLOATING_BACK:
            handle_back_priority(rt);
            break;
        default:
            break;
    }
}

static void handle_left_drawer_item(android_runtime_t *rt, int item) {
    if (!rt) return;
    if (item == 0) {
        switch_root_tab(rt, ASCREEN_LAUNCHER);
    } else if (item == 1) {
        switch_root_tab(rt, ASCREEN_DOWNLOADS);
    } else if (item == 2) {
        switch_root_tab(rt, ASCREEN_DIAGNOSTICS);
    } else {
        rt->drawer_mode = ADRAWER_NONE;
    }
}

static void handle_right_drawer_item(android_runtime_t *rt, int item) {
    if (!rt) return;
    rt->drawer_mode = ADRAWER_NONE;
    if (item == 0) {
        trigger_rescan_apks(rt);
    } else if (item == 1) {
        switch_root_tab(rt, ASCREEN_DOWNLOADS);
        trigger_rescan_apks(rt);
    } else if (item == 2) {
        switch_root_tab(rt, ASCREEN_DIAGNOSTICS);
    } else if (item == 3) {
        /* Pin to Home Screen: active Activity app, or first installed app on Launcher */
        android_activity_t *act = afr_top_activity(rt);
        if (rt->screen_mode == ASCREEN_ACTIVITY && act && act->package_name[0]) {
            (void)android_runtime_pin_package(rt, act->package_name);
        } else {
            const android_package_info_t *target = NULL;
            for (size_t i = 0; i < rt->package_count; i++) {
                if (!rt->packages[i].from_downloads) {
                    target = &rt->packages[i];
                    break;
                }
            }
            if (!target && rt->package_count > 0) {
                target = &rt->packages[0];
            }
            if (target) {
                (void)android_runtime_pin_package(rt, target->package_name);
            } else {
                afr_show_toast(rt, "No Android app available to pin", 0);
            }
        }
    } else if (item == 4 && rt->activity_count > 0) {
        afr_pop_activity(rt);
    } else if (item == 99) {
        /* Bottom-pinned destructive action in #D60000 */
        afr_clear_prefs_and_cache(rt);
    }
}

static void update_autohide_on_scroll(android_runtime_t *rt, int delta_scroll, int new_scroll_y) {
    if (!rt || rt->drawer_mode != ADRAWER_NONE) return;
    int thresh = 18 * rt->ui_scale;
    if (new_scroll_y <= 0) {
        rt->actionbar_hidden = 0;
        rt->scroll_accum_dy = 0;
        return;
    }
    if ((delta_scroll > 0 && rt->scroll_accum_dy < 0) ||
        (delta_scroll < 0 && rt->scroll_accum_dy > 0)) {
        rt->scroll_accum_dy = 0;
    }
    rt->scroll_accum_dy += delta_scroll;
    if (rt->scroll_accum_dy >= thresh && new_scroll_y > thresh) {
        rt->actionbar_hidden = 1;
        rt->scroll_accum_dy = 0;
    } else if (rt->scroll_accum_dy <= -thresh) {
        rt->actionbar_hidden = 0;
        rt->scroll_accum_dy = 0;
    }
}

static void afr_dispatch_motion_event(android_runtime_t *rt, android_activity_t *act,
                                      android_view_t *v, int action, int screen_x, int screen_y) {
#if !defined(BB10_FRAMEWORK_STANDALONE) && defined(ART_BRIDGE_HAS_CANVAS_V2)
    if (!rt || !act || !act->vm || !v) return;
    art_object_t *jview = v->touch_view_obj ? v->touch_view_obj : v->java_view_obj;
    if (!jview && !v->touch_listener_obj) return;
    float lx = (float)(screen_x - v->x);
    float ly = (float)(screen_y - v->y);
    int64_t time_ms = (int64_t)rt->frame * 16;
    (void)art_vm_dispatch_touch(act->vm, jview, v->touch_listener_obj, action, lx, ly, time_ms);
    art_vm_clear_exception(act->vm);
#else
    (void)rt; (void)act; (void)v; (void)action; (void)screen_x; (void)screen_y;
#endif
}

static int qnx_sym_to_android_keycode(int sym, int *out_unicode) {
    int uni = 0;
    if (sym >= 'a' && sym <= 'z') {
        uni = sym;
        if (out_unicode) *out_unicode = uni;
        return 29 + (sym - 'a'); /* KEYCODE_A..Z */
    }
    if (sym >= 'A' && sym <= 'Z') {
        uni = sym;
        if (out_unicode) *out_unicode = uni;
        return 29 + (sym - 'A');
    }
    if (sym >= '0' && sym <= '9') {
        uni = sym;
        if (out_unicode) *out_unicode = uni;
        return 7 + (sym - '0'); /* KEYCODE_0..9 */
    }
    if (sym == '\r' || sym == '\n' || sym == 0xF00D || sym == 0xFF0D) {
        if (out_unicode) *out_unicode = '\n';
        return 66; /* KEYCODE_ENTER */
    }
    if (sym == 0x08 || sym == 0x7F || sym == 0xF008 || sym == 0xFF08) {
        if (out_unicode) *out_unicode = 0;
        return 67; /* KEYCODE_DEL */
    }
    if (sym == ' ') {
        if (out_unicode) *out_unicode = ' ';
        return 62; /* KEYCODE_SPACE */
    }
    if (sym == '.') { if (out_unicode) *out_unicode = '.'; return 56; }
    if (sym == ',') { if (out_unicode) *out_unicode = ','; return 55; }
    if (sym == '@') { if (out_unicode) *out_unicode = '@'; return 77; }
    if (sym == '-') { if (out_unicode) *out_unicode = '-'; return 69; }
    if (sym == '/') { if (out_unicode) *out_unicode = '/'; return 76; }
    if (sym == 0xF051 || sym == 0xFF51) { if (out_unicode) *out_unicode = 0; return 21; /* DPAD_LEFT */ }
    if (sym == 0xF052 || sym == 0xFF52) { if (out_unicode) *out_unicode = 0; return 19; /* DPAD_UP */ }
    if (sym == 0xF053 || sym == 0xFF53) { if (out_unicode) *out_unicode = 0; return 22; /* DPAD_RIGHT */ }
    if (sym == 0xF054 || sym == 0xFF54) { if (out_unicode) *out_unicode = 0; return 20; /* DPAD_DOWN */ }
    if (sym >= 0x20 && sym <= 0x7E) {
        if (out_unicode) *out_unicode = sym;
        return 0;
    }
    if (out_unicode) *out_unicode = 0;
    return 0;
}

static int normalize_touch_type(int type) {
    if (type == 100) return ANDROID_TOUCH_DOWN;
    if (type == 101) return ANDROID_TOUCH_MOVE;
    if (type == 102) return ANDROID_TOUCH_UP;
    return type;
}

void android_runtime_on_touch(android_runtime_t *rt, int raw_type, int x, int y) {
    if (!rt) return;
    int type = normalize_touch_type(raw_type);
    int drag_thresh = 10 * rt->ui_scale;

    if (type == ANDROID_TOUCH_DOWN) {
        rt->touch_down = 1;
        rt->touch_start_x = x;
        rt->touch_start_y = y;
        rt->touch_last_x = x;
        rt->touch_last_y = y;
        rt->touch_dragged = 0;
        rt->drawer_pressed_item = -1;

        /* Active drawers capture all touches above underlying content */
        if (rt->drawer_mode == ADRAWER_LEFT) {
            rt->drawer_pressed_item = aui_left_drawer_hit(rt, x, y);
            return;
        }
        if (rt->drawer_mode == ADRAWER_RIGHT) {
            rt->drawer_pressed_item = aui_right_drawer_hit(rt, x, y);
            return;
        }

        int slot = aui_actionbar_hit(rt, x, y);
        rt->nav_pressed_idx = slot;
        if (slot >= 0) return;

        if (rt->screen_mode == ASCREEN_LAUNCHER) {
            rt->launcher_pressed_pin_card = aui_launcher_hit_pin(rt, x, y);
            rt->launcher_pressed_card = (rt->launcher_pressed_pin_card >= 0)
                                        ? -1 : aui_launcher_hit_card(rt, x, y);
        } else if (rt->screen_mode == ASCREEN_DOWNLOADS) {
            rt->launcher_pressed_pin_card = aui_downloads_hit_pin(rt, x, y);
            rt->launcher_pressed_card = (rt->launcher_pressed_pin_card >= 0)
                                        ? -1 : aui_downloads_hit_row(rt, x, y);
        } else if (rt->screen_mode == ASCREEN_ACTIVITY) {
            android_activity_t *act = afr_top_activity(rt);
            if (act && !act->compat.is_compat_inspector && act->root_view) {
                canvas_rect_t vp;
                aui_activity_viewport(rt, &vp);
                aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
                android_view_t *hit = aview_hit_test(act->root_view, x, y);
                act->touch_target_view = hit;
                if (hit && (hit->kind == AVIEW_BUTTON || hit->kind == AVIEW_RADIO_BUTTON ||
                            hit->kind == AVIEW_CHECK_BOX || hit->kind == AVIEW_SWITCH ||
                            hit->click_listener_obj || hit->native_on_click ||
                            hit->on_click_method[0])) {
                    hit->pressed = 1;
                    act->pressed_view = hit;
                }
                if (hit && (hit->kind == AVIEW_SURFACE_VIEW || hit->touch_listener_obj ||
                            hit->java_view_obj)) {
                    afr_dispatch_motion_event(rt, act, hit, 0 /* ACTION_DOWN */, x, y);
                }
            }
        }
    } else if (type == ANDROID_TOUCH_MOVE) {
        if (!rt->touch_down) return;
        int dx = x - rt->touch_start_x;
        int dy = y - rt->touch_start_y;
        int step_y = y - rt->touch_last_y;
        rt->touch_last_x = x;
        rt->touch_last_y = y;

        if (rt->drawer_mode != ADRAWER_NONE) return;

        /* SurfaceView / custom OnTouchListener owns raw touch stream (including drags) */
        if (rt->screen_mode == ASCREEN_ACTIVITY) {
            android_activity_t *act = afr_top_activity(rt);
            if (act && act->touch_target_view &&
                (act->touch_target_view->kind == AVIEW_SURFACE_VIEW ||
                 act->touch_target_view->touch_listener_obj)) {
                afr_dispatch_motion_event(rt, act, act->touch_target_view, 2 /* ACTION_MOVE */, x, y);
                return;
            }
        }

        if (abs(dx) > drag_thresh || abs(dy) > drag_thresh) {
            rt->touch_dragged = 1;
            rt->launcher_pressed_card = -1;
            rt->launcher_pressed_pin_card = -1;
            rt->nav_pressed_idx = ABAR_NONE;
            android_activity_t *act = afr_top_activity(rt);
            if (act && act->pressed_view) {
                act->pressed_view->pressed = 0;
                act->pressed_view = NULL;
            }
        }

        if (rt->touch_dragged) {
            int delta_scroll = -step_y; /* positive when scrolling down content */
            if (rt->screen_mode == ASCREEN_LAUNCHER) {
                int max_scroll = aui_launcher_max_scroll(rt);
                rt->launcher_scroll_y += delta_scroll;
                if (rt->launcher_scroll_y < 0) rt->launcher_scroll_y = 0;
                if (rt->launcher_scroll_y > max_scroll) rt->launcher_scroll_y = max_scroll;
                update_autohide_on_scroll(rt, delta_scroll, rt->launcher_scroll_y);
            } else if (rt->screen_mode == ASCREEN_DOWNLOADS) {
                int max_scroll = aui_downloads_max_scroll(rt);
                rt->downloads_scroll_y += delta_scroll;
                if (rt->downloads_scroll_y < 0) rt->downloads_scroll_y = 0;
                if (rt->downloads_scroll_y > max_scroll) rt->downloads_scroll_y = max_scroll;
                update_autohide_on_scroll(rt, delta_scroll, rt->downloads_scroll_y);
            } else if (rt->screen_mode == ASCREEN_DIAGNOSTICS) {
                int max_scroll = aui_diag_max_scroll(rt);
                rt->diag_scroll_y += delta_scroll;
                if (rt->diag_scroll_y < 0) rt->diag_scroll_y = 0;
                if (rt->diag_scroll_y > max_scroll) rt->diag_scroll_y = max_scroll;
                update_autohide_on_scroll(rt, delta_scroll, rt->diag_scroll_y);
            } else if (rt->screen_mode == ASCREEN_ACTIVITY) {
                android_activity_t *act = afr_top_activity(rt);
                if (act && act->compat.is_compat_inspector) {
                    int max_scroll = aui_compat_max_scroll(rt);
                    act->compat.scroll_y += delta_scroll;
                    if (act->compat.scroll_y < 0) act->compat.scroll_y = 0;
                    if (act->compat.scroll_y > max_scroll) act->compat.scroll_y = max_scroll;
                    update_autohide_on_scroll(rt, delta_scroll, act->compat.scroll_y);
                } else if (act && act->root_view) {
                    android_view_t *hit = aview_hit_test(act->root_view, x, y);
                    android_view_t *sc = aview_find_scroll_ancestor(hit ? hit : act->root_view);
                    if (sc) {
                        sc->scroll_y += delta_scroll;
                        int max_sc = sc->content_h - sc->h;
                        if (max_sc < 0) max_sc = 0;
                        if (sc->scroll_y < 0) sc->scroll_y = 0;
                        if (sc->scroll_y > max_sc) sc->scroll_y = max_sc;
                        update_autohide_on_scroll(rt, delta_scroll, sc->scroll_y);
                    }
                }
            }
        }
    } else if (type == ANDROID_TOUCH_UP) {
        int was_drag = rt->touch_dragged;
        int pressed_nav = rt->nav_pressed_idx;
        int pressed_card = rt->launcher_pressed_card;
        int pressed_pin = rt->launcher_pressed_pin_card;
        int pressed_drawer = rt->drawer_pressed_item;

        rt->touch_down = 0;
        rt->touch_dragged = 0;
        rt->nav_pressed_idx = ABAR_NONE;
        rt->launcher_pressed_card = -1;
        rt->launcher_pressed_pin_card = -1;
        rt->drawer_pressed_item = -1;

        android_activity_t *act = afr_top_activity(rt);
        android_view_t *touch_tgt = act ? act->touch_target_view : NULL;
        if (act) act->touch_target_view = NULL;
        if (act && act->pressed_view) {
            act->pressed_view->pressed = 0;
            act->pressed_view = NULL;
        }

        if (rt->screen_mode == ASCREEN_ACTIVITY && act && touch_tgt &&
            (touch_tgt->kind == AVIEW_SURFACE_VIEW || touch_tgt->touch_listener_obj ||
             touch_tgt->java_view_obj)) {
            afr_dispatch_motion_event(rt, act, touch_tgt, 1 /* ACTION_UP */, x, y);
        }

        if (was_drag) return;

        /* Handle Drawer taps or scrim dismissal */
        if (rt->drawer_mode == ADRAWER_LEFT) {
            int hit = aui_left_drawer_hit(rt, x, y);
            if (hit >= 0 && (pressed_drawer < 0 || pressed_drawer == hit)) {
                handle_left_drawer_item(rt, hit);
            } else if (hit == -2) {
                /* Scrim tap dismisses drawer */
                rt->drawer_mode = ADRAWER_NONE;
            }
            return;
        }
        if (rt->drawer_mode == ADRAWER_RIGHT) {
            int hit = aui_right_drawer_hit(rt, x, y);
            if (hit >= 0 && (pressed_drawer < 0 || pressed_drawer == hit)) {
                handle_right_drawer_item(rt, hit);
            } else if (hit == -2) {
                rt->drawer_mode = ADRAWER_NONE;
            }
            return;
        }

        /* Bottom BB10 ActionBar (or FloatingBackBtn when auto-hidden) */
        int slot = aui_actionbar_hit(rt, x, y);
        if (slot >= 0 && (pressed_nav == slot || pressed_nav < 0)) {
            handle_actionbar_slot(rt, slot);
            return;
        }

        if (rt->screen_mode == ASCREEN_LAUNCHER) {
            int pin_card = aui_launcher_hit_pin(rt, x, y);
            if (pin_card >= 0 && (size_t)pin_card < rt->package_count &&
                (pressed_pin < 0 || pressed_pin == pin_card)) {
                (void)android_runtime_pin_package(rt, rt->packages[pin_card].package_name);
            } else {
                int card = aui_launcher_hit_card(rt, x, y);
                if (card >= 0 && (size_t)card < rt->package_count &&
                    (pressed_card < 0 || pressed_card == card)) {
                    rt->standalone_app_mode = 0;
                    if (rt->packages[card].from_downloads) {
                        (void)android_runtime_install_apk(rt, rt->packages[card].apk_path, 1);
                    } else {
                        (void)android_runtime_launch_apk(rt, rt->packages[card].apk_path);
                    }
                }
            }
        } else if (rt->screen_mode == ASCREEN_DOWNLOADS) {
            int pin_row = aui_downloads_hit_pin(rt, x, y);
            if (pin_row >= 0 && (size_t)pin_row < rt->package_count &&
                (pressed_pin < 0 || pressed_pin == pin_row)) {
                (void)android_runtime_pin_package(rt, rt->packages[pin_row].package_name);
            } else {
                int row = aui_downloads_hit_row(rt, x, y);
                if (row >= 0 && (size_t)row < rt->package_count &&
                    (pressed_card < 0 || pressed_card == row)) {
                    rt->standalone_app_mode = 0;
                    if (rt->packages[row].from_downloads) {
                        (void)android_runtime_install_apk(rt, rt->packages[row].apk_path, 1);
                    } else {
                        (void)android_runtime_launch_apk(rt, rt->packages[row].apk_path);
                    }
                }
            }
        } else if (rt->screen_mode == ASCREEN_ACTIVITY && act) {
            if (!act->compat.is_compat_inspector && act->root_view) {
                canvas_rect_t vp;
                aui_activity_viewport(rt, &vp);
                aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
                android_view_t *hit = aview_hit_test(act->root_view, x, y);
                if (hit && hit->kind == AVIEW_EDIT_TEXT) {
                    if (act->focused_view && act->focused_view != hit) {
                        act->focused_view->focused = 0;
                    }
                    act->focused_view = hit;
                    hit->focused = 1;
                } else {
                    unfocus_activity_edit(act);
                }
                if (hit) {
                    afr_dispatch_view_click(rt, hit);
                }
            }
        }
    }
}

int android_runtime_on_key(android_runtime_t *rt, int flags, int sym) {
    if (!rt) return 0;
    int is_down = (flags & ANDROID_KEY_FLAG_DOWN) != 0;

    /* Escape closes open drawer, unfocuses EditText, or acts as BB10 Back */
    if (is_down && (sym == 0x1B || sym == 0xF01B || sym == 0xFF1B)) {
        if (rt->drawer_mode != ADRAWER_NONE) {
            rt->drawer_mode = ADRAWER_NONE;
            return 1;
        }
        android_activity_t *act = afr_top_activity(rt);
        if (rt->screen_mode == ASCREEN_ACTIVITY && act && act->focused_view) {
            unfocus_activity_edit(act);
            return 1;
        }
        if (rt->standalone_app_mode && rt->screen_mode == ASCREEN_ACTIVITY) {
            if (rt->activity_count > 1) {
                afr_pop_activity(rt);
            } else {
                afr_pop_activity(rt);
                rt->wants_exit = 1;
            }
            return 1;
        }
        if (rt->screen_mode != ASCREEN_LAUNCHER) {
            handle_back_priority(rt);
            return 1;
        }
        return 0;
    }

    if (rt->screen_mode == ASCREEN_ACTIVITY && rt->drawer_mode == ADRAWER_NONE) {
        android_activity_t *act = afr_top_activity(rt);
        if (act && act->focused_view && act->focused_view->kind == AVIEW_EDIT_TEXT) {
            char prev_text[ANDROID_VIEW_TEXT_CAP];
            snprintf(prev_text, sizeof(prev_text), "%s", act->focused_view->text);
            int rc = aview_handle_key(act->focused_view, flags, sym);
#ifndef BB10_FRAMEWORK_STANDALONE
            if (rc > 0 && strcmp(prev_text, act->focused_view->text) != 0 &&
                act->vm && act->focused_view->text_watcher_obj) {
                art_object_t *str_obj = art_vm_new_string(act->vm, act->focused_view->text);
                int32_t new_len = (int32_t)strlen(act->focused_view->text);
                art_value_t otc_args[4] = {
                    art_val_obj(str_obj),
                    art_val_int(0),
                    art_val_int((int32_t)strlen(prev_text)),
                    art_val_int(new_len)
                };
                art_value_t ret = art_val_void();
                (void)art_vm_call_method(act->vm, act->focused_view->text_watcher_obj,
                                         "onTextChanged", "(Ljava/lang/CharSequence;III)V",
                                         otc_args, 4, &ret);
                art_vm_clear_exception(act->vm);
                art_value_t atc_arg = art_val_obj(str_obj);
                (void)art_vm_call_method(act->vm, act->focused_view->text_watcher_obj,
                                         "afterTextChanged", "(Landroid/text/Editable;)V",
                                         &atc_arg, 1, &ret);
                art_vm_clear_exception(act->vm);
                if (act->root_view) {
                    canvas_rect_t vp;
                    aui_activity_viewport(rt, &vp);
                    aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
                }
            }
#endif
            if (rc == 2) {
                afr_dispatch_view_click(rt, act->focused_view);
                return 1;
            }
            if (rc > 0) return 1;
        }
#if !defined(BB10_FRAMEWORK_STANDALONE) && defined(ART_BRIDGE_HAS_CANVAS_V2)
        if (act && act->vm && !act->compat.is_compat_inspector) {
            int unicode = 0;
            int keycode = qnx_sym_to_android_keycode(sym, &unicode);
            if (keycode > 0 || unicode > 0) {
                int action = is_down ? 0 /* ACTION_DOWN */ : 1 /* ACTION_UP */;
                android_view_t *target_v = act->focused_view ? act->focused_view : act->root_view;
                art_object_t *view_obj = NULL;
                art_object_t *key_lst = NULL;
                if (target_v) {
                    view_obj = target_v->key_view_obj ? target_v->key_view_obj : target_v->java_view_obj;
                    key_lst = target_v->key_listener_obj;
                }
                int handled = art_vm_dispatch_key(act->vm, act->java_activity, view_obj, key_lst,
                                                  action, keycode, unicode);
                art_vm_clear_exception(act->vm);
                if (handled > 0) return 1;
            }
        }
#else
        (void)qnx_sym_to_android_keycode;
#endif
    }
    return 0;
}

/* =========================================================================
 * Runtime Lifecycle & Render Loop
 * ========================================================================= */

android_runtime_t *android_runtime_create(int width, int height,
                                          const android_runtime_config_t *cfg) {
    if (width <= 0) width = 720;
    if (height <= 0) height = 720;

    android_runtime_t *rt = (android_runtime_t *)calloc(1, sizeof(*rt));
    if (!rt) return NULL;

    rt->width = width;
    rt->height = height;
    rt->ui_scale = (width >= 1200) ? 2 : 1;
    rt->launcher_pressed_card = -1;
    rt->launcher_pressed_pin_card = -1;
    rt->nav_pressed_idx = ABAR_NONE;
    rt->drawer_pressed_item = -1;
    rt->screen_mode = ASCREEN_LAUNCHER;
    rt->prev_screen_mode = ASCREEN_LAUNCHER;
    rt->drawer_mode = ADRAWER_NONE;

    snprintf(rt->prefs.prefs_dir, sizeof(rt->prefs.prefs_dir), "data/prefs");
    snprintf(rt->native_cache_dir, sizeof(rt->native_cache_dir), "data/native_cache");
    snprintf(rt->files_dir, sizeof(rt->files_dir), "data/files");
    snprintf(rt->installed_dir, sizeof(rt->installed_dir), "data/installed");
    snprintf(rt->installed_registry_path, sizeof(rt->installed_registry_path), "data/installed_apps.ini");
    rt->icons_dir[0] = '\0';

    if (cfg) {
        rt->headless = cfg->headless;
        rt->diag_m2a_ok = cfg->m2a_ok;
        rt->diag_m2b_ok = cfg->m2b_ok;
        rt->diag_shim_count = cfg->shim_count;
        if (cfg->m2a_detail) {
            snprintf(rt->diag_m2a_detail, sizeof(rt->diag_m2a_detail), "%s", cfg->m2a_detail);
        }
        if (cfg->prefs_dir && cfg->prefs_dir[0]) {
            snprintf(rt->prefs.prefs_dir, sizeof(rt->prefs.prefs_dir), "%s", cfg->prefs_dir);
        }
        if (cfg->native_cache_dir && cfg->native_cache_dir[0]) {
            snprintf(rt->native_cache_dir, sizeof(rt->native_cache_dir), "%s", cfg->native_cache_dir);
        }
        if (cfg->installed_dir && cfg->installed_dir[0]) {
            snprintf(rt->installed_dir, sizeof(rt->installed_dir), "%s", cfg->installed_dir);
            snprintf(rt->installed_registry_path, sizeof(rt->installed_registry_path),
                     "%s/installed_apps.ini", rt->installed_dir);
        }
        if (cfg->icons_dir && cfg->icons_dir[0]) {
            snprintf(rt->icons_dir, sizeof(rt->icons_dir), "%s", cfg->icons_dir);
        }
        rt->log_fn = cfg->log_fn;
        rt->log_user_data = cfg->log_user_data;
        rt->pin_to_homescreen = cfg->pin_to_homescreen;
        rt->pin_user_data = cfg->pin_user_data;
        size_t n = cfg->extra_apk_dir_count < 4u ? cfg->extra_apk_dir_count : 4u;
        for (size_t i = 0; i < n; i++) {
            if (cfg->extra_apk_dirs[i]) {
                snprintf(rt->extra_apk_dirs[rt->extra_apk_dir_count],
                         sizeof(rt->extra_apk_dirs[0]), "%s", cfg->extra_apk_dirs[i]);
                rt->extra_apk_dir_count++;
            }
        }
    }

    if (canvas_init(&rt->canvas, width, height) != 0) {
        free(rt);
        return NULL;
    }

    if (!rt->headless) {
        if (gl_presenter_init(&rt->presenter, width, height) != 0) {
            android_runtime_log(rt, "[GL] gl_presenter_init warning: %s", rt->presenter.error);
        }
    }

    afr_init_art_bridge(rt);
    android_runtime_log(rt, "[Framework] BB10 Cascades Android 7.1.2 (API 25) ready (%dx%d scale=%dx)",
                        width, height, rt->ui_scale);

    size_t count = android_runtime_scan_apks(rt);
    rt->loading_frames = 0; /* Ready immediately on initial boot */
    android_runtime_log(rt, "[PkgMgr] Catalog ready: %zu APK(s) discovered", count);
    return rt;
}

int android_runtime_resize(android_runtime_t *rt, int width, int height) {
    if (!rt || width <= 0 || height <= 0) return -1;
    if (canvas_resize(&rt->canvas, width, height) != 0) return -1;
    rt->width = width;
    rt->height = height;
    rt->ui_scale = (width >= 1200) ? 2 : 1;
    android_activity_t *act = afr_top_activity(rt);
    if (act && !act->compat.is_compat_inspector && act->root_view) {
        canvas_rect_t vp;
        aui_activity_viewport(rt, &vp);
        aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
        afr_sync_activity_surfaces(rt, act);
    }
    return 0;
}

void android_runtime_tick_and_render(android_runtime_t *rt) {
    if (!rt) return;

    (void)afr_looper_pump(&rt->looper, (uint64_t)rt->frame);

    if (rt->screen_mode == ASCREEN_ACTIVITY) {
        android_activity_t *act = afr_top_activity(rt);
        if (act && !act->compat.is_compat_inspector && act->root_view) {
            canvas_rect_t vp;
            aui_activity_viewport(rt, &vp);
            aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
            afr_sync_activity_surfaces(rt, act);
#if !defined(BB10_FRAMEWORK_STANDALONE) && defined(ART_BRIDGE_HAS_CANVAS_V2)
            if (act->vm) {
                int ticked = art_vm_tick(act->vm);
                art_vm_clear_exception(act->vm);
                if (getenv("ART_TRACE_EXC") && rt->frame <= 20) {
                    fprintf(stderr, "[ART_FRAME] f=%u ticked=%d\n", rt->frame, ticked);
                }
                aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
                afr_sync_activity_surfaces(rt, act);
            }
#endif
            afr_pump_view_draws(rt, act);
        }
    }

    if (rt->toast.active && rt->frame >= rt->toast.expire_frame) {
        rt->toast.active = 0;
    }
    if (rt->loading_frames > 0) {
        rt->loading_frames--;
    }

    aui_render_frame(rt);

    if (getenv("ART_TRACE_EXC") && (rt->frame == 5 || rt->frame == 15) && rt->canvas.pixels) {
        size_t n = (size_t)rt->canvas.width * (size_t)rt->canvas.height;
        const uint8_t *px = rt->canvas.pixels;
        size_t nb = 0;
        for (size_t k = 0; k < n; k++) {
            if (px[k * 4 + 0] || px[k * 4 + 1] || px[k * 4 + 2]) nb++;
        }
        uint8_t cr = 0, cg = 0, cb = 0, ca = 0;
        if (rt->canvas.width > 0 && rt->canvas.height > 0) {
            size_t mk = ((size_t)(rt->canvas.height / 2) * (size_t)rt->canvas.width) +
                        (size_t)(rt->canvas.width / 2);
            cr = px[mk * 4 + 0]; cg = px[mk * 4 + 1]; cb = px[mk * 4 + 2]; ca = px[mk * 4 + 3];
        }
        fprintf(stderr, "[ART_CANVAS] f=%u %dx%d nb=%zu mid=(%u,%u,%u,%u)\n",
                rt->frame, rt->canvas.width, rt->canvas.height, nb, cr, cg, cb, ca);
        if (rt->frame == 15) {
            FILE *pf = fopen("data/frame_dump.ppm", "wb");
            if (pf) {
                fprintf(pf, "P6\n%d %d\n255\n", rt->canvas.width, rt->canvas.height);
                for (size_t k = 0; k < n; k++) {
                    fputc(px[k * 4 + 0], pf);
                    fputc(px[k * 4 + 1], pf);
                    fputc(px[k * 4 + 2], pf);
                }
                fclose(pf);
            }
        }
    }

    if (!rt->headless && rt->presenter.initialized) {
        (void)gl_presenter_present(&rt->presenter, &rt->canvas);
    }

    rt->frame++;
}

void android_runtime_destroy(android_runtime_t *rt) {
    if (!rt) return;
    while (rt->activity_count > 0) {
        afr_pop_activity(rt);
    }
    if (!rt->headless) {
        gl_presenter_destroy(&rt->presenter);
    }
    canvas_destroy(&rt->canvas);
    free(rt);
}

/* =========================================================================
 * State Query Helpers
 * ========================================================================= */

void android_runtime_on_swipe_down(android_runtime_t *rt) {
    if (!rt) return;
    if (rt->screen_mode == ASCREEN_ACTIVITY) {
        rt->drawer_mode = (rt->drawer_mode == ADRAWER_RIGHT) ? ADRAWER_NONE : ADRAWER_RIGHT;
        android_runtime_log(rt, "[BB10/UI] Top-bezel swipe -> ActionSet %s",
                            rt->drawer_mode == ADRAWER_RIGHT ? "opened" : "closed");
    }
}

int android_runtime_is_standalone_mode(const android_runtime_t *rt) {
    return (rt && rt->standalone_app_mode) ? 1 : 0;
}

int android_runtime_is_text_input_active(const android_runtime_t *rt) {
    if (!rt || rt->screen_mode != ASCREEN_ACTIVITY || rt->activity_count == 0) return 0;
    const android_activity_t *act = &rt->activities[rt->activity_count - 1u];
    return (act->focused_view && act->focused_view->kind == AVIEW_EDIT_TEXT) ? 1 : 0;
}

int android_runtime_wants_exit(const android_runtime_t *rt) {
    return rt ? rt->wants_exit : 0;
}

size_t android_runtime_apk_count(const android_runtime_t *rt) {
    return rt ? rt->package_count : 0;
}

size_t android_runtime_activity_depth(const android_runtime_t *rt) {
    return rt ? rt->activity_count : 0;
}

const canvas_t *android_runtime_get_canvas(const android_runtime_t *rt) {
    return rt ? &rt->canvas : NULL;
}

int android_runtime_get_app_card_center(const android_runtime_t *rt,
                                        size_t index,
                                        int *out_x,
                                        int *out_y) {
    if (!rt || index >= rt->package_count) return -1;
    canvas_rect_t r;
    if (aui_launcher_card_rect(rt, index, &r) != 0) return -1;
    if (out_x) *out_x = r.x + r.w / 2;
    if (out_y) *out_y = r.y + r.h / 2;
    return 0;
}

int android_runtime_get_app_pin_center(const android_runtime_t *rt,
                                       size_t index,
                                       int *out_x,
                                       int *out_y) {
    if (!rt || index >= rt->package_count) return -1;
    canvas_rect_t r;
    if (aui_launcher_pin_rect(rt, index, &r) != 0) return -1;
    if (out_x) *out_x = r.x + r.w / 2;
    if (out_y) *out_y = r.y + r.h / 2;
    return 0;
}
