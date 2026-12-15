#define _POSIX_C_SOURCE 200809L

#include <EGL/egl.h>
#undef eglCreateWindowSurface
#undef eglSwapBuffers

#include <GLES2/gl2.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <bps/bps.h>
#include <bps/navigator.h>
#include <bps/navigator_invoke.h>
#include <bps/screen.h>
#include <screen/screen.h>
#include <zlib.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <unistd.h>

#define DOMAIN_NAVIGATOR 1
#define DOMAIN_SCREEN 2

struct screen_context_emu {
    int dummy;
};

struct screen_event_emu {
    int type;
    int pos[2];
    int key_flags;
    int key_sym;
    int key_cap;
    int key_scan;
};

struct navigator_invoke_invocation {
    char target[128];
    char action[64];
    char type[64];
    char uri[512];
};

struct bps_event_emu {
    int domain;
    unsigned int code;
    struct screen_event_emu screen_ev;
    struct navigator_invoke_invocation invoke;
};

typedef struct {
    unsigned int frame;
    int kind; /* 1=screenshot, 2=touch_down, 3=touch_move, 4=touch_up, 5=key */
    int x;
    int y;
    int key_sym;
    char path[320];
    int executed;
} script_action_t;

#define MAX_EVENTS 128
#define MAX_SCRIPT 64

static Display *g_dpy = NULL;
static Window g_win = 0;
static Atom g_wm_delete = 0;
static int g_win_w = 720;
static int g_win_h = 720;
static int g_mouse_down = 0;
static unsigned int g_frame_count = 0;

static struct bps_event_emu g_queue[MAX_EVENTS];
static size_t g_q_head = 0;
static size_t g_q_tail = 0;
static struct bps_event_emu g_current_ev;

static script_action_t g_script[MAX_SCRIPT];
static size_t g_script_count = 0;
static int g_script_loaded = 0;

static void queue_push(const struct bps_event_emu *ev) {
    size_t next = (g_q_tail + 1) % MAX_EVENTS;
    if (next == g_q_head) return;
    g_queue[g_q_tail] = *ev;
    g_q_tail = next;
}

static int queue_pop(struct bps_event_emu *out) {
    if (g_q_head == g_q_tail) return 0;
    *out = g_queue[g_q_head];
    g_q_head = (g_q_head + 1) % MAX_EVENTS;
    return 1;
}

static void queue_screen_touch(int type, int x, int y) {
    struct bps_event_emu ev;
    memset(&ev, 0, sizeof(ev));
    ev.domain = DOMAIN_SCREEN;
    ev.screen_ev.type = type;
    ev.screen_ev.pos[0] = x;
    ev.screen_ev.pos[1] = y;
    queue_push(&ev);
}

static void queue_screen_key(int down, int sym, int scan) {
    struct bps_event_emu ev;
    memset(&ev, 0, sizeof(ev));
    ev.domain = DOMAIN_SCREEN;
    ev.screen_ev.type = SCREEN_EVENT_KEYBOARD;
    ev.screen_ev.key_flags = down ? 0x00000001 : 0x00000000;
    ev.screen_ev.key_sym = sym;
    ev.screen_ev.key_cap = sym;
    ev.screen_ev.key_scan = scan;
    queue_push(&ev);
}

static void load_script_once(void) {
    if (g_script_loaded) return;
    g_script_loaded = 1;
    const char *env = getenv("BB10_EMU_SCRIPT");
    if (!env || !*env) return;

    char *copy = strdup(env);
    if (!copy) return;
    char *saveptr = NULL;
    for (char *tok = strtok_r(copy, ";", &saveptr);
         tok != NULL && g_script_count < MAX_SCRIPT;
         tok = strtok_r(NULL, ";", &saveptr)) {
        unsigned int frm = 0;
        char rest[320] = {0};
        if (sscanf(tok, "frame:%u:%319[^\n]", &frm, rest) != 2) continue;

        script_action_t *a = &g_script[g_script_count];
        memset(a, 0, sizeof(*a));
        a->frame = frm;

        if (strncmp(rest, "screenshot:", 11) == 0) {
            a->kind = 1;
            snprintf(a->path, sizeof(a->path), "%s", rest + 11);
            g_script_count++;
        } else if (sscanf(rest, "touch_down:%d:%d", &a->x, &a->y) == 2) {
            a->kind = 2;
            g_script_count++;
        } else if (sscanf(rest, "touch_move:%d:%d", &a->x, &a->y) == 2) {
            a->kind = 3;
            g_script_count++;
        } else if (sscanf(rest, "touch_up:%d:%d", &a->x, &a->y) == 2) {
            a->kind = 4;
            g_script_count++;
        } else if (strncmp(rest, "key:", 4) == 0 && rest[4] != '\0') {
            a->kind = 5;
            a->key_sym = (unsigned char)rest[4];
            g_script_count++;
        }
    }
    free(copy);
}

