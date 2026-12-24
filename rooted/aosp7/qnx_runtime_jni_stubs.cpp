#include <errno.h>
#include <jni.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string>
#include <sys/types.h>
#include <nativehelper/JNIHelp.h>
#include <utils/RefBase.h>
#include "SkMatrix.h"
#include "SkBitmap.h"
#include "hwui/Canvas.h"

// Deferred JNI registration stubs for remaining M5 / M6 subsystems (camera, audio, sensors, GL1, GPU HWUI layers).
int register_android_graphics_BitmapRegionDecoder(JNIEnv*) { return 0; }
int register_android_graphics_Camera(JNIEnv*) { return 0; }
int register_android_graphics_Movie(JNIEnv*) { return 0; }
int register_android_graphics_YuvImage(JNIEnv*) { return 0; }

// AOSP EGL stack is not ported to QNX. Register zero-return EGLImpl natives so
// apps probing EGL (e.g. Aurora device fingerprint) fail cleanly with no
// display/configs instead of dying on an unresolved _nativeClassInit.
// shortcut: no real EGL1 contexts, upgrade when a public EGL1 consumer needs them.
static jboolean gles_stub_bool(JNIEnv*, jobject, ...) { return JNI_FALSE; }
static jlong gles_stub_long(JNIEnv*, jobject, ...) { return 0; }
static jint gles_stub_int(JNIEnv*, jclass, ...) { return 0; }
static jstring gles_stub_string(JNIEnv*, jobject, ...) { return nullptr; }
static void gles_stub_void(JNIEnv*, jobject, ...) {}
static void gles_stub_classinit(JNIEnv*, jclass) {}
#define GLES_STUB_DISPLAY "Ljavax/microedition/khronos/egl/EGLDisplay;"
#define GLES_STUB_CONTEXT "Ljavax/microedition/khronos/egl/EGLContext;"
#define GLES_STUB_CONFIG "Ljavax/microedition/khronos/egl/EGLConfig;"
#define GLES_STUB_SURFACE "Ljavax/microedition/khronos/egl/EGLSurface;"
#define GLES_STUB_OBJECT "Ljava/lang/Object;"
#define GLES_STUB_STRING "Ljava/lang/String;"
static const JNINativeMethod gEGLImplStubMethods[] = {
    {"_nativeClassInit", "()V", (void*)gles_stub_classinit},
    {"eglWaitGL", "()Z", (void*)gles_stub_bool},
    {"eglInitialize", "(" GLES_STUB_DISPLAY "[I)Z", (void*)gles_stub_bool},
    {"eglQueryContext", "(" GLES_STUB_DISPLAY GLES_STUB_CONTEXT "I[I)Z", (void*)gles_stub_bool},
    {"eglQuerySurface", "(" GLES_STUB_DISPLAY GLES_STUB_SURFACE "I[I)Z", (void*)gles_stub_bool},
    {"eglReleaseThread", "()Z", (void*)gles_stub_bool},
    {"getInitCount", "(" GLES_STUB_DISPLAY ")I", (void*)gles_stub_int},
    {"eglChooseConfig", "(" GLES_STUB_DISPLAY "[I[" GLES_STUB_CONFIG "I[I)Z", (void*)gles_stub_bool},
    {"_eglCreateContext", "(" GLES_STUB_DISPLAY GLES_STUB_CONFIG GLES_STUB_CONTEXT "[I)J", (void*)gles_stub_long},
    {"eglGetConfigs", "(" GLES_STUB_DISPLAY "[" GLES_STUB_CONFIG "I[I)Z", (void*)gles_stub_bool},
    {"eglTerminate", "(" GLES_STUB_DISPLAY ")Z", (void*)gles_stub_bool},
    {"eglCopyBuffers", "(" GLES_STUB_DISPLAY GLES_STUB_SURFACE GLES_STUB_OBJECT ")Z", (void*)gles_stub_bool},
    {"eglWaitNative", "(I" GLES_STUB_OBJECT ")Z", (void*)gles_stub_bool},
    {"eglGetError", "()I", (void*)gles_stub_int},
    {"eglGetConfigAttrib", "(" GLES_STUB_DISPLAY GLES_STUB_CONFIG "I[I)Z", (void*)gles_stub_bool},
    {"_eglGetDisplay", "(" GLES_STUB_OBJECT ")J", (void*)gles_stub_long},
    {"_eglGetCurrentContext", "()J", (void*)gles_stub_long},
    {"_eglGetCurrentDisplay", "()J", (void*)gles_stub_long},
    {"_eglGetCurrentSurface", "(I)J", (void*)gles_stub_long},
    {"_eglCreatePbufferSurface", "(" GLES_STUB_DISPLAY GLES_STUB_CONFIG "[I)J", (void*)gles_stub_long},
    {"_eglCreatePixmapSurface", "(" GLES_STUB_SURFACE GLES_STUB_DISPLAY GLES_STUB_CONFIG GLES_STUB_OBJECT "[I)V", (void*)gles_stub_void},
    {"_eglCreateWindowSurface", "(" GLES_STUB_DISPLAY GLES_STUB_CONFIG GLES_STUB_OBJECT "[I)J", (void*)gles_stub_long},
    {"_eglCreateWindowSurfaceTexture", "(" GLES_STUB_DISPLAY GLES_STUB_CONFIG GLES_STUB_OBJECT "[I)J", (void*)gles_stub_long},
    {"eglDestroyContext", "(" GLES_STUB_DISPLAY GLES_STUB_CONTEXT ")Z", (void*)gles_stub_bool},
    {"eglDestroySurface", "(" GLES_STUB_DISPLAY GLES_STUB_SURFACE ")Z", (void*)gles_stub_bool},
    {"eglMakeCurrent", "(" GLES_STUB_DISPLAY GLES_STUB_SURFACE GLES_STUB_SURFACE GLES_STUB_CONTEXT ")Z", (void*)gles_stub_bool},
    {"eglQueryString", "(" GLES_STUB_DISPLAY "I)" GLES_STUB_STRING, (void*)gles_stub_string},
    {"eglSwapBuffers", "(" GLES_STUB_DISPLAY GLES_STUB_SURFACE ")Z", (void*)gles_stub_bool},
};
int register_com_google_android_gles_jni_EGLImpl(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "com/google/android/gles_jni/EGLImpl",
                                    gEGLImplStubMethods, NELEM(gEGLImplStubMethods));
}
// GLImpl has ~250 generated gl* natives; only _nativeClassInit is registered so
// EGLContextImpl construction (via EGLImpl) does not die in <clinit>. Individual
// gl* calls still fail with UnsatisfiedLinkError, as before this stub existed.
static const JNINativeMethod gGLImplStubMethods[] = {
    {"_nativeClassInit", "()V", (void*)gles_stub_classinit},
};
int register_com_google_android_gles_jni_GLImpl(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "com/google/android/gles_jni/GLImpl",
                                    gGLImplStubMethods, NELEM(gGLImplStubMethods));
}
int register_android_opengl_jni_EGLExt(JNIEnv*) { return 0; }
int register_android_opengl_jni_GLES10(JNIEnv*) { return 0; }
int register_android_opengl_jni_GLES10Ext(JNIEnv*) { return 0; }
int register_android_opengl_jni_GLES11(JNIEnv*) { return 0; }
int register_android_opengl_jni_GLES11Ext(JNIEnv*) { return 0; }
int register_android_opengl_jni_GLES30(JNIEnv*) { return 0; }
int register_android_opengl_jni_GLES31(JNIEnv*) { return 0; }
int register_android_opengl_jni_GLES31Ext(JNIEnv*) { return 0; }
int register_android_opengl_jni_GLES32(JNIEnv*) { return 0; }

