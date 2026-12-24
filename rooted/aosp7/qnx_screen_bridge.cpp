// qnx_screen_bridge.cpp - Live QNX Screen window, EGL/Skia GPU & framebuffer, and input bridge for AOSP 7.1.2 on BB10
#include <screen/screen.h>
#include <bps/notification.h>
#include <bps/navigator_invoke.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

#include <GrContext.h>
#include <gl/GrGLInterface.h>
#include <gl/GrGLAssembleInterface.h>
#include <SkSurface.h>
#include <SkCanvas.h>
#include "hwui/Canvas.h"

void bb10_video_start();
void bb10_video_stop(JNIEnv*);
bool bb10_video_draw(JNIEnv*, GrContext*, SkCanvas*, jobject, const SkRect&, const SkPaint*);

#ifdef __cplusplus
extern "C" {
#endif

// Simple struct wrapped as jlong handle
struct QnxScreenWindowHandle {
    screen_context_t ctx;
    screen_window_t win;
    screen_event_t ev;
    int keypad_id;
    screen_device_t keypad_device;
    int width;
    int height;
    int buf_count;
    int context_flags;
    int swap_rb;
    int adopted;
    int gpu_enabled;
    EGLDisplay egl_dpy;
    EGLSurface egl_surf;
    EGLContext egl_ctx;
    GrContext* gr_ctx;
    SkSurface* sk_surface;
    android::Canvas* hwui_canvas;
};

static void destroy_egl_skia_gpu(QnxScreenWindowHandle* h) {
    if (!h) return;
    if (h->hwui_canvas) {
        delete h->hwui_canvas;
        h->hwui_canvas = nullptr;
    }
    if (h->sk_surface) {
        h->sk_surface->unref();
        h->sk_surface = nullptr;
    }
    if (h->gr_ctx) {
        h->gr_ctx->unref();
        h->gr_ctx = nullptr;
    }
    if (h->egl_dpy != EGL_NO_DISPLAY) {
        eglMakeCurrent(h->egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (h->egl_surf != EGL_NO_SURFACE) {
            eglDestroySurface(h->egl_dpy, h->egl_surf);
            h->egl_surf = EGL_NO_SURFACE;
        }
        if (h->egl_ctx != EGL_NO_CONTEXT) {
            eglDestroyContext(h->egl_dpy, h->egl_ctx);
            h->egl_ctx = EGL_NO_CONTEXT;
        }
        eglTerminate(h->egl_dpy);
        h->egl_dpy = EGL_NO_DISPLAY;
    }
    h->gpu_enabled = 0;
}

struct QnxGlProcHandles {
    void* gles;
    void* egl;
};

static GrGLFuncPtr qnx_get_gl_proc(void* ctx, const char name[]) {
    if (!name || !*name) return nullptr;
    QnxGlProcHandles* hh = static_cast<QnxGlProcHandles*>(ctx);
    void* p = nullptr;
    if (name[0] == 'e' && name[1] == 'g' && name[2] == 'l') {
        if (hh && hh->egl) p = dlsym(hh->egl, name);
        if (!p) p = reinterpret_cast<void*>(eglGetProcAddress(name));
    } else {
        if (hh && hh->gles) p = dlsym(hh->gles, name);
        if (!p) p = reinterpret_cast<void*>(eglGetProcAddress(name));
    }
    return reinterpret_cast<GrGLFuncPtr>(p);
}

static bool init_egl_skia_gpu(QnxScreenWindowHandle* h) {
    const char* env_gpu = getenv("AOSP7_GPU");
    if (env_gpu && strcmp(env_gpu, "0") == 0) {
        fprintf(stderr, "QnxScreenBridge: AOSP7_GPU=0, using NEON CPU path\n");
        fflush(stderr);
        return false;
    }
    h->egl_dpy = EGL_NO_DISPLAY;
    h->egl_surf = EGL_NO_SURFACE;
    h->egl_ctx = EGL_NO_CONTEXT;

    int usage = SCREEN_USAGE_OPENGL_ES2 | SCREEN_USAGE_NATIVE;
    if (screen_set_window_property_iv(h->win, SCREEN_PROPERTY_USAGE, &usage) != 0) {
        usage = SCREEN_USAGE_OPENGL_ES2;
        if (screen_set_window_property_iv(h->win, SCREEN_PROPERTY_USAGE, &usage) != 0) {
            fprintf(stderr, "QnxScreenBridge: GPU init failed at SCREEN_PROPERTY_USAGE errno=%d, falling back to NEON CPU\n", errno);
            fflush(stderr);
            return false;
        }
    }
    int swap_iv = 1;
    screen_set_window_property_iv(h->win, SCREEN_PROPERTY_SWAP_INTERVAL, &swap_iv);

    if (screen_create_window_buffers(h->win, 2) != 0) {
        fprintf(stderr, "QnxScreenBridge: GPU init failed at screen_create_window_buffers(2) errno=%d, falling back to NEON CPU\n", errno);
        fflush(stderr);
        return false;
    }

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min)) {
        fprintf(stderr, "QnxScreenBridge: GPU init failed at eglInitialize err=0x%x, falling back to NEON CPU\n", eglGetError());
        fflush(stderr);
        screen_destroy_window_buffers(h->win);
        return false;
    }
    h->egl_dpy = dpy;
    eglBindAPI(EGL_OPENGL_ES_API);

    static const EGLint cfgAttrStencil[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_STENCIL_SIZE, 8,
        EGL_NONE
    };
    static const EGLint cfgAttrNoStencil[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = nullptr;
    EGLint numCfg = 0;
    if (!eglChooseConfig(dpy, cfgAttrStencil, &cfg, 1, &numCfg) || numCfg < 1) {
        if (!eglChooseConfig(dpy, cfgAttrNoStencil, &cfg, 1, &numCfg) || numCfg < 1) {
            fprintf(stderr, "QnxScreenBridge: GPU init failed at eglChooseConfig err=0x%x, falling back to NEON CPU\n", eglGetError());
            fflush(stderr);
            destroy_egl_skia_gpu(h);
            screen_destroy_window_buffers(h->win);
            return false;
        }
    }

    EGLSurface surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)h->win, nullptr);
    if (surf == EGL_NO_SURFACE) {
        fprintf(stderr, "QnxScreenBridge: GPU init failed at eglCreateWindowSurface err=0x%x, falling back to NEON CPU\n", eglGetError());
        fflush(stderr);
        destroy_egl_skia_gpu(h);
        screen_destroy_window_buffers(h->win);
        return false;
    }
    h->egl_surf = surf;

    static const EGLint ctxAttr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxAttr);
    if (ctx == EGL_NO_CONTEXT) {
        fprintf(stderr, "QnxScreenBridge: GPU init failed at eglCreateContext err=0x%x, falling back to NEON CPU\n", eglGetError());
        fflush(stderr);
        destroy_egl_skia_gpu(h);
        screen_destroy_window_buffers(h->win);
        return false;
    }
    h->egl_ctx = ctx;

    if (!eglMakeCurrent(dpy, surf, surf, ctx)) {
        fprintf(stderr, "QnxScreenBridge: GPU init failed at eglMakeCurrent err=0x%x, falling back to NEON CPU\n", eglGetError());
        fflush(stderr);
        destroy_egl_skia_gpu(h);
        screen_destroy_window_buffers(h->win);
        return false;
    }
    eglSwapInterval(dpy, 1);

    const GLubyte* vendor = glGetString(GL_VENDOR);
    const GLubyte* renderer = glGetString(GL_RENDERER);
    const GLubyte* version = glGetString(GL_VERSION);

    static QnxGlProcHandles s_glh = { nullptr, nullptr };
    if (!s_glh.gles) {
        s_glh.gles = dlopen("libGLESv2.so.1", RTLD_LAZY | RTLD_NOLOAD);
        if (!s_glh.gles) s_glh.gles = dlopen("/usr/lib/libGLESv2.so.1", RTLD_LAZY);
    }
    if (!s_glh.egl) {
        s_glh.egl = dlopen("libEGL.so.1", RTLD_LAZY | RTLD_NOLOAD);
        if (!s_glh.egl) s_glh.egl = dlopen("/usr/lib/libEGL.so.1", RTLD_LAZY);
    }

    const GrGLInterface* glIface = nullptr;
    GrContext* grCtx = nullptr;
    SkSurface* surfSk = nullptr;
    android::Canvas* hwCanvas = nullptr;
    EGLint stencilBits = 0;
    eglGetConfigAttrib(dpy, cfg, EGL_STENCIL_SIZE, &stencilBits);

    try {
        glIface = GrGLAssembleInterface(&s_glh, qnx_get_gl_proc);
        if (!glIface || !glIface->validate()) {
            fprintf(stderr, "QnxScreenBridge: GPU init failed at GrGLAssembleInterface/validate (iface=%p ver=%s), falling back to NEON CPU\n",
                    (const void*)glIface, version ? (const char*)version : "?");
            fflush(stderr);
            if (glIface) glIface->unref();
            destroy_egl_skia_gpu(h);
            screen_destroy_window_buffers(h->win);
            return false;
        }
        grCtx = GrContext::Create(kOpenGL_GrBackend, (GrBackendContext)glIface);
        glIface->unref();
        glIface = nullptr;
        if (!grCtx) {
            fprintf(stderr, "QnxScreenBridge: GPU init failed at GrContext::Create, falling back to NEON CPU\n");
            fflush(stderr);
            destroy_egl_skia_gpu(h);
            screen_destroy_window_buffers(h->win);
            return false;
        }
        h->gr_ctx = grCtx;
        grCtx->resetContext();
        grCtx->setResourceCacheLimits(256, 32 * 1024 * 1024);

        GrBackendRenderTargetDesc desc;
        desc.fWidth = h->width;
        desc.fHeight = h->height;
        desc.fConfig = kRGBA_8888_GrPixelConfig;
        desc.fOrigin = kBottomLeft_GrSurfaceOrigin;
        desc.fSampleCnt = 0;
        desc.fStencilBits = stencilBits;
        desc.fRenderTargetHandle = 0;

        surfSk = SkSurface::NewFromBackendRenderTarget(grCtx, desc, nullptr);
        if (!surfSk || !surfSk->getCanvas()) {
            fprintf(stderr, "QnxScreenBridge: GPU init failed at SkSurface::NewFromBackendRenderTarget, falling back to NEON CPU\n");
            fflush(stderr);
            if (surfSk) surfSk->unref();
            destroy_egl_skia_gpu(h);
            screen_destroy_window_buffers(h->win);
            return false;
        }
        h->sk_surface = surfSk;

        hwCanvas = android::Canvas::create_canvas(surfSk->getCanvas());
        if (!hwCanvas) {
            fprintf(stderr, "QnxScreenBridge: GPU init failed at Canvas::create_canvas, falling back to NEON CPU\n");
            fflush(stderr);
            destroy_egl_skia_gpu(h);
            screen_destroy_window_buffers(h->win);
            return false;
        }
        h->hwui_canvas = hwCanvas;
    } catch (...) {
        fprintf(stderr, "QnxScreenBridge: GPU init caught C++ exception (ver=%s), falling back to NEON CPU\n",
                version ? (const char*)version : "?");
        fflush(stderr);
        if (glIface) glIface->unref();
        destroy_egl_skia_gpu(h);
        screen_destroy_window_buffers(h->win);
        return false;
    }

    h->buf_count = 2;
    h->gpu_enabled = 1;
    fprintf(stderr, "QnxScreenBridge: GPU EGL active vendor=%s renderer=%s version=%s size=%dx%d stencil=%d\n",
            vendor ? (const char*)vendor : "?",
            renderer ? (const char*)renderer : "?",
            version ? (const char*)version : "?",
            h->width, h->height, (int)stencilBits);
    fflush(stderr);
    return true;
}

