#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200112L
#endif

#include "../bionic_loader/bionic_loader.h"
#include "../framework/android_runtime.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <bps/bps.h>
#include <bps/navigator.h>
#include <bps/navigator_invoke.h>
#include <bps/screen.h>
#include <screen/screen.h>
#include <sys/utsname.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static FILE *g_log_fp = NULL;
static android_runtime_t *g_rt = NULL;
static int g_suppress_sink = 0;

#define BOOT_LOG_CAP 32
static char g_boot_logs[BOOT_LOG_CAP][256];
static size_t g_boot_log_count = 0;

static void write_log_raw(const char *line) {
    if (!line) return;
    fprintf(stderr, "%s\n", line);
    if (g_log_fp) {
        fprintf(g_log_fp, "%s\n", line);
        fflush(g_log_fp);
    }
}

static void log_line(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (g_rt) {
        android_runtime_log_line(g_rt, buf);
    } else {
        write_log_raw(buf);
        if (g_boot_log_count < BOOT_LOG_CAP) {
            snprintf(g_boot_logs[g_boot_log_count], sizeof(g_boot_logs[0]), "%.255s", buf);
            g_boot_log_count++;
        }
    }
}

static void runtime_log_sink(const char *line, void *user_data) {
    (void)user_data;
    if (!g_suppress_sink) {
        write_log_raw(line);
    }
}

static void guest_android_log_sink(int prio, const char *tag, const char *msg) {
    log_line("[GuestLog/%d/%s] %s", prio, tag ? tag : "Android", msg ? msg : "");
}

static void open_log_file(void) {
    const char *paths[] = {
        "/accounts/1000/shared/misc/bb10-android7.log",
        "data/bb10-android7.log",
        "/tmp/bb10-android7.log"
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        g_log_fp = fopen(paths[i], "w");
        if (g_log_fp) {
            log_line("=== bb10-android7 Passport Host Log (%s) ===", paths[i]);
            return;
        }
    }
}

typedef int (*guest_get_api_level_fn)(void);
typedef int (*guest_run_selftest_fn)(char *out_buf, size_t out_sz);

static int run_milestone2a_selftest(char *detail_out, size_t detail_sz) {
    if (detail_out && detail_sz > 0) detail_out[0] = '\0';

    const char *candidates[] = {
        "app/native/assets/libguest_android7.so",
        "assets/libguest_android7.so",
        "dist/libguest_android7.so",
        "libguest_android7.so"
    };
    const char *so_path = NULL;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        FILE *f = fopen(candidates[i], "rb");
        if (f) {
            fclose(f);
            so_path = candidates[i];
            break;
        }
    }
    if (!so_path) {
        log_line("[M2a] FAIL: libguest_android7.so not found in assets");
        if (detail_out && detail_sz > 0) {
            snprintf(detail_out, detail_sz, "libguest_android7.so missing");
        }
        return -1;
    }

    char errbuf[256] = {0};
    log_line("[M2a] Loading Android 7 guest library: %s (shims=%zu)",
             so_path, bionic_shim_count());

    bionic_handle_t *h = bionic_dlopen(so_path, errbuf, sizeof(errbuf));
    if (!h) {
        log_line("[M2a] FAIL: bionic_dlopen error: %s", errbuf);
        if (detail_out && detail_sz > 0) {
            snprintf(detail_out, detail_sz, "dlopen failed: %s", errbuf);
        }
        return -2;
    }

    guest_get_api_level_fn get_api =
        (guest_get_api_level_fn)(uintptr_t)bionic_dlsym(h, "guest_get_api_level");
    guest_run_selftest_fn run_test =
        (guest_run_selftest_fn)(uintptr_t)bionic_dlsym(h, "guest_run_selftest");

    if (!get_api || !run_test) {
        log_line("[M2a] FAIL: missing symbols (get_api=%p run_test=%p)",
                 (void *)(uintptr_t)get_api, (void *)(uintptr_t)run_test);
        bionic_dlclose(h);
        if (detail_out && detail_sz > 0) {
            snprintf(detail_out, detail_sz, "missing guest symbols");
        }
        return -3;
    }

    int api = get_api();
    char result[1024] = {0};
    int rc = run_test(result, sizeof(result));
    log_line("[M2a] guest_get_api_level()=%d guest_run_selftest()=%d", api, rc);
    log_line("[M2a] detail: %s", result);
    if (detail_out && detail_sz > 0) {
        snprintf(detail_out, detail_sz, "API %d: %s", api, result);
    }

    bionic_dlclose(h);
    return (rc == 0 && api >= 24) ? 0 : -4;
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
    if (o == 0) {
        snprintf(out, out_sz, "Android App");
    }
}