int register_android_hardware_Camera(JNIEnv*) { return 0; }
int register_android_hardware_camera2_CameraMetadata(JNIEnv*) { return 0; }
int register_android_hardware_camera2_legacy_LegacyCameraDevice(JNIEnv*) { return 0; }
int register_android_hardware_camera2_legacy_PerfMeasurement(JNIEnv*) { return 0; }
int register_android_hardware_camera2_DngCreator(JNIEnv*) { return 0; }
int register_android_hardware_Radio(JNIEnv*) { return 0; }
int register_android_hardware_SensorManager(JNIEnv*) { return 0; }
int register_android_hardware_SerialPort(JNIEnv*) { return 0; }
int register_android_hardware_SoundTrigger(JNIEnv*) { return 0; }
int register_android_hardware_UsbDevice(JNIEnv*) { return 0; }
int register_android_hardware_UsbDeviceConnection(JNIEnv*) { return 0; }
int register_android_hardware_UsbRequest(JNIEnv*) { return 0; }
int register_android_hardware_location_ActivityRecognitionHardware(JNIEnv*) { return 0; }
int register_android_hardware_location_ContextHubService(JNIEnv*) { return 0; }

int register_android_media_AudioRecord(JNIEnv*) { return 0; }
int register_android_media_JetPlayer(JNIEnv*) { return 0; }
int register_android_media_ToneGenerator(JNIEnv*) { return 0; }

namespace android {

int register_android_graphics_CanvasProperty(JNIEnv*) { return 0; }
static jlong avd_createAnimatorSet(JNIEnv*, jclass) { return 0; }
static void avd_setVectorDrawableTarget(JNIEnv*, jclass, jlong, jlong) {}
static void avd_addAnimator(JNIEnv*, jclass, jlong, jlong, jlong, jlong, jlong, jint, jint) {}
static jlong avd_createGroupPropertyHolder(JNIEnv*, jclass, jlong, jint, jfloat, jfloat) { return 0; }
static jlong avd_createPathDataPropertyHolder(JNIEnv*, jclass, jlong, jlong, jlong) { return 0; }
static jlong avd_createPathColorPropertyHolder(JNIEnv*, jclass, jlong, jint, jint, jint) { return 0; }
static jlong avd_createPathPropertyHolder(JNIEnv*, jclass, jlong, jint, jfloat, jfloat) { return 0; }
static jlong avd_createRootAlphaPropertyHolder(JNIEnv*, jclass, jlong, jfloat, jfloat) { return 0; }
static void avd_setFloatPropertyHolderData(JNIEnv*, jclass, jlong, jfloatArray, jint) {}
static void avd_setIntPropertyHolderData(JNIEnv*, jclass, jlong, jintArray, jint) {}
static void avd_start(JNIEnv*, jclass, jlong, jobject, jint) {}
static void avd_reverse(JNIEnv*, jclass, jlong, jobject, jint) {}
static void avd_end(JNIEnv*, jclass, jlong) {}
static void avd_reset(JNIEnv*, jclass, jlong) {}
static const JNINativeMethod gAnimatedVectorDrawableMethods[] = {
    { "nCreateAnimatorSet", "()J", (void*)avd_createAnimatorSet },
    { "nSetVectorDrawableTarget", "(JJ)V", (void*)avd_setVectorDrawableTarget },
    { "nAddAnimator", "(JJJJJII)V", (void*)avd_addAnimator },
    { "nCreateGroupPropertyHolder", "(JIFF)J", (void*)avd_createGroupPropertyHolder },
    { "nCreatePathDataPropertyHolder", "(JJJ)J", (void*)avd_createPathDataPropertyHolder },
    { "nCreatePathColorPropertyHolder", "(JIII)J", (void*)avd_createPathColorPropertyHolder },
    { "nCreatePathPropertyHolder", "(JIFF)J", (void*)avd_createPathPropertyHolder },
    { "nCreateRootAlphaPropertyHolder", "(JFF)J", (void*)avd_createRootAlphaPropertyHolder },
    { "nSetPropertyHolderData", "(J[FI)V", (void*)avd_setFloatPropertyHolderData },
    { "nSetPropertyHolderData", "(J[II)V", (void*)avd_setIntPropertyHolderData },
    { "nStart", "(JLandroid/graphics/drawable/AnimatedVectorDrawable$VectorDrawableAnimatorRT;I)V", (void*)avd_start },
    { "nReverse", "(JLandroid/graphics/drawable/AnimatedVectorDrawable$VectorDrawableAnimatorRT;I)V", (void*)avd_reverse },
    { "nEnd", "(J)V", (void*)avd_end },
    { "nReset", "(J)V", (void*)avd_reset },
};
int register_android_graphics_drawable_AnimatedVectorDrawable(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "android/graphics/drawable/AnimatedVectorDrawable",
                                    gAnimatedVectorDrawableMethods, NELEM(gAnimatedVectorDrawableMethods));
}
static void vrbp_incStrong(JNIEnv*, jobject, jlong objPtr) {
    if (objPtr == 0) return;
    reinterpret_cast<VirtualLightRefBase*>(objPtr)->incStrong(0);
}
static void vrbp_decStrong(JNIEnv*, jobject, jlong objPtr) {
    if (objPtr == 0) return;
    reinterpret_cast<VirtualLightRefBase*>(objPtr)->decStrong(0);
}
static const JNINativeMethod gVirtualRefBasePtrMethods[] = {
    { "nIncStrong", "(J)V", (void*)vrbp_incStrong },
    { "nDecStrong", "(J)V", (void*)vrbp_decStrong },
};
int register_com_android_internal_util_VirtualRefBasePtr(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "com/android/internal/util/VirtualRefBasePtr",
                                    gVirtualRefBasePtrMethods, NELEM(gVirtualRefBasePtrMethods));
}
int register_android_graphics_pdf_PdfDocument(JNIEnv*) { return 0; }
int register_android_graphics_pdf_PdfEditor(JNIEnv*) { return 0; }
int register_android_graphics_pdf_PdfRenderer(JNIEnv*) { return 0; }

