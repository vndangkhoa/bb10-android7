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

static uint32_t accent_color_for_package(const char *pkg) {
    static const uint32_t k_palette[6] = {
        0xFF00897Bu, /* Material Teal 600 */
        0xFF1E88E5u, /* Material Blue 600 */
        0xFF3949ABu, /* Material Indigo 600 */
        0xFFF4511Eu, /* Material Deep Orange 600 */
        0xFF8E24AAu, /* Material Purple 600 */
        0xFF43A047u  /* Material Green 600 */
    };
    if (!pkg || !*pkg) return k_palette[0];
    if (strcmp(pkg, "com.bb10.android7.demo") == 0) return k_palette[0];
    if (strcmp(pkg, "com.bb10.android7.notes") == 0) return k_palette[1];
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
    if (!store || !key) return;
    prefs_load(store, pkg);
    const char *v = val ? val : "";
    for (size_t i = 0; i < store->count; i++) {
        if (strcmp(store->entries[i].key, key) == 0) {
            snprintf(store->entries[i].value, sizeof(store->entries[0].value), "%s", v);
            prefs_save(store);
            return;
        }
    }
    if (store->count < ANDROID_MAX_PREF_ENTRIES) {
        snprintf(store->entries[store->count].key, sizeof(store->entries[0].key), "%s", key);
        snprintf(store->entries[store->count].value, sizeof(store->entries[0].value), "%s", v);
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

static void activity_track_view(android_activity_t *act, android_view_t *v) {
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

static void activity_cleanup(android_activity_t *act) {
    if (!act) return;
#ifndef BB10_FRAMEWORK_STANDALONE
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
    return act;
}

void afr_pop_activity(android_runtime_t *rt) {
    if (!rt || rt->activity_count == 0) return;
    android_activity_t *top = &rt->activities[rt->activity_count - 1u];
    android_runtime_log(rt, "[ActivityMgr] Closing %s", top->package_name);
    activity_cleanup(top);
    rt->activity_count--;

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
    (void)ud;
    aview_add_child((android_view_t *)parent_peer, (android_view_t *)child_peer);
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
    aview_set_hint((android_view_t *)view_peer, hint);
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
}

/* =========================================================================
 * PackageManager: Directory Scanner & Deterministic Catalog
 * ========================================================================= */

static int pkg_priority(const char *pkg) {
    if (!pkg) return 100;
    if (strcmp(pkg, "com.bb10.android7.demo") == 0) return 0;
    if (strcmp(pkg, "com.bb10.android7.notes") == 0) return 1;
    return 10;
}

static int compare_packages(const void *a, const void *b) {
    const android_package_info_t *pa = (const android_package_info_t *)a;
    const android_package_info_t *pb = (const android_package_info_t *)b;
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

static void scan_apk_directory(android_runtime_t *rt, const char *dir_path) {
    if (!rt || !dir_path || !*dir_path) return;
    DIR *dir = opendir(dir_path);
    if (!dir) return;

    struct dirent *ent = NULL;
    while ((ent = readdir(dir)) != NULL && rt->package_count < ANDROID_MAX_PACKAGES) {
        if (ent->d_name[0] == '.') continue;
        if (!ends_with_ci(ent->d_name, ".apk")) continue;

        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, ent->d_name);

        apk_manifest_t man;
        memset(&man, 0, sizeof(man));
        char err[256] = {0};

#ifndef BB10_FRAMEWORK_STANDALONE
        if (apk_inspect_file(full_path, &man, err, sizeof(err)) != 0) {
            android_runtime_log(rt, "[PkgMgr] Skipped %s (%s)", ent->d_name, err);
            continue;
        }
#else
        (void)err;
        snprintf(man.package_name, sizeof(man.package_name), "apk.%s", ent->d_name);
        snprintf(man.app_label, sizeof(man.app_label), "%s", ent->d_name);
        man.target_sdk_version = 25;
        man.min_sdk_version = 24;
#endif
        const char *pkg_id = man.package_name[0] ? man.package_name : ent->d_name;
        if (catalog_has_package(rt, pkg_id)) continue;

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
        info->accent_color = accent_color_for_package(info->package_name);

        android_runtime_log(rt, "[PkgMgr] Found %s (%s, API %d)",
                            info->label, info->package_name, info->target_sdk);
    }
    closedir(dir);
}

size_t android_runtime_scan_apks(android_runtime_t *rt) {
    if (!rt) return 0;
    rt->package_count = 0;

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
 * Launching Real Android 7.1.2 APKs via APK Reader + ART VM
 * ========================================================================= */

int android_runtime_launch_apk(android_runtime_t *rt, const char *apk_path) {
    if (!rt || !apk_path || !*apk_path) return -1;
    if (rt->activity_count >= ANDROID_MAX_ACTIVITIES) {
        afr_show_toast(rt, "Activity stack full", 0);
        return -2;
    }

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

    art_vm_t *vm = art_vm_create();
    if (!vm) {
        apk_close(apk);
        afr_show_toast(rt, "Failed to create ART VM", 0);
        return -5;
    }
    art_vm_set_bridge(vm, &rt->art_bridge);

    char pkg_safe[160];
    sanitize_filename(man.package_name[0] ? man.package_name : "app", pkg_safe, sizeof(pkg_safe));
    char cache_dir[512];
    snprintf(cache_dir, sizeof(cache_dir), "%s/%s",
             rt->native_cache_dir[0] ? rt->native_cache_dir : "data/native_cache",
             pkg_safe);
    ensure_dir_recursive(cache_dir);

    if (art_vm_load_apk(vm, apk, cache_dir, err, sizeof(err)) != 0) {
        android_runtime_log(rt, "[ART] Load failed for %s: %s", man.package_name, err);
        art_vm_destroy(vm);
        apk_close(apk);
        afr_show_toast(rt, "DEX load failed", 0);
        return -6;
    }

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
    act->vm = vm;
    snprintf(act->apk_path, sizeof(act->apk_path), "%s", apk_path);
    snprintf(act->package_name, sizeof(act->package_name), "%s", man.package_name);
    snprintf(act->class_name, sizeof(act->class_name), "%s", man.main_activity);
    snprintf(act->title, sizeof(act->title), "%.127s",
             man.app_label[0] ? man.app_label : man.package_name);

    rt->screen_mode = ASCREEN_ACTIVITY;

    const char *main_cls = man.main_activity;
    if (!main_cls[0] && man.activity_count > 0) {
        main_cls = man.activities[0].name;
    }

    android_runtime_log(rt, "[ActivityMgr] Launching %s (%s)", act->title, main_cls);

    act->java_activity = art_vm_create_activity(vm, main_cls);
    if (!act->java_activity) {
        android_runtime_log(rt, "[ART] Failed to create Activity %s: %s",
                            main_cls, art_vm_last_error(vm));
        afr_pop_activity(rt);
        afr_show_toast(rt, "Activity class not found", 0);
        return -7;
    }

    if (art_vm_activity_on_create(vm, act->java_activity, NULL) != 0) {
        android_runtime_log(rt, "[ART] onCreate error: %s", art_vm_last_error(vm));
    }
    if (art_vm_activity_on_resume(vm, act->java_activity) != 0) {
        android_runtime_log(rt, "[ART] onResume error: %s", art_vm_last_error(vm));
    }

    if (act->root_view) {
        canvas_rect_t vp;
        aui_activity_viewport(rt, &vp);
        aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
    }

    android_runtime_log(rt, "[ActivityMgr] %s running (DEX=%zu classes=%zu)",
                        act->package_name, art_vm_dex_count(vm), art_vm_class_count(vm));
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
    while (cur && !cur->click_listener_obj && !cur->native_on_click) {
        cur = cur->parent;
    }
    if (!cur) return;

    if (cur->native_on_click) {
        cur->native_on_click(cur, cur->native_click_ud);
    }
#ifndef BB10_FRAMEWORK_STANDALONE
    android_activity_t *act = afr_top_activity(rt);
    if (act && act->vm && cur->click_listener_obj) {
        int rc = art_vm_invoke_click_listener(act->vm, cur->click_listener_obj,
                                              cur->click_view_obj ? cur->click_view_obj : cur->java_view_obj);
        if (rc != 0) {
            android_runtime_log(rt, "[ART] onClick error: %s", art_vm_last_error(act->vm));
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

static void handle_nav_action(android_runtime_t *rt, int btn) {
    if (btn == 0) {
        /* Back */
        if (rt->screen_mode == ASCREEN_DIAGNOSTICS) {
            rt->screen_mode = rt->prev_screen_mode;
            if (rt->screen_mode == ASCREEN_ACTIVITY && rt->activity_count == 0) {
                rt->screen_mode = ASCREEN_LAUNCHER;
            }
        } else if (rt->screen_mode == ASCREEN_ACTIVITY && rt->activity_count > 0) {
            afr_pop_activity(rt);
        } else {
            afr_show_toast(rt, "Launcher Home (Q to exit)", 0);
        }
    } else if (btn == 1) {
        /* Home */
        android_activity_t *act = afr_top_activity(rt);
        unfocus_activity_edit(act);
        rt->screen_mode = ASCREEN_LAUNCHER;
    } else if (btn == 2) {
        /* Diagnostics / Logs toggle */
        if (rt->screen_mode == ASCREEN_DIAGNOSTICS) {
            rt->screen_mode = rt->prev_screen_mode;
            if (rt->screen_mode == ASCREEN_ACTIVITY && rt->activity_count == 0) {
                rt->screen_mode = ASCREEN_LAUNCHER;
            }
        } else {
            android_activity_t *act = afr_top_activity(rt);
            unfocus_activity_edit(act);
            rt->prev_screen_mode = rt->screen_mode;
            rt->screen_mode = ASCREEN_DIAGNOSTICS;
        }
    }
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

        int nav = aui_nav_bar_hit(rt, x, y);
        rt->nav_pressed_idx = nav;
        if (nav >= 0) return;

        if (rt->screen_mode == ASCREEN_LAUNCHER) {
            rt->launcher_pressed_card = aui_launcher_hit_card(rt, x, y);
        } else if (rt->screen_mode == ASCREEN_ACTIVITY) {
            android_activity_t *act = afr_top_activity(rt);
            if (act && act->root_view) {
                canvas_rect_t vp;
                aui_activity_viewport(rt, &vp);
                aview_layout_tree(act->root_view, vp.x, vp.y, vp.w, vp.h, rt->ui_scale);
                android_view_t *hit = aview_hit_test(act->root_view, x, y);
                if (hit && (hit->kind == AVIEW_BUTTON || hit->click_listener_obj || hit->native_on_click)) {
                    hit->pressed = 1;
                    act->pressed_view = hit;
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

        if (abs(dx) > drag_thresh || abs(dy) > drag_thresh) {
            rt->touch_dragged = 1;
            rt->launcher_pressed_card = -1;
            android_activity_t *act = afr_top_activity(rt);
            if (act && act->pressed_view) {
                act->pressed_view->pressed = 0;
                act->pressed_view = NULL;
            }
        }

        if (rt->touch_dragged) {
            if (rt->screen_mode == ASCREEN_LAUNCHER) {
                rt->launcher_scroll_y -= step_y;
                if (rt->launcher_scroll_y < 0) rt->launcher_scroll_y = 0;
                int rows = (int)((rt->package_count + 1u) / 2u);
                int max_scroll = rows * (144 * rt->ui_scale) - 320 * rt->ui_scale;
                if (max_scroll < 0) max_scroll = 0;
                if (rt->launcher_scroll_y > max_scroll) rt->launcher_scroll_y = max_scroll;
            } else if (rt->screen_mode == ASCREEN_ACTIVITY) {
                android_activity_t *act = afr_top_activity(rt);
                if (act && act->root_view) {
                    android_view_t *hit = aview_hit_test(act->root_view, x, y);
                    android_view_t *sc = aview_find_scroll_ancestor(hit ? hit : act->root_view);
                    if (sc) {
                        sc->scroll_y -= step_y;
                        int max_sc = sc->content_h - sc->h;
                        if (max_sc < 0) max_sc = 0;
                        if (sc->scroll_y < 0) sc->scroll_y = 0;
                        if (sc->scroll_y > max_sc) sc->scroll_y = max_sc;
                    }
                }
            }
        }
    } else if (type == ANDROID_TOUCH_UP) {
        int was_drag = rt->touch_dragged;
        int pressed_nav = rt->nav_pressed_idx;
        int pressed_card = rt->launcher_pressed_card;

        rt->touch_down = 0;
        rt->touch_dragged = 0;
        rt->nav_pressed_idx = -1;
        rt->launcher_pressed_card = -1;

        android_activity_t *act = afr_top_activity(rt);
        if (act && act->pressed_view) {
            act->pressed_view->pressed = 0;
            act->pressed_view = NULL;
        }

        if (was_drag) return;

        /* Bottom Nav Bar tap */
        int nav = aui_nav_bar_hit(rt, x, y);
        if (nav >= 0 && (pressed_nav == nav || pressed_nav < 0)) {
            handle_nav_action(rt, nav);
            return;
        }

        if (rt->screen_mode == ASCREEN_LAUNCHER) {
            if (aui_launcher_hit_rescan(rt, x, y)) {
                size_t n = android_runtime_scan_apks(rt);
                char msg[64];
                snprintf(msg, sizeof(msg), "Scanned %zu Android APK(s)", n);
                afr_show_toast(rt, msg, 0);
                return;
            }
            int card = aui_launcher_hit_card(rt, x, y);
            if (card >= 0 && (size_t)card < rt->package_count &&
                (pressed_card < 0 || pressed_card == card)) {
                (void)android_runtime_launch_apk(rt, rt->packages[card].apk_path);
            }
        } else if (rt->screen_mode == ASCREEN_ACTIVITY && act) {
            if (aui_appbar_close_hit(rt, x, y)) {
                afr_pop_activity(rt);
                return;
            }
            if (act->root_view) {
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

    /* Escape unfocuses EditText or acts as Android Back */
    if (is_down && (sym == 0x1B || sym == 0xF01B || sym == 0xFF1B)) {
        android_activity_t *act = afr_top_activity(rt);
        if (rt->screen_mode == ASCREEN_ACTIVITY && act && act->focused_view) {
            unfocus_activity_edit(act);
            return 1;
        }
        if (rt->screen_mode != ASCREEN_LAUNCHER) {
            handle_nav_action(rt, 0);
            return 1;
        }
        return 0;
    }

    if (rt->screen_mode == ASCREEN_ACTIVITY) {
        android_activity_t *act = afr_top_activity(rt);
        if (act && act->focused_view && act->focused_view->kind == AVIEW_EDIT_TEXT) {
            int rc = aview_handle_key(act->focused_view, flags, sym);
            if (rc == 2) {
                afr_dispatch_view_click(rt, act->focused_view);
                return 1;
            }
            if (rc > 0) return 1;
        }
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
    rt->nav_pressed_idx = -1;
    rt->screen_mode = ASCREEN_LAUNCHER;
    rt->prev_screen_mode = ASCREEN_LAUNCHER;

    snprintf(rt->prefs.prefs_dir, sizeof(rt->prefs.prefs_dir), "data/prefs");
    snprintf(rt->native_cache_dir, sizeof(rt->native_cache_dir), "data/native_cache");
    snprintf(rt->files_dir, sizeof(rt->files_dir), "data/files");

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
        rt->log_fn = cfg->log_fn;
        rt->log_user_data = cfg->log_user_data;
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
    android_runtime_log(rt, "[Framework] Android 7.1.2 (API 25) runtime ready (%dx%d scale=%dx)",
                        width, height, rt->ui_scale);

    size_t count = android_runtime_scan_apks(rt);
    android_runtime_log(rt, "[PkgMgr] Catalog ready: %zu APK(s) discovered", count);
    return rt;
}

int android_runtime_resize(android_runtime_t *rt, int width, int height) {
    if (!rt || width <= 0 || height <= 0) return -1;
    if (canvas_resize(&rt->canvas, width, height) != 0) return -1;
    rt->width = width;
    rt->height = height;
    rt->ui_scale = (width >= 1200) ? 2 : 1;
    return 0;
}

void android_runtime_tick_and_render(android_runtime_t *rt) {
    if (!rt) return;

    (void)afr_looper_pump(&rt->looper, (uint64_t)rt->frame);

    if (rt->toast.active && rt->frame >= rt->toast.expire_frame) {
        rt->toast.active = 0;
    }

    aui_render_frame(rt);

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
