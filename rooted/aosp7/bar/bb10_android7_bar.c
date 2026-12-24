#include <arpa/inet.h>
#include <bps/bps.h>
#include <bps/navigator.h>
#include <bps/navigator_invoke.h>
#include <bps/screen.h>
#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <ifaddrs.h>
#include <libpng16/png.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <screen/screen.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define MANAGER_VERSION "0.2.0"
#define AOSP7_ROOT_DIR  "/var/bb10-android7-root/aosp7"
#define AOSP7_APKS_DIR  "/var/bb10-android7-root/aosp7/apks"
#define BB10_DL_DIR     "/accounts/1000/shared/downloads"
#define LAUNCH_SH_PATH  "/var/bb10-android7-root/aosp7/bin/aosp7-launch"
#define LAUNCH_LOG_PATH "/var/bb10-android7-root/aosp7/logs/bar_launch.log"
#define SETTINGS_PATH   "/var/bb10-android7-root/aosp7/data/settings.conf"
#define BUILD_PROP_PATH "/var/bb10-android7-root/aosp7/build.prop"
#define DALVIK_ARM_DIR  "/var/bb10-android7-root/aosp7/data/dalvik-cache/arm"
#define DEFAULT_ICON_PATH \
    "/apps/net.vndns.bb10android7.testDev_b10android7483c3a55/native/assets/icon.png"

#define MAX_APPS 32
#define ICON_SIZE 96

typedef struct {
    char filename[256];
    char path[512];
    char label[96];
    char source[32];
    int icon_state; /* 0 = unloaded, 1 = PNG loaded, -1 = no PNG */
    uint32_t icon_px[ICON_SIZE * ICON_SIZE];
} app_entry_t;

typedef struct {
    int heap_mb;
    int dpi;
    int preload;
    int permissions;
    char last_apk[512];
} mgr_settings_t;

typedef struct {
    int x, y, w, h;
} rect_t;

static screen_context_t g_sctx = NULL;
static screen_window_t  g_swin = NULL;
static screen_buffer_t  g_sbuf[2] = {NULL, NULL};
static int g_win_w = 1440;
static int g_win_h = 1440;
static int g_cur_buf = 0;
static int g_bps_down = 0;

static inline int sc(int v) { return (v * g_win_w + 720) / 1440; }
static inline int sc_min(int v, int m) { int r = sc(v); return r < m ? m : r; }
static inline rect_t sc_rect(int x, int y, int w, int h) {
    return (rect_t){sc(x), sc(y), sc(w), sc(h)};
}

static app_entry_t g_apps[MAX_APPS];
static int g_app_count = 0;
static int g_scroll_offset = 0;
static int g_active_tab = 0; /* 0 = Apps, 1 = Settings */
static int g_drawer_mode = 0; /* 0 = none, 1 = Left Tab Sidebar, 2 = Right ActionSet */
static mgr_settings_t g_settings = {208, 453, 0, 1, ""};
static char g_status[256] = "Ready";

static int g_prewarm_active = 0;
static int g_prewarm_launched = 0;
static char g_prewarm_apk[512] = "";
static char g_prewarm_label[96] = "";
static int (*g_apphost_run)(int argc, char **argv) = NULL;
static void (*g_apphost_request_launch)(void) = NULL;
static int (*g_apphost_state)(void) = NULL;
static void (*g_apphost_set_window)(void *, void *) = NULL;
static int g_handed_off = 0;
static char g_prewarm_argbuf[4096];
static char *g_prewarm_argv[48];
static int g_prewarm_argc = 0;

static volatile int g_wifi_running = 0;
static volatile int g_wifi_rescan_needed = 0;
static int g_wifi_listen_fd = -1;
static char g_wifi_ip[64] = "";
static char g_wifi_last_msg[200] = "";
static pthread_t g_wifi_thread;
static void stop_wifi_bridge(void);

static char g_android_rel[64] = "7.1.2";
static char g_android_sdk[32] = "25";
static char g_device_model[64] = "BlackBerry Passport";
static char g_runtime_status[32] = "READY";
static char g_self_exe[512] = "";
static char g_pending_uri_apk[512] = "";
static char g_pending_uri_title[96] = "";
static uint32_t g_default_icon_px[ICON_SIZE * ICON_SIZE];
static int g_default_icon_state = 0; /* 0 = unloaded, 1 = PNG loaded, -1 = missing */

static long long monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000L);
    }
    return 0;
}

#include "../../../src/render/font_8x16.h"

static const char *ci_strstr(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return hay;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

static void cleanup_ui(void) {
    if (g_sctx) {
        screen_stop_events(g_sctx);
    }
    bps_shutdown();
    if (g_swin) {
        screen_destroy_window(g_swin);
        g_swin = NULL;
    }
    if (g_sctx) {
        screen_destroy_context(g_sctx);
        g_sctx = NULL;
    }
}

static void destroy_manager_window(void) {
    if (g_swin == NULL && g_sctx == NULL) {
        return;
    }
    if (g_sctx) {
        screen_stop_events(g_sctx);
    }
    if (g_swin) {
        int vis = 0;
        screen_set_window_property_iv(g_swin, SCREEN_PROPERTY_VISIBLE, &vis);
        if (g_sctx) screen_flush_context(g_sctx, 0);
        screen_destroy_window(g_swin);
        g_swin = NULL;
    }
    if (g_sctx) {
        screen_flush_context(g_sctx, 0);
        screen_destroy_context(g_sctx);
        g_sctx = NULL;
    }
}

static void record_last_apk_and_save(const char *apk_path);

static void exec_android_apk(const char *apk_path, const char *title) {
    stop_wifi_bridge();
    record_last_apk_and_save(apk_path);
    /* Destroy the Manager Screen window/context before execv without calling
     * bps_shutdown(), so the Manager UI disappears immediately while Navigator
     * keeps the app process alive for app_process32 to open its window. */
    if (g_swin == NULL && g_sctx == NULL) {
        if (!g_bps_down) {
            bps_shutdown();
            g_bps_down = 1;
        }
    } else {
        destroy_manager_window();
    }

    int fd = open(LAUNCH_LOG_PATH,
                  O_WRONLY | O_CREAT | (g_prewarm_active ? O_APPEND : O_TRUNC), 0666);
    if (fd >= 0) {
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > 2) close(fd);
    }

    setenv("AOSP7_ROOT", AOSP7_ROOT_DIR, 1);
    setenv("AOSP7_NO_BINDER_POOL", "1", 1);

    fprintf(stderr, "bb10-android7-bar: exec fallback/launch state=%d\n",
            g_apphost_state ? g_apphost_state() : -9);
    fprintf(stderr, "bb10-android7-bar: uid=%d euid=%d launching %s\n",
            (int)getuid(), (int)geteuid(), apk_path);
    fflush(stderr);

    char *const argv[] = {
        "/bin/sh",
        (char *)LAUNCH_SH_PATH,
        (char *)apk_path,
        "--wait-ms",
        "0",
        "--title",
        (char *)(title && title[0] ? title : "Android App"),
        NULL
    };
    execv("/bin/sh", argv);
    fprintf(stderr, "bb10-android7-bar: execv(%s) failed: %s\n",
            LAUNCH_SH_PATH, strerror(errno));
    _exit(127);
}

static void format_label_from_filename(const char *fname, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    if (!fname || !fname[0]) {
        snprintf(out, out_sz, "Android App");
        return;
    }
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s", fname);
    size_t len = strlen(tmp);
    if (len > 4 && strcasecmp(tmp + len - 4, ".apk") == 0) {
        tmp[len - 4] = '\0';
    }
    if (strncasecmp(tmp, "aurora-store-", 13) == 0 || !strcasecmp(tmp, "com.aurora.store")) {
        snprintf(out, out_sz, "Aurora Store");
        return;
    }
    if (ci_strstr(tmp, "facebook-lite") != NULL) {
        snprintf(out, out_sz, "Facebook Lite");
        return;
    }
    size_t o = 0;
    int cap_next = 1;
    for (size_t i = 0; tmp[i] && o + 1 < out_sz; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c == '-' || c == '_') {
            out[o++] = ' ';
            cap_next = 1;
        } else {
            if (cap_next && isalpha(c)) {
                out[o++] = (char)toupper(c);
                cap_next = 0;
            } else {
                out[o++] = (char)c;
                cap_next = 0;
            }
        }
    }
    out[o] = '\0';
}

static void scan_dir_apks(const char *dir_path, const char *src_tag) {
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && g_app_count < MAX_APPS) {
        const char *name = ent->d_name;
        if (name[0] == '.') continue;
        size_t nlen = strlen(name);
        if (nlen <= 4 || strcasecmp(name + nlen - 4, ".apk") != 0) continue;

        /* Skip duplicates by filename */
        int dup = 0;
        for (int i = 0; i < g_app_count; i++) {
            if (strcmp(g_apps[i].filename, name) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup) continue;

        char full[512];
        snprintf(full, sizeof(full), "%s/%s", dir_path, name);
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        app_entry_t *e = &g_apps[g_app_count++];
        snprintf(e->filename, sizeof(e->filename), "%s", name);
        snprintf(e->path, sizeof(e->path), "%s", full);
        format_label_from_filename(name, e->label, sizeof(e->label));
        snprintf(e->source, sizeof(e->source), "%s", src_tag);
        e->icon_state = 0;
    }
    closedir(d);
}

static void rescan_apks(void) {
    g_app_count = 0;
    scan_dir_apks(AOSP7_APKS_DIR, "runtime");
    if (g_scroll_offset >= g_app_count) g_scroll_offset = 0;
}

static int resolve_launch_uri(const char *uri, char *out_apk, size_t out_sz,
                              char *out_title, size_t title_sz) {
    if (!uri || !uri[0]) return 0;
    const char *p = NULL;
    if (strncasecmp(uri, "bb10a7://launch/", 16) == 0) {
        p = uri + 16;
    } else if (strncasecmp(uri, "http://bb10a7.local/launch/", 27) == 0) {
        p = uri + 27;
    } else {
        return 0;
    }
    if (!p[0]) return 0;

    char target[256];
    snprintf(target, sizeof(target), "%s", p);
    char *q = strchr(target, '?');
    if (q) *q = '\0';
    char *h = strchr(target, '#');
    if (h) *h = '\0';

    if (g_app_count == 0) rescan_apks();

    for (int i = 0; i < g_app_count; i++) {
        if (strcasecmp(g_apps[i].filename, target) == 0) {
            snprintf(out_apk, out_sz, "%s", g_apps[i].path);
            snprintf(out_title, title_sz, "%s", g_apps[i].label);
            return 1;
        }
    }
    /* Match common package shortcuts */
    if (strcasecmp(target, "com.facebook.lite") == 0) {
        for (int i = 0; i < g_app_count; i++) {
            if (ci_strstr(g_apps[i].filename, "facebook-lite") != NULL) {
                snprintf(out_apk, out_sz, "%s", g_apps[i].path);
                snprintf(out_title, title_sz, "%s", g_apps[i].label);
                return 1;
            }
        }
    }
    return 0;
}

static void load_build_prop(void) {
    FILE *f = fopen(BUILD_PROP_PATH, "r");
    if (!f) {
        snprintf(g_runtime_status, sizeof(g_runtime_status), "MISSING");
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (strncmp(line, "ro.build.version.release=", 25) == 0) {
            snprintf(g_android_rel, sizeof(g_android_rel), "%s", line + 25);
        } else if (strncmp(line, "ro.build.version.sdk=", 21) == 0) {
            snprintf(g_android_sdk, sizeof(g_android_sdk), "%s", line + 21);
        } else if (strncmp(line, "ro.product.model=", 17) == 0) {
            snprintf(g_device_model, sizeof(g_device_model), "%s", line + 17);
        }
    }
    fclose(f);
    snprintf(g_runtime_status, sizeof(g_runtime_status), "READY");
}

static void load_settings(void) {
    g_settings.heap_mb = 208;
    g_settings.dpi = 453;
    g_settings.preload = 0;
    g_settings.permissions = 1;
    g_settings.last_apk[0] = '\0';
    FILE *f = fopen(SETTINGS_PATH, "r");
    if (!f) return;
    char line[640];
    while (fgets(line, sizeof(line), f)) {
        size_t l = strlen(line);
        while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
        if (strncmp(line, "HEAP_MB=", 8) == 0) {
            int v = atoi(line + 8);
            if (v == 64 || v == 76 || v == 96 || v == 128 || v == 160 || v == 176 || v == 192 || v == 208 || v == 224 || v == 256) {
                g_settings.heap_mb = v;
            }
        } else if (strncmp(line, "DPI=", 4) == 0) {
            int v = atoi(line + 4);
            if (v == 320 || v == 360 || v == 453) g_settings.dpi = v;
        } else if (strncmp(line, "PRELOAD=", 8) == 0) {
            int v = atoi(line + 8);
            if (v == 0 || v == 1) g_settings.preload = v;
        } else if (strncmp(line, "PERMISSIONS=", 12) == 0) {
            int v = atoi(line + 12);
            if (v == 0 || v == 1) g_settings.permissions = v;
        } else if (strncmp(line, "LAST_APK=", 9) == 0) {
            snprintf(g_settings.last_apk, sizeof(g_settings.last_apk), "%s", line + 9);
        }
    }
    fclose(f);
}

static int save_settings(void) {
    FILE *f = fopen(SETTINGS_PATH, "w");
    if (!f) return -1;
    fprintf(f, "HEAP_MB=%d\nDPI=%d\nPRELOAD=%d\nPERMISSIONS=%d\nLAST_APK=%s\n",
            g_settings.heap_mb, g_settings.dpi, g_settings.preload, g_settings.permissions, g_settings.last_apk);
    fclose(f);
    chmod(SETTINGS_PATH, 0666);
    return 0;
}

static void record_last_apk_and_save(const char *apk_path) {
    if (!apk_path || !apk_path[0]) return;
    snprintf(g_settings.last_apk, sizeof(g_settings.last_apk), "%s", apk_path);
    save_settings();
}

static void sanitize_navigator_label(const char *in, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    if (!in || !*in) {
        snprintf(out, out_sz, "Android App");
        return;
    }
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < out_sz; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == ',' || c == '\r' || c == '\n' || c == '\t') {
            out[o++] = ' ';
        } else if (c >= 0x20) {
            out[o++] = (char)c;
        }
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = '\0';
    if (o == 0) snprintf(out, out_sz, "Android App");
}

static int try_navigator_add_uri(const char *icon_path, const char *label,
                                 const char *category, const char *url,
                                 char *last_err, size_t last_err_sz) {
    char *err = NULL;
    const char *cat = category ? category : "";
    int rc = navigator_add_uri(icon_path, label, cat, url, &err);
    if (err) {
        if (last_err && last_err_sz > 0) snprintf(last_err, last_err_sz, "%s", err);
        bps_free(err);
    }
    return rc;
}

static int pin_app_to_homescreen(const app_entry_t *app, int *used_custom_icon,
                                 char *errbuf, size_t errsz) {
    if (errbuf && errsz > 0) errbuf[0] = '\0';
    if (used_custom_icon) *used_custom_icon = 0;
    char clean_label[64];
    sanitize_navigator_label(app->label, clean_label, sizeof(clean_label));

    char bb10_url[320];
    char http_url[320];
    snprintf(bb10_url, sizeof(bb10_url), "bb10a7://launch/%s", app->filename);
    snprintf(http_url, sizeof(http_url), "http://bb10a7.local/launch/%s", app->filename);

    char custom_shared[512];
    char custom_data[512];
    snprintf(custom_shared, sizeof(custom_shared),
             "/accounts/1000/shared/misc/bb10a7_icons/%s.png", app->filename);
    snprintf(custom_data, sizeof(custom_data),
             "%s/data/icons/%s.png", AOSP7_ROOT_DIR, app->filename);

    const char *icon_path = DEFAULT_ICON_PATH;
    struct stat st;
    if (stat(custom_shared, &st) == 0 && S_ISREG(st.st_mode)) {
        icon_path = custom_shared;
        if (used_custom_icon) *used_custom_icon = 1;
    } else if (stat(custom_data, &st) == 0 && S_ISREG(st.st_mode)) {
        icon_path = custom_data;
        if (used_custom_icon) *used_custom_icon = 1;
    }
    char last_err[256] = {0};

    if (try_navigator_add_uri(icon_path, clean_label, "", bb10_url, last_err, sizeof(last_err)) == BPS_SUCCESS) return 0;
    if (try_navigator_add_uri(icon_path, clean_label, "All", bb10_url, last_err, sizeof(last_err)) == BPS_SUCCESS) return 0;
    if (try_navigator_add_uri(icon_path, clean_label, "", http_url, last_err, sizeof(last_err)) == BPS_SUCCESS) return 0;
    if (try_navigator_add_uri(icon_path, clean_label, "All", http_url, last_err, sizeof(last_err)) == BPS_SUCCESS) return 0;

    if (errbuf && errsz > 0) {
        snprintf(errbuf, errsz, "%s", last_err[0] ? last_err : "navigator_add_uri failed");
    }
    return -1;
}

static int clear_dalvik_cache(void) {
    DIR *d = opendir(DALVIK_ARM_DIR);
    if (!d) return -1;
    int removed = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char p[512];
        snprintf(p, sizeof(p), "%s/%s", DALVIK_ARM_DIR, ent->d_name);
        if (unlink(p) == 0) removed++;
    }
    closedir(d);
    return removed;
}

/* ========================================================================= */
/* Software 2D Renderer + FreeType Slate Pro + libpng16 Icon Loader          */
/* ========================================================================= */
static FT_Library g_ft = NULL;
static FT_Face g_face_regular = NULL;
static FT_Face g_face_medium = NULL;
static FT_Face g_face_light = NULL;

static void init_fonts(void) {
    if (g_ft) return;
    if (FT_Init_FreeType(&g_ft) != 0) {
        g_ft = NULL;
        return;
    }
    const char *base = "/usr/fonts/font_repository/monotype";
    char path[256];
    snprintf(path, sizeof(path), "%s/SlatePro.ttf", base);
    if (FT_New_Face(g_ft, path, 0, &g_face_regular) != 0) {
        snprintf(path, sizeof(path), "%s/SlatePro-Regular.ttf", base);
        if (FT_New_Face(g_ft, path, 0, &g_face_regular) != 0) {
            g_face_regular = NULL;
        }
    }
    snprintf(path, sizeof(path), "%s/SlatePro-Medium.ttf", base);
    if (FT_New_Face(g_ft, path, 0, &g_face_medium) != 0) {
        g_face_medium = NULL;
    }
    snprintf(path, sizeof(path), "%s/SlatePro-Light.ttf", base);
    if (FT_New_Face(g_ft, path, 0, &g_face_light) != 0) {
        g_face_light = NULL;
    }
    if (!g_face_regular) g_face_regular = g_face_medium ? g_face_medium : g_face_light;
    if (!g_face_medium)  g_face_medium  = g_face_regular ? g_face_regular : g_face_light;
    if (!g_face_light)   g_face_light   = g_face_regular ? g_face_regular : g_face_medium;
}

static inline void blend_pixel(uint32_t *dst, uint32_t col, uint8_t alpha) {
    uint32_t a = ((col >> 24) * (uint32_t)alpha) / 255U;
    if (a == 0) return;
    if (a >= 255) {
        *dst = 0xFF000000U | (col & 0x00FFFFFFU);
        return;
    }
    uint32_t d = *dst;
    uint32_t inv = 255U - a;
    uint32_t r = (((col >> 16) & 0xFFU) * a + ((d >> 16) & 0xFFU) * inv) / 255U;
    uint32_t g = (((col >> 8) & 0xFFU) * a + ((d >> 8) & 0xFFU) * inv) / 255U;
    uint32_t b = ((col & 0xFFU) * a + (d & 0xFFU) * inv) / 255U;
    *dst = 0xFF000000U | (r << 16) | (g << 8) | b;
}

static void fill_rect(uint32_t *px, int stride_px, int x, int y, int w, int h, uint32_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g_win_w) w = g_win_w - x;
    if (y + h > g_win_h) h = g_win_h - y;
    if (w <= 0 || h <= 0) return;
    for (int row = y; row < y + h; row++) {
        uint32_t *dst = px + row * stride_px + x;
        for (int col_i = 0; col_i < w; col_i++) {
            dst[col_i] = col;
        }
    }
}

static void fill_rect_alpha(uint32_t *px, int stride_px, int x, int y, int w, int h, uint32_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > g_win_w) w = g_win_w - x;
    if (y + h > g_win_h) h = g_win_h - y;
    if (w <= 0 || h <= 0) return;
    uint32_t a = col >> 24;
    if (a == 0) return;
    if (a >= 255) {
        fill_rect(px, stride_px, x, y, w, h, col);
        return;
    }
    for (int row = y; row < y + h; row++) {
        uint32_t *dst = px + row * stride_px + x;
        for (int col_i = 0; col_i < w; col_i++) {
            blend_pixel(&dst[col_i], col, 255);
        }
    }
}

static void draw_thick_line(uint32_t *px, int stride_px, float x0, float y0,
                            float x1, float y1, float half_w, uint32_t col) {
    float min_xf = (x0 < x1 ? x0 : x1) - half_w - 1.5f;
    float max_xf = (x0 > x1 ? x0 : x1) + half_w + 1.5f;
    float min_yf = (y0 < y1 ? y0 : y1) - half_w - 1.5f;
    float max_yf = (y0 > y1 ? y0 : y1) + half_w + 1.5f;
    int ix0 = (int)floorf(min_xf);
    int iy0 = (int)floorf(min_yf);
    int ix1 = (int)ceilf(max_xf);
    int iy1 = (int)ceilf(max_yf);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 >= g_win_w) ix1 = g_win_w - 1;
    if (iy1 >= g_win_h) iy1 = g_win_h - 1;

    float vx = x1 - x0;
    float vy = y1 - y0;
    float len2 = vx * vx + vy * vy;
    if (len2 < 1e-4f) return;

    for (int y = iy0; y <= iy1; y++) {
        for (int x = ix0; x <= ix1; x++) {
            float wx = (float)x - x0;
            float wy = (float)y - y0;
            float t = (wx * vx + wy * vy) / len2;
            if (t < 0.0f) t = 0.0f;
            else if (t > 1.0f) t = 1.0f;
            float cx = x0 + t * vx;
            float cy = y0 + t * vy;
            float dx = (float)x - cx;
            float dy = (float)y - cy;
            float d = sqrtf(dx * dx + dy * dy) - half_w;
            if (d <= -0.5f) {
                blend_pixel(&px[y * stride_px + x], col, 255);
            } else if (d < 0.5f) {
                blend_pixel(&px[y * stride_px + x], col, (uint8_t)((0.5f - d) * 255.0f));
            }
        }
    }
}