static jlong der_nativeInit(JNIEnv*, jclass, jobject, jobject) { return 1; }
static void der_nativeDispose(JNIEnv*, jclass, jlong) {}
static void der_nativeScheduleVsync(JNIEnv*, jclass, jlong) {}
static const JNINativeMethod gDisplayEventReceiverMethods[] = {
    { "nativeInit", "(Ljava/lang/ref/WeakReference;Landroid/os/MessageQueue;)J", (void*)der_nativeInit },
    { "nativeDispose", "(J)V", (void*)der_nativeDispose },
    { "nativeScheduleVsync", "(J)V", (void*)der_nativeScheduleVsync },
};
int register_android_view_DisplayEventReceiver(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "android/view/DisplayEventReceiver",
                                    gDisplayEventReceiverMethods, NELEM(gDisplayEventReceiverMethods));
}
static jboolean dlc_isAvailable(JNIEnv*, jclass) { return JNI_FALSE; }
// Compose probes RenderNode by recording even on a software View hierarchy.
// Canvas.save/clip/restore always dereference the native wrapper. Give these
// probes normal Skia state without allocating a second framebuffer. The Java
// Canvas finalizer owns the wrapper, including when it leaves the canvas pool.
static SkBitmap dlc_bounds(jint width, jint height) {
    SkBitmap bounds;
    bounds.setInfo(SkImageInfo::MakeUnknown(width > 0 ? width : 0, height > 0 ? height : 0));
    return bounds;
}
static jlong dlc_create(JNIEnv*, jclass, jint width, jint height) {
    return reinterpret_cast<jlong>(Canvas::create_canvas(dlc_bounds(width, height)));
}
static void dlc_reset(JNIEnv*, jclass, jlong ptr, jint width, jint height) {
    auto* canvas = reinterpret_cast<Canvas*>(ptr);
    canvas->setBitmap(dlc_bounds(width, height));
    canvas->setDrawFilter(nullptr);
}
static jint dlc_maxTex(JNIEnv*, jclass) { return 4096; }
static void dlc_noopVoid1(JNIEnv*, jclass, jlong) {}
static void dlc_noopVoid2(JNIEnv*, jclass, jlong, jlong) {}
static void dlc_noopVoidBool(JNIEnv*, jclass, jlong, jboolean) {}
static jlong dlc_finishRecording(JNIEnv*, jclass, jlong) { return 0; }
static void dlc_drawCircle(JNIEnv*, jclass, jlong, jlong, jlong, jlong, jlong) {}
static void dlc_drawRoundRect(JNIEnv*, jclass, jlong, jlong, jlong, jlong, jlong, jlong, jlong, jlong) {}
static const JNINativeMethod gDisplayListCanvasMethods[] = {
    { "nIsAvailable", "()Z", (void*)dlc_isAvailable },
    { "nCreateDisplayListCanvas", "(II)J", (void*)dlc_create },
    { "nResetDisplayListCanvas", "(JII)V", (void*)dlc_reset },
    { "nGetMaximumTextureWidth", "()I", (void*)dlc_maxTex },
    { "nGetMaximumTextureHeight", "()I", (void*)dlc_maxTex },
    { "nInsertReorderBarrier", "(JZ)V", (void*)dlc_noopVoidBool },
    { "nFinishRecording", "(J)J", (void*)dlc_finishRecording },
    { "nDrawRenderNode", "(JJ)V", (void*)dlc_noopVoid2 },
    { "nDrawLayer", "(JJ)V", (void*)dlc_noopVoid2 },
    { "nDrawCircle", "(JJJJJ)V", (void*)dlc_drawCircle },
    { "nDrawRoundRect", "(JJJJJJJJ)V", (void*)dlc_drawRoundRect },
};
int register_android_view_DisplayListCanvas(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "android/view/DisplayListCanvas",
                                    gDisplayListCanvasMethods, NELEM(gDisplayListCanvasMethods));
}
int register_android_view_GraphicBuffer(JNIEnv*) { return 0; }
int register_android_view_HardwareLayer(JNIEnv*) { return 0; }

