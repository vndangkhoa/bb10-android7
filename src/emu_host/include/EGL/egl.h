#ifndef BB10_EMU_EGL_WRAP_H
#define BB10_EMU_EGL_WRAP_H

#include_next <EGL/egl.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

EGLBoolean bb10_emu_eglSwapBuffers(EGLDisplay dpy, EGLSurface surface);

static inline EGLSurface bb10_emu_eglCreateWindowSurface(EGLDisplay dpy,
                                                         EGLConfig cfg,
                                                         void *win,
                                                         const EGLint *attribs) {
    return eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)(uintptr_t)win, attribs);
}

#define eglCreateWindowSurface(dpy, cfg, win, attribs) \
    bb10_emu_eglCreateWindowSurface((dpy), (cfg), (void *)(win), (attribs))

#define eglSwapBuffers(dpy, surf) \
    bb10_emu_eglSwapBuffers((dpy), (surf))

#ifdef __cplusplus
}
#endif

#endif /* BB10_EMU_EGL_WRAP_H */