static void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xff);
    p[1] = (uint8_t)((v >> 16) & 0xff);
    p[2] = (uint8_t)((v >> 8) & 0xff);
    p[3] = (uint8_t)(v & 0xff);
}

static int write_png_chunk(FILE *fp, const char tag[4], const uint8_t *data, uint32_t len) {
    uint8_t len_be[4];
    write_be32(len_be, len);
    if (fwrite(len_be, 1, 4, fp) != 4) return -1;
    if (fwrite(tag, 1, 4, fp) != 4) return -1;
    if (len > 0 && fwrite(data, 1, len, fp) != len) return -1;

    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, (const Bytef *)tag, 4);
    if (len > 0) crc = crc32(crc, (const Bytef *)data, len);
    uint8_t crc_be[4];
    write_be32(crc_be, (uint32_t)crc);
    if (fwrite(crc_be, 1, 4, fp) != 4) return -1;
    return 0;
}

static void capture_png_screenshot(const char *path, int w, int h) {
    if (!path || w <= 0 || h <= 0) return;
    size_t rgba_sz = (size_t)w * (size_t)h * 4;
    uint8_t *rgba = (uint8_t *)malloc(rgba_sz);
    size_t raw_sz = (size_t)h * (1 + (size_t)w * 4);
    uint8_t *raw = (uint8_t *)malloc(raw_sz);
    if (!rgba || !raw) {
        free(rgba);
        free(raw);
        return;
    }

    glFinish();
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);

    /* Flip bottom-up OpenGL framebuffer into top-down PNG scanlines */
    size_t row_bytes = (size_t)w * 4;
    for (int y = 0; y < h; y++) {
        uint8_t *dst = raw + (size_t)y * (1 + row_bytes);
        const uint8_t *src = rgba + (size_t)(h - 1 - y) * row_bytes;
        dst[0] = 0;
        memcpy(dst + 1, src, row_bytes);
    }
    free(rgba);

    uLongf comp_bound = compressBound((uLong)raw_sz);
    uint8_t *comp = (uint8_t *)malloc(comp_bound);
    if (!comp) {
        free(raw);
        return;
    }
    if (compress2(comp, &comp_bound, raw, (uLong)raw_sz, 6) != Z_OK) {
        free(comp);
        free(raw);
        return;
    }
    free(raw);

    FILE *fp = fopen(path, "wb");
    if (fp) {
        static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
        uint8_t ihdr[13];
        write_be32(ihdr + 0, (uint32_t)w);
        write_be32(ihdr + 4, (uint32_t)h);
        ihdr[8] = 8;
        ihdr[9] = 6; /* RGBA */
        ihdr[10] = 0;
        ihdr[11] = 0;
        ihdr[12] = 0;

        fwrite(sig, 1, 8, fp);
        write_png_chunk(fp, "IHDR", ihdr, sizeof(ihdr));
        write_png_chunk(fp, "IDAT", comp, (uint32_t)comp_bound);
        write_png_chunk(fp, "IEND", NULL, 0);
        fclose(fp);
        fprintf(stderr, "[Emu] Saved screenshot: %s (%dx%d)\n", path, w, h);
    }
    free(comp);
}

EGLBoolean bb10_emu_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    load_script_once();
    for (size_t i = 0; i < g_script_count; i++) {
        if (!g_script[i].executed && g_script[i].frame == g_frame_count && g_script[i].kind == 1) {
            g_script[i].executed = 1;
            capture_png_screenshot(g_script[i].path, g_win_w, g_win_h);
        }
    }

    EGLBoolean ok = eglSwapBuffers(dpy, surface);
    g_frame_count++;

    for (size_t i = 0; i < g_script_count; i++) {
        if (!g_script[i].executed && g_script[i].frame == g_frame_count && g_script[i].kind != 1) {
            g_script[i].executed = 1;
            switch (g_script[i].kind) {
            case 2:
                queue_screen_touch(SCREEN_EVENT_MTOUCH_TOUCH, g_script[i].x, g_script[i].y);
                break;
            case 3:
                queue_screen_touch(SCREEN_EVENT_MTOUCH_MOVE, g_script[i].x, g_script[i].y);
                break;
            case 4:
                queue_screen_touch(SCREEN_EVENT_MTOUCH_RELEASE, g_script[i].x, g_script[i].y);
                break;
            case 5:
                queue_screen_key(1, g_script[i].key_sym, g_script[i].key_sym);
                queue_screen_key(0, g_script[i].key_sym, g_script[i].key_sym);
                break;
            default:
                break;
            }
        }
    }
    return ok;
}