static int set_win_title(screen_window_t win, const char* title) {
    if (!title || !*title) return 0;
#ifdef SCREEN_PROPERTY_ID_STRING
    return screen_set_window_property_cv(win, SCREEN_PROPERTY_ID_STRING, (int)strlen(title), title);
#else
    (void)win;
    return 0;
#endif
}

JNIEXPORT jboolean JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeGetDisplaySize(JNIEnv* env, jclass, jintArray jout2) {
    if (!jout2 || env->GetArrayLength(jout2) < 2) return JNI_FALSE;
    screen_context_t ctx = nullptr;
    if (screen_create_context(&ctx, SCREEN_APPLICATION_CONTEXT) != 0 || !ctx) {
        return JNI_FALSE;
    }
    int dpy_w = 0, dpy_h = 0;
    int dpy_count = 0;
    if (screen_get_context_property_iv(ctx, SCREEN_PROPERTY_DISPLAY_COUNT, &dpy_count) == 0 && dpy_count > 0) {
        screen_display_t* dpys = (screen_display_t*)calloc((size_t)dpy_count, sizeof(screen_display_t));
        if (dpys) {
            if (screen_get_context_property_pv(ctx, SCREEN_PROPERTY_DISPLAYS, (void**)dpys) == 0 && dpys[0]) {
                int dsize[2] = {0, 0};
                if (screen_get_display_property_iv(dpys[0], SCREEN_PROPERTY_SIZE, dsize) == 0 &&
                    dsize[0] > 0 && dsize[1] > 0) {
                    dpy_w = dsize[0];
                    dpy_h = dsize[1];
                }
            }
            free(dpys);
        }
    }
    screen_destroy_context(ctx);
    if (dpy_w <= 0 || dpy_h <= 0) return JNI_FALSE;
    jint out[2] = { dpy_w, dpy_h };
    env->SetIntArrayRegion(jout2, 0, 2, out);
    return JNI_TRUE;
}