static int try_navigator_add_uri(const char *icon_path,
                                 const char *label,
                                 const char *category,
                                 const char *url,
                                 char *last_err,
                                 size_t last_err_sz) {
    char *err = NULL;
    const char *cat = category ? category : "";
    int rc = navigator_add_uri(icon_path, label, cat, url, &err);
    log_line("[BB10/HomeScreen] navigator_add_uri(icon='%s', label='%s', cat='%s', url='%s') -> rc=%d err='%s'",
             icon_path, label, cat, url, rc, err ? err : "");
    if (err) {
        if (last_err && last_err_sz > 0) {
            snprintf(last_err, last_err_sz, "%s", err);
        }
        bps_free(err);
    }
    return rc;
}

static int bb10_pin_to_homescreen(const char *icon_path,
                                  const char *app_label,
                                  const char *pkg_name,
                                  const char *apk_path,
                                  char *errbuf,
                                  size_t errsz,
                                  void *user_data) {
    (void)apk_path;
    (void)user_data;
    if (errbuf && errsz > 0) errbuf[0] = '\0';
    if (!icon_path || !icon_path[0] || !pkg_name || !pkg_name[0]) {
        if (errbuf && errsz > 0) snprintf(errbuf, errsz, "invalid icon_path or pkg_name");
        return -1;
    }

    char clean_label[64];
    sanitize_navigator_label(app_label, clean_label, sizeof(clean_label));

    char bb10_url[320];
    char http_url[320];
    snprintf(bb10_url, sizeof(bb10_url), "bb10a7://launch/%s", pkg_name);
    snprintf(http_url, sizeof(http_url), "http://bb10a7.local/launch/%s", pkg_name);

    char last_err[256] = {0};
    /* Note: libbps navigator_add_uri calls strlen() on all 4 string params without NULL checks! */
    if (try_navigator_add_uri(icon_path, clean_label, "", bb10_url,
                              last_err, sizeof(last_err)) == BPS_SUCCESS) {
        return 0;
    }
    if (try_navigator_add_uri(icon_path, clean_label, "All", bb10_url,
                              last_err, sizeof(last_err)) == BPS_SUCCESS) {
        return 0;
    }
    if (try_navigator_add_uri(icon_path, clean_label, "", http_url,
                              last_err, sizeof(last_err)) == BPS_SUCCESS) {
        return 0;
    }
    if (try_navigator_add_uri(icon_path, clean_label, "All", http_url,
                              last_err, sizeof(last_err)) == BPS_SUCCESS) {
        return 0;
    }

    if (errbuf && errsz > 0) {
        snprintf(errbuf, errsz, "%s", last_err[0] ? last_err : "navigator_add_uri failed");
    }
    return -1;
}