struct QnxRenderNode {
    int left, top, right, bottom;
    float alpha, cameraDistance, elevation, scaleX, scaleY;
    float translationX, translationY, translationZ;
    float rotation, rotationX, rotationY;
    float pivotX, pivotY;
    bool pivotSet, clipToBounds, clipToOutline, hasOverlappingRendering;
    int layerType;
};

static jlong rn_create(JNIEnv*, jobject, jstring) {
    QnxRenderNode* n = (QnxRenderNode*)calloc(1, sizeof(QnxRenderNode));
    if (n) {
        n->alpha = 1.0f;
        n->scaleX = 1.0f;
        n->scaleY = 1.0f;
        n->hasOverlappingRendering = true;
    }
    return (jlong)(uintptr_t)n;
}
static void rn_destroy(JNIEnv*, jclass, jlong ptr) {
    free((void*)(uintptr_t)ptr);
}
static void rn_void2(JNIEnv*, jclass, jlong, jlong) {}
static void rn_void1(JNIEnv*, jclass, jlong) {}
static void rn_reqPos(JNIEnv*, jclass, jlong, jobject) {}
static jint rn_debugSize(JNIEnv*, jclass, jlong) { return 0; }
static jboolean rn_false1(JNIEnv*, jclass, jlong) { return JNI_FALSE; }
static jboolean rn_true1(JNIEnv*, jclass, jlong) { return JNI_TRUE; }
static jboolean rn_hasOverlapping(JNIEnv*, jclass, jlong ptr) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    return n && n->hasOverlappingRendering ? JNI_TRUE : JNI_FALSE;
}
static jboolean rn_getClipOutline(JNIEnv*, jclass, jlong ptr) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    return n && n->clipToOutline ? JNI_TRUE : JNI_FALSE;
}
static jboolean rn_isPivotSet(JNIEnv*, jclass, jlong ptr) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    return n && n->pivotSet ? JNI_TRUE : JNI_FALSE;
}
static jboolean rn_hasIdMatrix(JNIEnv*, jclass, jlong ptr) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n) return JNI_TRUE;
    return (n->translationX == 0.f && n->translationY == 0.f &&
            n->scaleX == 1.f && n->scaleY == 1.f &&
            n->rotation == 0.f && n->rotationX == 0.f && n->rotationY == 0.f) ? JNI_TRUE : JNI_FALSE;
}
static jboolean rn_setLayerType(JNIEnv*, jclass, jlong ptr, jint t) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || n->layerType == t) return JNI_FALSE;
    n->layerType = t; return JNI_TRUE;
}
static jboolean rn_setInt1(JNIEnv*, jclass, jlong, jint) { return JNI_FALSE; }
static jboolean rn_setLong1(JNIEnv*, jclass, jlong, jlong) { return JNI_FALSE; }
static jboolean rn_setClipBounds(JNIEnv*, jclass, jlong, jint, jint, jint, jint) { return JNI_FALSE; }
static jboolean rn_setOutlineRR(JNIEnv*, jclass, jlong, jint, jint, jint, jint, jfloat, jfloat) { return JNI_FALSE; }
static jboolean rn_setOutlinePath(JNIEnv*, jclass, jlong, jlong, jfloat) { return JNI_FALSE; }
static jboolean rn_setRevealClip(JNIEnv*, jclass, jlong, jboolean, jfloat, jfloat, jfloat) { return JNI_FALSE; }
static jboolean rn_setClipBoundsBool(JNIEnv*, jclass, jlong ptr, jboolean v) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || n->clipToBounds == (v != 0)) return JNI_FALSE;
    n->clipToBounds = (v != 0); return JNI_TRUE;
}
static jboolean rn_setClipOutlineBool(JNIEnv*, jclass, jlong ptr, jboolean v) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || n->clipToOutline == (v != 0)) return JNI_FALSE;
    n->clipToOutline = (v != 0); return JNI_TRUE;
}
static jboolean rn_setOverlappingBool(JNIEnv*, jclass, jlong ptr, jboolean v) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || n->hasOverlappingRendering == (v != 0)) return JNI_FALSE;
    n->hasOverlappingRendering = (v != 0); return JNI_TRUE;
}
static jboolean rn_setBoolNoop(JNIEnv*, jclass, jlong, jboolean) { return JNI_FALSE; }
#define RN_FLOAT_ACC(Name, field) \
static jboolean rn_set_##Name(JNIEnv*, jclass, jlong ptr, jfloat v) { \
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr; \
    if (!n || n->field == v) return JNI_FALSE; \
    n->field = v; return JNI_TRUE; \
} \
static jfloat rn_get_##Name(JNIEnv*, jclass, jlong ptr) { \
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr; \
    return n ? n->field : 0.0f; \
}
RN_FLOAT_ACC(alpha, alpha)
RN_FLOAT_ACC(cameraDist, cameraDistance)
RN_FLOAT_ACC(scaleX, scaleX)
RN_FLOAT_ACC(scaleY, scaleY)
RN_FLOAT_ACC(elevation, elevation)
RN_FLOAT_ACC(transX, translationX)
RN_FLOAT_ACC(transY, translationY)
RN_FLOAT_ACC(transZ, translationZ)
RN_FLOAT_ACC(rot, rotation)
RN_FLOAT_ACC(rotX, rotationX)
RN_FLOAT_ACC(rotY, rotationY)
static jboolean rn_set_pivotX(JNIEnv*, jclass, jlong ptr, jfloat v) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n) return JNI_FALSE;
    bool changed = (!n->pivotSet || n->pivotX != v);
    n->pivotX = v; n->pivotSet = true; return changed ? JNI_TRUE : JNI_FALSE;
}
static jfloat rn_get_pivotX(JNIEnv*, jclass, jlong ptr) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n) return 0.f;
    return n->pivotSet ? n->pivotX : (n->right - n->left) * 0.5f;
}
static jboolean rn_set_pivotY(JNIEnv*, jclass, jlong ptr, jfloat v) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n) return JNI_FALSE;
    bool changed = (!n->pivotSet || n->pivotY != v);
    n->pivotY = v; n->pivotSet = true; return changed ? JNI_TRUE : JNI_FALSE;
}
static jfloat rn_get_pivotY(JNIEnv*, jclass, jlong ptr) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n) return 0.f;
    return n->pivotSet ? n->pivotY : (n->bottom - n->top) * 0.5f;
}
static jboolean rn_setLeft(JNIEnv*, jclass, jlong ptr, jint l) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || n->left == l) return JNI_FALSE; n->left = l; return JNI_TRUE;
}
static jboolean rn_setTop(JNIEnv*, jclass, jlong ptr, jint t) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || n->top == t) return JNI_FALSE; n->top = t; return JNI_TRUE;
}
static jboolean rn_setRight(JNIEnv*, jclass, jlong ptr, jint r) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || n->right == r) return JNI_FALSE; n->right = r; return JNI_TRUE;
}
static jboolean rn_setBottom(JNIEnv*, jclass, jlong ptr, jint b) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || n->bottom == b) return JNI_FALSE; n->bottom = b; return JNI_TRUE;
}
static jboolean rn_setLTRB(JNIEnv*, jclass, jlong ptr, jint l, jint t, jint r, jint b) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n) return JNI_FALSE;
    if (n->left == l && n->top == t && n->right == r && n->bottom == b) return JNI_FALSE;
    n->left = l; n->top = t; n->right = r; n->bottom = b; return JNI_TRUE;
}
static jboolean rn_offLR(JNIEnv*, jclass, jlong ptr, jint d) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || d == 0) return JNI_FALSE; n->left += d; n->right += d; return JNI_TRUE;
}
static jboolean rn_offTB(JNIEnv*, jclass, jlong ptr, jint d) {
    QnxRenderNode* n = (QnxRenderNode*)(uintptr_t)ptr;
    if (!n || d == 0) return JNI_FALSE; n->top += d; n->bottom += d; return JNI_TRUE;
}