static void draw_hline(uint32_t *px, int stride_px, int x, int y, int w, uint32_t col) {
    fill_rect(px, stride_px, x, y, w, 1, col);
}

static void draw_circle(uint32_t *px, int stride_px, int cx, int cy, int r, uint32_t col) {
    if (r <= 0) return;
    int x0 = cx - r - 1;
    int y0 = cy - r - 1;
    int x1 = cx + r + 1;
    int y1 = cy + r + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= g_win_w) x1 = g_win_w - 1;
    if (y1 >= g_win_h) y1 = g_win_h - 1;
    for (int y = y0; y <= y1; y++) {
        float dy = (float)(y - cy);
        for (int x = x0; x <= x1; x++) {
            float dx = (float)(x - cx);
            float d = sqrtf(dx * dx + dy * dy) - (float)r;
            if (d <= -0.5f) {
                blend_pixel(&px[y * stride_px + x], col, 255);
            } else if (d < 0.5f) {
                uint8_t a = (uint8_t)((0.5f - d) * 255.0f);
                blend_pixel(&px[y * stride_px + x], col, a);
            }
        }
    }
}

static void draw_rounded_rect(uint32_t *px, int stride_px, rect_t r, int radius,
                              uint32_t fill, uint32_t border) {
    if (r.w <= 0 || r.h <= 0) return;
    if (radius < 0) radius = 0;
    if (radius * 2 > r.w) radius = r.w / 2;
    if (radius * 2 > r.h) radius = r.h / 2;

    if (radius == 0) {
        if ((fill >> 24) != 0) {
            fill_rect(px, stride_px, r.x, r.y, r.w, r.h, fill);
        }
        if ((border >> 24) != 0) {
            fill_rect(px, stride_px, r.x, r.y, r.w, 1, border);
            fill_rect(px, stride_px, r.x, r.y + r.h - 1, r.w, 1, border);
            fill_rect(px, stride_px, r.x, r.y, 1, r.h, border);
            fill_rect(px, stride_px, r.x + r.w - 1, r.y, 1, r.h, border);
        }
        return;
    }

    int x0 = r.x < 0 ? 0 : r.x;
    int y0 = r.y < 0 ? 0 : r.y;
    int x1 = (r.x + r.w > g_win_w) ? g_win_w : (r.x + r.w);
    int y1 = (r.y + r.h > g_win_h) ? g_win_h : (r.y + r.h);

    for (int y = y0; y < y1; y++) {
        int ry = y - r.y;
        int in_top = (ry < radius);
        int in_bot = (ry >= r.h - radius);
        if (!in_top && !in_bot) {
            uint32_t *rowp = px + y * stride_px;
            uint32_t fill_a = fill >> 24;
            if ((border >> 24) != 0) {
                if (r.x >= 0 && r.x < g_win_w) blend_pixel(&rowp[r.x], border, 255);
                if (fill_a != 0) {
                    int ix0 = (x0 > r.x) ? x0 : (r.x + 1);
                    int ix1 = (x1 < r.x + r.w - 1) ? x1 : (r.x + r.w - 1);
                    if (fill_a >= 255) {
                        for (int x = ix0; x < ix1; x++) rowp[x] = fill;
                    } else {
                        for (int x = ix0; x < ix1; x++) blend_pixel(&rowp[x], fill, 255);
                    }
                }
                if (r.x + r.w - 1 >= 0 && r.x + r.w - 1 < g_win_w) blend_pixel(&rowp[r.x + r.w - 1], border, 255);
            } else if (fill_a != 0) {
                if (fill_a >= 255) {
                    for (int x = x0; x < x1; x++) rowp[x] = fill;
                } else {
                    for (int x = x0; x < x1; x++) blend_pixel(&rowp[x], fill, 255);
                }
            }
            continue;
        }

        float cy = in_top ? (float)(r.y + radius - 0.5f) : (float)(r.y + r.h - radius - 0.5f);
        float dy = (float)y - cy;
        for (int x = x0; x < x1; x++) {
            int rx = x - r.x;
            int in_left = (rx < radius);
            int in_right = (rx >= r.w - radius);
            float d;
            if (in_left || in_right) {
                float cx = in_left ? (float)(r.x + radius - 0.5f) : (float)(r.x + r.w - radius - 0.5f);
                float dx = (float)x - cx;
                d = sqrtf(dx * dx + dy * dy) - (float)radius;
            } else {
                float dtop = (float)(ry);
                float dbot = (float)(r.h - 1 - ry);
                d = -(dtop < dbot ? dtop : dbot) - 0.5f;
            }

            if (d >= 0.5f) continue;
            if (border != 0) {
                if (d > -0.5f) {
                    uint8_t a = (uint8_t)((0.5f - d) * 255.0f);
                    blend_pixel(&px[y * stride_px + x], border, a);
                } else if (d > -1.5f) {
                    float t = d + 1.5f; /* 0 = inner fill, 1 = outer border */
                    blend_pixel(&px[y * stride_px + x], fill, 255);
                    blend_pixel(&px[y * stride_px + x], border, (uint8_t)(t * 255.0f));
                } else {
                    blend_pixel(&px[y * stride_px + x], fill, 255);
                }
            } else {
                if (d <= -0.5f) {
                    blend_pixel(&px[y * stride_px + x], fill, 255);
                } else {
                    uint8_t a = (uint8_t)((0.5f - d) * 255.0f);
                    blend_pixel(&px[y * stride_px + x], fill, a);
                }
            }
        }
    }
}

static uint32_t utf8_next(const char **sp) {
    const unsigned char *s = (const unsigned char *)*sp;
    unsigned char c = s[0];
    if (c < 0x80) {
        *sp += 1;
        return c;
    } else if ((c & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *sp += 2;
        return ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(s[1] & 0x3F);
    } else if ((c & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *sp += 3;
        return ((uint32_t)(c & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (uint32_t)(s[2] & 0x3F);
    }
    *sp += 1;
    return '?';
}

static void draw_char(uint32_t *px, int stride_px, int x, int y, char c, uint32_t col, int scale) {
    unsigned char uc = (unsigned char)c;
    if (uc < 32 || uc > 126) uc = '?';
    const uint8_t *glyph = g_font8x16_glyphs[uc - 32];
    for (int row = 0; row < 16; row++) {
        unsigned char bits = glyph[row];
        if (!bits) continue;
        for (int col_i = 0; col_i < 8; col_i++) {
            if (bits & (0x80 >> col_i)) {
                fill_rect(px, stride_px, x + col_i * scale, y + row * scale, scale, scale, col);
            }
        }
    }
}

static void draw_text_fallback(uint32_t *px, int stride_px, int x, int y, const char *s, uint32_t col, int scale) {
    if (!s) return;
    int cx = x;
    for (size_t i = 0; s[i]; i++) {
        if (cx + 8 * scale > g_win_w) break;
        draw_char(px, stride_px, cx, y, s[i], col, scale);
        cx += 8 * scale;
    }
}

static int measure_ft_text(const char *s, FT_Face face, int px_size) {
    if (!s || !*s) return 0;
    if (!face) {
        int scale = px_size >= 34 ? 3 : 2;
        return (int)strlen(s) * 8 * scale;
    }
    FT_Set_Pixel_Sizes(face, 0, (FT_UInt)px_size);
    int w = 0;
    const char *p = s;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT) == 0) {
            w += (int)(face->glyph->advance.x >> 6);
        }
    }
    return w;
}

static void draw_ft_text(uint32_t *px, int stride_px, int x, int baseline_y,
                         const char *text, uint32_t col, FT_Face face, int px_size, int max_w) {
    if (!text || !*text) return;
    if (!face) {
        int scale = px_size >= 34 ? 3 : 2;
        draw_text_fallback(px, stride_px, x, baseline_y - (13 * scale), text, col, scale);
        return;
    }
    FT_Set_Pixel_Sizes(face, 0, (FT_UInt)px_size);

    char clipped[256];
    const char *src = text;
    if (max_w > 0 && measure_ft_text(text, face, px_size) > max_w) {
        int ell_w = measure_ft_text("...", face, px_size);
        int limit = max_w - ell_w;
        if (limit < 0) limit = 0;
        const char *p = text;
        int w = 0;
        size_t keep = 0;
        while (*p && keep + 4 < sizeof(clipped)) {
            const char *prev = p;
            uint32_t cp = utf8_next(&p);
            int adv = 0;
            if (FT_Load_Char(face, cp, FT_LOAD_DEFAULT) == 0) {
                adv = (int)(face->glyph->advance.x >> 6);
            }
            if (w + adv > limit) break;
            size_t clen = (size_t)(p - prev);
            if (keep + clen + 4 >= sizeof(clipped)) break;
            memcpy(clipped + keep, prev, clen);
            keep += clen;
            w += adv;
        }
        memcpy(clipped + keep, "...", 4);
        src = clipped;
    }

    int pen_x = x;
    const char *p = src;
    while (*p) {
        uint32_t cp = utf8_next(&p);
        if (FT_Load_Char(face, cp, FT_LOAD_RENDER) != 0) continue;
        FT_GlyphSlot g = face->glyph;
        FT_Bitmap *bm = &g->bitmap;
        int gx = pen_x + g->bitmap_left;
        int gy = baseline_y - g->bitmap_top;
        for (int row = 0; row < (int)bm->rows; row++) {
            int dy = gy + row;
            if (dy < 0 || dy >= g_win_h) continue;
            const uint8_t *srow = bm->buffer + row * bm->pitch;
            uint32_t *drow = px + dy * stride_px;
            for (int col_i = 0; col_i < (int)bm->width; col_i++) {
                int dx = gx + col_i;
                if (dx < 0 || dx >= g_win_w) continue;
                uint8_t a = srow[col_i];
                if (a) blend_pixel(&drow[dx], col, a);
            }
        }
        pen_x += (int)(g->advance.x >> 6);
    }
}

static void draw_ft_text_centered(uint32_t *px, int stride_px, rect_t r, const char *text,
                                  uint32_t col, FT_Face face, int px_size) {
    int tw = measure_ft_text(text, face, px_size);
    int tx = r.x + (r.w - tw) / 2;
    int ty = r.y + r.h / 2 + (px_size * 36) / 100;
    draw_ft_text(px, stride_px, tx, ty, text, col, face, px_size, r.w - 16);
}

static int decode_png_96x96(const char *path, uint32_t *out_px) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    uint8_t sig[8];
    if (fread(sig, 1, 8, fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
        fclose(fp);
        return -1;
    }
    png_structp png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png_ptr) { fclose(fp); return -1; }
    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (!info_ptr) {
        png_destroy_read_struct(&png_ptr, NULL, NULL);
        fclose(fp);
        return -1;
    }
    uint8_t *raw = NULL;
    png_bytep *rows = NULL;
    if (setjmp(png_jmpbuf(png_ptr))) {
        free(rows);
        free(raw);
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        fclose(fp);
        return -1;
    }
    png_init_io(png_ptr, fp);
    png_set_sig_bytes(png_ptr, 8);
    png_read_info(png_ptr, info_ptr);

    png_uint_32 w = png_get_image_width(png_ptr, info_ptr);
    png_uint_32 h = png_get_image_height(png_ptr, info_ptr);
    png_byte color_type = png_get_color_type(png_ptr, info_ptr);
    png_byte bit_depth = png_get_bit_depth(png_ptr, info_ptr);

    if (w == 0 || h == 0 || w > 1024 || h > 1024) {
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        fclose(fp);
        return -1;
    }
    if (bit_depth == 16) png_set_strip_16(png_ptr);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png_ptr);
    if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png_ptr);
    }
    if (color_type == PNG_COLOR_TYPE_RGB || color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png_ptr, 0xFF, PNG_FILLER_AFTER);
    }
    png_read_update_info(png_ptr, info_ptr);

    png_size_t rowbytes = png_get_rowbytes(png_ptr, info_ptr);
    raw = (uint8_t *)malloc(rowbytes * h);
    rows = (png_bytep *)malloc(sizeof(png_bytep) * h);
    if (!raw || !rows) {
        free(rows);
        free(raw);
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        fclose(fp);
        return -1;
    }
    for (png_uint_32 y = 0; y < h; y++) rows[y] = raw + y * rowbytes;
    png_read_image(png_ptr, rows);
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
    fclose(fp);

    /* Bilinear scale to ICON_SIZE x ICON_SIZE BGRA8888 */
    for (int dy = 0; dy < ICON_SIZE; dy++) {
        float sy = ((float)dy + 0.5f) * (float)h / (float)ICON_SIZE - 0.5f;
        if (sy < 0.0f) sy = 0.0f;
        if (sy > (float)(h - 1)) sy = (float)(h - 1);
        int y0 = (int)sy;
        int y1 = (y0 + 1 < (int)h) ? (y0 + 1) : y0;
        float wy = sy - (float)y0;
        for (int dx = 0; dx < ICON_SIZE; dx++) {
            float sx = ((float)dx + 0.5f) * (float)w / (float)ICON_SIZE - 0.5f;
            if (sx < 0.0f) sx = 0.0f;
            if (sx > (float)(w - 1)) sx = (float)(w - 1);
            int x0 = (int)sx;
            int x1 = (x0 + 1 < (int)w) ? (x0 + 1) : x0;
            float wx = sx - (float)x0;

            const uint8_t *p00 = raw + y0 * rowbytes + x0 * 4;
            const uint8_t *p10 = raw + y0 * rowbytes + x1 * 4;
            const uint8_t *p01 = raw + y1 * rowbytes + x0 * 4;
            const uint8_t *p11 = raw + y1 * rowbytes + x1 * 4;
            uint32_t ch[4];
            for (int c = 0; c < 4; c++) {
                float top = p00[c] * (1.0f - wx) + p10[c] * wx;
                float bot = p01[c] * (1.0f - wx) + p11[c] * wx;
                int v = (int)(top * (1.0f - wy) + bot * wy + 0.5f);
                if (v < 0) v = 0;
                if (v > 255) v = 255;
                ch[c] = (uint32_t)v;
            }
            out_px[dy * ICON_SIZE + dx] = (ch[3] << 24) | (ch[0] << 16) | (ch[1] << 8) | ch[2];
        }
    }
    free(rows);
    free(raw);
    return 0;
}

static void ensure_app_icon(app_entry_t *app) {
    if (app->icon_state != 0) return;
    char p1[512], p2[512];
    snprintf(p1, sizeof(p1), "/accounts/1000/shared/misc/bb10a7_icons/%s.png", app->filename);
    if (decode_png_96x96(p1, app->icon_px) == 0) {
        app->icon_state = 1;
        return;
    }
    snprintf(p2, sizeof(p2), "%s/data/icons/%s.png", AOSP7_ROOT_DIR, app->filename);
    if (decode_png_96x96(p2, app->icon_px) == 0) {
        app->icon_state = 1;
        return;
    }
    app->icon_state = -1;
}

static void ensure_default_icon(void) {
    if (g_default_icon_state != 0) return;
    if (decode_png_96x96(DEFAULT_ICON_PATH, g_default_icon_px) == 0) {
        g_default_icon_state = 1;
    } else {
        g_default_icon_state = -1;
    }
}

static void blit_icon_scaled(uint32_t *px, int stride_px, int ox, int oy,
                             int dst_sz, int rad, const uint32_t *src, int clip_squircle) {
    if (dst_sz <= 0) return;
    for (int y = 0; y < dst_sz; y++) {
        int dy = oy + y;
        if (dy < 0 || dy >= g_win_h) continue;
        float fsy = ((float)y + 0.5f) * (float)ICON_SIZE / (float)dst_sz - 0.5f;
        if (fsy < 0.0f) fsy = 0.0f;
        if (fsy > (float)(ICON_SIZE - 1)) fsy = (float)(ICON_SIZE - 1);
        int sy0 = (int)fsy;
        int sy1 = (sy0 + 1 < ICON_SIZE) ? (sy0 + 1) : sy0;
        float wy = fsy - (float)sy0;
        int in_top = (y < rad);
        int in_bot = (y >= dst_sz - rad);
        float cy = in_top ? (float)(rad - 0.5f) : (float)(dst_sz - rad - 0.5f);
        float fdy = (float)y - cy;
        for (int x = 0; x < dst_sz; x++) {
            int dx = ox + x;
            if (dx < 0 || dx >= g_win_w) continue;
            uint32_t c;
            if (dst_sz == ICON_SIZE) {
                c = src[y * ICON_SIZE + x];
            } else {
                float fsx = ((float)x + 0.5f) * (float)ICON_SIZE / (float)dst_sz - 0.5f;
                if (fsx < 0.0f) fsx = 0.0f;
                if (fsx > (float)(ICON_SIZE - 1)) fsx = (float)(ICON_SIZE - 1);
                int sx0 = (int)fsx;
                int sx1 = (sx0 + 1 < ICON_SIZE) ? (sx0 + 1) : sx0;
                float wx = fsx - (float)sx0;
                uint32_t p00 = src[sy0 * ICON_SIZE + sx0];
                uint32_t p10 = src[sy0 * ICON_SIZE + sx1];
                uint32_t p01 = src[sy1 * ICON_SIZE + sx0];
                uint32_t p11 = src[sy1 * ICON_SIZE + sx1];
                uint32_t ch[4];
                for (int ci = 0; ci < 4; ci++) {
                    int sh = ci * 8;
                    float top = (float)((p00 >> sh) & 0xFFU) * (1.0f - wx) + (float)((p10 >> sh) & 0xFFU) * wx;
                    float bot = (float)((p01 >> sh) & 0xFFU) * (1.0f - wx) + (float)((p11 >> sh) & 0xFFU) * wx;
                    int v = (int)(top * (1.0f - wy) + bot * wy + 0.5f);
                    if (v < 0) v = 0;
                    if (v > 255) v = 255;
                    ch[ci] = (uint32_t)v;
                }
                c = (ch[3] << 24) | (ch[2] << 16) | (ch[1] << 8) | ch[0];
            }
            if ((c >> 24) == 0) continue;
            uint8_t mask_a = 255;
            if (clip_squircle && (in_top || in_bot) && (x < rad || x >= dst_sz - rad)) {
                float cx = (x < rad) ? (float)(rad - 0.5f) : (float)(dst_sz - rad - 0.5f);
                float fdx = (float)x - cx;
                float d = sqrtf(fdx * fdx + fdy * fdy) - (float)rad;
                if (d >= 0.5f) continue;
                if (d > -0.5f) {
                    mask_a = (uint8_t)((0.5f - d) * 255.0f);
                }
            }
            blend_pixel(&px[dy * stride_px + dx], c, mask_a);
        }
    }
}

static void blit_icon_squircle(uint32_t *px, int stride_px, int ox, int oy,
                               const uint32_t *src, int clip_squircle) {
    blit_icon_scaled(px, stride_px, ox, oy, sc_min(ICON_SIZE, 24), sc_min(20, 5), src, clip_squircle);
}

static void draw_spinner_arc(uint32_t *px, int stride_px, int cx, int cy,
                             float r_in, float r_out, float start_deg, float sweep_deg,
                             uint32_t track_col, uint32_t arc_col) {
    int lim = (int)ceilf(r_out) + 2;
    int y0 = cy - lim;
    int y1 = cy + lim;
    int x0 = cx - lim;
    int x1 = cx + lim;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 >= g_win_w) x1 = g_win_w - 1;
    if (y1 >= g_win_h) y1 = g_win_h - 1;

    float half_th = (r_out - r_in) * 0.5f;
    float norm_start = fmodf(start_deg, 360.0f);
    if (norm_start < 0.0f) norm_start += 360.0f;

    float r_mid = (r_in + r_out) * 0.5f;
    float cap_deg = (r_mid > 1.0f) ? (half_th / r_mid) * 57.2957795f : 6.0f;
    if (cap_deg < 2.0f) cap_deg = 2.0f;

    int draw_track = ((track_col >> 24) != 0);
    int draw_arc = ((arc_col >> 24) != 0 && sweep_deg > 0.0f);

    for (int y = y0; y <= y1; y++) {
        float dy = (float)(y - cy);
        for (int x = x0; x <= x1; x++) {
            float dx = (float)(x - cx);
            float r = sqrtf(dx * dx + dy * dy);
            float d_in = r - r_in;
            float d_out = r_out - r;
            float band = (d_in < d_out) ? d_in : d_out;
            if (band <= -0.5f) continue;
            float cov = band + 0.5f;
            if (cov > 1.0f) cov = 1.0f;

            if (draw_track) {
                blend_pixel(&px[y * stride_px + x], track_col, (uint8_t)(cov * 255.0f));
            }
            if (draw_arc) {
                float ang = atan2f(dy, dx) * 57.2957795f;
                if (ang < 0.0f) ang += 360.0f;
                float rel = ang - norm_start;
                if (rel < 0.0f) rel += 360.0f;
                if (rel <= sweep_deg) {
                    float end_fade = 1.0f;
                    if (rel < cap_deg) {
                        end_fade = rel / cap_deg;
                    } else if (rel > sweep_deg - cap_deg) {
                        end_fade = (sweep_deg - rel) / cap_deg;
                    }
                    if (end_fade < 0.0f) end_fade = 0.0f;
                    if (end_fade > 1.0f) end_fade = 1.0f;
                    float a = cov * end_fade;
                    if (a > 0.0f) {
                        blend_pixel(&px[y * stride_px + x], arc_col, (uint8_t)(a * 255.0f));
                    }
                }
            }
        }
    }
}