JNIEXPORT jlong JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeCreateWindow(
        JNIEnv* env, jclass /*clazz*/, jint reqWidth, jint reqHeight, jstring jtitle) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)calloc(1, sizeof(QnxScreenWindowHandle));
    if (!h) return 0;
    h->buf_count = 3;
    h->swap_rb = 0;
    h->adopted = 0;

    typedef int (*get_win_fn)(void**, void**);
    get_win_fn gw = (get_win_fn)dlsym(RTLD_DEFAULT, "bb10_apphost_get_window");
    void* actx = nullptr;
    void* awin = nullptr;
    if (gw && gw(&actx, &awin)) {
        h->ctx = (screen_context_t)actx;
        h->win = (screen_window_t)awin;
        h->adopted = 1;
        h->context_flags = SCREEN_APPLICATION_CONTEXT;
        screen_destroy_window_buffers(h->win);
        fprintf(stderr, "QnxScreenBridge: adopted existing manager window\n");
    } else {
        int rc = screen_create_context(&h->ctx, SCREEN_APPLICATION_CONTEXT);
        h->context_flags = SCREEN_APPLICATION_CONTEXT;
        if (rc != 0) {
            int err1 = errno;
            rc = screen_create_context(&h->ctx, SCREEN_WINDOW_MANAGER_CONTEXT);
            h->context_flags = SCREEN_WINDOW_MANAGER_CONTEXT;
            if (rc != 0) {
                fprintf(stderr, "QnxScreenBridge: screen_create_context failed (app=%d wm=%d)\n", err1, errno);
                free(h);
                return 0;
            }
        }
    }

    int dpy_w = 1440;
    int dpy_h = 1440;
    int dpy_count = 0;
    if (screen_get_context_property_iv(h->ctx, SCREEN_PROPERTY_DISPLAY_COUNT, &dpy_count) == 0 && dpy_count > 0) {
        screen_display_t* dpys = (screen_display_t*)calloc((size_t)dpy_count, sizeof(screen_display_t));
        if (dpys) {
            if (screen_get_context_property_pv(h->ctx, SCREEN_PROPERTY_DISPLAYS, (void**)dpys) == 0 && dpys[0]) {
                int dsize[2] = {0, 0};
                if (screen_get_display_property_iv(dpys[0], SCREEN_PROPERTY_SIZE, dsize) == 0 &&
                    dsize[0] > 0 && dsize[1] > 0) {
                    dpy_w = dsize[0];
                    dpy_h = dsize[1];
                }
            }
            free(dpys);
        }
    }

    if (!h->adopted && screen_create_window(&h->win, h->ctx) != 0) {
        fprintf(stderr, "QnxScreenBridge: screen_create_window failed errno=%d\n", errno);
        screen_destroy_context(h->ctx);
        free(h);
        return 0;
    }

    int w = (reqWidth > 0) ? (int)reqWidth : dpy_w;
    int height = (reqHeight > 0) ? (int)reqHeight : dpy_h;

    int format = SCREEN_FORMAT_RGBA8888;
    screen_set_window_property_iv(h->win, SCREEN_PROPERTY_FORMAT, &format);

    int size[2] = { w, height };
    screen_set_window_property_iv(h->win, SCREEN_PROPERTY_BUFFER_SIZE, size);
    screen_set_window_property_iv(h->win, SCREEN_PROPERTY_SIZE, size);

    int pos[2] = { (dpy_w - w) / 2, (dpy_h - height) / 2 };
    if (pos[0] < 0) pos[0] = 0;
    if (pos[1] < 0) pos[1] = 0;
    screen_set_window_property_iv(h->win, SCREEN_PROPERTY_POSITION, pos);

    int zorder = 10;
    screen_set_window_property_iv(h->win, SCREEN_PROPERTY_ZORDER, &zorder);
    int vis = 1;
    screen_set_window_property_iv(h->win, SCREEN_PROPERTY_VISIBLE, &vis);

    if (jtitle) {
        const char* title = env->GetStringUTFChars(jtitle, nullptr);
        if (title) {
            set_win_title(h->win, title);
            env->ReleaseStringUTFChars(jtitle, title);
        }
    }

    h->width = w;
    h->height = height;

    if (!init_egl_skia_gpu(h)) {
        int usage = SCREEN_USAGE_WRITE | SCREEN_USAGE_NATIVE;
        if (screen_set_window_property_iv(h->win, SCREEN_PROPERTY_USAGE, &usage) != 0) {
            usage = SCREEN_USAGE_WRITE;
            screen_set_window_property_iv(h->win, SCREEN_PROPERTY_USAGE, &usage);
        }
        int swap_iv = 0;
        screen_set_window_property_iv(h->win, SCREEN_PROPERTY_SWAP_INTERVAL, &swap_iv);

        if (screen_create_window_buffers(h->win, h->buf_count) != 0) {
            fprintf(stderr, "QnxScreenBridge: screen_create_window_buffers(%dx%d) failed errno=%d\n", w, height, errno);
            if (!h->adopted) {
                screen_destroy_window(h->win);
                screen_destroy_context(h->ctx);
            }
            free(h);
            return 0;
        }
    }

    int actual_size[2] = { w, height };
    if (screen_get_window_property_iv(h->win, SCREEN_PROPERTY_BUFFER_SIZE, actual_size) == 0 &&
        actual_size[0] > 0 && actual_size[1] > 0) {
        h->width = actual_size[0];
        h->height = actual_size[1];
    }

    h->keypad_id = -1;
    screen_create_event(&h->ev);
    return (jlong)(uintptr_t)h;
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeGetWidth(JNIEnv*, jclass, jlong handle) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)(uintptr_t)handle;
    return h ? h->width : 0;
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeGetHeight(JNIEnv*, jclass, jlong handle) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)(uintptr_t)handle;
    return h ? h->height : 0;
}