static int handle_invoke_target_event(android_runtime_t *rt, bps_event_t *ev) {
    const navigator_invoke_invocation_t *inv =
        navigator_invoke_event_get_invocation(ev);
    if (inv) {
        const char *inv_action = navigator_invoke_invocation_get_action(inv);
        const char *inv_uri = navigator_invoke_invocation_get_uri(inv);
        const char *inv_target = navigator_invoke_invocation_get_target(inv);
        const char *inv_type = navigator_invoke_invocation_get_type(inv);
        log_line("[Host/Invoke] NAVIGATOR_INVOKE_TARGET target=%s action=%s type=%s uri=%s",
                 inv_target ? inv_target : "(null)",
                 inv_action ? inv_action : "(null)",
                 inv_type ? inv_type : "(null)",
                 inv_uri ? inv_uri : "(null)");
        if (inv_uri && inv_uri[0]) {
            int lrc = android_runtime_launch_package(rt, inv_uri);
            log_line("[Host/Invoke] android_runtime_launch_package('%s') -> %d",
                     inv_uri, lrc);
            return 1;
        }
    } else {
        log_line("[Host/Invoke] NAVIGATOR_INVOKE_TARGET received with NULL invocation");
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *launch_apk_arg = NULL;
    const char *launch_pkg_arg = NULL;
    int launched_via_invoke = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--apk") == 0 && i + 1 < argc) {
            launch_apk_arg = argv[++i];
        } else if (strcmp(argv[i], "--launch") == 0 && i + 1 < argc) {
            launch_pkg_arg = argv[++i];
        } else if (strncmp(argv[i], "bb10a7://", 9) == 0 ||
                   strncmp(argv[i], "http://bb10a7.local/", 20) == 0 ||
                   strncmp(argv[i], "https://bb10a7.local/", 21) == 0) {
            launch_pkg_arg = argv[i];
        } else if (strncmp(argv[i], "invoke://", 9) == 0) {
            launched_via_invoke = 1;
        } else if (strstr(argv[i], ".apk") != NULL) {
            launch_apk_arg = argv[i];
        }
    }

    if (access("data/trace_exc.txt", R_OK) == 0) {
        setenv("ART_TRACE_EXC", "1", 1);
        (void)remove("data/trace_exc.txt");
    }

    open_log_file();
    bionic_set_log_sink(guest_android_log_sink);

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    if (uname(&uts) == 0) {
        log_line("[Host] OS=%s release=%s version=%s machine=%s",
                 uts.sysname, uts.release, uts.version, uts.machine);
    }

    if (bps_initialize() != BPS_SUCCESS) {
        log_line("[Host] FATAL: bps_initialize failed");
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }

    screen_context_t screen_ctx = NULL;
    screen_window_t screen_win = NULL;
    if (screen_create_context(&screen_ctx, SCREEN_APPLICATION_CONTEXT) != 0) {
        log_line("[Host] FATAL: screen_create_context failed");
        bps_shutdown();
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }
    if (screen_create_window(&screen_win, screen_ctx) != 0) {
        log_line("[Host] FATAL: screen_create_window failed");
        screen_destroy_context(screen_ctx);
        bps_shutdown();
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }

    int usage = SCREEN_USAGE_OPENGL_ES2 | SCREEN_USAGE_ROTATION;
    int format = SCREEN_FORMAT_RGBA8888;
    screen_set_window_property_iv(screen_win, SCREEN_PROPERTY_USAGE, &usage);
    screen_set_window_property_iv(screen_win, SCREEN_PROPERTY_FORMAT, &format);
#if defined(SCREEN_PROPERTY_IDLE_MODE) && defined(SCREEN_IDLE_MODE_KEEP_AWAKE)
    {
        int idle_mode = SCREEN_IDLE_MODE_KEEP_AWAKE;
        screen_set_window_property_iv(screen_win, SCREEN_PROPERTY_IDLE_MODE, &idle_mode);
    }