static void draw_progress_bar(uint32_t *px, int stride_px, rect_t bar, float frac,
                              float shimmer_phase, uint32_t track_col, uint32_t border_col,
                              uint32_t fill_col, uint32_t glow_col) {
    if (bar.w <= 0 || bar.h <= 0) return;
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;

    int rad = bar.h / 2;
    draw_rounded_rect(px, stride_px, bar, rad, track_col, border_col);

    int inner_max = bar.w - 4;
    int inner_h = bar.h - 4;
    if (inner_max <= 0 || inner_h <= 0) return;

    int fill_w = (int)(frac * (float)inner_max + 0.5f);
    if (fill_w <= 0) return;
    if (fill_w < inner_h && frac > 0.005f) fill_w = inner_h;
    if (fill_w > inner_max) fill_w = inner_max;

    rect_t fill_r = {bar.x + 2, bar.y + 2, fill_w, inner_h};
    draw_rounded_rect(px, stride_px, fill_r, inner_h / 2, fill_col, 0);

    if ((glow_col >> 24) != 0 && fill_w > inner_h) {
        int sheen_w = sc_min(140, 64);
        int sx0 = fill_r.x + (int)((shimmer_phase * (float)(fill_w + sheen_w)) - (float)sheen_w);
        int sx1 = sx0 + sheen_w;
        if (sx0 < fill_r.x) sx0 = fill_r.x;
        if (sx1 > fill_r.x + fill_w) sx1 = fill_r.x + fill_w;
        if (sx1 > sx0) {
            int center_x = (sx0 + sx1) / 2;
            int half_span = sheen_w / 2;
            if (half_span < 1) half_span = 1;
            int sy0 = fill_r.y + 1;
            int sy1 = fill_r.y + fill_r.h - 1;
            if (sy0 < 0) sy0 = 0;
            if (sy1 > g_win_h) sy1 = g_win_h;
            for (int x = sx0; x < sx1; x++) {
                if (x < 0 || x >= g_win_w) continue;
                int dist = abs(x - center_x);
                float t = 1.0f - (float)dist / (float)half_span;
                if (t <= 0.0f) continue;
                uint8_t a = (uint8_t)(t * t * 96.0f);
                if (a == 0) continue;
                for (int y = sy0; y < sy1; y++) {
                    blend_pixel(&px[y * stride_px + x], glow_col, a);
                }
            }
        }
    }
}

static void draw_indeterminate_bar(uint32_t *px, int stride_px, rect_t bar, float phase,
                                   uint32_t track_col, uint32_t fill_col) {
    if (bar.w <= 0 || bar.h <= 0) return;
    float p = fmodf(phase, 1.0f);
    if (p < 0.0f) p += 1.0f;
    /* Smooth ease-in-out glide */
    float eased = 0.5f - 0.5f * cosf(p * 3.14159265f);
    int rad = bar.h / 2;
    draw_rounded_rect(px, stride_px, bar, rad, track_col, 0);

    int seg_w = bar.w / 3;
    if (seg_w < bar.h) seg_w = bar.h;
    int start_x = bar.x - seg_w + (int)(eased * (float)(bar.w + seg_w));
    int draw_x0 = start_x;
    int draw_x1 = start_x + seg_w;
    if (draw_x0 < bar.x) draw_x0 = bar.x;
    if (draw_x1 > bar.x + bar.w) draw_x1 = bar.x + bar.w;
    if (draw_x1 > draw_x0) {
        rect_t seg = {draw_x0, bar.y, draw_x1 - draw_x0, bar.h};
        draw_rounded_rect(px, stride_px, seg, rad, fill_col, 0);
    }
}

static void make_monogram(const char *label, char out[4]) {
    out[0] = 'A'; out[1] = '\0';
    if (!label || !*label) return;
    int oi = 0;
    int word_start = 1;
    for (const char *p = label; *p && oi < 2; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == ' ' || c == '-' || c == '_') {
            word_start = 1;
        } else if (word_start && isalnum(c)) {
            out[oi++] = (char)toupper(c);
            word_start = 0;
        }
    }
    if (oi == 1) {
        for (const char *p = label + 1; *p && oi < 2; p++) {
            if (isalnum((unsigned char)*p)) out[oi++] = (char)toupper((unsigned char)*p);
        }
    }
    out[oi] = '\0';
}

static void draw_app_icon(uint32_t *px, int stride_px, int ox, int oy, app_entry_t *app) {
    ensure_app_icon(app);
    int dst_sz = sc_min(ICON_SIZE, 24);
    int rad = sc_min(20, 5);
    rect_t ir = {ox, oy, dst_sz, dst_sz};
    if (app->icon_state == 1) {
        uint8_t a_tl = (uint8_t)(app->icon_px[2 * ICON_SIZE + 2] >> 24);
        uint8_t a_tr = (uint8_t)(app->icon_px[2 * ICON_SIZE + (ICON_SIZE - 3)] >> 24);
        uint8_t a_bl = (uint8_t)(app->icon_px[(ICON_SIZE - 3) * ICON_SIZE + 2] >> 24);
        uint8_t a_br = (uint8_t)(app->icon_px[(ICON_SIZE - 3) * ICON_SIZE + (ICON_SIZE - 3)] >> 24);
        int transparent_corners = (a_tl < 64 && a_tr < 64 && a_bl < 64 && a_br < 64);
        blit_icon_squircle(px, stride_px, ox, oy, app->icon_px, !transparent_corners);
        if (!transparent_corners) {
            draw_rounded_rect(px, stride_px, ir, rad, 0x00000000, 0xFF2F3840);
        }
        return;
    }
    static const uint32_t kTiles[4] = {0xFF1D3342, 0xFF222D38, 0xFF24352F, 0xFF2B2C38};
    uint32_t h = 0;
    for (const char *p = app->filename; *p; p++) h = h * 31U + (unsigned char)*p;
    draw_rounded_rect(px, stride_px, ir, rad, kTiles[h & 3U], 0xFF364654);
    char mono[4];
    make_monogram(app->label, mono);
    draw_ft_text_centered(px, stride_px, ir, mono, 0xFFD8E6F0, g_face_medium, sc_min(34, 14));
}

static void draw_icon_apps_grid(uint32_t *px, int stride_px, int cx, int cy, uint32_t col) {
    int s = sc_min(16, 6);
    int g = sc_min(6, 2);
    int r = sc_min(3, 1);
    draw_rounded_rect(px, stride_px, (rect_t){cx - s - g / 2, cy - s - g / 2, s, s}, r, col, 0);
    draw_rounded_rect(px, stride_px, (rect_t){cx + g / 2, cy - s - g / 2, s, s}, r, col, 0);
    draw_rounded_rect(px, stride_px, (rect_t){cx - s - g / 2, cy + g / 2, s, s}, r, col, 0);
    draw_rounded_rect(px, stride_px, (rect_t){cx + g / 2, cy + g / 2, s, s}, r, col, 0);
}

static void draw_icon_settings_sliders(uint32_t *px, int stride_px, int cx, int cy, uint32_t col) {
    int hw = sc_min(20, 8);
    int lx = cx - hw;
    int w = hw * 2;
    int th = sc_min(4, 2);
    int kr = sc_min(6, 2);
    int sp = sc_min(12, 5);
    fill_rect(px, stride_px, lx, cy - sp - th / 2, w, th, col);
    draw_circle(px, stride_px, cx - sc_min(6, 2), cy - sp, kr, col);
    fill_rect(px, stride_px, lx, cy - th / 2, w, th, col);
    draw_circle(px, stride_px, cx + sc_min(8, 3), cy, kr, col);
    fill_rect(px, stride_px, lx, cy + sp - th / 2, w, th, col);
    draw_circle(px, stride_px, cx - sc_min(2, 1), cy + sp, kr, col);
}

static void draw_icon_hamburger(uint32_t *px, int stride_px, int lx, int cy, uint32_t col) {
    int w = sc_min(40, 16);
    int h = sc_min(5, 2);
    int sp = sc_min(14, 5);
    fill_rect(px, stride_px, lx, cy - sp - h / 2, w, h, col);
    fill_rect(px, stride_px, lx, cy - h / 2,      w, h, col);
    fill_rect(px, stride_px, lx, cy + sp - h / 2, w, h, col);
}

static void draw_icon_dots_v(uint32_t *px, int stride_px, int cx, int cy, uint32_t col) {
    int dr = sc_min(6, 3);
    int sp = sc_min(24, 10);
    draw_circle(px, stride_px, cx, cy - sp, dr, col);
    draw_circle(px, stride_px, cx, cy,      dr, col);
    draw_circle(px, stride_px, cx, cy + sp, dr, col);
}

static void draw_icon_rescan(uint32_t *px, int stride_px, int cx, int cy, uint32_t col) {
    float sf = (float)g_win_w / 1440.0f;
    if (sf < 0.45f) sf = 0.45f;
    int lim = (int)(22.0f * sf);
    float r_in = 12.0f * sf;
    float r_out = 16.5f * sf;
    for (int dy = -lim; dy <= lim; dy++) {
        int py = cy + dy;
        if (py < 0 || py >= g_win_h) continue;
        for (int dx = -lim; dx <= lim; dx++) {
            int px_x = cx + dx;
            if (px_x < 0 || px_x >= g_win_w) continue;
            if ((float)dx > 3.0f * sf && (float)dy < -3.0f * sf && (float)(dx - dy) > 6.0f * sf) continue;
            float r = sqrtf((float)(dx * dx + dy * dy));
            float d_in = r - r_in;
            float d_out = r_out - r;
            float band = (d_in < d_out) ? d_in : d_out;
            if (band > -0.5f) {
                float c = band + 0.5f;
                if (c > 1.0f) c = 1.0f;
                blend_pixel(&px[py * stride_px + px_x], col, (uint8_t)(c * 255.0f));
            }
        }
    }
    draw_thick_line(px, stride_px, (float)cx + 4.0f * sf, (float)cy - 15.0f * sf,
                    (float)cx + 15.0f * sf, (float)cy - 15.0f * sf, 2.0f * sf, col);
    draw_thick_line(px, stride_px, (float)cx + 15.0f * sf, (float)cy - 15.0f * sf,
                    (float)cx + 15.0f * sf, (float)cy - 4.0f * sf, 2.0f * sf, col);
}

static void draw_icon_wifi(uint32_t *px, int stride_px, int cx, int cy, uint32_t col) {
    /* Three crisp anti-aliased BB10 Wi-Fi arcs above a base dot */
    float sf = (float)g_win_w / 1440.0f;
    if (sf < 0.45f) sf = 0.45f;
    int dot_y = cy + sc_min(11, 5);
    draw_circle(px, stride_px, cx, dot_y, sc_min(3, 2), col);
    const float kRMin[3] = {10.5f * sf, 18.5f * sf, 26.5f * sf};
    const float kRMax[3] = {13.5f * sf, 21.5f * sf, 29.5f * sf};
    int dy0 = -(int)(23.0f * sf);
    int dy1 = sc_min(11, 5);
    int dxl = (int)(25.0f * sf);
    for (int dy = dy0; dy <= dy1; dy++) {
        int py = cy + dy;
        if (py < 0 || py >= g_win_h) continue;
        int ady = py - dot_y;
        if (ady > 0) continue;
        for (int dx = -dxl; dx <= dxl; dx++) {
            int px_x = cx + dx;
            if (px_x < 0 || px_x >= g_win_w) continue;
            int abs_dx = dx < 0 ? -dx : dx;
            if (abs_dx > -ady) continue;
            float r = sqrtf((float)(dx * dx + ady * ady));
            float cov = 0.0f;
            for (int i = 0; i < 3; i++) {
                float d_in = r - kRMin[i];
                float d_out = kRMax[i] - r;
                float band = (d_in < d_out) ? d_in : d_out;
                if (band > -0.5f) {
                    float c = band + 0.5f;
                    if (c > 1.0f) c = 1.0f;
                    if (c > cov) cov = c;
                }
            }
            if (cov > 0.0f) {
                blend_pixel(&px[py * stride_px + px_x], col, (uint8_t)(cov * 255.0f));
            }
        }
    }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int sanitize_apk_name(const char *in, char *out, size_t out_sz) {
    if (!in || !*in || !out || out_sz < 6) return -1;
    char dec[256];
    size_t di = 0;
    for (size_t i = 0; in[i] && di + 1 < sizeof(dec); i++) {
        if (in[i] == '%' && in[i + 1] && in[i + 2]) {
            int h1 = hex_val(in[i + 1]);
            int h2 = hex_val(in[i + 2]);
            if (h1 >= 0 && h2 >= 0) {
                dec[di++] = (char)((h1 << 4) | h2);
                i += 2;
                continue;
            }
        } else if (in[i] == '+') {
            dec[di++] = ' ';
            continue;
        }
        dec[di++] = in[i];
    }
    dec[di] = '\0';

    const char *base = dec;
    const char *sl = strrchr(dec, '/');
    if (sl) base = sl + 1;
    const char *bs = strrchr(base, '\\');
    if (bs) base = bs + 1;

    if (!base[0] || base[0] == '.' || strstr(base, "..") != NULL) return -1;
    size_t oi = 0;
    for (size_t i = 0; base[i] && oi + 1 < out_sz; i++) {
        unsigned char c = (unsigned char)base[i];
        if (isalnum(c) || c == '.' || c == '-' || c == '_') {
            out[oi++] = (char)c;
        } else if (c == ' ') {
            out[oi++] = '-';
        }
    }
    out[oi] = '\0';
    if (oi < 5 || strcasecmp(out + oi - 4, ".apk") != 0) return -1;
    return 0;
}

static void detect_local_ip(char *out, size_t out_sz) {
    snprintf(out, out_sz, "127.0.0.1");
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0 || !ifap) return;
    char fallback_ip[64] = "";
    for (struct ifaddrs *ifa = ifap; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        char buf[INET_ADDRSTRLEN] = "";
        if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) continue;
        if (strcmp(buf, "127.0.0.1") == 0) continue;
        if (strncmp(buf, "169.254.", 8) != 0) {
            snprintf(out, out_sz, "%s", buf);
            freeifaddrs(ifap);
            return;
        }
        if (!fallback_ip[0]) snprintf(fallback_ip, sizeof(fallback_ip), "%s", buf);
    }
    freeifaddrs(ifap);
    if (fallback_ip[0]) snprintf(out, out_sz, "%s", fallback_ip);
}

static void send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static void send_http_resp(int fd, int code, const char *status_txt,
                           const char *ctype, const char *body, size_t body_len) {
    char hdr[384];
    int hl = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n"
                      "Cache-Control: no-store\r\n\r\n",
                      code, status_txt, ctype, body_len);
    if (hl > 0) send_all(fd, hdr, (size_t)hl);
    if (body && body_len > 0) send_all(fd, body, body_len);
}

static const char *kWifiHtml =
    "<!doctype html><html><head><meta charset='utf-8'>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<title>BB10 Android 7 - Wi-Fi Bridge</title>"
    "<style>"
    "*{box-sizing:border-box;}"
    "body{margin:0;padding:0 0 74px;font-family:'Slate Pro','Segoe UI','Roboto','Helvetica Neue',sans-serif;"
    "background:#000000;color:#f0f0f0;-webkit-font-smoothing:antialiased;}"
    ".tb{background:#323232;}"
    ".tbi{max-width:780px;margin:0 auto;padding:12px 18px;display:flex;align-items:center;justify-content:space-between;gap:12px;}"
    ".tb-title{font-size:21px;font-weight:700;color:#f0f0f0;}"
    ".tb-sub{font-size:14px;color:#969696;margin-top:2px;}"
    ".stat{display:inline-flex;align-items:center;gap:6px;background:#282828;border:1px solid #3a3a3a;"
    "border-radius:2px;padding:5px 12px;font-size:12px;font-weight:700;color:#f0f0f0;letter-spacing:0.5px;white-space:nowrap;}"
    ".dot{width:8px;height:8px;border-radius:50%;background:#00b800;display:inline-block;}"
    ".bar{height:3px;width:100%;background:#191919;overflow:hidden;}"
    ".fill{height:100%;width:0%;background:#0092cc;transition:width .1s;}"
    ".wrap{max-width:780px;margin:0 auto;}"
    ".sh{padding:18px 18px 9px;font-size:16px;font-weight:700;color:#f0f0f0;border-bottom:2px solid #0092cc;"
    "display:flex;align-items:center;justify-content:space-between;gap:10px;}"
    ".sh-meta{font-size:13px;font-weight:400;color:#969696;}"
    ".sec{padding:14px 18px;border-bottom:1px solid #2a2a2a;}"
    ".drop{display:flex;flex-direction:column;align-items:center;justify-content:center;gap:12px;width:100%;"
    "background:#141414;border:1px solid #2a2a2a;border-left:3px solid #0092cc;border-radius:2px;"
    "padding:26px 16px;text-align:center;cursor:pointer;transition:background .12s,border-color .12s;}"
    ".drop:hover,.drop.drag{background:#0b3547;border:2px solid #00a8df;padding:25px 15px;}"
    "input[type=file]{display:none;}"
    ".d-title{font-size:18px;font-weight:700;color:#f0f0f0;}"
    ".cta{display:inline-block;background:#0092cc;color:#ffffff;border-radius:2px;padding:10px 22px;"
    "font-size:15px;font-weight:700;}"
    ".drop:active .cta{background:#087099;}"
    ".meta{font-size:14px;color:#969696;}"
    ".row{display:flex;justify-content:space-between;align-items:center;gap:12px;padding:14px 18px;"
    "background:#000000;border-bottom:1px solid #2a2a2a;transition:background .1s;}"
    ".row:hover{background:#0b3547;}"
    ".row-l{display:flex;align-items:center;gap:12px;min-width:0;}"
    ".ico{width:40px;height:40px;border-radius:2px;background:#282828;border:1px solid #3a3a3a;flex:0 0 40px;"
    "display:flex;align-items:center;justify-content:center;}"
    ".app-n{font-size:17px;font-weight:700;color:#f0f0f0;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;}"
    ".app-m{font-size:14px;color:#969696;margin-top:3px;}"
    ".btn-del{background:#282828;color:#d60000;border:1px solid #3a3a3a;padding:8px 16px;border-radius:2px;"
    "font-size:14px;font-weight:700;cursor:pointer;flex:0 0 auto;}"
    ".btn-del:hover,.btn-del:active{background:#3a0c0c;border-color:#d60000;}"
    ".empty{padding:24px 18px;font-size:15px;color:#7d7d7d;text-align:center;border-bottom:1px solid #2a2a2a;}"
    ".ab{position:fixed;left:0;right:0;bottom:0;height:48px;background:#191919;border-top:1px solid #2a2a2a;"
    "display:flex;align-items:center;justify-content:space-between;z-index:20;overflow:visible;}"
    ".abi{width:100%;max-width:780px;margin:0 auto;height:48px;display:flex;align-items:center;justify-content:space-between;overflow:visible;}"
    ".ab-l{width:76px;height:48px;display:flex;align-items:center;justify-content:center;gap:6px;background:transparent;"
    "border:0;color:#f0f0f0;cursor:pointer;position:relative;padding:0;}"
    ".ab-l svg.slant{position:absolute;right:0;top:5px;}"
    ".ab-sig{width:56px;height:56px;margin-top:-12px;border-radius:50%;background:#0092cc;border:0;color:#ffffff;"
    "display:flex;align-items:center;justify-content:center;cursor:pointer;box-shadow:none;}"
    ".ab-sig:active{background:#087099;}"
    ".ab-r{width:64px;height:48px;display:flex;align-items:center;justify-content:center;background:transparent;"
    "border:0;color:#f0f0f0;cursor:pointer;font-size:22px;}"
    ".scrim{position:fixed;inset:0;background:rgba(0,0,0,0.6);display:none;z-index:30;}"
    ".dr{position:fixed;top:0;bottom:0;width:252px;background:#141414;display:none;z-index:40;flex-direction:column;}"
    ".dr.left{left:0;width:240px;border-right:1px solid #2a2a2a;}"
    ".dr.right{right:0;border-left:1px solid #2a2a2a;}"
    ".dr-h{padding:16px;font-size:18px;font-weight:700;color:#f0f0f0;border-bottom:2px solid #0092cc;}"
    ".dr-item{padding:15px 16px;font-size:16px;color:#f0f0f0;border-bottom:1px solid #2a2a2a;background:transparent;"
    "border-left:0;border-right:0;border-top:0;text-align:left;width:100%;cursor:pointer;}"
    ".dr-item.active{background:#0092cc;color:#ffffff;font-weight:700;}"
    ".dr-item:hover:not(.active){background:#0b3547;}"
    ".dr-foot{margin-top:auto;padding:12px 16px;font-size:13px;color:#7d7d7d;border-top:1px solid #2a2a2a;}"
    "</style></head><body>"
    "<div class='tb'><div class='tbi'>"
    "<div><div class='tb-title'>BB10 Android 7</div>"
    "<div class='tb-sub'>Wi-Fi APK Bridge &middot; BlackBerry Passport</div></div>"
    "<div class='stat'><span class='dot'></span>ONLINE</div>"
    "</div></div>"
    "<div class='bar' id='pb'><div class='fill' id='pf'></div></div>"
    "<div class='wrap'>"
    "<div class='sh'><span>INSTALL APK</span><span class='sh-meta'>.apk &middot; max 256 MB</span></div>"
    "<div class='sec'><label class='drop' id='dz'><input id='fi' type='file' accept='.apk'>"
    "<svg width='28' height='28' viewBox='0 0 24 24' fill='none' stroke='#0092cc' stroke-width='2' stroke-linecap='round' stroke-linejoin='round'>"
    "<path d='M12 16V4'/><path d='M7 9l5-5 5 5'/><path d='M4 17v2a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2v-2'/></svg>"
    "<div class='d-title'>Drop an .apk file here</div>"
    "<span class='cta'>Choose .apk File</span>"
    "<div class='meta' id='st'>Ready to install</div></label></div>"
    "<div class='sh'><span>INSTALLED APPS</span><span class='sh-meta' id='cnt'>0 apps</span></div>"
    "<div id='list'><div class='empty'>Loading...</div></div>"
    "</div>"
    "<div class='ab'><div class='abi'>"
    "<button class='ab-l' type='button' onclick=\"openDr('ld')\" title='Navigation'>"
    "<svg width='20' height='20' viewBox='0 0 24 24' stroke='#f0f0f0' stroke-width='2.2' stroke-linecap='round'>"
    "<line x1='3' y1='6' x2='17' y2='6'/><line x1='3' y1='12' x2='17' y2='12'/><line x1='3' y1='18' x2='17' y2='18'/></svg>"
    "<svg class='slant' width='10' height='38' viewBox='0 0 10 38'>"
    "<line x1='1' y1='37' x2='9' y2='1' stroke='#0092cc' stroke-width='2'/></svg></button>"
    "<button class='ab-sig' type='button' onclick='fi.click()' title='Upload APK'>"
    "<svg width='24' height='24' viewBox='0 0 24 24' fill='none' stroke='#ffffff' stroke-width='2.2' stroke-linecap='round' stroke-linejoin='round'>"
    "<path d='M12 16V4'/><path d='M7 9l5-5 5 5'/><path d='M4 17v2a2 2 0 0 0 2 2h12a2 2 0 0 0 2-2v-2'/></svg></button>"
    "<button class='ab-r' type='button' onclick=\"openDr('rd')\" title='Actions'>&#8942;</button>"
    "</div></div>"
    "<div class='scrim' id='sc' onclick='closeDr()'></div>"
    "<div class='dr left' id='ld'><div class='dr-h'>BB10 Android 7</div>"
    "<button class='dr-item active' type='button' onclick='closeDr()'>Wi-Fi APK Bridge</button>"
    "<button class='dr-item' type='button' onclick='fi.click();closeDr()'>Upload APK File</button>"
    "<button class='dr-item' type='button' onclick='load();closeDr()'>Refresh App List</button>"
    "<div class='dr-foot'>Manager v" MANAGER_VERSION " &middot; Android 7.1.2</div></div>"
    "<div class='dr right' id='rd'><div class='dr-h'>Actions</div>"
    "<button class='dr-item' type='button' onclick='load();closeDr()'>Refresh List</button>"
    "<button class='dr-item' type='button' onclick='fi.click();closeDr()'>Upload APK</button>"
    "<div class='dr-foot'>Runtime: /var/bb10-android7-root/aosp7/apks</div></div>"
    "<script>"
    "const fi=document.getElementById('fi'),dz=document.getElementById('dz'),st=document.getElementById('st'),"
    "pf=document.getElementById('pf'),ls=document.getElementById('list'),cnt=document.getElementById('cnt'),"
    "sc=document.getElementById('sc'),ld=document.getElementById('ld'),rd=document.getElementById('rd');"
    "function esc(s){return s.replace(/[&<>\"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]));}"
    "function openDr(id){closeDr();sc.style.display='block';document.getElementById(id).style.display='flex';}"
    "function closeDr(){sc.style.display='none';ld.style.display='none';rd.style.display='none';}"
    "async function load(){const r=await fetch('/api/apps');const a=await r.json();"
    "cnt.textContent=a.length===1?'1 app':a.length+' apps';"
    "ls.innerHTML=a.length?a.map(x=>`<div class='row'><div class='row-l'><div class='ico'>"
    "<svg width='18' height='18' viewBox='0 0 24 24' fill='none' stroke='#0092cc' stroke-width='2' stroke-linecap='round' stroke-linejoin='round'>"
    "<rect x='5' y='4' width='14' height='16' rx='2'/><path d='M9 9h6'/><path d='M9 13h6'/></svg></div>"
    "<div style='min-width:0'><div class='app-n'>${esc(x.name)}</div>"
    "<div class='app-m'>${(x.size/1048576).toFixed(2)} MB &middot; Runtime</div></div></div>"
    "<button class='btn-del' type='button' onclick=\"delApk('${encodeURIComponent(x.name)}')\">Remove</button></div>`).join(''):'<div class=empty>No APKs installed</div>';}"
    "async function delApk(n){if(!confirm('Remove APK?'))return;await fetch('/delete?name='+n,{method:'POST'});load();}"
    "function upload(f){if(!f||!f.name.toLowerCase().endsWith('.apk')){st.textContent='Please select a valid .apk file';return;}"
    "pf.style.width='0%';st.textContent='Uploading '+f.name+' (0%)...';"
    "const x=new XMLHttpRequest();x.open('POST','/upload?name='+encodeURIComponent(f.name));"
    "x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded*100/e.total);pf.style.width=p+'%';st.textContent='Uploading '+f.name+' ('+p+'%)...';}};"
    "x.onload=()=>{if(x.status===200){pf.style.width='100%';st.textContent='Installed '+f.name;setTimeout(()=>{pf.style.width='0%';},1200);}else{pf.style.width='0%';st.textContent='Failed: '+x.responseText;}load();};"
    "x.onerror=()=>{pf.style.width='0%';st.textContent='Upload error';};x.send(f);}"
    "fi.onchange=()=>{if(fi.files[0])upload(fi.files[0]);fi.value='';};"
    "dz.ondragenter=e=>{e.preventDefault();dz.classList.add('drag');};"
    "dz.ondragover=e=>{e.preventDefault();dz.classList.add('drag');};"
    "dz.ondragleave=e=>{if(!dz.contains(e.relatedTarget))dz.classList.remove('drag');};"
    "dz.ondrop=e=>{e.preventDefault();dz.classList.remove('drag');if(e.dataTransfer.files[0])upload(e.dataTransfer.files[0]);};"
    "load();</script></body></html>";