static void pump_x11_events(int timeout_ms) {
    if (!g_dpy) return;
    if (XPending(g_dpy) == 0 && timeout_ms > 0) {
        int fd = ConnectionNumber(g_dpy);
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        select(fd + 1, &rfds, NULL, NULL, &tv);
    }

    while (XPending(g_dpy) > 0) {
        XEvent xev;
        XNextEvent(g_dpy, &xev);
        if (xev.type == ClientMessage && (Atom)xev.xclient.data.l[0] == g_wm_delete) {
            struct bps_event_emu ev;
            memset(&ev, 0, sizeof(ev));
            ev.domain = DOMAIN_NAVIGATOR;
            ev.code = NAVIGATOR_EXIT;
            queue_push(&ev);
        } else if (xev.type == ButtonPress && xev.xbutton.button == Button1) {
            g_mouse_down = 1;
            queue_screen_touch(SCREEN_EVENT_MTOUCH_TOUCH, xev.xbutton.x, xev.xbutton.y);
        } else if (xev.type == MotionNotify && g_mouse_down) {
            queue_screen_touch(SCREEN_EVENT_MTOUCH_MOVE, xev.xmotion.x, xev.xmotion.y);
        } else if (xev.type == ButtonRelease && xev.xbutton.button == Button1) {
            g_mouse_down = 0;
            queue_screen_touch(SCREEN_EVENT_MTOUCH_RELEASE, xev.xbutton.x, xev.xbutton.y);
        } else if (xev.type == KeyPress || xev.type == KeyRelease) {
            KeySym ks = NoSymbol;
            char ch[8] = {0};
            int n = XLookupString(&xev.xkey, ch, sizeof(ch) - 1, &ks, NULL);
            int sym = (n > 0) ? (unsigned char)ch[0] : (int)ks;
            queue_screen_key(xev.type == KeyPress, sym, (int)xev.xkey.keycode);
        }
    }
}

int bps_initialize(void) {
    const char *sz_env = getenv("BB10_EMU_SIZE");
    if (sz_env && *sz_env) {
        int s = atoi(sz_env);
        if (s >= 240 && s <= 1440) {
            g_win_w = s;
            g_win_h = s;
        }
    }
    return BPS_SUCCESS;
}

void bps_shutdown(void) {
    /* Cleanup handled by screen_destroy_* */
}

int bps_get_event(bps_event_t **event, int timeout_ms) {
    if (!event) return BPS_FAILURE;
    if (queue_pop(&g_current_ev)) {
        *event = &g_current_ev;
        return BPS_SUCCESS;
    }
    pump_x11_events(timeout_ms);
    if (queue_pop(&g_current_ev)) {
        *event = &g_current_ev;
        return BPS_SUCCESS;
    }
    *event = NULL;
    return BPS_SUCCESS;
}

int bps_event_get_domain(bps_event_t *event) {
    return event ? event->domain : 0;
}

unsigned int bps_event_get_code(bps_event_t *event) {
    return event ? event->code : 0;
}

int navigator_get_domain(void) {
    return DOMAIN_NAVIGATOR;
}

int navigator_request_events(int flags) {
    (void)flags;
    const char *invoke_uri = getenv("BB10_EMU_INVOKE_URI");
    if (invoke_uri && invoke_uri[0]) {
        struct bps_event_emu ev;
        memset(&ev, 0, sizeof(ev));
        ev.domain = DOMAIN_NAVIGATOR;
        ev.code = NAVIGATOR_INVOKE_TARGET;
        snprintf(ev.invoke.target, sizeof(ev.invoke.target), "net.vndns.bb10android7.launch");
        snprintf(ev.invoke.action, sizeof(ev.invoke.action), "bb.action.OPEN");
        snprintf(ev.invoke.type, sizeof(ev.invoke.type), "*");
        snprintf(ev.invoke.uri, sizeof(ev.invoke.uri), "%s", invoke_uri);
        queue_push(&ev);
    }
    return BPS_SUCCESS;
}

void bps_free(void *ptr) {
    free(ptr);
}

int navigator_add_uri(const char *icon_path,
                      const char *icon_label,
                      const char *default_category,
                      const char *url,
                      char **err) {
    if (err) *err = NULL;
    if (!icon_path || !icon_label || !default_category || !url) {
        if (err) {
            *err = strdup("navigator_add_uri: NULL argument");
        }
        return BPS_FAILURE;
    }
    fprintf(stderr, "[Emu/Navigator] navigator_add_uri(icon='%s', label='%s', cat='%s', url='%s') -> OK\n",
            icon_path, icon_label, default_category, url);
    return BPS_SUCCESS;
}

const navigator_invoke_invocation_t *navigator_invoke_event_get_invocation(bps_event_t *event) {
    if (!event || event->domain != DOMAIN_NAVIGATOR || event->code != NAVIGATOR_INVOKE_TARGET) {
        return NULL;
    }
    return &event->invoke;
}