static void rn_buildMatrix(const QnxRenderNode* n, SkMatrix* out) {
    out->reset();
    if (!n) return;
    const bool hasScale = (n->scaleX != 1.0f || n->scaleY != 1.0f);
    const bool hasRot = (n->rotation != 0.0f);
    if (hasScale || hasRot) {
        const float px = n->pivotSet ? n->pivotX : (n->right - n->left) * 0.5f;
        const float py = n->pivotSet ? n->pivotY : (n->bottom - n->top) * 0.5f;
        out->postTranslate(-px, -py);
        if (hasScale) out->postScale(n->scaleX, n->scaleY);
        if (hasRot) out->postRotate(n->rotation);
        out->postTranslate(px + n->translationX, py + n->translationY);
    } else if (n->translationX != 0.0f || n->translationY != 0.0f) {
        out->setTranslate(n->translationX, n->translationY);
    }
}

static void rn_getTransformMatrix(JNIEnv*, jclass, jlong ptr, jlong outMatrixPtr) {
    if (!outMatrixPtr) return;
    SkMatrix* out = reinterpret_cast<SkMatrix*>(static_cast<uintptr_t>(outMatrixPtr));
    rn_buildMatrix(reinterpret_cast<const QnxRenderNode*>(static_cast<uintptr_t>(ptr)), out);
}

static void rn_getInverseTransformMatrix(JNIEnv*, jclass, jlong ptr, jlong outMatrixPtr) {
    if (!outMatrixPtr) return;
    SkMatrix* out = reinterpret_cast<SkMatrix*>(static_cast<uintptr_t>(outMatrixPtr));
    SkMatrix m;
    rn_buildMatrix(reinterpret_cast<const QnxRenderNode*>(static_cast<uintptr_t>(ptr)), &m);
    if (!m.invert(out)) {
        out->reset();
    }
}