static void handle_wifi_client(int cfd) {
    char req[4096];
    size_t used = 0;
    size_t hdr_end = 0;
    while (used + 1 < sizeof(req)) {
        ssize_t n = recv(cfd, req + used, sizeof(req) - 1 - used, 0);
        if (n <= 0) break;
        used += (size_t)n;
        req[used] = '\0';
        char *eoh = strstr(req, "\r\n\r\n");
        if (eoh) {
            hdr_end = (size_t)(eoh - req) + 4;
            break;
        }
    }
    if (hdr_end == 0) {
        close(cfd);
        return;
    }

    char method[16] = "", target[512] = "";
    sscanf(req, "%15s %511s", method, target);

    char *qmark = strchr(target, '?');
    const char *query = qmark ? qmark + 1 : "";
    if (qmark) *qmark = '\0';

    if (strcmp(method, "GET") == 0 && strcmp(target, "/") == 0) {
        send_http_resp(cfd, 200, "OK", "text/html; charset=utf-8", kWifiHtml, strlen(kWifiHtml));
        close(cfd);
        return;
    }

    if (strcmp(method, "GET") == 0 && strcmp(target, "/api/apps") == 0) {
        char json[8192];
        size_t pos = 0;
        pos += (size_t)snprintf(json + pos, sizeof(json) - pos, "[");
        DIR *d = opendir(AOSP7_APKS_DIR);
        int first = 1;
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL && pos + 320 < sizeof(json)) {
                const char *nm = ent->d_name;
                size_t nl = strlen(nm);
                if (nm[0] == '.' || nl <= 4 || strcasecmp(nm + nl - 4, ".apk") != 0) continue;
                char fp[512];
                snprintf(fp, sizeof(fp), "%s/%s", AOSP7_APKS_DIR, nm);
                struct stat st;
                if (stat(fp, &st) != 0 || !S_ISREG(st.st_mode)) continue;
                pos += (size_t)snprintf(json + pos, sizeof(json) - pos,
                                        "%s{\"name\":\"%s\",\"size\":%llu}",
                                        first ? "" : ",", nm, (unsigned long long)st.st_size);
                first = 0;
            }
            closedir(d);
        }
        pos += (size_t)snprintf(json + pos, sizeof(json) - pos, "]");
        send_http_resp(cfd, 200, "OK", "application/json", json, pos);
        close(cfd);
        return;
    }

    /* Parse query name= parameter */
    char raw_name[256] = "";
    const char *np = strstr(query, "name=");
    if (np) {
        np += 5;
        size_t ri = 0;
        while (np[ri] && np[ri] != '&' && ri + 1 < sizeof(raw_name)) {
            raw_name[ri] = np[ri];
            ri++;
        }
        raw_name[ri] = '\0';
    }
    char safe_name[256] = "";

    if (strcmp(method, "POST") == 0 && strcmp(target, "/delete") == 0) {
        if (sanitize_apk_name(raw_name, safe_name, sizeof(safe_name)) != 0) {
            const char *err = "{\"ok\":false,\"error\":\"invalid name\"}";
            send_http_resp(cfd, 400, "Bad Request", "application/json", err, strlen(err));
            close(cfd);
            return;
        }
        char dst[512];
        snprintf(dst, sizeof(dst), "%s/%s", AOSP7_APKS_DIR, safe_name);
        if (unlink(dst) == 0) {
            snprintf(g_wifi_last_msg, sizeof(g_wifi_last_msg), "Removed %s via Wi-Fi", safe_name);
            g_wifi_rescan_needed = 1;
            const char *ok = "{\"ok\":true}";
            send_http_resp(cfd, 200, "OK", "application/json", ok, strlen(ok));
        } else {
            const char *err = "{\"ok\":false,\"error\":\"unlink failed\"}";
            send_http_resp(cfd, 404, "Not Found", "application/json", err, strlen(err));
        }
        close(cfd);
        return;
    }

    if (strcmp(method, "POST") == 0 && strcmp(target, "/upload") == 0) {
        long long content_len = -1;
        for (char *p = req; p < req + hdr_end; ) {
            char *nl = strstr(p, "\r\n");
            if (!nl) break;
            if (strncasecmp(p, "Content-Length:", 15) == 0) {
                content_len = atoll(p + 15);
                break;
            }
            p = nl + 2;
        }
        if (content_len <= 4 || content_len > (256LL * 1024LL * 1024LL) ||
            sanitize_apk_name(raw_name, safe_name, sizeof(safe_name)) != 0) {
            const char *err = "{\"ok\":false,\"error\":\"invalid upload\"}";
            send_http_resp(cfd, 400, "Bad Request", "application/json", err, strlen(err));
            close(cfd);
            return;
        }

        char tmp_path[512], dst_path[512];
        snprintf(tmp_path, sizeof(tmp_path), "%s/%s.tmp", AOSP7_APKS_DIR, safe_name);
        snprintf(dst_path, sizeof(dst_path), "%s/%s", AOSP7_APKS_DIR, safe_name);
        int out_fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0664);
        if (out_fd < 0) {
            const char *err = "{\"ok\":false,\"error\":\"write open failed\"}";
            send_http_resp(cfd, 500, "Internal Error", "application/json", err, strlen(err));
            close(cfd);
            return;
        }

        long long received = 0;
        int bad_sig = 0;
        uint8_t magic[2] = {0, 0};
        size_t in_hdr_body = used - hdr_end;
        if (in_hdr_body > 0) {
            size_t to_w = ((long long)in_hdr_body > content_len) ? (size_t)content_len : in_hdr_body;
            for (size_t i = 0; i < to_w && received + (long long)i < 2; i++) {
                magic[received + (long long)i] = (uint8_t)req[hdr_end + i];
            }
            if (write(out_fd, req + hdr_end, to_w) != (ssize_t)to_w) bad_sig = 1;
            received += (long long)to_w;
        }

        char chunk[32768];
        while (!bad_sig && received < content_len) {
            long long rem = content_len - received;
            size_t ask = (rem < (long long)sizeof(chunk)) ? (size_t)rem : sizeof(chunk);
            ssize_t n = recv(cfd, chunk, ask, 0);
            if (n <= 0) break;
            for (ssize_t i = 0; i < n && received + i < 2; i++) {
                magic[received + i] = (uint8_t)chunk[i];
            }
            size_t off = 0;
            while (off < (size_t)n) {
                ssize_t w = write(out_fd, chunk + off, (size_t)n - off);
                if (w <= 0) { bad_sig = 1; break; }
                off += (size_t)w;
            }
            received += n;
        }
        close(out_fd);

        if (bad_sig || received != content_len || magic[0] != 'P' || magic[1] != 'K') {
            unlink(tmp_path);
            const char *err = "{\"ok\":false,\"error\":\"corrupt or non-APK upload\"}";
            send_http_resp(cfd, 400, "Bad Request", "application/json", err, strlen(err));
            close(cfd);
            return;
        }
        chmod(tmp_path, 0664);
        if (rename(tmp_path, dst_path) != 0) {
            unlink(tmp_path);
            const char *err = "{\"ok\":false,\"error\":\"rename failed\"}";
            send_http_resp(cfd, 500, "Internal Error", "application/json", err, strlen(err));
            close(cfd);
            return;
        }
        snprintf(g_wifi_last_msg, sizeof(g_wifi_last_msg), "Installed %s via Wi-Fi", safe_name);
        g_wifi_rescan_needed = 1;
        const char *ok = "{\"ok\":true}";
        send_http_resp(cfd, 200, "OK", "application/json", ok, strlen(ok));
        close(cfd);
        return;
    }

    const char *nf = "Not Found";
    send_http_resp(cfd, 404, "Not Found", "text/plain", nf, strlen(nf));
    close(cfd);
}

static void *wifi_bridge_thread(void *arg) {
    (void)arg;
    while (g_wifi_running && g_wifi_listen_fd >= 0) {
        int lfd = g_wifi_listen_fd;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(lfd, &rfds);
        struct timeval tv = {0, 250000};
        int r = select(lfd + 1, &rfds, NULL, NULL, &tv);
        if (r > 0 && FD_ISSET(lfd, &rfds)) {
            int cfd = accept(lfd, NULL, NULL);
            if (cfd >= 0) handle_wifi_client(cfd);
        }
    }
    return NULL;
}

static void start_wifi_bridge(void) {
    if (g_wifi_running) return;
    detect_local_ip(g_wifi_ip, sizeof(g_wifi_ip));
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        snprintf(g_status, sizeof(g_status), "Wi-Fi Bridge socket failed");
        return;
    }
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(8080);
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(s, 8) != 0) {
        close(s);
        snprintf(g_status, sizeof(g_status), "Wi-Fi Bridge port 8080 busy");
        return;
    }
    g_wifi_listen_fd = s;
    g_wifi_running = 1;

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&g_wifi_thread, &attr, wifi_bridge_thread, NULL) != 0) {
        pthread_attr_destroy(&attr);
        g_wifi_running = 0;
        close(g_wifi_listen_fd);
        g_wifi_listen_fd = -1;
        snprintf(g_status, sizeof(g_status), "Wi-Fi Bridge thread failed");
        return;
    }
    pthread_attr_destroy(&attr);
    snprintf(g_status, sizeof(g_status), "Wi-Fi Bridge: http://%s:8080", g_wifi_ip);
}

static void stop_wifi_bridge(void) {
    if (!g_wifi_running && g_wifi_listen_fd < 0) return;
    g_wifi_running = 0;
    if (g_wifi_listen_fd >= 0) {
        int fd = g_wifi_listen_fd;
        g_wifi_listen_fd = -1;
        close(fd);
    }
    snprintf(g_status, sizeof(g_status), "Wi-Fi Bridge stopped");
}

static int hit_rect(rect_t r, int x, int y) {
    return x >= r.x && x < (r.x + r.w) && y >= r.y && y < (r.y + r.h);
}

/* UI Layout Constants - BB10.3 Cascades + BBTube Fundamentals (1440 base, Q20/Passport scaled) */
#define ROWS_PER_PAGE 5

static void row_rects(int idx, rect_t *row_box, rect_t *btn_launch, rect_t *btn_pin) {
    int y_hdr = g_wifi_running ? 244 : 128;
    int y_base = y_hdr + 66;
    int y = y_base + idx * 176;
    *row_box = sc_rect(0, y, 1440, 176);
    *btn_launch = sc_rect(956, y + 49, 224, 78);
    *btn_pin = sc_rect(1200, y + 49, 204, 78);
}

static void draw_section_header(uint32_t *px, int stride_px, int y_v, const char *title) {
    int y = sc(y_v);
    draw_ft_text(px, stride_px, sc(36), y + sc(40), title, 0xFFF0F0F0, g_face_medium, sc_min(36, 16), sc(900));
    fill_rect(px, stride_px, 0, y + sc(54), g_win_w, sc_min(6, 2), 0xFF0092CC);
}