JNIEXPORT void JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeSetSwapRb(JNIEnv*, jclass, jlong handle, jboolean swapRb) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)(uintptr_t)handle;
    if (h) h->swap_rb = swapRb ? 1 : 0;
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativePostArgbPixels(
        JNIEnv* env, jclass, jlong handle, jintArray jpixels, jint srcW, jint srcH) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)(uintptr_t)handle;
    if (!h || !h->win || !jpixels || srcW <= 0 || srcH <= 0) return -EINVAL;

    jsize len = env->GetArrayLength(jpixels);
    if ((jlong)len < (jlong)srcW * (jlong)srcH) return -EINVAL;

    screen_buffer_t bufs[4] = {nullptr, nullptr, nullptr, nullptr};
    if (screen_get_window_property_pv(h->win, SCREEN_PROPERTY_RENDER_BUFFERS, (void**)bufs) != 0 || !bufs[0]) {
        return errno ? -errno : -EIO;
    }

    void* dst_ptr = nullptr;
    int stride = 0;
    if (screen_get_buffer_property_pv(bufs[0], SCREEN_PROPERTY_POINTER, &dst_ptr) != 0 || !dst_ptr) {
        return errno ? -errno : -EFAULT;
    }
    if (screen_get_buffer_property_iv(bufs[0], SCREEN_PROPERTY_STRIDE, &stride) != 0 || stride <= 0) {
        stride = h->width * 4;
    }

    jint* src = (jint*)env->GetPrimitiveArrayCritical(jpixels, nullptr);
    if (!src) return -ENOMEM;

    int copy_w = srcW < h->width ? (int)srcW : h->width;
    int copy_h = srcH < h->height ? (int)srcH : h->height;

    uint8_t* dst_bytes = (uint8_t*)dst_ptr;
    if (!h->swap_rb) {
        for (int y = 0; y < copy_h; ++y) {
            memcpy(dst_bytes + (size_t)y * (size_t)stride,
                   src + (size_t)y * (size_t)srcW,
                   (size_t)copy_w * 4);
        }
    } else {
        for (int y = 0; y < copy_h; ++y) {
            const uint32_t* srow = (const uint32_t*)(src + (size_t)y * (size_t)srcW);
            uint32_t* drow = (uint32_t*)(dst_bytes + (size_t)y * (size_t)stride);
            for (int x = 0; x < copy_w; ++x) {
                uint32_t p = srow[x];
                drow[x] = (p & 0xFF00FF00u) | ((p & 0x00FF0000u) >> 16) | ((p & 0x000000FFu) << 16);
            }
        }
    }

    env->ReleasePrimitiveArrayCritical(jpixels, src, JNI_ABORT);

    int dirty[4] = { 0, 0, copy_w, copy_h };
    if (screen_post_window(h->win, bufs[0], 1, dirty, 0) != 0) {
        return errno ? -errno : -EIO;
    }
    return 0;
}

