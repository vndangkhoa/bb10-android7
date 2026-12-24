#include "qnx_yuv.h"
#include <GrContext.h>
#include <GrTextureProvider.h>
#include <SkCanvas.h>
#include <SkImage.h>
#include <SkPaint.h>
#include <atomic>
#include <mutex>
#include <memory>
#include <stdio.h>
#include <string.h>

// Each Surface alternates two Android bitmap previews. Match by object identity,
// never by surface coordinates (several videos may be visible during a swipe).
// Hold at most four pending frames and two cached GPU results. No GL calls on
// decoder threads, and no references to Activities or Views.
namespace {
struct Frame {
    jweak preview = nullptr;
    unsigned serial = 0;
    int width, height;
    SkYUVColorSpace space;
    std::unique_ptr<uint8_t[]> bytes;
    size_t capacity = 0;
};
Frame frames[4];
unsigned sequence;
std::mutex lock;
std::atomic<bool> enabled(false);
Frame upload;
struct ImageCache {
    SkImage* image = nullptr;
    unsigned serial = 0;
};
ImageCache current, previous;
bool logged;

SkImage* convert(GrContext* context, const Frame& frame) {
    GrBackendObject handles[3];
    SkISize sizes[3];
    GrTexture* textures[3] = {};
    const uint8_t* pixels = frame.bytes.get();
    SkImage* result = nullptr;
    for (int i = 0; i < 3; ++i) {
        GrSurfaceDesc desc;
        desc.fOrigin = kTopLeft_GrSurfaceOrigin;
        desc.fConfig = kAlpha_8_GrPixelConfig;
        desc.fWidth = i ? (frame.width + 1) / 2 : frame.width;
        desc.fHeight = i ? (frame.height + 1) / 2 : frame.height;
        sizes[i].set(desc.fWidth, desc.fHeight);
        textures[i] = context->textureProvider()->createTexture(
                desc, SkBudgeted::kYes, pixels, desc.fWidth);
        if (!textures[i]) break;
        handles[i] = textures[i]->getTextureHandle();
        pixels += desc.fWidth * desc.fHeight;
    }
    if (textures[2]) {
        // Skia's GLES2 GrYUVEffect performs the conversion on the same context
        // as the UI. Its RGB output is drawn with the current clip and matrix.
        result = SkImage::NewFromYUVTexturesCopy(context, frame.space, handles, sizes,
                                                 kTopLeft_GrSurfaceOrigin);
    }
    for (auto texture : textures) {
        if (texture) {
            texture->textureParamsModified();
            texture->unref();
        }
    }
    return result;
}
}

extern "C" bool bb10_yuv_enabled() { return enabled.load(); }

extern "C" void bb10_yuv_queue(JNIEnv* env, jobject preview, int w, int h, BbVideoRange range,
                               uint8_t* const planes[], const int strides[]) {
    size_t size = bb10_yuv_size(w, h, planes, strides);
    if (!preview || !size) return;
    std::lock_guard<std::mutex> guard(lock);
    if (!enabled.load()) return;
    Frame* f = frames;
    for (auto& slot : frames) {
        if (slot.preview && env->IsSameObject(slot.preview, preview)) { f = &slot; break; }
        if (slot.serial < f->serial) f = &slot;
    }
    if (size > f->capacity) {
        std::unique_ptr<uint8_t[]> data(new (std::nothrow) uint8_t[size]);
        if (!data) { enabled.store(false); return; }
        f->bytes.swap(data);
        f->capacity = size;
    }
    if (!f->preview || !env->IsSameObject(f->preview, preview)) {
        if (f->preview) env->DeleteWeakGlobalRef(f->preview);
        f->preview = env->NewWeakGlobalRef(preview);
        if (!f->preview) return;
    }
    f->width = w;
    f->height = h;
    f->space = range == BB_FULL ? kJPEG_SkYUVColorSpace :
               range == BB_709 ? kRec709_SkYUVColorSpace : kRec601_SkYUVColorSpace;
    f->serial = ++sequence;
    bb10_pack_yuv(f->bytes.get(), w, h, planes, strides);
}

// Called only from the EGL owner thread.
void bb10_video_start() { enabled.store(true); }
void bb10_video_stop(JNIEnv* env) {
    std::lock_guard<std::mutex> guard(lock);
    enabled.store(false);
    for (auto& f : frames) {
        if (f.preview) env->DeleteWeakGlobalRef(f.preview);
        f = Frame{};
    }
    upload = Frame{};
    SkSafeUnref(current.image);
    SkSafeUnref(previous.image);
    current = previous = ImageCache{};
}

bool bb10_video_draw(JNIEnv* env, GrContext* ctx, SkCanvas* canvas, jobject preview,
                     const SkRect& dst, const SkPaint* paint) {
    if (!enabled.load()) return false;
    // Move the plane storage out while uploading to avoid blocking decoders
    // on GPU work. Reuse the spare storage on the following frame.
    unsigned serial = 0;
    {
        std::lock_guard<std::mutex> guard(lock);
        for (auto& slot : frames) {
            if (slot.preview && env->IsSameObject(slot.preview, preview)) {
                serial = slot.serial;
                if (serial == previous.serial) std::swap(current, previous);
                if (serial != current.serial) {
                    if (!slot.width) return false;
                    upload.width = slot.width;
                    upload.height = slot.height;
                    upload.space = slot.space;
                    upload.bytes.swap(slot.bytes);
                    std::swap(upload.capacity, slot.capacity);
                    slot.width = 0;
                }
                break;
            }
        }
    }
    if (!serial) return false;
    if (serial != current.serial) {
        SkImage* image = convert(ctx, upload);
        if (!image) {
            fprintf(stderr, "BB10_YUV shader unavailable, reverting to CPU\n");
            enabled.store(false);
            return false;
        }
        SkSafeUnref(previous.image);
        previous = current;
        current.image = image;
        current.serial = serial;
        if (!logged) {
            fprintf(stderr, "BB10_YUV GLES2 active %dx%d\n", upload.width, upload.height);
            logged = true;
        }
    }
    canvas->drawImageRect(current.image, dst, paint);
    return true;
}