static void render_frame(void) {
    if (g_handed_off || !g_swin) return;
    screen_buffer_t buf = g_sbuf[g_cur_buf];
    void *ptr = NULL;
    int stride = 0;
    if (screen_get_buffer_property_pv(buf, SCREEN_PROPERTY_POINTER, &ptr) != 0 || !ptr) return;
    if (screen_get_buffer_property_iv(buf, SCREEN_PROPERTY_STRIDE, &stride) != 0 || stride <= 0) return;

    uint32_t *px = (uint32_t *)ptr;
    int stride_px = stride / 4;

    /* BB10.3 Cascades + BBTube Exact Design Tokens (ARGB -> BGRA memory layout) */
    const uint32_t C_BG           = 0xFF000000;
    const uint32_t C_TITLE_BAR    = 0xFF323232;
    const uint32_t C_CHROME       = 0xFF191919;
    const uint32_t C_DRAWER       = 0xF5141414;
    const uint32_t C_SCRIM        = 0x99000000;
    const uint32_t C_SURFACE      = 0xFF282828;
    const uint32_t C_SURFACE_BD   = 0xFF3A3A3A;
    const uint32_t C_DIVIDER      = 0xFF2A2A2A;
    const uint32_t C_TEXT         = 0xFFF0F0F0;
    const uint32_t C_MUTED        = 0xFF969696;
    const uint32_t C_TERTIARY     = 0xFF7D7D7D;
    const uint32_t C_PRIMARY      = 0xFF0092CC;
    const uint32_t C_HIGHLIGHT    = 0xFF00A8DF;
    const uint32_t C_OK           = 0xFF00B800;
    const uint32_t C_WARN         = 0xFFE6B400;
    const uint32_t C_ERR          = 0xFFD60000;

    fill_rect(px, stride_px, 0, 0, g_win_w, g_win_h, C_BG);

    /* 1. Flat BB10.3 TitleBar (y = 0..118) */
    fill_rect(px, stride_px, 0, 0, g_win_w, sc(118), C_TITLE_BAR);
    draw_ft_text(px, stride_px, sc(36), sc(76), "BB10 Android 7", C_TEXT, g_face_medium, sc_min(52, 24), sc(600));

    int ready_ok = (strcmp(g_runtime_status, "READY") == 0);
    int badge_fs = sc_min(26, 13);
    int st_tw = measure_ft_text(g_runtime_status, g_face_medium, badge_fs);
    int badge_w = sc(56) + st_tw;
    int badge_x = g_win_w - sc(36) - badge_w;
    int rad6 = sc_min(6, 2);
    draw_rounded_rect(px, stride_px, (rect_t){badge_x, sc(32), badge_w, sc(54)}, rad6, C_SURFACE, C_SURFACE_BD);
    draw_circle(px, stride_px, badge_x + sc(22), sc(59), sc_min(7, 3), ready_ok ? C_OK : C_ERR);
    draw_ft_text(px, stride_px, badge_x + sc(40), sc(68), g_runtime_status, C_TEXT, g_face_medium, badge_fs, st_tw + sc(8));

    char hdr_sub[128];
    snprintf(hdr_sub, sizeof(hdr_sub), "Android %s  \xE2\x80\xA2  v%s", g_android_rel, MANAGER_VERSION);
    int sub_fs = sc_min(28, 13);
    int sub_w = measure_ft_text(hdr_sub, g_face_light, sub_fs);
    draw_ft_text(px, stride_px, badge_x - sc(22) - sub_w, sc(68), hdr_sub, C_MUTED, g_face_light, sub_fs, sc(520));

    int pre_st = (g_prewarm_active && g_apphost_state) ? g_apphost_state() : -1;

    /* 2. Top 3dp Non-Blurring Accent Loading Bar (y = 118..124) */
    if (g_prewarm_active && pre_st == 0) {
        float bar_phase = (float)(monotonic_ms() % 1400) / 1400.0f;
        draw_indeterminate_bar(px, stride_px, (rect_t){0, sc(118), g_win_w, sc_min(6, 2)},
                               bar_phase, C_CHROME, C_HIGHLIGHT);
    }

    if (g_active_tab == 0) {
        /* 3. Wi-Fi Bridge MiniBar (y = 118..236, modeled after MiniPlayerBar) */
        if (g_wifi_running) {
            fill_rect(px, stride_px, 0, sc(118), g_win_w, sc(118), C_CHROME);
            fill_rect(px, stride_px, 0, sc(118), sc_min(6, 3), sc(118), C_PRIMARY);
            draw_hline(px, stride_px, 0, sc(235), g_win_w, C_DIVIDER);
            draw_circle(px, stride_px, sc(36), sc(150), sc_min(8, 3), C_OK);
            draw_ft_text(px, stride_px, sc(58), sc(160), "Wi-Fi Bridge", C_TEXT, g_face_medium, sc_min(30, 14), sc(360));
            char url[96];
            snprintf(url, sizeof(url), "http://%s:8080", g_wifi_ip);
            draw_ft_text(px, stride_px, sc(36), sc(210), url, C_HIGHLIGHT, g_face_medium, sc_min(40, 18), sc(620));
            draw_ft_text(px, stride_px, sc(670), sc(208), "Open in browser on same Wi-Fi",
                         C_MUTED, g_face_light, sc_min(26, 12), sc(540));
            rect_t btn_stop = sc_rect(1240, 144, 164, 66);
            draw_rounded_rect(px, stride_px, btn_stop, rad6, C_SURFACE, C_SURFACE_BD);
            draw_ft_text_centered(px, stride_px, btn_stop, "Stop", C_TEXT, g_face_medium, sc_min(32, 15));
        }

        /* 4. Apps Section Header (Bold text over PRIMARY bottom rule) */
        int y_hdr = g_wifi_running ? 244 : 128;
        draw_section_header(px, stride_px, y_hdr, "INSTALLED APPS");
        char cnt_str[32];
        snprintf(cnt_str, sizeof(cnt_str), "%d %s", g_app_count, g_app_count == 1 ? "app" : "apps");
        int cnt_fs = sc_min(28, 13);
        int cw = measure_ft_text(cnt_str, g_face_light, cnt_fs);
        draw_ft_text(px, stride_px, g_win_w - sc(36) - cw, sc(y_hdr + 40), cnt_str, C_MUTED, g_face_light, cnt_fs, sc(260));

        int page_size = g_wifi_running ? 4 : ROWS_PER_PAGE;
        if (g_app_count == 0) {
            int empty_y = sc(y_hdr + 100);
            draw_ft_text(px, stride_px, sc(36), empty_y + sc(48), "No APK files installed",
                         C_TEXT, g_face_medium, sc_min(42, 19), sc(1340));
            draw_ft_text(px, stride_px, sc(36), empty_y + sc(108),
                         "Tap the Wi-Fi button on the bottom ActionBar to upload .apk files.",
                         C_MUTED, g_face_light, sc_min(30, 14), sc(1340));
        } else {
            int end = g_scroll_offset + page_size;
            if (end > g_app_count) end = g_app_count;

            for (int i = g_scroll_offset; i < end; i++) {
                int row = i - g_scroll_offset;
                rect_t rbox, b_launch, b_pin;
                row_rects(row, &rbox, &b_launch, &b_pin);

                draw_app_icon(px, stride_px, sc(36), rbox.y + sc(40), &g_apps[i]);

                int is_pre = (g_prewarm_active && strcmp(g_apps[i].path, g_prewarm_apk) == 0);
                int title_fs = sc_min(48, 22);
                int title_w = measure_ft_text(g_apps[i].label, g_face_regular, title_fs);
                int max_title = is_pre ? sc(540) : sc(760);
                draw_ft_text(px, stride_px, sc(160), rbox.y + sc(78), g_apps[i].label, C_TEXT, g_face_regular, title_fs, max_title);

                if (is_pre) {
                    int px_off = sc(160) + (title_w < max_title ? title_w : max_title) + sc(18);
                    uint32_t dot_c   = (pre_st == 1) ? C_OK : (pre_st == 0 ? C_HIGHLIGHT : C_ERR);
                    const char *ptxt = (pre_st == 1) ? "Ready" : (pre_st == 0 ? "Preloading" : "Cold");
                    int pfs = sc_min(26, 12);
                    int ptw = measure_ft_text(ptxt, g_face_medium, pfs);
                    rect_t ppill = {px_off, rbox.y + sc(42), sc(48) + ptw, sc(42)};
                    draw_rounded_rect(px, stride_px, ppill, rad6, C_SURFACE, C_SURFACE_BD);
                    if (pre_st == 0) {
                        float sp_deg = (float)(monotonic_ms() % 1000) * 0.36f;
                        draw_spinner_arc(px, stride_px, ppill.x + sc(20), ppill.y + sc(21),
                                         (float)sc_min(5, 2), (float)sc_min(9, 4),
                                         sp_deg, 220.0f, 0xFF3A444E, C_HIGHLIGHT);
                    } else {
                        draw_circle(px, stride_px, ppill.x + sc(20), ppill.y + sc(21), sc_min(6, 3), dot_c);
                    }
                    draw_ft_text(px, stride_px, ppill.x + sc(35), ppill.y + sc(30), ptxt, C_TEXT, g_face_medium, pfs, ptw + sc(8));
                }

                char meta[320];
                const char *src_disp = (strcmp(g_apps[i].source, "runtime") == 0) ? "Runtime" : g_apps[i].source;
                snprintf(meta, sizeof(meta), "%s  \xE2\x80\xA2  %s", g_apps[i].filename, src_disp);
                draw_ft_text(px, stride_px, sc(160), rbox.y + sc(132), meta, C_MUTED, g_face_light, sc_min(30, 14), sc(760));

                draw_rounded_rect(px, stride_px, b_launch, rad6, C_PRIMARY, 0);
                draw_ft_text_centered(px, stride_px, b_launch, "Launch", 0xFFFFFFFF, g_face_medium, sc_min(34, 16));

                draw_rounded_rect(px, stride_px, b_pin, rad6, C_SURFACE, C_SURFACE_BD);
                draw_ft_text_centered(px, stride_px, b_pin, "Pin", C_TEXT, g_face_regular, sc_min(34, 16));

                draw_hline(px, stride_px, 0, rbox.y + rbox.h - 1, g_win_w, C_DIVIDER);
            }
        }
    } else {
        /* 5. Settings Tab (Pure #000000 canvas + BB10.3 Section Headers) */
        draw_section_header(px, stride_px, 128, "RUNTIME");

        char v_ver[64], v_os[96];
        snprintf(v_ver, sizeof(v_ver), "v%s", MANAGER_VERSION);
        snprintf(v_os, sizeof(v_os), "Android %s (API %s)", g_android_rel, g_android_sdk);
        const char *r_keys[4] = {"Manager Version", "Android Runtime", "Device Profile", "Runtime Path"};
        const char *r_vals[4] = {v_ver, v_os, g_device_model, AOSP7_ROOT_DIR};
        int val_fs = sc_min(30, 14);
        int key_fs = sc_min(34, 16);
        for (int i = 0; i < 4; i++) {
            int ry = sc(190 + i * 68);
            draw_ft_text(px, stride_px, sc(36), ry + sc(46), r_keys[i], C_TEXT, g_face_regular, key_fs, sc(520));
            int vw = measure_ft_text(r_vals[i], g_face_light, val_fs);
            int vx = g_win_w - sc(36) - (vw < sc(840) ? vw : sc(840));
            draw_ft_text(px, stride_px, vx, ry + sc(46), r_vals[i], C_MUTED, g_face_light, val_fs, sc(840));
            draw_hline(px, stride_px, 0, ry + sc(67), g_win_w, C_DIVIDER);
        }

        draw_section_header(px, stride_px, 472, "PERFORMANCE");

        rect_t r_heap = sc_rect(0, 534, 1440, 108);
        rect_t b_heap = sc_rect(1124, 550, 280, 76);
        draw_ft_text(px, stride_px, sc(36), r_heap.y + sc(48), "ART Heap Limit", C_TEXT, g_face_regular, sc_min(38, 18), sc(740));
        draw_ft_text(px, stride_px, sc(36), r_heap.y + sc(86), "Maximum Dalvik/ART Java heap (Xmx) per app", C_MUTED, g_face_light, sc_min(28, 13), sc(1040));
        char heap_val[32];
        snprintf(heap_val, sizeof(heap_val), "%d MB", g_settings.heap_mb);
        draw_rounded_rect(px, stride_px, b_heap, rad6, C_SURFACE, C_SURFACE_BD);
        draw_ft_text_centered(px, stride_px, b_heap, heap_val, C_HIGHLIGHT, g_face_medium, sc_min(34, 16));
        draw_hline(px, stride_px, 0, r_heap.y + r_heap.h - 1, g_win_w, C_DIVIDER);

        rect_t r_dpi = sc_rect(0, 642, 1440, 108);
        rect_t b_dpi = sc_rect(1124, 658, 280, 76);
        draw_ft_text(px, stride_px, sc(36), r_dpi.y + sc(48), "Display Density", C_TEXT, g_face_regular, sc_min(38, 18), sc(740));
        draw_ft_text(px, stride_px, sc(36), r_dpi.y + sc(86), "Virtual screen scaling for Android layouts", C_MUTED, g_face_light, sc_min(28, 13), sc(1040));
        char dpi_val[32];
        snprintf(dpi_val, sizeof(dpi_val), "%d DPI", g_settings.dpi);
        draw_rounded_rect(px, stride_px, b_dpi, rad6, C_SURFACE, C_SURFACE_BD);
        draw_ft_text_centered(px, stride_px, b_dpi, dpi_val, C_HIGHLIGHT, g_face_medium, sc_min(34, 16));
        draw_hline(px, stride_px, 0, r_dpi.y + r_dpi.h - 1, g_win_w, C_DIVIDER);

        rect_t r_perm = sc_rect(0, 750, 1440, 108);
        rect_t b_perm = sc_rect(1124, 766, 280, 76);
        draw_ft_text(px, stride_px, sc(36), r_perm.y + sc(48), "App Permissions", C_TEXT, g_face_regular, sc_min(38, 18), sc(740));
        draw_ft_text(px, stride_px, sc(36), r_perm.y + sc(86), "Default grant policy for Android runtime permissions", C_MUTED, g_face_light, sc_min(28, 13), sc(1040));
        int perm_on = g_settings.permissions ? 1 : 0;
        draw_rounded_rect(px, stride_px, b_perm, rad6, C_SURFACE, perm_on ? C_PRIMARY : C_WARN);
        draw_ft_text_centered(px, stride_px, b_perm, perm_on ? "Grant All" : "Restricted",
                              perm_on ? C_HIGHLIGHT : C_WARN, g_face_medium, sc_min(32, 15));
        draw_hline(px, stride_px, 0, r_perm.y + r_perm.h - 1, g_win_w, C_DIVIDER);

        draw_section_header(px, stride_px, 876, "MAINTENANCE");

        rect_t b_dal = sc_rect(36, 954, 666, 92);
        rect_t b_log = sc_rect(738, 954, 666, 92);
        draw_rounded_rect(px, stride_px, b_dal, rad6, C_SURFACE, C_WARN);
        draw_ft_text_centered(px, stride_px, b_dal, "Clear Dalvik Cache", C_WARN, g_face_medium, sc_min(34, 16));

        draw_rounded_rect(px, stride_px, b_log, rad6, C_SURFACE, C_ERR);
        draw_ft_text_centered(px, stride_px, b_log, "Clear Launch Logs", C_ERR, g_face_medium, sc_min(34, 16));

        rect_t b_pmgr = sc_rect(36, 1068, 1368, 88);
        draw_rounded_rect(px, stride_px, b_pmgr, rad6, C_SURFACE, C_SURFACE_BD);
        draw_ft_text_centered(px, stride_px, b_pmgr, "Manage Per-App Permissions", C_HIGHLIGHT, g_face_medium, sc_min(34, 16));
    }

    /* 6. Subtle Status Strip (y = 1226..1296) */
    fill_rect(px, stride_px, 0, sc(1226), g_win_w, sc(70), C_BG);
    draw_hline(px, stride_px, 0, sc(1226), g_win_w, C_DIVIDER);

    int pre_cur = (g_prewarm_active && !g_prewarm_launched && g_apphost_state) ? g_apphost_state() : -9;
    uint32_t sdot = C_TERTIARY;
    if (pre_cur == 1 || ci_strstr(g_status, "ready") || ci_strstr(g_status, "Pinned") || ci_strstr(g_status, "Saved")) {
        sdot = C_OK;
    } else if (pre_cur == 0 || ci_strstr(g_status, "Preloading") || ci_strstr(g_status, "Opening")) {
        sdot = C_PRIMARY;
    } else if (pre_cur == -1 || ci_strstr(g_status, "failed") || ci_strstr(g_status, "Failed")) {
        sdot = C_ERR;
    }
    draw_circle(px, stride_px, sc(44), sc(1261), sc_min(7, 3), sdot);
    draw_ft_text(px, stride_px, sc(66), sc(1271), g_status, C_MUTED, g_face_regular, sc_min(28, 13), sc(530));

    int page_size_foot = (g_active_tab == 0 && g_wifi_running) ? 4 : ROWS_PER_PAGE;
    if (g_active_tab == 0 && g_app_count > page_size_foot) {
        int end = g_scroll_offset + page_size_foot;
        if (end > g_app_count) end = g_app_count;
        char pg[32];
        snprintf(pg, sizeof(pg), "%d-%d / %d", g_scroll_offset + 1, end, g_app_count);
        draw_ft_text_centered(px, stride_px, sc_rect(1140, 1232, 160, 56), pg, C_MUTED, g_face_regular, sc_min(28, 13));

        int has_prev = (g_scroll_offset > 0);
        int has_next = (end < g_app_count);
        rect_t b_prev = sc_rect(1036, 1232, 98, 56);
        rect_t b_next = sc_rect(1306, 1232, 98, 56);
        draw_rounded_rect(px, stride_px, b_prev, rad6, C_SURFACE, has_prev ? C_SURFACE_BD : C_DIVIDER);
        draw_ft_text_centered(px, stride_px, b_prev, "<", has_prev ? C_TEXT : C_TERTIARY, g_face_medium, sc_min(30, 14));

        draw_rounded_rect(px, stride_px, b_next, rad6, C_SURFACE, has_next ? C_SURFACE_BD : C_DIVIDER);
        draw_ft_text_centered(px, stride_px, b_next, ">", has_next ? C_TEXT : C_TERTIARY, g_face_medium, sc_min(30, 14));
    }

    /* 7. Iconic BB10.3 + BBTube Bottom ActionBar (y = 1296..1440, #191919) */
    int ab_y = sc(1296);
    fill_rect(px, stride_px, 0, ab_y, g_win_w, g_win_h - ab_y, C_CHROME);
    draw_hline(px, stride_px, 0, ab_y, g_win_w, C_DIVIDER);

    /* Left Slot: Hamburger '≡' + Active Tab Icon + Slanted #0092CC '/' Divider */
    int ab_cy = sc(1368);
    draw_icon_hamburger(px, stride_px, sc(32), ab_cy, C_TEXT);
    if (g_active_tab == 0) {
        draw_icon_apps_grid(px, stride_px, sc(132), ab_cy, C_TEXT);
    } else {
        draw_icon_settings_sliders(px, stride_px, sc(132), ab_cy, C_TEXT);
    }
    float lw = (float)sc_min(4, 2) * 0.55f;
    draw_thick_line(px, stride_px, (float)sc(204), (float)sc(1422), (float)sc(224), (float)sc(1312), lw, C_PRIMARY);

    int bar_lbl_fs = sc_min(28, 13);
    /* Left On-Bar Action */
    if (g_active_tab == 0) {
        draw_icon_rescan(px, stride_px, sc(404), sc(1342), C_TEXT);
        draw_ft_text_centered(px, stride_px, sc_rect(228, 1380, 352, 48), "Rescan", C_TEXT, g_face_regular, bar_lbl_fs);
    } else {
        draw_icon_apps_grid(px, stride_px, sc(404), sc(1342), C_TEXT);
        draw_ft_text_centered(px, stride_px, sc_rect(228, 1380, 352, 48), "Apps", C_TEXT, g_face_regular, bar_lbl_fs);
    }

    /* Right On-Bar Action */
    if (g_active_tab == 0) {
        draw_icon_settings_sliders(px, stride_px, sc(1054), sc(1342), C_TEXT);
        draw_ft_text_centered(px, stride_px, sc_rect(860, 1380, 388, 48), "Settings", C_TEXT, g_face_regular, bar_lbl_fs);
    } else {
        draw_icon_rescan(px, stride_px, sc(1054), sc(1342), C_TEXT);
        draw_ft_text_centered(px, stride_px, sc_rect(860, 1380, 388, 48), "Rescan", C_TEXT, g_face_regular, bar_lbl_fs);
    }

    /* Right Overflow Slot: 3 Vertical Dots */
    draw_icon_dots_v(px, stride_px, sc(1344), ab_cy, C_TEXT);

    /* Center Elevated Circular Signature Button (drawn last so it rises unclipped above ActionBar) */
    int sig_cx = sc(720);
    int sig_cy = sc(1354);
    if (g_wifi_running) {
        draw_circle(px, stride_px, sig_cx, sig_cy, sc_min(86, 40), C_OK);
    }
    draw_circle(px, stride_px, sig_cx, sig_cy, sc_min(80, 37), g_wifi_running ? C_HIGHLIGHT : C_PRIMARY);
    draw_icon_wifi(px, stride_px, sig_cx, sc(1338), 0xFFFFFFFF);
    draw_ft_text_centered(px, stride_px, sc_rect(632, 1380, 176, 42),
                          g_wifi_running ? "Stop" : "Wi-Fi", 0xFFFFFFFF, g_face_medium, sc_min(26, 12));

    /* 8. Slide-Over Drawers (when active) */
    if (g_drawer_mode == 1) {
        int dw = sc(680);
        fill_rect_alpha(px, stride_px, 0, 0, g_win_w, g_win_h, C_SCRIM);
        fill_rect_alpha(px, stride_px, 0, 0, dw, g_win_h, C_DRAWER);
        fill_rect(px, stride_px, dw - 1, 0, 1, g_win_h, C_DIVIDER);
        draw_ft_text(px, stride_px, sc(36), sc(76), "BB10 Android 7", C_TEXT, g_face_medium, sc_min(46, 21), dw - sc(60));
        fill_rect(px, stride_px, 0, sc(112), dw, sc_min(6, 2), C_PRIMARY);

        int dr_fs = sc_min(38, 18);
        int rh = sc(120);
        int y0 = sc(118);

        /* Row 0: Installed Apps */
        if (g_active_tab == 0) fill_rect(px, stride_px, 0, y0, dw - 1, rh, C_PRIMARY);
        draw_ft_text(px, stride_px, sc(36), y0 + sc(74), "Installed Apps", g_active_tab == 0 ? 0xFFFFFFFF : C_TEXT,
                     g_active_tab == 0 ? g_face_medium : g_face_regular, dr_fs, dw - sc(72));
        draw_hline(px, stride_px, 0, y0 + rh - 1, dw - 1, C_DIVIDER);

        /* Row 1: Wi-Fi APK Bridge */
        int y1 = y0 + rh;
        draw_ft_text(px, stride_px, sc(36), y1 + sc(74), "Wi-Fi APK Bridge", C_TEXT, g_face_regular, dr_fs, dw - sc(130));
        draw_circle(px, stride_px, dw - sc(56), y1 + rh / 2, sc_min(10, 4), g_wifi_running ? C_OK : C_TERTIARY);
        draw_hline(px, stride_px, 0, y1 + rh - 1, dw - 1, C_DIVIDER);

        /* Row 2: Android Settings */
        int y2 = y1 + rh;
        if (g_active_tab == 1) fill_rect(px, stride_px, 0, y2, dw - 1, rh, C_PRIMARY);
        draw_ft_text(px, stride_px, sc(36), y2 + sc(74), "Android Settings", g_active_tab == 1 ? 0xFFFFFFFF : C_TEXT,
                     g_active_tab == 1 ? g_face_medium : g_face_regular, dr_fs, dw - sc(72));
        draw_hline(px, stride_px, 0, y2 + rh - 1, dw - 1, C_DIVIDER);

        draw_hline(px, stride_px, 0, sc(1316), dw - 1, C_DIVIDER);
        draw_ft_text(px, stride_px, sc(36), sc(1390), hdr_sub, C_TERTIARY, g_face_light, sc_min(28, 13), dw - sc(72));
    } else if (g_drawer_mode == 2) {
        int rx = sc(720);
        int dw = g_win_w - rx;
        fill_rect_alpha(px, stride_px, 0, 0, g_win_w, g_win_h, C_SCRIM);
        fill_rect_alpha(px, stride_px, rx, 0, dw, g_win_h, C_DRAWER);
        fill_rect(px, stride_px, rx, 0, 1, g_win_h, C_DIVIDER);
        draw_ft_text(px, stride_px, rx + sc(36), sc(76), "Actions", C_TEXT, g_face_medium, sc_min(46, 21), dw - sc(60));
        fill_rect(px, stride_px, rx, sc(112), dw, sc_min(6, 2), C_PRIMARY);

        int dr_fs = sc_min(38, 18);
        int rh = sc(120);
        int y0 = sc(118);

        draw_ft_text(px, stride_px, rx + sc(36), y0 + sc(74), "Rescan APKs", C_TEXT, g_face_regular, dr_fs, dw - sc(72));
        draw_hline(px, stride_px, rx + 1, y0 + rh - 1, dw - 1, C_DIVIDER);

        int y1 = y0 + rh;
        draw_ft_text(px, stride_px, rx + sc(36), y1 + sc(74),
                     g_wifi_running ? "Stop Wi-Fi Bridge" : "Start Wi-Fi Bridge",
                     C_TEXT, g_face_regular, dr_fs, dw - sc(72));
        draw_hline(px, stride_px, rx + 1, y1 + rh - 1, dw - 1, C_DIVIDER);

        int y2 = y1 + rh;
        draw_ft_text(px, stride_px, rx + sc(36), y2 + sc(74),
                     (g_active_tab == 0) ? "Android Settings" : "Installed Apps",
                     C_TEXT, g_face_regular, dr_fs, dw - sc(72));
        draw_hline(px, stride_px, rx + 1, y2 + rh - 1, dw - 1, C_DIVIDER);

        /* Destructive Actions Pinned at Bottom in #D60000 */
        int yd0 = sc(1198);
        int yd1 = sc(1318);
        draw_hline(px, stride_px, rx + 1, yd0 - 1, dw - 1, C_DIVIDER);
        draw_ft_text(px, stride_px, rx + sc(36), yd0 + sc(74), "Clear Dalvik Cache", C_ERR, g_face_medium, dr_fs, dw - sc(72));
        draw_hline(px, stride_px, rx + 1, yd1 - 1, dw - 1, C_DIVIDER);
        draw_ft_text(px, stride_px, rx + sc(36), yd1 + sc(74), "Clear Launch Logs", C_ERR, g_face_medium, dr_fs, dw - sc(72));
    }

    int dirty[4] = {0, 0, g_win_w, g_win_h};
    screen_post_window(g_swin, buf, 1, dirty, 0);
    g_cur_buf ^= 1;
}

static void launch_app(const char *apk_path, const char *title);