static inline void copyRgbaToBgraRow(uint32_t* drow, const uint32_t* srow, int count) {
    int x = 0;
#if defined(__ARM_NEON__) || defined(__ARM_NEON)
    const uint8_t* sp = reinterpret_cast<const uint8_t*>(srow);
    uint8_t* dp = reinterpret_cast<uint8_t*>(drow);
    for (; x + 8 <= count; x += 8) {
        asm volatile(
            "vld4.8 {d0, d1, d2, d3}, [%0]!\n\t"
            "vswp d0, d2\n\t"
            "vst4.8 {d0, d1, d2, d3}, [%1]!\n\t"
            : "+r"(sp), "+r"(dp)
            :
            : "d0", "d1", "d2", "d3", "memory"
        );
    }
#endif
    for (; x < count; ++x) {
        uint32_t p = srow[x];
        drow[x] = (p & 0xFF00FF00u) | ((p & 0x00FF0000u) >> 16) | ((p & 0x000000FFu) << 16);
    }
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativePostRgbaBufferRect(
        JNIEnv* env, jclass, jlong handle, jobject jbuf, jint srcW, jint srcH,
        jint rx, jint ry, jint rw, jint rh) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)(uintptr_t)handle;
    if (!h || !h->win || !jbuf || srcW <= 0 || srcH <= 0) return -EINVAL;

    const void* src_ptr = env->GetDirectBufferAddress(jbuf);
    jlong cap = env->GetDirectBufferCapacity(jbuf);
    if (!src_ptr || cap < (jlong)srcW * (jlong)srcH * 4) return -EINVAL;

    screen_buffer_t bufs[4] = {nullptr, nullptr, nullptr, nullptr};
    if (screen_get_window_property_pv(h->win, SCREEN_PROPERTY_RENDER_BUFFERS, (void**)bufs) != 0 || !bufs[0]) {
        return errno ? -errno : -EIO;
    }

    void* dst_ptr = nullptr;
    int stride = 0;
    if (screen_get_buffer_property_pv(bufs[0], SCREEN_PROPERTY_POINTER, &dst_ptr) != 0 || !dst_ptr) {
        return errno ? -errno : -EFAULT;
    }
    if (screen_get_buffer_property_iv(bufs[0], SCREEN_PROPERTY_STRIDE, &stride) != 0 || stride <= 0) {
        stride = h->width * 4;
    }

    int copy_w = srcW < h->width ? (int)srcW : h->width;
    int copy_h = srcH < h->height ? (int)srcH : h->height;

    int x0 = 0, y0 = 0, x1 = copy_w, y1 = copy_h;
    if (rw > 0 && rh > 0) {
        x0 = rx < 0 ? 0 : (int)rx;
        y0 = ry < 0 ? 0 : (int)ry;
        int ex = (int)rx + (int)rw;
        int ey = (int)ry + (int)rh;
        x1 = ex > copy_w ? copy_w : ex;
        y1 = ey > copy_h ? copy_h : ey;
        if (x0 >= x1 || y0 >= y1) {
            x0 = 0; y0 = 0; x1 = copy_w; y1 = copy_h;
        }
    }

    const uint32_t* src = (const uint32_t*)src_ptr;
    uint8_t* dst_bytes = (uint8_t*)dst_ptr;
    if (h->swap_rb) {
        size_t row_bytes = (size_t)copy_w * 4;
        for (int y = 0; y < copy_h; ++y) {
            memcpy(dst_bytes + (size_t)y * (size_t)stride,
                   src + (size_t)y * (size_t)srcW,
                   row_bytes);
        }
    } else {
        // copyPixelsToBuffer() writes Skia RGBA byte order, whereas Passport SCREEN_FORMAT_RGBA8888 expects BGRA.
        // Keep full triple-buffered back-buffer coherent via NEON, while passing dirty rect to screen_post_window.
        for (int y = 0; y < copy_h; ++y) {
            const uint32_t* srow = src + (size_t)y * (size_t)srcW;
            uint32_t* drow = (uint32_t*)(dst_bytes + (size_t)y * (size_t)stride);
            copyRgbaToBgraRow(drow, srow, copy_w);
        }
    }

    int dirty[4] = { x0, y0, x1 - x0, y1 - y0 };
    if (screen_post_window(h->win, bufs[0], 1, dirty, 0) != 0) {
        return errno ? -errno : -EIO;
    }
    return 0;
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativePostRgbaBuffer(
        JNIEnv* env, jclass clazz, jlong handle, jobject jbuf, jint srcW, jint srcH) {
    return Java_org_bb10_aosp7_QnxScreenBridge_nativePostRgbaBufferRect(
            env, clazz, handle, jbuf, srcW, srcH, 0, 0, srcW, srcH);
}