static const JNINativeMethod gRenderNodeMethods[] = {
    { "nCreate", "(Ljava/lang/String;)J", (void*)rn_create },
    { "nDestroyRenderNode", "(J)V", (void*)rn_destroy },
    { "nSetDisplayList", "(JJ)V", (void*)rn_void2 },
    { "nOutput", "(J)V", (void*)rn_void1 },
    { "nGetDebugSize", "(J)I", (void*)rn_debugSize },
    { "nSetLayerType", "(JI)Z", (void*)rn_setLayerType },
    { "nSetLayerPaint", "(JJ)Z", (void*)rn_setLong1 },
    { "nSetStaticMatrix", "(JJ)Z", (void*)rn_setLong1 },
    { "nSetAnimationMatrix", "(JJ)Z", (void*)rn_setLong1 },
    { "nSetClipToBounds", "(JZ)Z", (void*)rn_setClipBoundsBool },
    { "nSetClipBounds", "(JIIII)Z", (void*)rn_setClipBounds },
    { "nSetClipBoundsEmpty", "(J)Z", (void*)rn_false1 },
    { "nSetProjectBackwards", "(JZ)Z", (void*)rn_setBoolNoop },
    { "nSetProjectionReceiver", "(JZ)Z", (void*)rn_setBoolNoop },
    { "nSetOutlineRoundRect", "(JIIIIFF)Z", (void*)rn_setOutlineRR },
    { "nSetOutlineConvexPath", "(JJF)Z", (void*)rn_setOutlinePath },
    { "nSetOutlineEmpty", "(J)Z", (void*)rn_false1 },
    { "nSetOutlineNone", "(J)Z", (void*)rn_false1 },
    { "nHasShadow", "(J)Z", (void*)rn_false1 },
    { "nSetClipToOutline", "(JZ)Z", (void*)rn_setClipOutlineBool },
    { "nSetRevealClip", "(JZFFF)Z", (void*)rn_setRevealClip },
    { "nSetAlpha", "(JF)Z", (void*)rn_set_alpha },
    { "nSetHasOverlappingRendering", "(JZ)Z", (void*)rn_setOverlappingBool },
    { "nSetElevation", "(JF)Z", (void*)rn_set_elevation },
    { "nSetTranslationX", "(JF)Z", (void*)rn_set_transX },
    { "nSetTranslationY", "(JF)Z", (void*)rn_set_transY },
    { "nSetTranslationZ", "(JF)Z", (void*)rn_set_transZ },
    { "nSetRotation", "(JF)Z", (void*)rn_set_rot },
    { "nSetRotationX", "(JF)Z", (void*)rn_set_rotX },
    { "nSetRotationY", "(JF)Z", (void*)rn_set_rotY },
    { "nSetScaleX", "(JF)Z", (void*)rn_set_scaleX },
    { "nSetScaleY", "(JF)Z", (void*)rn_set_scaleY },
    { "nSetPivotX", "(JF)Z", (void*)rn_set_pivotX },
    { "nSetPivotY", "(JF)Z", (void*)rn_set_pivotY },
    { "nSetCameraDistance", "(JF)Z", (void*)rn_set_cameraDist },
    { "nSetLeft", "(JI)Z", (void*)rn_setLeft },
    { "nSetTop", "(JI)Z", (void*)rn_setTop },
    { "nSetRight", "(JI)Z", (void*)rn_setRight },
    { "nSetBottom", "(JI)Z", (void*)rn_setBottom },
    { "nSetLeftTopRightBottom", "(JIIII)Z", (void*)rn_setLTRB },
    { "nOffsetLeftAndRight", "(JI)Z", (void*)rn_offLR },
    { "nOffsetTopAndBottom", "(JI)Z", (void*)rn_offTB },
    { "nHasOverlappingRendering", "(J)Z", (void*)rn_hasOverlapping },
    { "nGetClipToOutline", "(J)Z", (void*)rn_getClipOutline },
    { "nGetAlpha", "(J)F", (void*)rn_get_alpha },
    { "nGetCameraDistance", "(J)F", (void*)rn_get_cameraDist },
    { "nGetScaleX", "(J)F", (void*)rn_get_scaleX },
    { "nGetScaleY", "(J)F", (void*)rn_get_scaleY },
    { "nGetElevation", "(J)F", (void*)rn_get_elevation },
    { "nGetTranslationX", "(J)F", (void*)rn_get_transX },
    { "nGetTranslationY", "(J)F", (void*)rn_get_transY },
    { "nGetTranslationZ", "(J)F", (void*)rn_get_transZ },
    { "nGetRotation", "(J)F", (void*)rn_get_rot },
    { "nGetRotationX", "(J)F", (void*)rn_get_rotX },
    { "nGetRotationY", "(J)F", (void*)rn_get_rotY },
    { "nIsPivotExplicitlySet", "(J)Z", (void*)rn_isPivotSet },
    { "nHasIdentityMatrix", "(J)Z", (void*)rn_hasIdMatrix },
    { "nGetTransformMatrix", "(JJ)V", (void*)rn_getTransformMatrix },
    { "nGetInverseTransformMatrix", "(JJ)V", (void*)rn_getInverseTransformMatrix },
    { "nGetPivotX", "(J)F", (void*)rn_get_pivotX },
    { "nGetPivotY", "(J)F", (void*)rn_get_pivotY },
    { "nAddAnimator", "(JJ)V", (void*)rn_void2 },
    { "nEndAllAnimators", "(J)V", (void*)rn_void1 },
    { "nRequestPositionUpdates", "(JLandroid/view/SurfaceView;)V", (void*)rn_reqPos },
};
int register_android_view_RenderNode(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "android/view/RenderNode",
                                    gRenderNodeMethods, NELEM(gRenderNodeMethods));
}
int register_android_view_RenderNodeAnimator(JNIEnv*) { return 0; }
int register_android_view_SurfaceControl(JNIEnv*) { return 0; }
int register_android_view_SurfaceSession(JNIEnv*) { return 0; }
int register_android_view_TextureView(JNIEnv*) { return 0; }
int register_android_view_ThreadedRenderer(JNIEnv*) { return 0; }
static jlong nif_noop0(JNIEnv*, jclass) { return 0; }
static jlong nif_noop1f(JNIEnv*, jclass, jfloat) { return 0; }
static jlong nif_noop1fa(JNIEnv*, jclass, jfloatArray) { return 0; }
static const JNINativeMethod gNativeInterpolatorFactoryHelperMethods[] = {
    { "createAccelerateDecelerateInterpolator", "()J", (void*)nif_noop0 },
    { "createAccelerateInterpolator", "(F)J", (void*)nif_noop1f },
    { "createAnticipateInterpolator", "(F)J", (void*)nif_noop1f },
    { "createAnticipateOvershootInterpolator", "(F)J", (void*)nif_noop1f },
    { "createBounceInterpolator", "()J", (void*)nif_noop0 },
    { "createCycleInterpolator", "(F)J", (void*)nif_noop1f },
    { "createDecelerateInterpolator", "(F)J", (void*)nif_noop1f },
    { "createLinearInterpolator", "()J", (void*)nif_noop0 },
    { "createOvershootInterpolator", "(F)J", (void*)nif_noop1f },
    { "createLutInterpolator", "([F)J", (void*)nif_noop1fa },
};
int register_com_android_internal_view_animation_NativeInterpolatorFactoryHelper(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "com/android/internal/view/animation/NativeInterpolatorFactoryHelper",
                                    gNativeInterpolatorFactoryHelperMethods,
                                    NELEM(gNativeInterpolatorFactoryHelperMethods));
}