const char *navigator_invoke_invocation_get_action(const navigator_invoke_invocation_t *invocation) {
    return invocation ? invocation->action : NULL;
}

const char *navigator_invoke_invocation_get_uri(const navigator_invoke_invocation_t *invocation) {
    return invocation ? invocation->uri : NULL;
}

const char *navigator_invoke_invocation_get_target(const navigator_invoke_invocation_t *invocation) {
    return invocation ? invocation->target : NULL;
}

const char *navigator_invoke_invocation_get_type(const navigator_invoke_invocation_t *invocation) {
    return invocation ? invocation->type : NULL;
}

int screen_get_domain(void) {
    return DOMAIN_SCREEN;
}

screen_event_t screen_event_get_event(bps_event_t *event) {
    return event ? &event->screen_ev : NULL;
}

int screen_create_context(screen_context_t *pctx, int flags) {
    (void)flags;
    if (!pctx) return -1;
    g_dpy = XOpenDisplay(NULL);
    if (!g_dpy) {
        fprintf(stderr, "[Emu] FATAL: XOpenDisplay failed (DISPLAY=%s)\n",
                getenv("DISPLAY") ? getenv("DISPLAY") : "(null)");
        return -1;
    }
    *pctx = (screen_context_t)calloc(1, sizeof(struct screen_context_emu));
    return *pctx ? 0 : -1;
}

int screen_destroy_context(screen_context_t ctx) {
    free(ctx);
    if (g_dpy) {
        XCloseDisplay(g_dpy);
        g_dpy = NULL;
    }
    return 0;
}

int screen_create_window(screen_window_t *pwin, screen_context_t ctx) {
    (void)ctx;
    if (!pwin || !g_dpy) return -1;
    int scr = DefaultScreen(g_dpy);
    Window root = RootWindow(g_dpy, scr);
    g_win = XCreateSimpleWindow(g_dpy, root, 0, 0,
                                (unsigned int)g_win_w, (unsigned int)g_win_h, 0,
                                BlackPixel(g_dpy, scr), BlackPixel(g_dpy, scr));
    XStoreName(g_dpy, g_win, "BlackBerry Passport BB10 Emulator (bb10-android7)");
    XSizeHints *hints = XAllocSizeHints();
    if (hints) {
        hints->flags = PMinSize | PMaxSize;
        hints->min_width = hints->max_width = g_win_w;
        hints->min_height = hints->max_height = g_win_h;
        XSetWMNormalHints(g_dpy, g_win, hints);
        XFree(hints);
    }
    XSelectInput(g_dpy, g_win,
                 ExposureMask | KeyPressMask | KeyReleaseMask |
                 ButtonPressMask | ButtonReleaseMask | PointerMotionMask);
    g_wm_delete = XInternAtom(g_dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(g_dpy, g_win, &g_wm_delete, 1);
    XMapWindow(g_dpy, g_win);
    XSync(g_dpy, False);

    *pwin = (screen_window_t)(uintptr_t)g_win;
    return 0;
}

int screen_destroy_window(screen_window_t win) {
    (void)win;
    if (g_dpy && g_win) {
        XDestroyWindow(g_dpy, g_win);
        g_win = 0;
    }
    return 0;
}

int screen_set_window_property_iv(screen_window_t win, int pname, const int *param) {
    (void)win;
    (void)pname;
    (void)param;
    return 0;
}

int screen_get_window_property_iv(screen_window_t win, int pname, int *param) {
    (void)win;
    if (!param) return -1;
    if (pname == SCREEN_PROPERTY_SIZE) {
        param[0] = g_win_w;
        param[1] = g_win_h;
        return 0;
    }
    return -1;
}

int screen_create_window_buffers(screen_window_t win, int count) {
    (void)win;
    (void)count;
    return 0;
}

int screen_request_events(screen_context_t ctx) {
    (void)ctx;
    return BPS_SUCCESS;
}

int screen_stop_events(screen_context_t ctx) {
    (void)ctx;
    return 0;
}

int screen_get_event_property_iv(screen_event_t ev, int pname, int *param) {
    if (!ev || !param) return -1;
    switch (pname) {
    case SCREEN_PROPERTY_TYPE:
        *param = ev->type;
        return 0;
    case SCREEN_PROPERTY_SOURCE_POSITION:
        param[0] = ev->pos[0];
        param[1] = ev->pos[1];
        return 0;
    case SCREEN_PROPERTY_KEY_FLAGS:
        *param = ev->key_flags;
        return 0;
    case SCREEN_PROPERTY_KEY_SYM:
        *param = ev->key_sym;
        return 0;
    case SCREEN_PROPERTY_KEY_CAP:
        *param = ev->key_cap;
        return 0;
    case SCREEN_PROPERTY_KEY_SCAN:
        *param = ev->key_scan;
        return 0;
    default:
        return -1;
    }
}