static void handle_touch_release(int x, int y) {
    if (g_drawer_mode == 1) {
        int dw = sc(680);
        int rh = sc(120);
        int y0 = sc(118);
        if (x >= dw) {
            g_drawer_mode = 0;
            render_frame();
            return;
        }
        if (y >= y0 && y < y0 + rh) {
            g_active_tab = 0;
            g_drawer_mode = 0;
            snprintf(g_status, sizeof(g_status), "Showing %d APK(s)", g_app_count);
            render_frame();
            return;
        }
        if (y >= y0 + rh && y < y0 + 2 * rh) {
            g_drawer_mode = 0;
            if (g_wifi_running) stop_wifi_bridge();
            else {
                g_active_tab = 0;
                start_wifi_bridge();
            }
            render_frame();
            return;
        }
        if (y >= y0 + 2 * rh && y < y0 + 3 * rh) {
            g_active_tab = 1;
            g_drawer_mode = 0;
            snprintf(g_status, sizeof(g_status), "Android Runtime Settings");
            render_frame();
            return;
        }
        return;
    }

    if (g_drawer_mode == 2) {
        int rx = sc(720);
        int rh = sc(120);
        int y0 = sc(118);
        int yd0 = sc(1198);
        int yd1 = sc(1318);
        if (x < rx) {
            g_drawer_mode = 0;
            render_frame();
            return;
        }
        if (y >= y0 && y < y0 + rh) {
            g_drawer_mode = 0;
            g_active_tab = 0;
            rescan_apks();
            snprintf(g_status, sizeof(g_status), "Rescanned: %d APK(s) found", g_app_count);
            render_frame();
            return;
        }
        if (y >= y0 + rh && y < y0 + 2 * rh) {
            g_drawer_mode = 0;
            if (g_wifi_running) stop_wifi_bridge();
            else {
                g_active_tab = 0;
                start_wifi_bridge();
            }
            render_frame();
            return;
        }
        if (y >= y0 + 2 * rh && y < y0 + 3 * rh) {
            g_drawer_mode = 0;
            g_active_tab = (g_active_tab == 0) ? 1 : 0;
            snprintf(g_status, sizeof(g_status),
                     g_active_tab == 0 ? "Installed Apps" : "Android Runtime Settings");
            render_frame();
            return;
        }
        if (y >= yd0 && y < yd1) {
            g_drawer_mode = 0;
            int n = clear_dalvik_cache();
            if (n >= 0) snprintf(g_status, sizeof(g_status), "Cleared %d Dalvik cache file(s)", n);
            else snprintf(g_status, sizeof(g_status), "Failed to clear Dalvik cache");
            render_frame();
            return;
        }
        if (y >= yd1) {
            g_drawer_mode = 0;
            FILE *f = fopen(LAUNCH_LOG_PATH, "w");
            if (f) {
                fclose(f);
                snprintf(g_status, sizeof(g_status), "Cleared bar_launch.log");
            } else {
                snprintf(g_status, sizeof(g_status), "Failed to clear bar_launch.log");
            }
            render_frame();
            return;
        }
        return;
    }

    /* Signature Button first so upper raised arc hits cleanly */
    if (hit_rect(sc_rect(616, 1264, 208, 176), x, y)) {
        if (g_wifi_running) {
            stop_wifi_bridge();
        } else {
            g_active_tab = 0;
            start_wifi_bridge();
        }
        render_frame();
        return;
    }
    if (hit_rect(sc_rect(0, 1296, 228, 144), x, y)) {
        g_drawer_mode = 1;
        render_frame();
        return;
    }
    if (hit_rect(sc_rect(1248, 1296, 192, 144), x, y)) {
        g_drawer_mode = 2;
        render_frame();
        return;
    }
    if (hit_rect(sc_rect(228, 1296, 352, 144), x, y)) {
        if (g_active_tab == 0) {
            rescan_apks();
            snprintf(g_status, sizeof(g_status), "Rescanned: %d APK(s) found", g_app_count);
        } else {
            g_active_tab = 0;
            snprintf(g_status, sizeof(g_status), "Showing %d APK(s)", g_app_count);
        }
        render_frame();
        return;
    }
    if (hit_rect(sc_rect(860, 1296, 388, 144), x, y)) {
        if (g_active_tab == 0) {
            g_active_tab = 1;
            snprintf(g_status, sizeof(g_status), "Android Runtime Settings");
        } else {
            g_active_tab = 0;
            rescan_apks();
            snprintf(g_status, sizeof(g_status), "Rescanned: %d APK(s) found", g_app_count);
        }
        render_frame();
        return;
    }

    if (g_active_tab == 0) {
        if (g_wifi_running && hit_rect(sc_rect(1240, 144, 164, 66), x, y)) {
            stop_wifi_bridge();
            render_frame();
            return;
        }
        int page_size = g_wifi_running ? 4 : ROWS_PER_PAGE;
        if (g_app_count > page_size) {
            if (g_scroll_offset > 0 && hit_rect(sc_rect(1036, 1232, 98, 56), x, y)) {
                g_scroll_offset -= page_size;
                if (g_scroll_offset < 0) g_scroll_offset = 0;
                render_frame();
                return;
            }
            if (g_scroll_offset + page_size < g_app_count && hit_rect(sc_rect(1306, 1232, 98, 56), x, y)) {
                g_scroll_offset += page_size;
                render_frame();
                return;
            }
        }
        int end = g_scroll_offset + page_size;
        if (end > g_app_count) end = g_app_count;
        for (int i = g_scroll_offset; i < end; i++) {
            int row = i - g_scroll_offset;
            rect_t row_box, b_launch, b_pin;
            row_rects(row, &row_box, &b_launch, &b_pin);
            if (hit_rect(b_pin, x, y)) {
                char err[192] = {0};
                int custom_icon = 0;
                if (pin_app_to_homescreen(&g_apps[i], &custom_icon, err, sizeof(err)) == 0) {
                    snprintf(g_status, sizeof(g_status), "Pinned '%s' (%s)",
                             g_apps[i].label, custom_icon ? "app icon" : "default icon");
                } else {
                    snprintf(g_status, sizeof(g_status), "Pin failed: %s", err);
                }
                render_frame();
                return;
            }
            if (hit_rect(b_launch, x, y) || hit_rect(row_box, x, y)) {
                launch_app(g_apps[i].path, g_apps[i].label);
                return;
            }
        }
    } else {
        if (hit_rect(sc_rect(0, 534, 1440, 108), x, y)) {
            if (g_settings.heap_mb == 96) g_settings.heap_mb = 128;
            else if (g_settings.heap_mb == 128) g_settings.heap_mb = 160;
            else if (g_settings.heap_mb == 160) g_settings.heap_mb = 176;
            else if (g_settings.heap_mb == 176) g_settings.heap_mb = 192;
            else if (g_settings.heap_mb == 192) g_settings.heap_mb = 208;
            else if (g_settings.heap_mb == 208) g_settings.heap_mb = 256;
            else g_settings.heap_mb = 96;
            if (save_settings() == 0) {
                snprintf(g_status, sizeof(g_status), "Saved ART Heap Limit: %d MB", g_settings.heap_mb);
            } else {
                snprintf(g_status, sizeof(g_status), "Failed to save settings.conf");
            }
            render_frame();
            return;
        }
        if (hit_rect(sc_rect(0, 642, 1440, 108), x, y)) {
            if (g_settings.dpi == 453) g_settings.dpi = 360;
            else if (g_settings.dpi == 360) g_settings.dpi = 320;
            else g_settings.dpi = 453;
            if (save_settings() == 0) {
                snprintf(g_status, sizeof(g_status), "Saved Display DPI: %d", g_settings.dpi);
            } else {
                snprintf(g_status, sizeof(g_status), "Failed to save settings.conf");
            }
            render_frame();
            return;
        }
        if (hit_rect(sc_rect(0, 750, 1440, 108), x, y)) {
            g_settings.permissions = g_settings.permissions ? 0 : 1;
            if (save_settings() == 0) {
                snprintf(g_status, sizeof(g_status), "Saved App Permissions: %s",
                         g_settings.permissions ? "Grant All" : "Restricted");
            } else {
                snprintf(g_status, sizeof(g_status), "Failed to save settings.conf");
            }
            render_frame();
            return;
        }
        if (hit_rect(sc_rect(36, 954, 666, 92), x, y)) {
            int n = clear_dalvik_cache();
            if (n >= 0) {
                snprintf(g_status, sizeof(g_status), "Cleared %d Dalvik cache file(s)", n);
            } else {
                snprintf(g_status, sizeof(g_status), "Failed to clear Dalvik cache");
            }
            render_frame();
            return;
        }
        if (hit_rect(sc_rect(738, 954, 666, 92), x, y)) {
            FILE *f = fopen(LAUNCH_LOG_PATH, "w");
            if (f) {
                fclose(f);
                snprintf(g_status, sizeof(g_status), "Cleared bar_launch.log");
            } else {
                snprintf(g_status, sizeof(g_status), "Failed to clear bar_launch.log");
            }
            render_frame();
            return;
        }
        if (hit_rect(sc_rect(36, 1068, 1368, 88), x, y)) {
            if (g_app_count > 0) {
                const app_entry_t *target = &g_apps[0];
                if (g_settings.last_apk[0]) {
                    for (int i = 0; i < g_app_count; i++) {
                        if (strcmp(g_apps[i].path, g_settings.last_apk) == 0) {
                            target = &g_apps[i];
                            break;
                        }
                    }
                }
                setenv("AOSP7_OPEN_PERMISSIONS", "1", 1);
                launch_app(target->path, target->label);
                return;
            }
            snprintf(g_status, sizeof(g_status), "No APK installed to configure");
            render_frame();
            return;
        }
    }
}

static void *prewarm_thread_fn(void *arg) {
    (void)arg;
    g_apphost_run(g_prewarm_argc, g_prewarm_argv);
    return NULL;
}

static void start_apphost_target(const char *apk_path, const char *label) {
    if (!apk_path || !apk_path[0]) return;
    int fd = open(LAUNCH_LOG_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        dup2(fd, STDOUT_FILENO);
        dup2(fd, STDERR_FILENO);
        if (fd > 2) close(fd);
    }
    fprintf(stderr, "bb10-android7-bar: apphost start %s\n", apk_path);
    fflush(stderr);

    setenv("ANDROID_ROOT", AOSP7_ROOT_DIR, 1);
    setenv("ANDROID_DATA", AOSP7_ROOT_DIR "/data", 1);
    setenv("HOME", AOSP7_ROOT_DIR "/data", 1);
    setenv("TMPDIR", AOSP7_ROOT_DIR "/data/tmp", 1);
    setenv("BOOTCLASSPATH",
           AOSP7_ROOT_DIR "/framework/core-oj.jar:"
           AOSP7_ROOT_DIR "/framework/core-libart.jar:"
           AOSP7_ROOT_DIR "/framework/conscrypt.jar:"
           AOSP7_ROOT_DIR "/framework/okhttp.jar:"
           AOSP7_ROOT_DIR "/framework/bouncycastle.jar:"
           AOSP7_ROOT_DIR "/framework/apache-xml.jar:"
           AOSP7_ROOT_DIR "/framework/ext.jar:"
           AOSP7_ROOT_DIR "/framework/framework.jar", 1);
    setenv("CLASSPATH",
           AOSP7_ROOT_DIR "/framework/aosp7-launcher.jar:"
           AOSP7_ROOT_DIR "/framework/apache-codec.jar", 1);
    setenv("AOSP7_NO_BINDER_POOL", "1", 1);
    setenv("AOSP7_ROOT", AOSP7_ROOT_DIR, 1);
    setenv("AOSP7_PERMISSIONS", g_settings.permissions ? "grant" : "restricted", 1);
    if (g_win_w > 0 && g_win_h > 0) {
        char wbuf[16], hbuf[16];
        snprintf(wbuf, sizeof(wbuf), "%d", g_win_w);
        snprintf(hbuf, sizeof(hbuf), "%d", g_win_h);
        setenv("AOSP7_SCREEN_W", wbuf, 1);
        setenv("AOSP7_SCREEN_H", hbuf, 1);
    }
    if (g_settings.dpi == 320 || g_settings.dpi == 360 || g_settings.dpi == 453) {
        char dpibuf[16];
        snprintf(dpibuf, sizeof(dpibuf), "%d", g_settings.dpi);
        setenv("AOSP7_DPI", dpibuf, 1);
    }
    chdir(AOSP7_ROOT_DIR "/data");

    void *h = dlopen(AOSP7_ROOT_DIR "/lib/libbb10_apphost.so", RTLD_LAZY | RTLD_GLOBAL);
    if (!h) {
        fprintf(stderr, "bb10-android7-bar: apphost dlopen failed: %s\n", dlerror());
        fflush(stderr);
        return;
    }
    g_apphost_run = (int (*)(int, char **))dlsym(h, "bb10_apphost_run");
    g_apphost_request_launch = (void (*)(void))dlsym(h, "bb10_apphost_request_launch");
    g_apphost_state = (int (*)(void))dlsym(h, "bb10_apphost_state");
    g_apphost_set_window = (void (*)(void *, void *))dlsym(h, "bb10_apphost_set_window");
    if (!g_apphost_run || !g_apphost_request_launch || !g_apphost_state || !g_apphost_set_window) {
        fprintf(stderr, "bb10-android7-bar: apphost dlsym failed: %s\n", dlerror());
        fflush(stderr);
        return;
    }

    int heap_mb = g_settings.heap_mb;
    if (!(heap_mb == 64 || heap_mb == 76 || heap_mb == 96 || heap_mb == 112 || heap_mb == 128 ||
          heap_mb == 144 || heap_mb == 160 || heap_mb == 176 || heap_mb == 192 || heap_mb == 208 ||
          heap_mb == 224 || heap_mb == 256)) {
        heap_mb = 208;
    }
    int init_mb = (g_win_w > 0 && g_win_w <= 720) ? 48 : 80;
    if (init_mb > heap_mb) init_mb = heap_mb;

    char opt_xms[32], opt_xmx[32], opt_lim[40];
    snprintf(opt_xms, sizeof(opt_xms), "-Xms%dm", init_mb);
    snprintf(opt_xmx, sizeof(opt_xmx), "-Xmx%dm", heap_mb);
    snprintf(opt_lim, sizeof(opt_lim), "-XX:HeapGrowthLimit=%dm", heap_mb);

    struct stat st_art, st_oat;
    int has_boot_image = (stat(AOSP7_ROOT_DIR "/framework/arm/boot.art", &st_art) == 0 && st_art.st_size > 0 &&
                          stat(AOSP7_ROOT_DIR "/framework/arm/boot.oat", &st_oat) == 0 && st_oat.st_size > 0);
    fprintf(stderr, "bb10-android7-bar: apphost boot.art=%s\n", has_boot_image ? "on" : "off");
    fflush(stderr);

    const char *args[32];
    int n = 0;
    args[n++] = "app_process32";
    args[n++] = "-Djava.library.path=" AOSP7_ROOT_DIR "/lib";
    args[n++] = opt_xms;
    args[n++] = opt_xmx;
    args[n++] = opt_lim;
    args[n++] = "-XX:HeapTargetUtilization=0.75";
    args[n++] = "-Xverify:none";
    args[n++] = "-Xnoimage-dex2oat";
    args[n++] = "-Xnodex2oat";
    if (has_boot_image) {
        args[n++] = "-Ximage:" AOSP7_ROOT_DIR "/framework/boot.art";
        args[n++] = "-Xnorelocate";
    }
    args[n++] = "-Xusejit:true";
    args[n++] = "-Xjitthreshold:200";
    args[n++] = "-Xjitinitialsize:2m";
    args[n++] = "-Xjitmaxsize:6m";
    args[n++] = "-XX:NativeBridge=libbb10_bionic_bridge.so";
    args[n++] = "-Xforce-nb-testing";
    args[n++] = AOSP7_ROOT_DIR "/bin";
    args[n++] = "org.bb10.aosp7.Aosp7ApkLauncher";
    args[n++] = apk_path;
    args[n++] = "--wait-ms";
    args[n++] = "0";
    args[n++] = "--title";
    args[n++] = (label && label[0]) ? label : "Android App";
    args[n++] = "--prewarm";
    size_t pos = 0;
    g_prewarm_argc = 0;
    for (int i = 0; i < n; i++) {
        size_t len = strlen(args[i]) + 1;
        if (pos + len > sizeof(g_prewarm_argbuf) || g_prewarm_argc >= 47) return;
        memcpy(g_prewarm_argbuf + pos, args[i], len);
        g_prewarm_argv[g_prewarm_argc++] = g_prewarm_argbuf + pos;
        pos += len;
    }
    g_prewarm_argv[g_prewarm_argc] = NULL;

    snprintf(g_prewarm_apk, sizeof(g_prewarm_apk), "%s", apk_path);
    snprintf(g_prewarm_label, sizeof(g_prewarm_label), "%s",
             (label && label[0]) ? label : "Android App");

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
    pthread_t tid;
    if (pthread_create(&tid, &attr, prewarm_thread_fn, NULL) != 0) {
        fprintf(stderr, "bb10-android7-bar: apphost pthread_create failed errno=%d\n", errno);
        fflush(stderr);
        pthread_attr_destroy(&attr);
        return;
    }
    pthread_attr_destroy(&attr);
    g_prewarm_active = 1;
}

static void start_prewarm(void) {
    if (!g_settings.preload || g_app_count <= 0) return;

    const app_entry_t *target = &g_apps[0];
    if (g_settings.last_apk[0]) {
        for (int i = 0; i < g_app_count; i++) {
            if (strcmp(g_apps[i].path, g_settings.last_apk) == 0) {
                target = &g_apps[i];
                break;
            }
        }
    }
    start_apphost_target(target->path, target->label);
}

static void update_prewarm_status(int st) {
    if (st == 0) {
        snprintf(g_status, sizeof(g_status), "Preloading %s...", g_prewarm_label);
    } else if (st == 1) {
        snprintf(g_status, sizeof(g_status), "%s ready - tap Launch", g_prewarm_label);
    } else {
        snprintf(g_status, sizeof(g_status), "Preload failed");
    }
}

static void render_app_launch_frame(app_entry_t *app, const char *label,
                                    const char *subtitle, float anim_t) {
    if (g_handed_off || !g_swin) return;
    screen_buffer_t buf = g_sbuf[g_cur_buf];
    void *ptr = NULL;
    int stride = 0;
    if (screen_get_buffer_property_pv(buf, SCREEN_PROPERTY_POINTER, &ptr) != 0 || !ptr) return;
    if (screen_get_buffer_property_iv(buf, SCREEN_PROPERTY_STRIDE, &stride) != 0 || stride <= 0) return;

    uint32_t *px = (uint32_t *)ptr;
    int stride_px = stride / 4;

    const uint32_t C_BG        = 0xFF000000;
    const uint32_t C_TEXT      = 0xFFF0F0F0;
    const uint32_t C_MUTED     = 0xFF969696;
    const uint32_t C_FOOT      = 0xFF5A6570;
    const uint32_t C_TRACK     = 0xFF191919;
    const uint32_t C_RING_TRK  = 0xFF1E262C;
    const uint32_t C_HIGHLIGHT = 0xFF00A8DF;

    fill_rect(px, stride_px, 0, 0, g_win_w, g_win_h, C_BG);

    int cx = g_win_w / 2;
    int cy = sc(540);
    int icon_sz = sc_min(144, 68);
    int icon_rad = sc_min(30, 14);
    int ox = cx - icon_sz / 2;
    int oy = cy - icon_sz / 2;

    if (app) ensure_app_icon(app);
    if (app && app->icon_state == 1) {
        uint8_t a_tl = (uint8_t)(app->icon_px[2 * ICON_SIZE + 2] >> 24);
        uint8_t a_tr = (uint8_t)(app->icon_px[2 * ICON_SIZE + (ICON_SIZE - 3)] >> 24);
        uint8_t a_bl = (uint8_t)(app->icon_px[(ICON_SIZE - 3) * ICON_SIZE + 2] >> 24);
        uint8_t a_br = (uint8_t)(app->icon_px[(ICON_SIZE - 3) * ICON_SIZE + (ICON_SIZE - 3)] >> 24);
        int transparent_corners = (a_tl < 64 && a_tr < 64 && a_bl < 64 && a_br < 64);
        blit_icon_scaled(px, stride_px, ox, oy, icon_sz, icon_rad, app->icon_px, !transparent_corners);
    } else {
        rect_t ir = {ox, oy, icon_sz, icon_sz};
        draw_rounded_rect(px, stride_px, ir, icon_rad, 0xFF1D3342, 0xFF364654);
        char mono[4];
        make_monogram(label, mono);
        draw_ft_text_centered(px, stride_px, ir, mono, 0xFFD8E6F0, g_face_medium, sc_min(52, 24));
    }

    draw_spinner_arc(px, stride_px, cx, cy,
                     (float)sc(100), (float)sc(108),
                     anim_t * 320.0f, 110.0f,
                     C_RING_TRK, C_HIGHLIGHT);

    const char *show_title = (label && label[0]) ? label : "Android App";
    draw_ft_text_centered(px, stride_px, sc_rect(120, 696, 1200, 72),
                          show_title, C_TEXT, g_face_medium, sc_min(50, 23));

    static const char *const kDots[4] = {"", ".", "..", "..."};
    int dot_idx = ((int)(anim_t * 2.5f)) & 3;
    char sub_buf[128];
    snprintf(sub_buf, sizeof(sub_buf), "%s%s", (subtitle && subtitle[0]) ? subtitle : "Loading", kDots[dot_idx]);
    draw_ft_text_centered(px, stride_px, sc_rect(120, 772, 1200, 48),
                          sub_buf, C_MUTED, g_face_light, sc_min(30, 14));

    rect_t bar = sc_rect(460, 868, 520, 10);
    draw_indeterminate_bar(px, stride_px, bar, fmodf(anim_t * 0.7f, 1.0f), C_TRACK, C_HIGHLIGHT);

    char foot[128];
    snprintf(foot, sizeof(foot), "BB10 Android 7  \xE2\x80\xA2  Android %s", g_android_rel);
    draw_ft_text_centered(px, stride_px, sc_rect(120, 1340, 1200, 48),
                          foot, C_FOOT, g_face_light, sc_min(26, 12));

    int dirty[4] = {0, 0, g_win_w, g_win_h};
    screen_post_window(g_swin, buf, 1, dirty, 0);
    g_cur_buf ^= 1;
}