int register_android_view_InputDevice(JNIEnv*) { return 0; }
static jlong ier_nativeInit(JNIEnv*, jclass, jobject, jobject, jobject) { return 1; }
static void ier_nativeDispose(JNIEnv*, jclass, jlong) {}
static void ier_nativeFinishInputEvent(JNIEnv*, jclass, jlong, jint, jboolean) {}
static jboolean ier_nativeConsumeBatchedInputEvents(JNIEnv*, jclass, jlong, jlong) { return JNI_FALSE; }
static const JNINativeMethod gInputEventReceiverMethods[] = {
    { "nativeInit", "(Ljava/lang/ref/WeakReference;Landroid/view/InputChannel;Landroid/os/MessageQueue;)J", (void*)ier_nativeInit },
    { "nativeDispose", "(J)V", (void*)ier_nativeDispose },
    { "nativeFinishInputEvent", "(JIZ)V", (void*)ier_nativeFinishInputEvent },
    { "nativeConsumeBatchedInputEvents", "(JJ)Z", (void*)ier_nativeConsumeBatchedInputEvents },
};
int register_android_view_InputEventReceiver(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "android/view/InputEventReceiver",
                                    gInputEventReceiverMethods, NELEM(gInputEventReceiverMethods));
}
int register_android_view_InputEventSender(JNIEnv*) { return 0; }
int register_android_view_InputQueue(JNIEnv*) { return 0; }
static jlong kcm_nativeReadFromParcel(JNIEnv*, jclass, jobject) { return 1; }
static void kcm_nativeWriteToParcel(JNIEnv*, jclass, jlong, jobject) {}
static void kcm_nativeDispose(JNIEnv*, jclass, jlong) {}
static jint kcm_nativeGetKeyboardType(JNIEnv*, jclass, jlong) { return 2; /* ALPHA */ }
static jchar kcm_mapKey(jint keyCode, jint metaState) {
    bool shift = (metaState & 1) != 0;
    if (keyCode >= 29 && keyCode <= 54) {
        return (jchar)((shift ? 'A' : 'a') + (keyCode - 29));
    }
    if (keyCode >= 7 && keyCode <= 16) {
        return (jchar)('0' + (keyCode - 7));
    }
    switch (keyCode) {
        case 62: return ' ';
        case 66: return '\n';
        case 56: return '.';
        case 55: return ',';
        case 77: return '@';
        case 69: return shift ? '_' : '-';
        case 70: return shift ? '+' : '=';
        case 76: return shift ? '?' : '/';
        case 75: return shift ? '"' : '\'';
        case 74: return shift ? ':' : ';';
        case 18: return '#';
        case 17: return '*';
        case 81: return '+';
        default: return 0;
    }
}
static jchar kcm_nativeGetCharacter(JNIEnv*, jclass, jlong, jint keyCode, jint metaState) {
    return kcm_mapKey(keyCode, metaState);
}
static jboolean kcm_nativeGetFallbackAction(JNIEnv*, jclass, jlong, jint, jint, jobject) {
    return JNI_FALSE;
}
static jchar kcm_nativeGetNumber(JNIEnv*, jclass, jlong, jint keyCode) {
    if (keyCode >= 7 && keyCode <= 16) return (jchar)('0' + (keyCode - 7));
    return 0;
}
static jchar kcm_nativeGetMatch(JNIEnv* env, jclass, jlong, jint keyCode, jcharArray jchars, jint metaState) {
    if (!jchars) return 0;
    jchar c = kcm_mapKey(keyCode, metaState);
    if (!c) return 0;
    jsize len = env->GetArrayLength(jchars);
    jchar* arr = env->GetCharArrayElements(jchars, nullptr);
    jchar hit = 0;
    if (arr) {
        for (jsize i = 0; i < len; ++i) {
            if (arr[i] == c) { hit = c; break; }
        }
        env->ReleaseCharArrayElements(jchars, arr, JNI_ABORT);
    }
    return hit;
}
static jchar kcm_nativeGetDisplayLabel(JNIEnv*, jclass, jlong, jint keyCode) {
    return kcm_mapKey(keyCode, 1);
}
static jobjectArray kcm_nativeGetEvents(JNIEnv*, jclass, jlong, jcharArray) { return nullptr; }
static const JNINativeMethod gKeyCharacterMapMethods[] = {
    { "nativeReadFromParcel", "(Landroid/os/Parcel;)J", (void*)kcm_nativeReadFromParcel },
    { "nativeWriteToParcel", "(JLandroid/os/Parcel;)V", (void*)kcm_nativeWriteToParcel },
    { "nativeDispose", "(J)V", (void*)kcm_nativeDispose },
    { "nativeGetCharacter", "(JII)C", (void*)kcm_nativeGetCharacter },
    { "nativeGetFallbackAction", "(JIILandroid/view/KeyCharacterMap$FallbackAction;)Z", (void*)kcm_nativeGetFallbackAction },
    { "nativeGetNumber", "(JI)C", (void*)kcm_nativeGetNumber },
    { "nativeGetMatch", "(JI[CI)C", (void*)kcm_nativeGetMatch },
    { "nativeGetDisplayLabel", "(JI)C", (void*)kcm_nativeGetDisplayLabel },
    { "nativeGetKeyboardType", "(J)I", (void*)kcm_nativeGetKeyboardType },
    { "nativeGetEvents", "(J[C)[Landroid/view/KeyEvent;", (void*)kcm_nativeGetEvents },
};
int register_android_view_KeyCharacterMap(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "android/view/KeyCharacterMap",
                                    gKeyCharacterMapMethods, NELEM(gKeyCharacterMapMethods));
}
int register_android_view_PointerIcon(JNIEnv*) { return 0; }

