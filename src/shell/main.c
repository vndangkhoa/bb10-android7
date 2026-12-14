#include "../bionic_loader/bionic_loader.h"

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <bps/bps.h>
#include <bps/navigator.h>
#include <bps/screen.h>
#include <screen/screen.h>
#include <sys/utsname.h>

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static FILE *g_log_fp = NULL;

static void log_line(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    fprintf(stderr, "%s\n", buf);
    if (g_log_fp) {
        fprintf(g_log_fp, "%s\n", buf);
        fflush(g_log_fp);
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

static void draw_rect_scissor(int win_h, int x, int y_top, int w, int h,
                              float r, float g, float b, float a) {
    if (w <= 0 || h <= 0) return;
    int gl_y = win_h - (y_top + h);
    glEnable(GL_SCISSOR_TEST);
    glScissor(x, gl_y, w, h);
    glClearColor(r, g, b, a);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
}

typedef int (*guest_get_api_level_fn)(void);
typedef int (*guest_run_selftest_fn)(char *out_buf, size_t out_sz);

static int run_milestone2a_selftest(void) {
    const char *candidates[] = {
        "app/native/assets/libguest_android7.so",
        "assets/libguest_android7.so",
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
        return -1;
    }

    char errbuf[256] = {0};
    log_line("[M2a] Loading Android 7 guest library: %s (shims=%zu)",
             so_path, bionic_shim_count());

    bionic_handle_t *h = bionic_dlopen(so_path, errbuf, sizeof(errbuf));
    if (!h) {
        log_line("[M2a] FAIL: bionic_dlopen error: %s", errbuf);
        return -2;
    }

    guest_get_api_level_fn get_api =
        (guest_get_api_level_fn)bionic_dlsym(h, "guest_get_api_level");
    guest_run_selftest_fn run_test =
        (guest_run_selftest_fn)bionic_dlsym(h, "guest_run_selftest");

    if (!get_api || !run_test) {
        log_line("[M2a] FAIL: missing symbols (get_api=%p run_test=%p)",
                 (void *)get_api, (void *)run_test);
        bionic_dlclose(h);
        return -3;
    }

    int api = get_api();
    char result[1024] = {0};
    int rc = run_test(result, sizeof(result));
    log_line("[M2a] guest_get_api_level()=%d guest_run_selftest()=%d", api, rc);
    log_line("[M2a] detail: %s", result);

    bionic_dlclose(h);
    return (rc == 0 && api >= 24) ? 0 : -4;
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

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
        return 1;
    }

    screen_context_t screen_ctx = NULL;
    screen_window_t screen_win = NULL;
    if (screen_create_context(&screen_ctx, SCREEN_APPLICATION_CONTEXT) != 0) {
        log_line("[Host] FATAL: screen_create_context failed");
        bps_shutdown();
        return 1;
    }
    if (screen_create_window(&screen_win, screen_ctx) != 0) {
        log_line("[Host] FATAL: screen_create_window failed");
        screen_destroy_context(screen_ctx);
        bps_shutdown();
        return 1;
    }

    int usage = SCREEN_USAGE_OPENGL_ES2 | SCREEN_USAGE_ROTATION;
    int format = SCREEN_FORMAT_RGBA8888;
    screen_set_window_property_iv(screen_win, SCREEN_PROPERTY_USAGE, &usage);
    screen_set_window_property_iv(screen_win, SCREEN_PROPERTY_FORMAT, &format);

    if (screen_create_window_buffers(screen_win, 2) != 0) {
        log_line("[Host] FATAL: screen_create_window_buffers failed");
        screen_destroy_window(screen_win);
        screen_destroy_context(screen_ctx);
        bps_shutdown();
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

    int m2a_ok = (run_milestone2a_selftest() == 0);
    log_line("[Host] Milestone 1+2a startup check: %s", m2a_ok ? "PASS" : "FAIL");

    screen_request_events(screen_ctx);
    navigator_request_events(0);

    int running = 1;
    int active = 1;
    int touch_x = win_w / 2;
    int touch_y = win_h / 2;
    int touch_down = 0;
    int key_flash = 0;
    unsigned int frame = 0;

    while (running) {
        bps_event_t *ev = NULL;
        while (bps_get_event(&ev, active ? 16 : -1) == BPS_SUCCESS && ev != NULL) {
            int domain = bps_event_get_domain(ev);
            if (domain == navigator_get_domain()) {
                unsigned int code = bps_event_get_code(ev);
                if (code == NAVIGATOR_EXIT) {
                    log_line("[Host] NAVIGATOR_EXIT received");
                    running = 0;
                } else if (code == NAVIGATOR_WINDOW_INACTIVE) {
                    active = 0;
                } else if (code == NAVIGATOR_WINDOW_ACTIVE) {
                    active = 1;
                }
            } else if (domain == screen_get_domain()) {
                screen_event_t sev = screen_event_get_event(ev);
                int stype = 0;
                screen_get_event_property_iv(sev, SCREEN_PROPERTY_TYPE, &stype);

                if (stype == SCREEN_EVENT_MTOUCH_TOUCH ||
                    stype == SCREEN_EVENT_MTOUCH_MOVE ||
                    stype == SCREEN_EVENT_MTOUCH_RELEASE) {
                    int pos[2] = {0, 0};
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_SOURCE_POSITION, pos);
                    touch_x = pos[0];
                    touch_y = pos[1];
                    touch_down = (stype != SCREEN_EVENT_MTOUCH_RELEASE);
                    if (stype != SCREEN_EVENT_MTOUCH_MOVE) {
                        log_line("[Input/Touch] type=%d x=%d y=%d", stype, touch_x, touch_y);
                    }
                } else if (stype == SCREEN_EVENT_KEYBOARD) {
                    int flags = 0, sym = 0, cap = 0, scan = 0;
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_KEY_FLAGS, &flags);
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_KEY_SYM, &sym);
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_KEY_CAP, &cap);
                    screen_get_event_property_iv(sev, SCREEN_PROPERTY_KEY_SCAN, &scan);
                    log_line("[Input/Key] flags=0x%x sym=0x%x cap=0x%x scan=0x%x",
                             flags, sym, cap, scan);
                    if (flags & 0x00000001) {
                        key_flash = 20;
                        if (sym == 'q' || sym == 'Q') {
                            log_line("[Host] Q pressed -> exiting cleanly");
                            running = 0;
                        }
                    }
                }
            }
        }

        if (!running || !active) continue;

        /* OLED Black Background (#000000) */
        glViewport(0, 0, win_w, win_h);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        /* Top Status Banner: Green (#00B800) on PASS, Red (#D60000) on FAIL */
        if (m2a_ok) {
            draw_rect_scissor(win_h, 0, 0, win_w, 96, 0.0f, 0.72f, 0.0f, 1.0f);
        } else {
            draw_rect_scissor(win_h, 0, 0, win_w, 96, 0.84f, 0.0f, 0.0f, 1.0f);
        }

        /* BB10 Title Surface (#323232) + Hairline Divider (#2A2A2A) */
        draw_rect_scissor(win_h, 0, 108, win_w, 120, 0.196f, 0.196f, 0.196f, 1.0f);
        draw_rect_scissor(win_h, 40, 140, 240, 56, 0.0f, 0.573f, 0.80f, 1.0f);

        /* Keyboard Pulse Box (center-top) */
        if (key_flash > 0) {
            draw_rect_scissor(win_h, win_w / 2 - 120, 320, 240, 80, 0.90f, 0.70f, 0.0f, 1.0f);
            key_flash--;
        } else {
            draw_rect_scissor(win_h, win_w / 2 - 120, 320, 240, 80, 0.15f, 0.15f, 0.15f, 1.0f);
        }

        /* Interactive Touch Reticle */
        int box = touch_down ? 110 : 72;
        if (touch_down) {
            draw_rect_scissor(win_h, touch_x - box / 2, touch_y - box / 2, box, box,
                              0.0f, 0.659f, 0.875f, 1.0f);
        } else {
            draw_rect_scissor(win_h, touch_x - box / 2, touch_y - box / 2, box, box,
                              0.0f, 0.573f, 0.80f, 1.0f);
        }

        /* Animated Heartbeat Bar at Bottom (#191919 chrome + #0092CC slider) */
        draw_rect_scissor(win_h, 0, win_h - 140, win_w, 140, 0.098f, 0.098f, 0.098f, 1.0f);
        int bar_w = 240;
        int travel = win_w - bar_w;
        int pos_x = (int)((0.5 + 0.5 * sin((double)frame * 0.06)) * (double)travel);
        draw_rect_scissor(win_h, pos_x, win_h - 110, bar_w, 28, 0.0f, 0.573f, 0.80f, 1.0f);

        eglSwapBuffers(egl_disp, egl_surf);
        frame++;
    }

    log_line("[Host] Shutting down cleanly after %u frames", frame);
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