static void render_aot_progress_frame(int step_idx, int total_steps,
                                      const char *step_title, const char *step_detail,
                                      float overall_frac, long long elapsed_ms, float anim_t) {
    if (g_handed_off || !g_swin) return;
    screen_buffer_t buf = g_sbuf[g_cur_buf];
    void *ptr = NULL;
    int stride = 0;
    if (screen_get_buffer_property_pv(buf, SCREEN_PROPERTY_POINTER, &ptr) != 0 || !ptr) return;
    if (screen_get_buffer_property_iv(buf, SCREEN_PROPERTY_STRIDE, &stride) != 0 || stride <= 0) return;

    uint32_t *px = (uint32_t *)ptr;
    int stride_px = stride / 4;

    const uint32_t C_BG         = 0xFF000000;
    const uint32_t C_TITLE_BAR  = 0xFF323232;
    const uint32_t C_CHROME     = 0xFF191919;
    const uint32_t C_SURFACE    = 0xFF282828;
    const uint32_t C_SURFACE_BD = 0xFF3A3A3A;
    const uint32_t C_BAR_BD     = 0xFF2F3840;
    const uint32_t C_TEXT       = 0xFFF0F0F0;
    const uint32_t C_MUTED      = 0xFF969696;
    const uint32_t C_TERTIARY   = 0xFF7D7D7D;
    const uint32_t C_PRIMARY    = 0xFF0092CC;
    const uint32_t C_HIGHLIGHT  = 0xFF00A8DF;
    const uint32_t C_OK         = 0xFF00B800;

    if (overall_frac < 0.0f) overall_frac = 0.0f;
    if (overall_frac > 1.0f) overall_frac = 1.0f;

    fill_rect(px, stride_px, 0, 0, g_win_w, g_win_h, C_BG);

    /* TitleBar */
    fill_rect(px, stride_px, 0, 0, g_win_w, sc(118), C_TITLE_BAR);
    draw_ft_text(px, stride_px, sc(36), sc(76), "BB10 Android 7", C_TEXT, g_face_medium, sc_min(52, 24), sc(600));

    int is_done = (overall_frac >= 0.999f);
    const char *badge_txt = is_done ? "READY" : "SETUP";
    int badge_fs = sc_min(26, 13);
    int st_tw = measure_ft_text(badge_txt, g_face_medium, badge_fs);
    int badge_w = sc(56) + st_tw;
    int badge_x = g_win_w - sc(36) - badge_w;
    int rad6 = sc_min(6, 2);
    draw_rounded_rect(px, stride_px, (rect_t){badge_x, sc(32), badge_w, sc(54)}, rad6, C_SURFACE, C_SURFACE_BD);
    draw_circle(px, stride_px, badge_x + sc(22), sc(59), sc_min(7, 3), is_done ? C_OK : C_HIGHLIGHT);
    draw_ft_text(px, stride_px, badge_x + sc(40), sc(68), badge_txt, C_TEXT, g_face_medium, badge_fs, st_tw + sc(8));

    char hdr_sub[128];
    snprintf(hdr_sub, sizeof(hdr_sub), "Android %s  \xE2\x80\xA2  v%s", g_android_rel, MANAGER_VERSION);
    int sub_fs = sc_min(28, 13);
    int sub_w = measure_ft_text(hdr_sub, g_face_light, sub_fs);
    draw_ft_text(px, stride_px, badge_x - sc(22) - sub_w, sc(68), hdr_sub, C_MUTED, g_face_light, sub_fs, sc(520));

    /* Subtle accent progress line under TitleBar */
    fill_rect(px, stride_px, 0, sc(118), g_win_w, sc_min(6, 2), C_CHROME);
    int top_w = (int)(overall_frac * (float)g_win_w + 0.5f);
    if (top_w > 0) fill_rect(px, stride_px, 0, sc(118), top_w, sc_min(6, 2), is_done ? C_OK : C_HIGHLIGHT);

    /* Centered Hero Icon + Ring */
    int cx = g_win_w / 2;
    int cy = sc(450);
    int icon_sz = sc_min(144, 68);
    int icon_rad = sc_min(30, 14);
    int ox = cx - icon_sz / 2;
    int oy = cy - icon_sz / 2;
    ensure_default_icon();
    if (g_default_icon_state == 1) {
        blit_icon_scaled(px, stride_px, ox, oy, icon_sz, icon_rad, g_default_icon_px, 1);
    } else {
        rect_t ir = {ox, oy, icon_sz, icon_sz};
        draw_rounded_rect(px, stride_px, ir, icon_rad, 0xFF142A38, 0xFF2E4D60);
        draw_ft_text_centered(px, stride_px, ir, "A7", C_HIGHLIGHT, g_face_medium, sc_min(52, 24));
    }
    draw_spinner_arc(px, stride_px, cx, cy,
                     (float)sc(96), (float)sc(104),
                     anim_t * 280.0f, is_done ? 360.0f : 105.0f,
                     0xFF222A30, is_done ? C_OK : C_HIGHLIGHT);

    /* Heading & Step Title */
    char heading[96];
    snprintf(heading, sizeof(heading), "Setting Up Android %s", g_android_rel);
    draw_ft_text_centered(px, stride_px, sc_rect(100, 590, 1240, 72),
                          is_done ? "Setup Complete" : heading,
                          C_TEXT, g_face_medium, sc_min(52, 24));

    draw_ft_text_centered(px, stride_px, sc_rect(100, 672, 1240, 54),
                          step_title ? step_title : "Optimizing Runtime",
                          is_done ? C_OK : C_HIGHLIGHT, g_face_regular, sc_min(34, 16));

    /* Determinate Pill Progress Bar */
    rect_t bar = sc_rect(180, 770, 1080, 28);
    draw_progress_bar(px, stride_px, bar, overall_frac,
                      fmodf(anim_t * 0.55f, 1.0f),
                      C_CHROME, C_BAR_BD,
                      is_done ? C_OK : C_PRIMARY,
                      is_done ? 0x00000000 : C_HIGHLIGHT);

    /* Detail + Percentage & Elapsed Time Row */
    char left_info[192];
    if (total_steps > 0) {
        if (step_detail && step_detail[0]) {
            snprintf(left_info, sizeof(left_info), "Step %d of %d \xE2\x80\x94 %s",
                     step_idx, total_steps, step_detail);
        } else {
            snprintf(left_info, sizeof(left_info), "Step %d of %d", step_idx, total_steps);
        }
    } else {
        snprintf(left_info, sizeof(left_info), "%s", step_detail ? step_detail : "");
    }
    int pct = (int)(overall_frac * 100.0f + 0.5f);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    long long secs = elapsed_ms / 1000LL;
    if (secs < 0) secs = 0;
    char right_info[64];
    snprintf(right_info, sizeof(right_info), "%d%%  \xE2\x80\xA2  %d:%02d",
             pct, (int)(secs / 60), (int)(secs % 60));
    int r_fs = sc_min(30, 14);
    int r_w = measure_ft_text(right_info, g_face_medium, r_fs);
    draw_ft_text(px, stride_px, bar.x + bar.w - r_w, sc(846),
                 right_info, C_TEXT, g_face_medium, r_fs, r_w + sc(8));
    draw_ft_text(px, stride_px, bar.x, sc(846),
                 left_info, C_MUTED, g_face_regular, sc_min(28, 13), bar.w - r_w - sc(24));

    /* Bottom Helper Note */
    draw_ft_text_centered(px, stride_px, sc_rect(100, 1236, 1240, 56),
                          "One-time optimization \xE2\x80\x94 future launches will be instant",
                          C_TERTIARY, g_face_light, sc_min(28, 13));

    int dirty[4] = {0, 0, g_win_w, g_win_h};
    screen_post_window(g_swin, buf, 1, dirty, 0);
    g_cur_buf ^= 1;
}

static void launch_app(const char *apk_path, const char *title) {
    stop_wifi_bridge();
    const char *label = (title && title[0]) ? title : "Android App";
    app_entry_t *app = NULL;
    for (int i = 0; i < g_app_count; i++) {
        if (strcmp(g_apps[i].path, apk_path) == 0) {
            app = &g_apps[i];
            break;
        }
    }
    if (app) ensure_app_icon(app);

    /* Start in-process apphost on-demand when Launch is tapped (no auto-preload
     * on Manager startup). This keeps Navigator's window handle so BB10 never
     * drops the app to Home Screen and closing the Active Frame exits cleanly. */
    if (!g_prewarm_active && g_swin != NULL) {
        render_app_launch_frame(app, label, "Starting", 0.0f);
        start_apphost_target(apk_path, label);
    }

    int st = (g_prewarm_active && g_apphost_state) ? g_apphost_state() : -1;
    if (g_prewarm_active && strcmp(apk_path, g_prewarm_apk) == 0 && st != -1) {
        record_last_apk_and_save(apk_path);
        g_prewarm_launched = 1;
        long long t0 = monotonic_ms();
        /* Keep animating the launch splash on our window while prewarm finishes initializing */
        while (g_apphost_state && g_apphost_state() == 0) {
            float anim_t = (float)(monotonic_ms() - t0) / 1000.0f;
            render_app_launch_frame(app, label, "Loading", anim_t);
            bps_event_t *hev = NULL;
            if (bps_get_event(&hev, 40) == BPS_SUCCESS && hev &&
                bps_event_get_domain(hev) == navigator_get_domain() &&
                bps_event_get_code(hev) == NAVIGATOR_EXIT) {
                _exit(0);
            }
        }
        st = g_apphost_state ? g_apphost_state() : -1;
        if (st == -1) {
            fprintf(stderr, "bb10-android7-bar: prewarm host exited while loading; exec fallback\n");
            fflush(stderr);
            render_app_launch_frame(app, label, "Starting", 0.0f);
            exec_android_apk(apk_path, label);
            return;
        }
        render_app_launch_frame(app, label, "Opening", (float)(monotonic_ms() - t0) / 1000.0f);
        fprintf(stderr, "bb10-android7-bar: handoff begin (adopt window) state=%d\n", st);
        fflush(stderr);
        if (g_sctx) screen_stop_events(g_sctx);
        g_handed_off = 1;
        g_apphost_set_window((void *)g_sctx, (void *)g_swin);
        g_apphost_request_launch();
        for (;;) {
            int cur = g_apphost_state();
            if (cur >= 2) {
                fprintf(stderr, "bb10-android7-bar: handoff complete state=%d; window adopted by app\n", cur);
                fflush(stderr);
                for (;;) {
                    bps_event_t *hev = NULL;
                    if (bps_get_event(&hev, 1000) != BPS_SUCCESS) {
                        usleep(200000);
                        continue;
                    }
                    if (hev && bps_event_get_domain(hev) == navigator_get_domain() &&
                        bps_event_get_code(hev) == NAVIGATOR_EXIT) {
                        fprintf(stderr, "bb10-android7-bar: NAVIGATOR_EXIT after handoff\n");
                        fflush(stderr);
                        _exit(0);
                    }
                }
            }
            if (cur == -1) {
                fprintf(stderr, "bb10-android7-bar: prewarm host exited before launch; exec fallback\n");
                fflush(stderr);
                g_apphost_set_window(NULL, NULL);
                g_handed_off = 0;
                exec_android_apk(apk_path, label);
                return;
            }
            bps_event_t *hev = NULL;
            if (bps_get_event(&hev, 20) == BPS_SUCCESS && hev &&
                bps_event_get_domain(hev) == navigator_get_domain() &&
                bps_event_get_code(hev) == NAVIGATOR_EXIT) {
                _exit(0);
            }
        }
    }
    if (g_swin != NULL) {
        render_app_launch_frame(app, label, "Starting", 0.0f);
    }
    exec_android_apk(apk_path, label);
}

#define AOT_DISABLED_PATH AOSP7_ROOT_DIR "/data/.aot_disabled"
#define AOT_LOCK_PATH     AOSP7_ROOT_DIR "/data/.aot_in_progress"
#define AOT_BOOT_ART_PATH AOSP7_ROOT_DIR "/framework/arm/boot.art"
#define AOT_BOOT_OAT_PATH AOSP7_ROOT_DIR "/framework/arm/boot.oat"
#define AOT_BOOT_STAGE    AOSP7_ROOT_DIR "/framework/arm/staging"
#define AOT_FBL_APK_PATH  AOSP7_ROOT_DIR "/apks/facebook-lite-539-arm.apk"
#define AOT_FBL_ODEX_PATH AOSP7_ROOT_DIR "/apks/oat/arm/facebook-lite-539-arm.odex"
#define AOT_FBL_ODEX_TMP  AOSP7_ROOT_DIR "/apks/oat/arm/facebook-lite-539-arm.odex.tmp"
#define AOT_LCH_JAR_PATH  AOSP7_ROOT_DIR "/framework/aosp7-launcher.jar"
#define AOT_LCH_ODEX_PATH AOSP7_ROOT_DIR "/framework/oat/arm/aosp7-launcher.odex"
#define AOT_LCH_ODEX_TMP  AOSP7_ROOT_DIR "/framework/oat/arm/aosp7-launcher.odex.tmp"

static int file_nonempty(const char *path) {
    struct stat st;
    return (stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0);
}

static void aot_mkdir_777(const char *dir) {
    mkdir(dir, 0777);
    chmod(dir, 0777);
}

static void aot_cleanup_dir_pattern(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
        char fp[768];
        snprintf(fp, sizeof(fp), "%s/%s", dir_path, de->d_name);
        unlink(fp);
    }
    closedir(d);
    rmdir(dir_path);
}

static int init_screen_window(void) {
    if (g_swin != NULL) return 0;
    if (screen_create_context(&g_sctx, SCREEN_APPLICATION_CONTEXT) != 0) {
        return -1;
    }
    int dpy_count = 0;
    if (screen_get_context_property_iv(g_sctx, SCREEN_PROPERTY_DISPLAY_COUNT, &dpy_count) == 0 && dpy_count > 0) {
        screen_display_t *dpys = (screen_display_t *)calloc((size_t)dpy_count, sizeof(screen_display_t));
        if (dpys) {
            if (screen_get_context_property_pv(g_sctx, SCREEN_PROPERTY_DISPLAYS, (void **)dpys) == 0 && dpys[0]) {
                int dsize[2] = {0, 0};
                if (screen_get_display_property_iv(dpys[0], SCREEN_PROPERTY_SIZE, dsize) == 0 &&
                    dsize[0] > 0 && dsize[1] > 0) {
                    g_win_w = dsize[0];
                    g_win_h = dsize[1];
                }
            }
            free(dpys);
        }
    }
    if (screen_create_window(&g_swin, g_sctx) != 0) {
        screen_destroy_context(g_sctx);
        g_sctx = NULL;
        return -1;
    }

    int usage = SCREEN_USAGE_WRITE | SCREEN_USAGE_NATIVE;
    int fmt = SCREEN_FORMAT_RGBA8888;
    int size[2] = {g_win_w, g_win_h};
    screen_set_window_property_iv(g_swin, SCREEN_PROPERTY_USAGE, &usage);
    screen_set_window_property_iv(g_swin, SCREEN_PROPERTY_FORMAT, &fmt);
    screen_set_window_property_iv(g_swin, SCREEN_PROPERTY_BUFFER_SIZE, size);
    screen_set_window_property_iv(g_swin, SCREEN_PROPERTY_SIZE, size);

    if (screen_create_window_buffers(g_swin, 2) != 0) {
        screen_destroy_window(g_swin);
        g_swin = NULL;
        screen_destroy_context(g_sctx);
        g_sctx = NULL;
        return -1;
    }
    if (screen_get_window_property_pv(g_swin, SCREEN_PROPERTY_RENDER_BUFFERS, (void **)g_sbuf) != 0) {
        screen_destroy_window(g_swin);
        g_swin = NULL;
        screen_destroy_context(g_sctx);
        g_sctx = NULL;
        return -1;
    }
    screen_request_events(g_sctx);
    return 0;
}