// Polls one Screen event without blocking.
// Returns 1 if an event was written into out5[0..4] = {type, extra1, x, y, code}, 0 if no event, <0 on error.
static jint screen_get_event_decoded(
        JNIEnv* env, jlong handle, jintArray jout5, uint64_t timeout_ns) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)(uintptr_t)handle;
    if (!h || !h->ctx || !h->ev || !jout5) return -EINVAL;
    if (env->GetArrayLength(jout5) < 5) return -EINVAL;

    if (screen_get_event(h->ctx, h->ev, timeout_ns) != 0) {
        return errno ? -errno : -EIO;
    }

    int type = SCREEN_EVENT_NONE;
    if (screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_TYPE, &type) != 0) {
        return 0;
    }
    if (type == SCREEN_EVENT_NONE) {
        return 0;
    }

    jint out[5] = { type, 0, 0, 0, 0 };
    if (type == SCREEN_EVENT_MTOUCH_TOUCH ||
        type == SCREEN_EVENT_MTOUCH_MOVE ||
        type == SCREEN_EVENT_MTOUCH_RELEASE) {
        int pos[2] = {0, 0};
        int touch_id = 0;
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_SOURCE_POSITION, pos);
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_TOUCH_ID, &touch_id);
        int physical[2] = {pos[0], pos[1]};
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_POSITION, physical);
        screen_device_t device = nullptr;
        screen_get_event_property_pv(h->ev, SCREEN_PROPERTY_DEVICE, (void**)&device);
        if (type == SCREEN_EVENT_MTOUCH_TOUCH && h->width == 1440 && h->height == 1440) {
            char name[128] = {};
            if (device) screen_get_device_property_cv(device, SCREEN_PROPERTY_ID_STRING,
                                                      sizeof(name) - 1, name);
            // Windermere's second sensor is named touch_keypad. Its screen
            // coordinates are below the LCD on the stock Passport mapping.
            if (strstr(name, "keypad") || strstr(name, "touch_keyboard") ||
                    physical[1] >= h->height || pos[1] >= h->height) {
                h->keypad_id = touch_id;
                h->keypad_device = device;
            }
        }
        if (h->keypad_id >= 0 && h->keypad_id == touch_id && device == h->keypad_device) {
            out[4] = 1;
            pos[0] = physical[0];
            pos[1] = physical[1];
            if (type == SCREEN_EVENT_MTOUCH_RELEASE) h->keypad_id = -1;
        }
        out[1] = touch_id;
        out[2] = pos[0];
        out[3] = pos[1];
    } else if (type == SCREEN_EVENT_GESTURE || type == SCREEN_EVENT_JOG) {
        int delta[2] = {};
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_DISPLACEMENT, delta);
        out[2] = delta[0];
        out[3] = delta[1];
        if (type == SCREEN_EVENT_GESTURE)
            screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_SYM, &out[4]);
        else if (!out[3])
            screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_JOG_COUNT, &out[3]);
    } else if (type == SCREEN_EVENT_POINTER) {
        int pos[2] = {0, 0};
        int buttons = 0;
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_SOURCE_POSITION, pos);
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_BUTTONS, &buttons);
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_MOUSE_WHEEL, &out[4]);
        out[1] = buttons;
        out[2] = pos[0];
        out[3] = pos[1];
    } else if (type == SCREEN_EVENT_KEYBOARD) {
        int flags = 0, sym = 0, scan = 0, cap = 0, mods = 0, alt_sym = 0;
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_KEY_FLAGS, &flags);
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_KEY_SYM, &sym);
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_KEY_SCAN, &scan);
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_KEY_CAP, &cap);
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_KEY_MODIFIERS, &mods);
#ifdef SCREEN_PROPERTY_KEY_ALTERNATE_SYM
        screen_get_event_property_iv(h->ev, SCREEN_PROPERTY_KEY_ALTERNATE_SYM, &alt_sym);