#endif

    if (screen_create_window_buffers(screen_win, 2) != 0) {
        log_line("[Host] FATAL: screen_create_window_buffers failed");
        screen_destroy_window(screen_win);
        screen_destroy_context(screen_ctx);
        bps_shutdown();
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }

    int win_size[2] = {0, 0};
    screen_get_window_property_iv(screen_win, SCREEN_PROPERTY_SIZE, win_size);
    int win_w = win_size[0] > 0 ? win_size[0] : 1440;
    int win_h = win_size[1] > 0 ? win_size[1] : 1440;
    log_line("[Host] Screen window size: %dx%d", win_w, win_h);

    EGLDisplay egl_disp = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major = 0, minor = 0;
    if (egl_disp == EGL_NO_DISPLAY || !eglInitialize(egl_disp, &major, &minor)) {
        log_line("[Host] FATAL: eglInitialize failed");
        return 1;
    }

    const EGLint cfg_attrs[] = {
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig egl_cfg = NULL;
    EGLint num_cfg = 0;
    if (!eglChooseConfig(egl_disp, cfg_attrs, &egl_cfg, 1, &num_cfg) || num_cfg < 1) {
        log_line("[Host] FATAL: eglChooseConfig failed");
        return 1;
    }

    EGLSurface egl_surf = eglCreateWindowSurface(egl_disp, egl_cfg, screen_win, NULL);
    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext egl_ctx = eglCreateContext(egl_disp, egl_cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (egl_surf == EGL_NO_SURFACE || egl_ctx == EGL_NO_CONTEXT ||
        !eglMakeCurrent(egl_disp, egl_surf, egl_surf, egl_ctx)) {
        log_line("[Host] FATAL: EGL surface/context setup failed (err=0x%x)", eglGetError());
        return 1;
    }
    eglSwapInterval(egl_disp, 1);

    log_line("[GL] EGL=%d.%d VENDOR=%s RENDERER=%s VERSION=%s",
             major, minor,
             (const char *)glGetString(GL_VENDOR),
             (const char *)glGetString(GL_RENDERER),
             (const char *)glGetString(GL_VERSION));
    log_line("[GL] GLSL=%s", (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION));

    char m2a_detail[512] = {0};
    int m2a_ok = (run_milestone2a_selftest(m2a_detail, sizeof(m2a_detail)) == 0);
    size_t shim_cnt = bionic_shim_count();
    int m2b_ok = (m2a_ok && shim_cnt >= 200);
    log_line("[M2b] Multi-DSO Bionic loader ready: shims=%zu status=%s",
             shim_cnt, m2b_ok ? "PASS" : "WARN");
    log_line("[Host] Milestone 1+2a startup check: %s", m2a_ok ? "PASS" : "FAIL");

    android_runtime_config_t rt_cfg;
    memset(&rt_cfg, 0, sizeof(rt_cfg));
    rt_cfg.headless = 0;
    rt_cfg.m2a_ok = m2a_ok;
    rt_cfg.m2b_ok = m2b_ok;
    rt_cfg.shim_count = shim_cnt;
    rt_cfg.m2a_detail = m2a_detail;
    rt_cfg.prefs_dir = "data/prefs";
    rt_cfg.native_cache_dir = "data/native_cache";
    rt_cfg.installed_dir = "data/installed";
    rt_cfg.log_fn = runtime_log_sink;
    rt_cfg.log_user_data = NULL;
    rt_cfg.pin_to_homescreen = bb10_pin_to_homescreen;
    rt_cfg.pin_user_data = NULL;

    android_runtime_t *rt = android_runtime_create(win_w, win_h, &rt_cfg);
    if (!rt) {
        log_line("[Host] FATAL: android_runtime_create failed");
        eglMakeCurrent(egl_disp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(egl_disp, egl_ctx);
        eglDestroySurface(egl_disp, egl_surf);
        eglTerminate(egl_disp);
        screen_destroy_window(screen_win);
        screen_destroy_context(screen_ctx);
        bps_shutdown();
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }
    g_rt = rt;

    g_suppress_sink = 1;
    for (size_t i = 0; i < g_boot_log_count; i++) {
        android_runtime_log_line(rt, g_boot_logs[i]);
    }
    g_suppress_sink = 0;
    if (m2a_ok) {
        android_runtime_add_loaded_dso(rt, "libguest_android7.so (selftest PASS)");
    }
    size_t loaded_n = bionic_loaded_count();
    for (size_t i = 0; i < loaded_n; i++) {
        const char *name = bionic_loaded_name(i);
        if (name) android_runtime_add_loaded_dso(rt, name);
    }

    log_line("[Host] Android 7.1.2 (API 25) Launcher ready: %zu APK(s) discovered",
             android_runtime_apk_count(rt));

    if (launch_pkg_arg) {
        log_line("[Host] Auto-launching package/URI from CLI: %s", launch_pkg_arg);
        (void)android_runtime_launch_package(rt, launch_pkg_arg);
    } else if (launch_apk_arg) {
        log_line("[Host] Auto-launching APK from CLI: %s", launch_apk_arg);
        (void)android_runtime_launch_apk(rt, launch_apk_arg);
    } else {
        FILE *afp = fopen("data/autolaunch.txt", "r");
        if (afp) {
            char line[256] = {0};
            if (fgets(line, sizeof(line), afp)) {
                size_t len = strlen(line);
                while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r' ||
                                   line[len - 1] == ' ' || line[len - 1] == '\t')) {
                    line[--len] = '\0';
                }
                if (len > 0) {
                    log_line("[Host] Auto-launching from data/autolaunch.txt: %s", line);
                    (void)android_runtime_launch_package(rt, line);
                }
            }
            fclose(afp);
            (void)remove("data/autolaunch.txt");
        }
    }

    screen_request_events(screen_ctx);
    navigator_request_events(0);

    int running = 1;
    int active = 1;
    int pointer_down = 0;
    unsigned int frame = 0;

    if (launched_via_invoke && !launch_pkg_arg && !launch_apk_arg) {
        /* Drain initial NAVIGATOR_INVOKE_TARGET before first render so cold launch never flashes Launcher */
        for (int probe = 0; probe < 12; probe++) {
            bps_event_t *pre_ev = NULL;
            if (bps_get_event(&pre_ev, 250) != BPS_SUCCESS || pre_ev == NULL) {
                break;
            }
            if (bps_event_get_domain(pre_ev) == navigator_get_domain()) {
                unsigned int code = bps_event_get_code(pre_ev);
                if (code == NAVIGATOR_EXIT) {
                    log_line("[Host] NAVIGATOR_EXIT received during invoke startup");
                    running = 0;
                    break;
                } else if (code == NAVIGATOR_INVOKE_TARGET) {
                    if (handle_invoke_target_event(rt, pre_ev)) {
                        active = 1;
                        break;
                    }
                } else if (code == NAVIGATOR_WINDOW_ACTIVE) {
                    active = 1;
                }
            }
        }
    }

    while (running) {
        bps_event_t *ev = NULL;
        while (running && bps_get_event(&ev, active ? 16 : -1) == BPS_SUCCESS && ev != NULL) {
            int domain = bps_event_get_domain(ev);
            if (domain == navigator_get_domain()) {
                unsigned int code = bps_event_get_code(ev);
                if (code == NAVIGATOR_EXIT) {
                    log_line("[Host] NAVIGATOR_EXIT received");
                    running = 0;
                    break;
                } else if (code == NAVIGATOR_WINDOW_INACTIVE) {
                    active = 0;
                    pointer_down = 0;
                } else if (code == NAVIGATOR_WINDOW_ACTIVE) {
                    active = 1;
                } else if (code == NAVIGATOR_SWIPE_DOWN) {
                    log_line("[Host] NAVIGATOR_SWIPE_DOWN received");
                    android_runtime_on_swipe_down(rt);
                } else if (code == NAVIGATOR_INVOKE_TARGET) {
                    if (handle_invoke_target_event(rt, ev)) {
                        active = 1;
                    }
                }
            } else if (domain == screen_get_domain()) {
                screen_event_t sev = screen_event_get_event(ev);
                int stype = 0;
                screen_get_event_property_iv(sev, SCREEN_PROPERTY_TYPE, &stype);

                if (stype == SCREEN_EVENT_MTOUCH_TOUCH ||
                    stype == SCREEN_EVENT_MTOUCH_MOVE ||
                    stype == SCREEN_EVENT_MTOUCH_RELEASE) {
                    int pos[2] = {0, 0};
                    if (screen_get_event_property_iv(sev, SCREEN_PROPERTY_SOURCE_POSITION, pos) != 0 ||
                        (pos[0] == 0 && pos[1] == 0)) {
                        int gpos[2] = {0, 0};
                        if (screen_get_event_property_iv(sev, SCREEN_PROPERTY_POSITION, gpos) == 0 &&
                            (gpos[0] != 0 || gpos[1] != 0)) {
                            pos[0] = gpos[0];
                            pos[1] = gpos[1];
                        }
                    }
                    if (stype != SCREEN_EVENT_MTOUCH_MOVE) {
                        log_line("[Input/Touch] type=%d x=%d y=%d", stype, pos[0], pos[1]);
                    }
                    android_runtime_on_touch(rt, stype, pos[0], pos[1]);
                } else if (stype == SCREEN_EVENT_POINTER) {
                    int pos[2] = {0, 0};
                    int btns = 0;
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_BUTTONS, &btns);
                    if (screen_get_event_property_iv(sev, SCREEN_PROPERTY_SOURCE_POSITION, pos) != 0 ||
                        (pos[0] == 0 && pos[1] == 0)) {
                        int gpos[2] = {0, 0};
                        if (screen_get_event_property_iv(sev, SCREEN_PROPERTY_POSITION, gpos) == 0 &&
                            (gpos[0] != 0 || gpos[1] != 0)) {
                            pos[0] = gpos[0];
                            pos[1] = gpos[1];
                        }
                    }
                    int left_down = (btns & SCREEN_LEFT_MOUSE_BUTTON) != 0;
                    if (left_down && !pointer_down) {
                        pointer_down = 1;
                        log_line("[Input/Touch] type=%d x=%d y=%d (pointer)",
                                 SCREEN_EVENT_MTOUCH_TOUCH, pos[0], pos[1]);
                        android_runtime_on_touch(rt, SCREEN_EVENT_MTOUCH_TOUCH, pos[0], pos[1]);
                    } else if (left_down && pointer_down) {
                        android_runtime_on_touch(rt, SCREEN_EVENT_MTOUCH_MOVE, pos[0], pos[1]);
                    } else if (!left_down && pointer_down) {
                        pointer_down = 0;
                        log_line("[Input/Touch] type=%d x=%d y=%d (pointer)",
                                 SCREEN_EVENT_MTOUCH_RELEASE, pos[0], pos[1]);
                        android_runtime_on_touch(rt, SCREEN_EVENT_MTOUCH_RELEASE, pos[0], pos[1]);
                    }
                } else if (stype == SCREEN_EVENT_KEYBOARD) {
                    int flags = 0, sym = 0, cap = 0, scan = 0;
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_KEY_FLAGS, &flags);
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_KEY_SYM, &sym);
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_KEY_CAP, &cap);
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_KEY_SCAN, &scan);
                    log_line("[Input/Key] flags=0x%x sym=0x%x cap=0x%x scan=0x%x",
                             flags, sym, cap, scan);

                    int editing = android_runtime_is_text_input_active(rt);
                    int consumed = android_runtime_on_key(rt, flags, sym);
                    if ((flags & 0x00000001) && !editing && !consumed) {
                        if (sym == 'q' || sym == 'Q' || sym == 0x11) {
                            log_line("[Host] Q pressed -> exiting cleanly");
                            running = 0;
                            break;
                        }
                    }
                }
            }
        }

        if (android_runtime_wants_exit(rt)) {
            log_line("[Host] UI exit requested -> exiting cleanly");
            running = 0;
        }

        if (!running || !active) continue;

        android_runtime_tick_and_render(rt);
        eglSwapBuffers(egl_disp, egl_surf);
        frame++;
    }

    log_line("[Host] Shutting down cleanly after %u frames", frame);
    g_rt = NULL;
    android_runtime_destroy(rt);
    screen_stop_events(screen_ctx);
    eglMakeCurrent(egl_disp, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(egl_disp, egl_ctx);
    eglDestroySurface(egl_disp, egl_surf);
    eglTerminate(egl_disp);
    screen_destroy_window(screen_win);
    screen_destroy_context(screen_ctx);
    bps_shutdown();
    if (g_log_fp) fclose(g_log_fp);
    return m2a_ok ? 0 : 2;
}