static void aot_count_dex_dir(const char *dex_dir, int *out_steps, long long *out_weight) {
    DIR *d = opendir(dex_dir);
    if (!d) return;
    char oat_arm_dir[768];
    snprintf(oat_arm_dir, sizeof(oat_arm_dir), "%s/oat/arm", dex_dir);
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        size_t nlen = strlen(name);
        if (nlen <= 4 || strcmp(name + nlen - 4, ".dex") != 0) continue;
        char dex_path[768];
        snprintf(dex_path, sizeof(dex_path), "%s/%s", dex_dir, name);
        struct stat st;
        if (stat(dex_path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (st.st_size < (off_t)(100 * 1024)) continue;
        char base[256];
        size_t blen = nlen - 4;
        if (blen >= sizeof(base)) blen = sizeof(base) - 1;
        memcpy(base, name, blen);
        base[blen] = '\0';
        char odex_path[768];
        snprintf(odex_path, sizeof(odex_path), "%s/%s.odex", oat_arm_dir, base);
        if (file_nonempty(odex_path)) continue;
        (*out_steps)++;
        long long w = (long long)(st.st_size / 1024) * 3LL;
        if (w < 1500LL) w = 1500LL;
        *out_weight += w;
    }
    closedir(d);
}

static int aot_count_pending_work(int *out_steps, long long *out_weight) {
    *out_steps = 0;
    *out_weight = 0;
    if (access(AOT_DISABLED_PATH, F_OK) == 0) return 0;
    if (access(AOT_LOCK_PATH, F_OK) == 0) {
        rename(AOT_LOCK_PATH, AOT_DISABLED_PATH);
        aot_cleanup_dir_pattern(AOT_BOOT_STAGE);
        unlink(AOT_FBL_ODEX_TMP);
        unlink(AOT_LCH_ODEX_TMP);
        return 0;
    }
    if (!file_nonempty(AOT_BOOT_ART_PATH) || !file_nonempty(AOT_BOOT_OAT_PATH)) {
        (*out_steps)++;
        *out_weight += 45000LL;
    }
    if (file_nonempty(AOT_FBL_APK_PATH) && !file_nonempty(AOT_FBL_ODEX_PATH)) {
        (*out_steps)++;
        *out_weight += 5000LL;
    }
    if (file_nonempty(AOT_LCH_JAR_PATH) && !file_nonempty(AOT_LCH_ODEX_PATH)) {
        (*out_steps)++;
        *out_weight += 3000LL;
    }
    aot_count_dex_dir(AOSP7_ROOT_DIR "/data/apps/com.facebook.lite/dex", out_steps, out_weight);
    const char *mods_dir = AOSP7_ROOT_DIR "/data/apps/com.facebook.lite/app_modules";
    DIR *md = opendir(mods_dir);
    if (md) {
        struct dirent *me;
        while ((me = readdir(md)) != NULL) {
            if (me->d_name[0] == '.') continue;
            char sub_dex[768];
            snprintf(sub_dex, sizeof(sub_dex), "%s/%s/dex", mods_dir, me->d_name);
            aot_count_dex_dir(sub_dex, out_steps, out_weight);
        }
        closedir(md);
    }
    return (*out_steps > 0) ? 1 : 0;
}

static int spawn_and_wait_aot(char *const *dex_argv, int dex_argc,
                              const char *log_path, int append_log,
                              int step_idx, int total_steps,
                              const char *step_title, const char *step_detail,
                              long long done_weight, long long step_weight,
                              long long total_weight, long long aot_start_ms,
                              int *out_aborted) {
    if (out_aborted) *out_aborted = 0;
    if (!g_self_exe[0]) return -1;

    char *spawn_argv[64];
    int sargc = 0;
    spawn_argv[sargc++] = g_self_exe;
    spawn_argv[sargc++] = (char *)"--dex2oat";
    for (int i = 1; i < dex_argc && sargc < 63; i++) {
        spawn_argv[sargc++] = dex_argv[i];
    }
    spawn_argv[sargc] = NULL;

    if (log_path && log_path[0]) {
        setenv("BB10A7_DEX2OAT_LOG", log_path, 1);
        setenv("BB10A7_DEX2OAT_APPEND", append_log ? "1" : "0", 1);
    } else {
        unsetenv("BB10A7_DEX2OAT_LOG");
        unsetenv("BB10A7_DEX2OAT_APPEND");
    }

    pid_t pid = -1;
    int sp_rc = posix_spawn(&pid, g_self_exe, NULL, NULL, spawn_argv, environ);
    unsetenv("BB10A7_DEX2OAT_LOG");
    unsetenv("BB10A7_DEX2OAT_APPEND");
    if (sp_rc != 0 || pid <= 0) {
        return -1;
    }

    long long step_start = monotonic_ms();
    int status = 0;
    for (;;) {
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (w < 0 && errno != EINTR) {
            return -1;
        }
        long long now = monotonic_ms();
        long long step_elapsed = now - step_start;
        long long total_elapsed = now - aot_start_ms;
        float denom = (float)(step_weight > 0 ? step_weight : 1000LL) * 0.65f;
        float sub = 1.0f - expf(-(float)step_elapsed / denom);
        if (sub < 0.0f) sub = 0.0f;
        if (sub > 0.92f) sub = 0.92f;
        float frac = (total_weight > 0)
            ? ((float)done_weight + sub * (float)step_weight) / (float)total_weight
            : 0.0f;
        render_aot_progress_frame(step_idx, total_steps, step_title, step_detail,
                                  frac, total_elapsed, (float)total_elapsed / 1000.0f);

        bps_event_t *ev = NULL;
        if (bps_get_event(&ev, 50) == BPS_SUCCESS && ev) {
            int dom = bps_event_get_domain(ev);
            int code = bps_event_get_code(ev);
            if (dom == navigator_get_domain()) {
                if (code == NAVIGATOR_EXIT) {
                    kill(pid, SIGKILL);
                    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
                    if (out_aborted) *out_aborted = 1;
                    return -2;
                } else if (code == NAVIGATOR_INVOKE_TARGET) {
                    const navigator_invoke_invocation_t *inv =
                        navigator_invoke_event_get_invocation(ev);
                    const char *uri = inv ? navigator_invoke_invocation_get_uri(inv) : NULL;
                    char apk[512], title[96];
                    if (resolve_launch_uri(uri, apk, sizeof(apk), title, sizeof(title))) {
                        snprintf(g_pending_uri_apk, sizeof(g_pending_uri_apk), "%s", apk);
                        snprintf(g_pending_uri_title, sizeof(g_pending_uri_title), "%s", title);
                    }
                }
            }
        }
    }
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static int aot_compile_single_dex(const char *dex_path, const char *odex_path,
                                  const char *log_path, int step_idx, int total_steps,
                                  const char *step_detail, long long done_weight,
                                  long long step_weight, long long total_weight,
                                  long long aot_start_ms, int *out_aborted) {
    if (out_aborted) *out_aborted = 0;
    if (access(AOT_DISABLED_PATH, F_OK) == 0) return -1;
    if (!file_nonempty(dex_path) || file_nonempty(odex_path)) return 0;

    char odex_tmp[768];
    snprintf(odex_tmp, sizeof(odex_tmp), "%s.tmp", odex_path);

    char arg_dex_file[800], arg_dex_loc[800], arg_oat_file[800];
    snprintf(arg_dex_file, sizeof(arg_dex_file), "--dex-file=%s", dex_path);
    snprintf(arg_dex_loc, sizeof(arg_dex_loc), "--dex-location=%s", dex_path);
    snprintf(arg_oat_file, sizeof(arg_oat_file), "--oat-file=%s", odex_tmp);

    char *argv[] = {
        (char *)"dex2oat",
        (char *)"--runtime-arg", (char *)"-Xms64m",
        (char *)"--runtime-arg", (char *)"-Xmx256m",
        (char *)"--runtime-arg", (char *)"-Xgc:SS",
        (char *)"--runtime-arg", (char *)"-Xnorelocate",
        (char *)"--boot-image=" AOSP7_ROOT_DIR "/framework/boot.art",
        arg_dex_file,
        arg_dex_loc,
        arg_oat_file,
        (char *)"--instruction-set=arm",
        (char *)"--instruction-set-features=div,atomic_ldrd_strd",
        (char *)"--compiler-filter=speed",
        (char *)"-j2",
        NULL
    };
    int argc = (int)(sizeof(argv) / sizeof(argv[0])) - 1;

    setenv("ANDROID_ROOT", AOSP7_ROOT_DIR, 1);
    setenv("ANDROID_DATA", AOSP7_ROOT_DIR "/data", 1);
    setenv("HOME", AOSP7_ROOT_DIR "/data", 1);
    setenv("TMPDIR", AOSP7_ROOT_DIR "/data/tmp", 1);
    setenv("BOOTCLASSPATH",
           AOSP7_ROOT_DIR "/framework/core-oj.jar:"
           AOSP7_ROOT_DIR "/framework/core-libart.jar:"
           AOSP7_ROOT_DIR "/framework/conscrypt.jar:"
           AOSP7_ROOT_DIR "/framework/okhttp.jar:"
           AOSP7_ROOT_DIR "/framework/bouncycastle.jar:"
           AOSP7_ROOT_DIR "/framework/apache-xml.jar:"
           AOSP7_ROOT_DIR "/framework/ext.jar:"
           AOSP7_ROOT_DIR "/framework/framework.jar", 1);

    int lfd = open(AOT_LOCK_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (lfd >= 0) close(lfd);

    int aborted = 0;
    int rc = spawn_and_wait_aot(argv, argc, log_path, 1,
                                step_idx, total_steps,
                                "Optimizing App Module", step_detail,
                                done_weight, step_weight, total_weight,
                                aot_start_ms, &aborted);
    if (aborted) {
        unlink(odex_tmp);
        unlink(AOT_LOCK_PATH);
        if (out_aborted) *out_aborted = 1;
        return -2;
    }
    int ok = (rc == 0 && file_nonempty(odex_tmp));
    if (ok) {
        chmod(odex_tmp, 0666);
        rename(odex_tmp, odex_path);
        unlink(AOT_LOCK_PATH);
        return 0;
    } else {
        unlink(odex_tmp);
        rename(AOT_LOCK_PATH, AOT_DISABLED_PATH);
        return -1;
    }
}

static void aot_scan_dex_dir(const char *dex_dir, const char *log_path,
                             int *cur_step, int total_steps,
                             long long *done_weight, long long total_weight,
                             long long aot_start_ms, int *out_aborted) {
    if (access(AOT_DISABLED_PATH, F_OK) == 0) return;
    if (out_aborted && *out_aborted) return;
    DIR *d = opendir(dex_dir);
    if (!d) return;

    char oat_dir[768], oat_arm_dir[768];
    snprintf(oat_dir, sizeof(oat_dir), "%s/oat", dex_dir);
    snprintf(oat_arm_dir, sizeof(oat_arm_dir), "%s/oat/arm", dex_dir);

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (access(AOT_DISABLED_PATH, F_OK) == 0) break;
        const char *name = de->d_name;
        size_t nlen = strlen(name);
        if (nlen <= 4 || strcmp(name + nlen - 4, ".dex") != 0) continue;

        char dex_path[768];
        snprintf(dex_path, sizeof(dex_path), "%s/%s", dex_dir, name);
        struct stat st;
        if (stat(dex_path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (st.st_size < (off_t)(100 * 1024)) continue;

        char base[256];
        size_t blen = nlen - 4;
        if (blen >= sizeof(base)) blen = sizeof(base) - 1;
        memcpy(base, name, blen);
        base[blen] = '\0';

        char odex_path[768];
        snprintf(odex_path, sizeof(odex_path), "%s/%s.odex", oat_arm_dir, base);
        if (file_nonempty(odex_path)) continue;

        aot_mkdir_777(oat_dir);
        aot_mkdir_777(oat_arm_dir);

        long long w = (long long)(st.st_size / 1024) * 3LL;
        if (w < 1500LL) w = 1500LL;
        (*cur_step)++;
        char detail[64];
        snprintf(detail, sizeof(detail), "Module %.24s", base);
        int aborted = 0;
        int rc = aot_compile_single_dex(dex_path, odex_path, log_path,
                                        *cur_step, total_steps, detail,
                                        *done_weight, w, total_weight,
                                        aot_start_ms, &aborted);
        if (aborted) {
            if (out_aborted) *out_aborted = 1;
            break;
        }
        if (rc != 0) {
            break;
        }
        *done_weight += w;
    }
    closedir(d);
}

static void run_one_time_aot_if_needed(int total_steps, long long total_weight) {
    if (total_steps <= 0 || access(AOT_DISABLED_PATH, F_OK) == 0) {
        return;
    }
    if (access(AOT_LOCK_PATH, F_OK) == 0) {
        rename(AOT_LOCK_PATH, AOT_DISABLED_PATH);
        aot_cleanup_dir_pattern(AOT_BOOT_STAGE);
        unlink(AOT_FBL_ODEX_TMP);
        unlink(AOT_LCH_ODEX_TMP);
        return;
    }

    static char *boot_argv[] = {
        (char *)"dex2oat",
        (char *)"--runtime-arg", (char *)"-Xms128m",
        (char *)"--runtime-arg", (char *)"-Xmx256m",
        (char *)"--runtime-arg", (char *)"-Xgc:SS",
        (char *)"--dex-file=" AOSP7_ROOT_DIR "/framework/core-oj.jar",
        (char *)"--dex-location=" AOSP7_ROOT_DIR "/framework/core-oj.jar",
        (char *)"--dex-file=" AOSP7_ROOT_DIR "/framework/core-libart.jar",
        (char *)"--dex-location=" AOSP7_ROOT_DIR "/framework/core-libart.jar",
        (char *)"--dex-file=" AOSP7_ROOT_DIR "/framework/conscrypt.jar",
        (char *)"--dex-location=" AOSP7_ROOT_DIR "/framework/conscrypt.jar",
        (char *)"--dex-file=" AOSP7_ROOT_DIR "/framework/okhttp.jar",
        (char *)"--dex-location=" AOSP7_ROOT_DIR "/framework/okhttp.jar",
        (char *)"--dex-file=" AOSP7_ROOT_DIR "/framework/bouncycastle.jar",
        (char *)"--dex-location=" AOSP7_ROOT_DIR "/framework/bouncycastle.jar",
        (char *)"--dex-file=" AOSP7_ROOT_DIR "/framework/apache-xml.jar",
        (char *)"--dex-location=" AOSP7_ROOT_DIR "/framework/apache-xml.jar",
        (char *)"--dex-file=" AOSP7_ROOT_DIR "/framework/ext.jar",
        (char *)"--dex-location=" AOSP7_ROOT_DIR "/framework/ext.jar",
        (char *)"--dex-file=" AOSP7_ROOT_DIR "/framework/framework.jar",
        (char *)"--dex-location=" AOSP7_ROOT_DIR "/framework/framework.jar",
        (char *)"--oat-file=" AOT_BOOT_STAGE "/boot.oat",
        (char *)"--image=" AOT_BOOT_STAGE "/boot.art",
        (char *)"--base=0x58000000",
        (char *)"--instruction-set=arm",
        (char *)"--instruction-set-features=div,atomic_ldrd_strd",
        (char *)"--compiler-filter=speed",
        (char *)"-j2",
        NULL
    };
    static char *fbl_argv[] = {
        (char *)"dex2oat",
        (char *)"--runtime-arg", (char *)"-Xms64m",
        (char *)"--runtime-arg", (char *)"-Xmx192m",
        (char *)"--runtime-arg", (char *)"-Xgc:SS",
        (char *)"--runtime-arg", (char *)"-Xnorelocate",
        (char *)"--boot-image=" AOSP7_ROOT_DIR "/framework/boot.art",
        (char *)"--dex-file=" AOT_FBL_APK_PATH,
        (char *)"--dex-location=" AOT_FBL_APK_PATH,
        (char *)"--oat-file=" AOT_FBL_ODEX_TMP,
        (char *)"--instruction-set=arm",
        (char *)"--instruction-set-features=div,atomic_ldrd_strd",
        (char *)"--compiler-filter=speed",
        (char *)"-j2",
        NULL
    };
    static char *lch_argv[] = {
        (char *)"dex2oat",
        (char *)"--runtime-arg", (char *)"-Xms64m",
        (char *)"--runtime-arg", (char *)"-Xmx192m",
        (char *)"--runtime-arg", (char *)"-Xgc:SS",
        (char *)"--runtime-arg", (char *)"-Xnorelocate",
        (char *)"--boot-image=" AOSP7_ROOT_DIR "/framework/boot.art",
        (char *)"--dex-file=" AOT_LCH_JAR_PATH,
        (char *)"--dex-location=" AOT_LCH_JAR_PATH,
        (char *)"--oat-file=" AOT_LCH_ODEX_TMP,
        (char *)"--instruction-set=arm",
        (char *)"--instruction-set-features=div,atomic_ldrd_strd",
        (char *)"--compiler-filter=speed",
        (char *)"-j2",
        NULL
    };

    long long aot_start_ms = monotonic_ms();
    long long done_weight = 0;
    int cur_step = 0;
    int aborted = 0;

    render_aot_progress_frame(1, total_steps, "Preparing Optimizer", "Initializing",
                              0.0f, 0, 0.0f);

    for (int pass = 0; pass < 3; pass++) {
        int step = 0;
        const char *step_title = NULL;
        const char *step_detail = NULL;
        const char *log_path = NULL;
        char **aot_argv = NULL;
        int aot_argc = 0;
        long long step_w = 0;

        if (!file_nonempty(AOT_BOOT_ART_PATH) || !file_nonempty(AOT_BOOT_OAT_PATH)) {
            step = 1;
            step_title = "Compiling Boot Image";
            step_detail = "Android framework";
            log_path = AOSP7_ROOT_DIR "/logs/dex2oat_boot.log";
            aot_argv = boot_argv;
            aot_argc = (int)(sizeof(boot_argv) / sizeof(boot_argv[0])) - 1;
            step_w = 45000LL;
        } else if (file_nonempty(AOT_FBL_APK_PATH) && !file_nonempty(AOT_FBL_ODEX_PATH)) {
            step = 2;
            step_title = "Optimizing Facebook Lite";
            step_detail = "App bytecode";
            log_path = AOSP7_ROOT_DIR "/logs/dex2oat_app.log";
            aot_argv = fbl_argv;
            aot_argc = (int)(sizeof(fbl_argv) / sizeof(fbl_argv[0])) - 1;
            step_w = 5000LL;
        } else if (file_nonempty(AOT_LCH_JAR_PATH) && !file_nonempty(AOT_LCH_ODEX_PATH)) {
            step = 3;
            step_title = "Optimizing Launcher";
            step_detail = "System bridge";
            log_path = AOSP7_ROOT_DIR "/logs/dex2oat_launcher.log";
            aot_argv = lch_argv;
            aot_argc = (int)(sizeof(lch_argv) / sizeof(lch_argv[0])) - 1;
            step_w = 3000LL;
        } else {
            break;
        }

        aot_mkdir_777(AOSP7_ROOT_DIR "/framework/arm");
        aot_mkdir_777(AOT_BOOT_STAGE);
        aot_mkdir_777(AOSP7_ROOT_DIR "/apks/oat");
        aot_mkdir_777(AOSP7_ROOT_DIR "/apks/oat/arm");
        aot_mkdir_777(AOSP7_ROOT_DIR "/framework/oat");
        aot_mkdir_777(AOSP7_ROOT_DIR "/framework/oat/arm");

        setenv("ANDROID_ROOT", AOSP7_ROOT_DIR, 1);
        setenv("ANDROID_DATA", AOSP7_ROOT_DIR "/data", 1);
        setenv("HOME", AOSP7_ROOT_DIR "/data", 1);
        setenv("TMPDIR", AOSP7_ROOT_DIR "/data/tmp", 1);
        setenv("BOOTCLASSPATH",
               AOSP7_ROOT_DIR "/framework/core-oj.jar:"
               AOSP7_ROOT_DIR "/framework/core-libart.jar:"
               AOSP7_ROOT_DIR "/framework/conscrypt.jar:"
               AOSP7_ROOT_DIR "/framework/okhttp.jar:"
               AOSP7_ROOT_DIR "/framework/bouncycastle.jar:"
               AOSP7_ROOT_DIR "/framework/apache-xml.jar:"
               AOSP7_ROOT_DIR "/framework/ext.jar:"
               AOSP7_ROOT_DIR "/framework/framework.jar", 1);

        int lfd = open(AOT_LOCK_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (lfd >= 0) close(lfd);

        cur_step++;
        int rc = spawn_and_wait_aot(aot_argv, aot_argc, log_path, 0,
                                    cur_step, total_steps,
                                    step_title, step_detail,
                                    done_weight, step_w, total_weight,
                                    aot_start_ms, &aborted);
        if (aborted) {
            aot_cleanup_dir_pattern(AOT_BOOT_STAGE);
            unlink(AOT_FBL_ODEX_TMP);
            unlink(AOT_LCH_ODEX_TMP);
            unlink(AOT_LOCK_PATH);
            cleanup_ui();
            _exit(0);
        }
        if (rc == 0) {
            if (step == 1) {
                DIR *sd = opendir(AOT_BOOT_STAGE);
                if (sd) {
                    struct dirent *de;
                    while ((de = readdir(sd)) != NULL) {
                        size_t nl = strlen(de->d_name);
                        if ((nl > 4 && strcmp(de->d_name + nl - 4, ".art") == 0) ||
                            (nl > 4 && strcmp(de->d_name + nl - 4, ".oat") == 0)) {
                            char srcp[768], dstp[768];
                            snprintf(srcp, sizeof(srcp), "%s/%s", AOT_BOOT_STAGE, de->d_name);
                            snprintf(dstp, sizeof(dstp), "%s/framework/arm/%s", AOSP7_ROOT_DIR, de->d_name);
                            chmod(srcp, 0666);
                            rename(srcp, dstp);
                        }
                    }
                    closedir(sd);
                }
                aot_cleanup_dir_pattern(AOT_BOOT_STAGE);
            } else if (step == 2) {
                chmod(AOT_FBL_ODEX_TMP, 0666);
                rename(AOT_FBL_ODEX_TMP, AOT_FBL_ODEX_PATH);
            } else {
                chmod(AOT_LCH_ODEX_TMP, 0666);
                rename(AOT_LCH_ODEX_TMP, AOT_LCH_ODEX_PATH);
            }
            unlink(AOT_LOCK_PATH);
            done_weight += step_w;
        } else {
            aot_cleanup_dir_pattern(AOT_BOOT_STAGE);
            unlink(AOT_FBL_ODEX_TMP);
            unlink(AOT_LCH_ODEX_TMP);
            rename(AOT_LOCK_PATH, AOT_DISABLED_PATH);
            break;
        }
    }

    if (access(AOT_DISABLED_PATH, F_OK) != 0 && file_nonempty(AOT_BOOT_ART_PATH)) {
        const char *prog_log = AOSP7_ROOT_DIR "/logs/dex2oat_prog.log";
        aot_scan_dex_dir(AOSP7_ROOT_DIR "/data/apps/com.facebook.lite/dex", prog_log,
                         &cur_step, total_steps, &done_weight, total_weight,
                         aot_start_ms, &aborted);
        if (aborted) {
            cleanup_ui();
            _exit(0);
        }

        const char *mods_dir = AOSP7_ROOT_DIR "/data/apps/com.facebook.lite/app_modules";
        DIR *md = opendir(mods_dir);
        if (md) {
            struct dirent *me;
            while ((me = readdir(md)) != NULL) {
                if (access(AOT_DISABLED_PATH, F_OK) == 0 || aborted) break;
                if (me->d_name[0] == '.') continue;
                char sub_dex[768];
                snprintf(sub_dex, sizeof(sub_dex), "%s/%s/dex", mods_dir, me->d_name);
                aot_scan_dex_dir(sub_dex, prog_log,
                                 &cur_step, total_steps, &done_weight, total_weight,
                                 aot_start_ms, &aborted);
            }
            closedir(md);
        }
        if (aborted) {
            cleanup_ui();
            _exit(0);
        }
    }

    if (access(AOT_DISABLED_PATH, F_OK) != 0) {
        long long total_elapsed = monotonic_ms() - aot_start_ms;
        render_aot_progress_frame(total_steps, total_steps,
                                  "Optimization Complete", "Ready",
                                  1.0f, total_elapsed, (float)total_elapsed / 1000.0f);
        usleep(250000);
    }
}

static void capture_self_exe(const char *fallback) {
    if (fallback && fallback[0]) {
        snprintf(g_self_exe, sizeof(g_self_exe), "%s", fallback);
    }
    FILE *ef = fopen("/proc/self/exefile", "r");
    if (ef) {
        char buf[512];
        if (fgets(buf, sizeof(buf), ef)) {
            size_t el = strlen(buf);
            while (el > 0 && (buf[el - 1] == '\n' || buf[el - 1] == '\r')) buf[--el] = '\0';
            if (el > 0) snprintf(g_self_exe, sizeof(g_self_exe), "%s", buf);
        }
        fclose(ef);
    }
}

int main(int argc, char **argv) {
    capture_self_exe(argc > 0 ? argv[0] : "");
    if (getenv("BB10A7_REEXEC") == NULL) {
        setenv("BB10A7_REEXEC", "1", 1);
        setenv("LD_LIBRARY_PATH", AOSP7_ROOT_DIR "/lib:/usr/lib:/lib:/lib/dll", 1);
        execv(g_self_exe, argv);
    }

    if (argc >= 2 && strcmp(argv[1], "--dex2oat") == 0) {
        const char *log_path = getenv("BB10A7_DEX2OAT_LOG");
        const char *append_s = getenv("BB10A7_DEX2OAT_APPEND");
        int append = (append_s && strcmp(append_s, "1") == 0);
        if (log_path && log_path[0]) {
            int lfd = open(log_path, O_WRONLY | O_CREAT | (append ? O_APPEND : O_TRUNC), 0666);
            if (lfd >= 0) {
                dup2(lfd, STDOUT_FILENO);
                dup2(lfd, STDERR_FILENO);
                if (lfd > 2) close(lfd);
            }
        }
        setenv("ANDROID_ROOT", AOSP7_ROOT_DIR, 1);
        setenv("ANDROID_DATA", AOSP7_ROOT_DIR "/data", 1);
        setenv("HOME", AOSP7_ROOT_DIR "/data", 1);
        setenv("TMPDIR", AOSP7_ROOT_DIR "/data/tmp", 1);
        fprintf(stderr, "bb10-android7-bar: dex2oat child start\n");
        fflush(stderr);
        void *dh = dlopen(AOSP7_ROOT_DIR "/lib/libdex2oat.so", RTLD_NOW | RTLD_GLOBAL);
        int (*fn)(int, char **) = dh ? (int (*)(int, char **))dlsym(dh, "bb10_dex2oat_main") : NULL;
        if (!fn) {
            fprintf(stderr, "bb10-android7-bar: dex2oat dlopen/dlsym failed: %s\n", dlerror());
            fflush(stderr);
            return 127;
        }
        argv[1] = (char *)"dex2oat";
        int rc = fn(argc - 1, argv + 1);
        fprintf(stderr, "bb10-android7-bar: dex2oat child finished rc=%d\n", rc);
        fflush(stdout);
        fflush(stderr);
        return rc;
    }

    load_build_prop();
    load_settings();
    rescan_apks();

    int aot_steps = 0;
    long long aot_weight = 0;
    int has_aot = aot_count_pending_work(&aot_steps, &aot_weight);

    if (!has_aot) {
        for (int i = 1; i < argc; i++) {
            char apk[512], title[96];
            if (resolve_launch_uri(argv[i], apk, sizeof(apk), title, sizeof(title))) {
                exec_android_apk(apk, title);
            }
        }
    } else {
        for (int i = 1; i < argc; i++) {
            char apk[512], title[96];
            if (resolve_launch_uri(argv[i], apk, sizeof(apk), title, sizeof(title))) {
                snprintf(g_pending_uri_apk, sizeof(g_pending_uri_apk), "%s", apk);
                snprintf(g_pending_uri_title, sizeof(g_pending_uri_title), "%s", title);
                break;
            }
        }
    }

    if (bps_initialize() != BPS_SUCCESS) {
        return 1;
    }
    navigator_request_events(0);

    if (!has_aot) {
        /* Poll briefly for an initial NAVIGATOR_INVOKE_TARGET (pinned Home Screen icon) */
        int timeouts = 0;
        for (int poll = 0; poll < 15; poll++) {
            bps_event_t *ev = NULL;
            if (bps_get_event(&ev, 20) != BPS_SUCCESS) break;
            if (!ev) {
                if (++timeouts >= 2) break;
                continue;
            }
            timeouts = 0;
            int dom = bps_event_get_domain(ev);
            int code = bps_event_get_code(ev);
            if (dom == navigator_get_domain()) {
                if (code == NAVIGATOR_INVOKE_TARGET) {
                    const navigator_invoke_invocation_t *inv =
                        navigator_invoke_event_get_invocation(ev);
                    const char *uri = inv ? navigator_invoke_invocation_get_uri(inv) : NULL;
                    char apk[512], title[96];
                    if (resolve_launch_uri(uri, apk, sizeof(apk), title, sizeof(title))) {
                        exec_android_apk(apk, title);
                    }
                } else if (code == NAVIGATOR_EXIT) {
                    cleanup_ui();
                    return 0;
                }
            }
        }
    }

    init_fonts();

    if (init_screen_window() != 0) {
        cleanup_ui();
        return 1;
    }

    if (has_aot) {
        run_one_time_aot_if_needed(aot_steps, aot_weight);
        if (g_pending_uri_apk[0]) {
            exec_android_apk(g_pending_uri_apk, g_pending_uri_title);
        }
    }

    /* Auto-preload disabled: app_process32 owns InitializeSignalChain;
     * tapping Launch always runs exec_android_apk() cleanly. */
    int last_prewarm_state = 0;
    if (0) start_prewarm();
    snprintf(g_status, sizeof(g_status), "Found %d APK(s) - Tap Launch or Pin to Home Screen", g_app_count);
    render_frame();

    int running = 1;
    while (running) {
        bps_event_t *ev = NULL;
        int pre_anim = (g_prewarm_active && !g_prewarm_launched && last_prewarm_state == 0);
        int timeout_ms = pre_anim ? 50 : (g_wifi_running ? 250 : -1);
        if (bps_get_event(&ev, timeout_ms) != BPS_SUCCESS) continue;
        if (!ev) {
            int need_draw = 0;
            if (g_prewarm_active && !g_prewarm_launched && g_apphost_state) {
                int st = g_apphost_state();
                if (st != last_prewarm_state) {
                    last_prewarm_state = st;
                    update_prewarm_status(st);
                    need_draw = 1;
                } else if (st == 0) {
                    need_draw = 1;
                }
            }
            if (g_wifi_rescan_needed) {
                g_wifi_rescan_needed = 0;
                rescan_apks();
                if (g_wifi_last_msg[0]) {
                    snprintf(g_status, sizeof(g_status), "%s", g_wifi_last_msg);
                }
                need_draw = 1;
            }
            if (need_draw) render_frame();
            continue;
        }

        int dom = bps_event_get_domain(ev);
        int code = bps_event_get_code(ev);
        if (dom == navigator_get_domain()) {
            if (code == NAVIGATOR_EXIT) {
                if (g_prewarm_active && !g_prewarm_launched) _exit(0);
                running = 0;
            } else if (code == NAVIGATOR_INVOKE_TARGET) {
                const navigator_invoke_invocation_t *inv =
                    navigator_invoke_event_get_invocation(ev);
                const char *uri = inv ? navigator_invoke_invocation_get_uri(inv) : NULL;
                char apk[512], title[96];
                if (resolve_launch_uri(uri, apk, sizeof(apk), title, sizeof(title))) {
                    launch_app(apk, title);
                }
            }
        } else if (dom == screen_get_domain()) {
            screen_event_t sev = screen_event_get_event(ev);
            int stype = 0;
            screen_get_event_property_iv(sev, SCREEN_PROPERTY_TYPE, &stype);
            if (stype == SCREEN_EVENT_MTOUCH_RELEASE) {
                int pos[2] = {0, 0};
                screen_get_event_property_iv(sev, SCREEN_PROPERTY_SOURCE_POSITION, pos);
                handle_touch_release(pos[0], pos[1]);
            }
        }
    }

    cleanup_ui();
    return 0;
}