int register_android_os_GraphicsEnvironment(JNIEnv*) { return 0; }
int register_android_os_SELinux(JNIEnv*) { return 0; }
int register_android_net_LocalSocketImpl(JNIEnv*) { return 0; }
int register_android_net_NetworkUtils(JNIEnv*) { return 0; }
static jlong ts_getTotalStat(JNIEnv*, jclass, jint) { return -1; }
static jlong ts_getIfaceStat(JNIEnv*, jclass, jstring, jint) { return -1; }
static jlong ts_getUidStat(JNIEnv*, jclass, jint, jint) { return -1; }
static const JNINativeMethod gTrafficStatsMethods[] = {
    { "nativeGetTotalStat", "(I)J", (void*)ts_getTotalStat },
    { "nativeGetIfaceStat", "(Ljava/lang/String;I)J", (void*)ts_getIfaceStat },
    { "nativeGetUidStat", "(II)J", (void*)ts_getUidStat },
};
int register_android_net_TrafficStats(JNIEnv* env) {
    return jniRegisterNativeMethods(env, "android/net/TrafficStats",
                                    gTrafficStatsMethods, NELEM(gTrafficStatsMethods));
}
int register_android_opengl_classes(JNIEnv*) { return 0; }
int register_android_app_Activity(JNIEnv*) { return 0; }
int register_android_app_ActivityThread(JNIEnv*) { return 0; }
int register_android_app_NativeActivity(JNIEnv*) { return 0; }
int register_android_media_RemoteDisplay(JNIEnv*) { return 0; }
int register_com_android_internal_content_NativeLibraryHelper(JNIEnv*) { return 0; }
int register_com_android_internal_net_NetworkStatsFactory(JNIEnv*) { return 0; }

int register_android_os_FileObserver(JNIEnv*) { return 0; }
int register_android_util_MemoryIntArray(JNIEnv*) { return 0; }
int register_android_backup_BackupDataInput(JNIEnv*) { return 0; }
int register_android_backup_BackupDataOutput(JNIEnv*) { return 0; }
int register_android_backup_FileBackupHelperBase(JNIEnv*) { return 0; }
int register_android_backup_BackupHelperDispatcher(JNIEnv*) { return 0; }
int register_android_app_backup_FullBackup(JNIEnv*) { return 0; }
int register_android_os_UEventObserver(JNIEnv*) { return 0; }

}  // namespace android

extern "C" {
int gMallocLeakZygoteChild = 0;
int createProcessGroup(uid_t, int) { return 0; }
int killProcessGroup(uid_t, int, int) { return 0; }
void removeAllProcessGroups() {}
int qtaguid_setCounterSet(int, uid_t) { return 0; }
int qtaguid_tagSocket(int, int, uid_t) { return 0; }
int qtaguid_untagSocket(int) { return 0; }
int qtaguid_deleteTagData(int, uid_t) { return 0; }
int qtaguid_setPacifier(int) { return 0; }

int memtrack_init(void) { return -1; }
struct memtrack_proc* memtrack_proc_new(void) { return nullptr; }
void memtrack_proc_destroy(struct memtrack_proc*) {}
int memtrack_proc_get(struct memtrack_proc*, pid_t) { return -1; }
ssize_t memtrack_proc_graphics_total(struct memtrack_proc*) { return 0; }
ssize_t memtrack_proc_graphics_pss(struct memtrack_proc*) { return 0; }
ssize_t memtrack_proc_gl_total(struct memtrack_proc*) { return 0; }
ssize_t memtrack_proc_gl_pss(struct memtrack_proc*) { return 0; }
ssize_t memtrack_proc_other_total(struct memtrack_proc*) { return 0; }
ssize_t memtrack_proc_other_pss(struct memtrack_proc*) { return 0; }

void get_malloc_leak_info(uint8_t** info, size_t* overallSize, size_t* infoSize,
                          size_t* totalMemory, size_t* backtraceSize) {
    if (info) *info = nullptr;
    if (overallSize) *overallSize = 0;
    if (infoSize) *infoSize = 0;
    if (totalMemory) *totalMemory = 0;
    if (backtraceSize) *backtraceSize = 0;
}
void free_malloc_leak_info(uint8_t*) {}
int dump_backtrace_to_file(pid_t, int) { return -1; }

int capget(void*, void*) { errno = ENOSYS; return -1; }
int capset(void*, const void*) { errno = ENOSYS; return -1; }

int __android_log_security() { return 0; }
struct logger_list* android_logger_list_alloc(int, unsigned int, pid_t) { return nullptr; }
struct logger_list* android_logger_list_alloc_time(int, uint64_t, pid_t) { return nullptr; }
struct logger* android_logger_open(struct logger_list*, int) { return nullptr; }
struct logger_list* android_logger_list_open(int, int, unsigned int, pid_t) { return nullptr; }
int android_logger_list_read(struct logger_list*, void*) { errno = EBADF; return -1; }
void android_logger_list_free(struct logger_list*) {}
}

std::string GetUnreachableMemoryString(bool, size_t) {
    return "unreachable memory tracking unavailable on QNX\n";
}