#endif
        if ((mods & 0x0C0C) != 0 && alt_sym >= 0x20 && alt_sym <= 0x7E &&
            (sym == 0 || (sym >= 'a' && sym <= 'z') || (sym >= 'A' && sym <= 'Z'))) {
            sym = alt_sym;
        } else if (sym == 0 && cap >= 0x20 && cap <= 0x7E) {
            sym = cap;
        }
        out[1] = (flags & 0xFFFF) | ((mods & 0xFFFF) << 16);
        out[2] = scan;
        out[3] = cap;
        out[4] = sym;
    }

    env->SetIntArrayRegion(jout5, 0, 5, out);
    return 1;
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativePollEvent(
        JNIEnv* env, jclass, jlong handle, jintArray jout5) {
    return screen_get_event_decoded(env, handle, jout5, 0ULL);
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeWaitEvent(
        JNIEnv* env, jclass, jlong handle, jintArray jout5, jlong timeoutMs) {
    uint64_t ns = (timeoutMs > 0) ? (uint64_t)timeoutMs * 1000000ULL : 0ULL;
    return screen_get_event_decoded(env, handle, jout5, ns);
}

JNIEXPORT jlong JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeGetGpuCanvasWrapper(JNIEnv*, jclass, jlong handle) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)(uintptr_t)handle;
    return (h && h->gpu_enabled && h->hwui_canvas) ? (jlong)(uintptr_t)h->hwui_canvas : 0;
}

static int ensure_bps_thread_init() {
    static pthread_once_t s_bps_key_once = PTHREAD_ONCE_INIT;
    static pthread_key_t s_bps_key;
    pthread_once(&s_bps_key_once, []() { pthread_key_create(&s_bps_key, nullptr); });
    if (!pthread_getspecific(s_bps_key)) {
        if (bps_initialize() != BPS_SUCCESS) {
            return errno ? -errno : -EIO;
        }
        pthread_setspecific(s_bps_key, (void*)1);
    }
    return 0;
}

static int invoke_open_url(const char* url, const char* target) {
    navigator_invoke_invocation_t* inv = nullptr;
    if (navigator_invoke_invocation_create(&inv) != BPS_SUCCESS || !inv) {
        return errno ? -errno : -EIO;
    }
    int rc = navigator_invoke_invocation_set_action(inv, "bb.action.VIEW");
    if (rc == BPS_SUCCESS) rc = navigator_invoke_invocation_set_uri(inv, url);
    if (rc == BPS_SUCCESS && target && target[0]) {
        rc = navigator_invoke_invocation_set_target(inv, target);
    }
    if (rc == BPS_SUCCESS) rc = navigator_invoke_invocation_send(inv);
    int saved_err = errno;
    navigator_invoke_invocation_destroy(inv);
    if (rc == BPS_SUCCESS) return 0;
    return saved_err ? -saved_err : -EIO;
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeOpenUrl(JNIEnv* env, jclass, jstring jurl) {
    if (!jurl) return -EINVAL;
    const char* raw = env->GetStringUTFChars(jurl, nullptr);
    if (!raw) return -ENOMEM;
    bool is_http = (strncasecmp(raw, "http://", 7) == 0);
    bool is_https = (strncasecmp(raw, "https://", 8) == 0);
    if (!is_http && !is_https) {
        env->ReleaseStringUTFChars(jurl, raw);
        return -EINVAL;
    }
    char host[128] = {};
    const char* hp = raw + (is_https ? 8 : 7);
    size_t hi = 0;
    while (hp[hi] && hp[hi] != '/' && hp[hi] != '?' && hp[hi] != '#' && hi + 1 < sizeof(host)) {
        host[hi] = hp[hi];
        hi++;
    }
    int init_rc = ensure_bps_thread_init();
    if (init_rc != 0) {
        env->ReleaseStringUTFChars(jurl, raw);
        fprintf(stderr, "QnxScreenBridge: openUrl bps_initialize failed rc=%d\n", init_rc);
        fflush(stderr);
        return init_rc;
    }
    const char* target = "io.github.zsavajji.chromeberry";
    int rc = invoke_open_url(raw, target);
    if (rc != 0) {
        target = "default";
        rc = invoke_open_url(raw, nullptr);
    }
    env->ReleaseStringUTFChars(jurl, raw);
    fprintf(stderr, "QnxScreenBridge: openUrl target=%s scheme=%s host=%s rc=%d\n",
            target, is_https ? "https" : "http", host, rc);
    fflush(stderr);
    return rc;
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeHub(JNIEnv* env, jclass, jstring id,
        jstring label, jbyteArray body, jstring uri) {
    if (!id || !label || !uri) return -EINVAL;
    char text[1536] = {};
    if (body) {
        int n = env->GetArrayLength(body);
        if (n < 1 || n > (int)sizeof(text)) return -EINVAL;
        env->GetByteArrayRegion(body, 0, n, reinterpret_cast<jbyte*>(text));
        text[n - 1] = 0;
    }
    int init_rc = ensure_bps_thread_init();
    if (init_rc != 0) {
        fprintf(stderr, "QnxScreenBridge: nativeHub bps_initialize failed rc=%d\n", init_rc);
        fflush(stderr);
        return init_rc;
    }
    notification_message_t* msg = nullptr;
    int rc = notification_message_create(&msg);
    if (rc == BPS_SUCCESS) {
        const char* key = env->GetStringUTFChars(id, nullptr);
        rc = key ? notification_message_set_item_id(msg, key) : -1;
        if (key) env->ReleaseStringUTFChars(id, key);
        if (rc == BPS_SUCCESS && !body) {
            rc = notification_delete(msg);
        } else if (rc == BPS_SUCCESS) {
            const char* title = env->GetStringUTFChars(label, nullptr);
            rc = title ? notification_message_set_title(msg, title) : -1;
            if (title) env->ReleaseStringUTFChars(label, title);
            if (!rc) rc = notification_message_set_subtitle(msg, text);
            if (!rc) rc = notification_message_set_invocation_target(msg, "net.vndns.bb10android7.launch");
            if (!rc) rc = notification_message_set_invocation_action(msg, "bb.action.OPEN");
            if (!rc) {
                const char* dest = env->GetStringUTFChars(uri, nullptr);
                rc = dest ? notification_message_set_invocation_payload_uri(msg, dest) : -1;
                if (dest) env->ReleaseStringUTFChars(uri, dest);
            }
            if (!rc) rc = notification_notify(msg);
        }
        notification_message_destroy(&msg);
    }
    if (rc != BPS_SUCCESS) {
        fprintf(stderr, "QnxScreenBridge: nativeHub failed rc=%d errno=%d (%s)\n",
                rc, errno, strerror(errno));
        fflush(stderr);
        return errno ? -errno : -EIO;
    }
    return 0;
}

JNIEXPORT void JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeEnableVideo(JNIEnv*, jclass) {
    bb10_video_start();
}

JNIEXPORT jboolean JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeDrawVideo(JNIEnv* env, jclass, jlong handle,
        jobject bitmap, jint left, jint top, jint right, jint bottom, jlong paint) {
    auto* h = reinterpret_cast<QnxScreenWindowHandle*>(handle);
    if (!h || !h->gpu_enabled || eglGetCurrentContext() != h->egl_ctx) return JNI_FALSE;
    return bb10_video_draw(env, h->gr_ctx, h->sk_surface->getCanvas(), bitmap,
            SkRect::MakeLTRB(left, top, right, bottom), reinterpret_cast<const SkPaint*>(paint));
}

JNIEXPORT jint JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeGpuSwap(JNIEnv*, jclass, jlong handle) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)(uintptr_t)handle;
    if (!h || !h->gpu_enabled || h->egl_dpy == EGL_NO_DISPLAY || h->egl_surf == EGL_NO_SURFACE || !h->sk_surface || !h->gr_ctx) {
        return -EINVAL;
    }
    if (eglGetCurrentContext() != h->egl_ctx) {
        if (!eglMakeCurrent(h->egl_dpy, h->egl_surf, h->egl_surf, h->egl_ctx)) {
            return -EIO;
        }
    }
    try {
        h->sk_surface->getCanvas()->flush();
        h->gr_ctx->flush();
    } catch (...) {
        fprintf(stderr, "QnxScreenBridge: flush caught C++ exception\n");
        fflush(stderr);
        return -EIO;
    }
    EGLBoolean ok = eglSwapBuffers(h->egl_dpy, h->egl_surf);
    if (!ok) {
        static int s_swap_err_logged = 0;
        if (!s_swap_err_logged) {
            s_swap_err_logged = 1;
            fprintf(stderr, "QnxScreenBridge: eglSwapBuffers failed err=0x%x\n", eglGetError());
            fflush(stderr);
        }
        return -EIO;
    }
    return 0;
}

JNIEXPORT void JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeDestroyWindow(JNIEnv* env, jclass, jlong handle) {
    QnxScreenWindowHandle* h = (QnxScreenWindowHandle*)(uintptr_t)handle;
    if (!h) return;
    bb10_video_stop(env);
    destroy_egl_skia_gpu(h);
    if (h->ev) screen_destroy_event(h->ev);
    if (!h->adopted) {
        if (h->win) screen_destroy_window(h->win);
        if (h->ctx) screen_destroy_context(h->ctx);
    }
    free(h);
}

JNIEXPORT void JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeSetVirtualKeyboardVisible(JNIEnv*, jclass, jboolean show) {
    typedef int (*bps_init_fn)(void);
    typedef void (*vkb_fn)(void);
    static int s_inited = 0;
    static vkb_fn s_show = nullptr;
    static vkb_fn s_hide = nullptr;
    if (!s_inited) {
        s_inited = 1;
        void* h = dlopen("libbps.so.3", RTLD_LAZY);
        if (!h) h = dlopen("libbps.so", RTLD_LAZY);
        if (h) {
            bps_init_fn p_init = (bps_init_fn)dlsym(h, "bps_initialize");
            s_show = (vkb_fn)dlsym(h, "virtualkeyboard_show");
            s_hide = (vkb_fn)dlsym(h, "virtualkeyboard_hide");
            if (p_init) p_init();
        }
    }
    if (show && s_show) {
        s_show();
    } else if (!show && s_hide) {
        s_hide();
    }
}

JNIEXPORT void JNICALL
Java_org_bb10_aosp7_QnxScreenBridge_nativeFastExit(JNIEnv*, jclass, jint code) {
    fflush(stdout);
    fflush(stderr);
    _exit((int)code);
}

#ifdef __cplusplus
}
#endif
