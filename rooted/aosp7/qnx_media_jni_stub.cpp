#ifndef __STDC_CONSTANT_MACROS
#define __STDC_CONSTANT_MACROS 1
#endif
#ifndef __STDC_LIMIT_MACROS
#define __STDC_LIMIT_MACROS 1
#endif

#include <jni.h>
#include <dlfcn.h>
#include "qnx_yuv.h"
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int64_t monotonicMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000LL + static_cast<int64_t>(ts.tv_nsec) / 1000000LL;
}

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

#ifndef NELEM
#define NELEM(x) (static_cast<int>(sizeof(x) / sizeof((x)[0])))
#endif

extern "C" __attribute__((visibility("hidden"))) float __aeabi_h2f(uint16_t h) {
    uint32_t s = static_cast<uint32_t>(h & 0x8000u) << 16;
    uint32_t e = (h >> 10) & 0x1Fu;
    uint32_t m = h & 0x03FFu;
    uint32_t out = 0;
    if (e == 0) {
        if (m == 0) {
            out = s;
        } else {
            e = 1;
            while ((m & 0x0400u) == 0) {
                m <<= 1;
                e--;
            }
            m &= 0x03FFu;
            out = s | ((e + (127 - 15)) << 23) | (m << 13);
        }
    } else if (e == 31) {
        out = s | 0x7F800000u | (m << 13);
    } else {
        out = s | ((e + (127 - 15)) << 23) | (m << 13);
    }
    float res;
    memcpy(&res, &out, sizeof(res));
    return res;
}

namespace {

enum {
    BUFFER_FLAG_KEY_FRAME = 1,
    BUFFER_FLAG_CODEC_CONFIG = 2,
    BUFFER_FLAG_END_OF_STREAM = 4,

    INFO_TRY_AGAIN_LATER = -1,
    INFO_OUTPUT_FORMAT_CHANGED = -2,
    INFO_OUTPUT_BUFFERS_CHANGED = -3,
};

struct CodecDescriptor {
    const char* name;
    const char* mime;
    bool isVideo;
    AVCodecID codecId;
};

static const CodecDescriptor kCodecs[] = {
    { "OMX.bb10.avc.decoder",  "video/avc",           true,  AV_CODEC_ID_H264 },
    { "OMX.bb10.aac.decoder",  "audio/mp4a-latm",     false, AV_CODEC_ID_AAC },
    { "OMX.bb10.vp8.decoder",  "video/x-vnd.on2.vp8", true,  AV_CODEC_ID_VP8 },
    { "OMX.bb10.mp3.decoder",  "audio/mpeg",          false, AV_CODEC_ID_MP3 },
    { "OMX.bb10.opus.decoder", "audio/opus",          false, AV_CODEC_ID_OPUS },
    { "OMX.bb10.mpeg4.decoder","video/mp4v-es",       true,  AV_CODEC_ID_MPEG4 },
    // Keep VP9 last and hidden from MediaCodecList count so DASH ABR picks faster H.264/AVC;
    // explicit createDecoderByType("video/x-vnd.on2.vp9") / findByName still finds it.
    { "OMX.bb10.vp9.decoder",  "video/x-vnd.on2.vp9", true,  AV_CODEC_ID_VP9 },
};

static bool isCompactVideoDevice() {
    long ncpus = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpus > 0 && ncpus <= 2) return true;
    const char* sw = getenv("AOSP7_SCREEN_W");
    if (sw && sw[0]) {
        int w = atoi(sw);
        if (w > 0 && w <= 720) return true;
    }
    return false;
}

static const CodecDescriptor* findByName(const char* name) {
    if (!name) return nullptr;
    for (const auto& c : kCodecs) {
        if (strcmp(c.name, name) == 0) return &c;
    }
    return nullptr;
}

static const CodecDescriptor* findByMime(const char* mime) {
    if (!mime) return nullptr;
    for (const auto& c : kCodecs) {
        if (strcasecmp(c.mime, mime) == 0) return &c;
    }
    return nullptr;
}

static jfieldID gMcNativeCtx = nullptr;
static jclass gSurfaceCls = nullptr;
static jmethodID gSurfaceOnVideoFrame = nullptr;
static jmethodID gSurfaceGetFrame = nullptr;

// Resolve lazily: a headless preload may start the decoder before EGL exists.
struct YuvSink {
    decltype(&bb10_yuv_enabled) ready = nullptr;
    decltype(&bb10_yuv_queue) queue = nullptr;
    YuvSink() {
        // Keep the bridge loaded for the lifetime of these function pointers.
        void* h = dlopen("libbb10screen_bridge.so", RTLD_LAZY);
        if (h) {
            ready = reinterpret_cast<decltype(ready)>(dlsym(h, "bb10_yuv_enabled"));
            queue = reinterpret_cast<decltype(queue)>(dlsym(h, "bb10_yuv_queue"));
        }
    }
    bool available() const { return ready && queue && ready(); }
};
static jclass gBufferInfoCls = nullptr;
static jmethodID gBufferInfoSet = nullptr;
static jmethodID gByteBufferOrder = nullptr;
static jobject gLittleEndian = nullptr;

struct DecodedItem {
    bool isVideo = false;
    AVFrame* frame = nullptr;
    std::vector<uint8_t> pcm;
    int64_t ptsUs = 0;
    uint32_t flags = 0;
};

struct Bb10MediaCodec {
    static constexpr int kNumSlots = 6;

    std::mutex mu;
    std::condition_variable cv;

    const CodecDescriptor* desc = nullptr;
    std::string codecName;
    std::string mimeType;
    bool isVideo = false;

    jobject surfaceRef = nullptr;

    // Configured parameters
    int width = 0;
    int height = 0;
    int sampleRate = 48000;
    int channelCount = 2;
    std::vector<uint8_t> extradata;

    // FFmpeg state
    const AVCodec* avCodec = nullptr;
    AVCodecContext* codecCtx = nullptr;
    AVPacket* avPkt = nullptr;
    AVFrame* avFrame = nullptr;
    SwrContext* swrCtx = nullptr;
    int swrInRate = 0;
    int swrInChannels = 0;
    int swrInFmt = -1;

    std::vector<uint8_t> rgbaScratch;
    bool loggedFirstVideoFrame = false;
    bool loggedFirstAudioFrame = false;
    int videoFramesRendered = 0;
    int videoFramesForced = 0;
    int videoFramesDropped = 0;
    int64_t lastRenderMs = 0;

    // Buffer pools
    std::vector<uint8_t> inBufs[kNumSlots];
    bool inOwnedByClient[kNumSlots] {};

    std::vector<uint8_t> outBufs[kNumSlots];
    size_t outSlotSizes[kNumSlots] {};
    bool outOwnedByClient[kNumSlots] {};
    AVFrame* outSlotFrames[kNumSlots] {};

    std::deque<DecodedItem> outQueue;
    bool started = false;
    bool formatChangedPending = false;
    bool eosSent = false;
    bool eosDelivered = false;
    bool released = false;

    int outWidth = 0;
    int outHeight = 0;
    int outSampleRate = 48000;
    int outChannels = 2;

    ~Bb10MediaCodec() {
        closeCodecLocked();
    }

    void closeCodecLocked() {
        clearQueueAndSlotsLocked();
        if (swrCtx) { swr_free(&swrCtx); swrCtx = nullptr; }
        if (avFrame) { av_frame_free(&avFrame); }
        if (avPkt) { av_packet_free(&avPkt); }
        if (codecCtx) { avcodec_free_context(&codecCtx); }
    }

    void clearQueueAndSlotsLocked() {
        while (!outQueue.empty()) {
            DecodedItem& it = outQueue.front();
            if (it.frame) av_frame_free(&it.frame);
            outQueue.pop_front();
        }
        for (int i = 0; i < kNumSlots; i++) {
            inOwnedByClient[i] = false;
            outOwnedByClient[i] = false;
            outSlotSizes[i] = 0;
            if (outSlotFrames[i]) {
                av_frame_free(&outSlotFrames[i]);
            }
        }
    }

    bool openCodecLocked() {
        closeCodecLocked();
        if (!desc) return false;
        avCodec = avcodec_find_decoder(desc->codecId);
        if (!avCodec) {
            fprintf(stderr, "MEDIA_JNI: avcodec_find_decoder failed for %s\n", desc->mime);
            return false;
        }
        codecCtx = avcodec_alloc_context3(avCodec);
        if (!codecCtx) return false;

        if (isVideo) {
            codecCtx->width = width;
            codecCtx->height = height;
            long ncpus = sysconf(_SC_NPROCESSORS_ONLN);
            codecCtx->thread_count = (ncpus >= 1 && ncpus <= 4) ? static_cast<int>(ncpus) : 2;
            codecCtx->flags2 |= AV_CODEC_FLAG2_FAST;
            codecCtx->skip_loop_filter = (isCompactVideoDevice() || desc->codecId == AV_CODEC_ID_VP9)
                    ? AVDISCARD_ALL : AVDISCARD_NONREF;
        } else {
            codecCtx->sample_rate = sampleRate > 0 ? sampleRate : 48000;
#if LIBAVCODEC_VERSION_MAJOR >= 59
            av_channel_layout_default(&codecCtx->ch_layout, channelCount > 0 ? channelCount : 2);
#else
            codecCtx->channels = channelCount > 0 ? channelCount : 2;
#endif
        }

        if (!extradata.empty()) {
            codecCtx->extradata_size = static_cast<int>(extradata.size());
            codecCtx->extradata = static_cast<uint8_t*>(
                    av_mallocz(extradata.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (codecCtx->extradata) {
                memcpy(codecCtx->extradata, extradata.data(), extradata.size());
            }
        }

        int rc = avcodec_open2(codecCtx, avCodec, nullptr);
        if (rc < 0) {
            fprintf(stderr, "MEDIA_JNI: avcodec_open2(%s) failed rc=%d\n", desc->name, rc);
            avcodec_free_context(&codecCtx);
            return false;
        }

        avPkt = av_packet_alloc();
        avFrame = av_frame_alloc();
        if (!avPkt || !avFrame) {
            closeCodecLocked();
            return false;
        }

        size_t inSz = isVideo ? (512 * 1024) : (64 * 1024);
        size_t outSz = isVideo ? 64 : (128 * 1024);
        for (int i = 0; i < kNumSlots; i++) {
            inBufs[i].resize(inSz);
            outBufs[i].resize(outSz);
        }

        outWidth = width > 0 ? width : 0;
        outHeight = height > 0 ? height : 0;
        outSampleRate = sampleRate > 0 ? sampleRate : 48000;
        outChannels = channelCount > 0 ? channelCount : 2;
        loggedFirstVideoFrame = false;
        loggedFirstAudioFrame = false;
        videoFramesRendered = 0;
        videoFramesForced = 0;
        videoFramesDropped = 0;
        lastRenderMs = 0;
        formatChangedPending = true;
        eosSent = false;
        eosDelivered = false;
        return true;
    }
};

static Bb10MediaCodec* getCodec(JNIEnv* env, jobject thiz) {
    if (!gMcNativeCtx || !thiz) return nullptr;
    return reinterpret_cast<Bb10MediaCodec*>(
            static_cast<uintptr_t>(env->GetLongField(thiz, gMcNativeCtx)));
}

static void throwCodecError(JNIEnv* env, const char* clsName, const char* msg) {
    jclass cls = env->FindClass(clsName);
    if (cls) {
        env->ThrowNew(cls, msg);
        env->DeleteLocalRef(cls);
    } else {
        env->ExceptionClear();
    }
}

static void reg(JNIEnv* env, const char* cls, const JNINativeMethod* m, int n) {
    jclass c = env->FindClass(cls);
    if (!c) {
        env->ExceptionClear();
        fprintf(stderr, "MEDIA_JNI reg %s rc=-1\n", cls);
        return;
    }
    int rc = env->RegisterNatives(c, m, n);
    if (rc != 0) env->ExceptionClear();
    env->DeleteLocalRef(c);
    fprintf(stderr, "MEDIA_JNI reg %s rc=%d\n", cls, rc == 0 ? 0 : -1);
}

static void mapPutStr(JNIEnv* env, jobject mapObj, jmethodID putM, const char* k, const char* v) {
    jstring jk = env->NewStringUTF(k);
    jstring jv = env->NewStringUTF(v);
    jobject prev = env->CallObjectMethod(mapObj, putM, jk, jv);
    if (prev) env->DeleteLocalRef(prev);
    env->DeleteLocalRef(jk);
    env->DeleteLocalRef(jv);
}

static void mapPutInt(JNIEnv* env, jobject mapObj, jmethodID putM, const char* k, int val) {
    jclass intCls = env->FindClass("java/lang/Integer");
    jmethodID valueOfM = env->GetStaticMethodID(intCls, "valueOf", "(I)Ljava/lang/Integer;");
    jstring jk = env->NewStringUTF(k);
    jobject jv = env->CallStaticObjectMethod(intCls, valueOfM, val);
    jobject prev = env->CallObjectMethod(mapObj, putM, jk, jv);
    if (prev) env->DeleteLocalRef(prev);
    env->DeleteLocalRef(jk);
    env->DeleteLocalRef(jv);
    env->DeleteLocalRef(intCls);
}

// =========================================================================
// MediaCodecList JNI
// =========================================================================

static jint mcl_getCodecCount(JNIEnv*, jclass) {
    // Hide the trailing VP9 entry from MediaCodecList enumeration so DASH ABR
    // selects faster H.264/AVC; explicit findByName/createDecoderByType still finds VP9.
    return NELEM(kCodecs) - 1;
}

static jstring mcl_getCodecName(JNIEnv* env, jclass, jint idx) {
    if (idx < 0 || idx >= NELEM(kCodecs)) return nullptr;
    return env->NewStringUTF(kCodecs[idx].name);
}

static jboolean mcl_isEncoder(JNIEnv*, jclass, jint) {
    return JNI_FALSE;
}

static jobjectArray mcl_getSupportedTypes(JNIEnv* env, jclass, jint idx) {
    if (idx < 0 || idx >= NELEM(kCodecs)) return nullptr;
    jclass strCls = env->FindClass("java/lang/String");
    jobjectArray arr = env->NewObjectArray(1, strCls, nullptr);
    jstring s = env->NewStringUTF(kCodecs[idx].mime);
    env->SetObjectArrayElement(arr, 0, s);
    env->DeleteLocalRef(s);
    env->DeleteLocalRef(strCls);
    return arr;
}

static jint mcl_findCodecByName(JNIEnv* env, jclass, jstring jname) {
    if (!jname) return -1;
    const char* s = env->GetStringUTFChars(jname, nullptr);
    int found = -1;
    if (s) {
        for (int i = 0; i < NELEM(kCodecs); i++) {
            if (strcmp(kCodecs[i].name, s) == 0) {
                found = i;
                break;
            }
        }
        env->ReleaseStringUTFChars(jname, s);
    }
    return found;
}

static jobject mcl_getGlobalSettings(JNIEnv* env, jclass) {
    jclass mapCls = env->FindClass("java/util/HashMap");
    jmethodID ctor = env->GetMethodID(mapCls, "<init>", "()V");
    jobject mapObj = env->NewObject(mapCls, ctor);
    env->DeleteLocalRef(mapCls);
    return mapObj;
}

static jobject mcl_getCodecCapabilities(JNIEnv* env, jclass, jint idx, jstring jtype) {
    if (idx < 0 || idx >= NELEM(kCodecs) || !jtype) return nullptr;
    const char* reqType = env->GetStringUTFChars(jtype, nullptr);
    bool match = reqType && strcasecmp(kCodecs[idx].mime, reqType) == 0;
    if (reqType) env->ReleaseStringUTFChars(jtype, reqType);
    if (!match) return nullptr;

    const auto& cd = kCodecs[idx];
    jclass plCls = env->FindClass("android/media/MediaCodecInfo$CodecProfileLevel");
    jfieldID fProfile = env->GetFieldID(plCls, "profile", "I");
    jfieldID fLevel = env->GetFieldID(plCls, "level", "I");
    jmethodID plCtor = env->GetMethodID(plCls, "<init>", "()V");

    jobjectArray plArr = nullptr;
    jintArray colArr = nullptr;
    const bool compact = isCompactVideoDevice();
    if (cd.codecId == AV_CODEC_ID_H264) {
        const int profiles[3] = { 1, 2, 8 }; // Baseline, Main, High
        const int h264Level = compact ? 0x100 : 0x1000; // AVCLevel3 (480p) on dual-core Q20, AVCLevel41 on Passport
        plArr = env->NewObjectArray(3, plCls, nullptr);
        for (int i = 0; i < 3; i++) {
            jobject pl = env->NewObject(plCls, plCtor);
            env->SetIntField(pl, fProfile, profiles[i]);
            env->SetIntField(pl, fLevel, h264Level);
            env->SetObjectArrayElement(plArr, i, pl);
            env->DeleteLocalRef(pl);
        }
    } else if (cd.codecId == AV_CODEC_ID_VP9) {
        const int vp9Level = compact ? 0x04 : 0x40; // VP9Level2 (360p) on dual-core Q20, VP9Level4 on Passport
        plArr = env->NewObjectArray(1, plCls, nullptr);
        jobject pl = env->NewObject(plCls, plCtor);
        env->SetIntField(pl, fProfile, 1); // VP9Profile0
        env->SetIntField(pl, fLevel, vp9Level);
        env->SetObjectArrayElement(plArr, 0, pl);
        env->DeleteLocalRef(pl);
    } else {
        plArr = env->NewObjectArray(0, plCls, nullptr);
    }
    env->DeleteLocalRef(plCls);

    if (cd.isVideo) {
        colArr = env->NewIntArray(3);
        const jint fmts[3] = { 0x7F000789, 0x7F420888, 19 };
        env->SetIntArrayRegion(colArr, 0, 3, fmts);
    } else {
        colArr = env->NewIntArray(0);
    }

    jclass mapCls = env->FindClass("java/util/HashMap");
    jmethodID mapCtor = env->GetMethodID(mapCls, "<init>", "()V");
    jmethodID putM = env->GetMethodID(mapCls, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
    jobject defMap = env->NewObject(mapCls, mapCtor);
    jobject capMap = env->NewObject(mapCls, mapCtor);

    mapPutStr(env, defMap, putM, "mime", cd.mime);
    mapPutStr(env, capMap, putM, "mime", cd.mime);
    mapPutStr(env, capMap, putM, "max-supported-instances", "4");

    if (cd.isVideo) {
        const bool isAvc = (strcmp(cd.mime, "video/avc") == 0);
        const bool isVp9 = (strcmp(cd.mime, "video/x-vnd.on2.vp9") == 0);
        mapPutStr(env, capMap, putM, "alignment", "2x2");
        mapPutStr(env, capMap, putM, "block-size", "16x16");
        if (compact) {
            if (isAvc) {
                mapPutStr(env, capMap, putM, "size-range", "16x16-480x640");
                mapPutStr(env, capMap, putM, "block-count-range", "1-1200");
                mapPutStr(env, capMap, putM, "blocks-per-second-range", "1-36000");
                mapPutStr(env, capMap, putM, "bitrate-range", "1-1000000");
            } else if (isVp9) {
                mapPutStr(env, capMap, putM, "size-range", "16x16-360x480");
                mapPutStr(env, capMap, putM, "block-count-range", "1-675");
                mapPutStr(env, capMap, putM, "blocks-per-second-range", "1-20250");
                mapPutStr(env, capMap, putM, "bitrate-range", "1-500000");
            } else {
                mapPutStr(env, capMap, putM, "size-range", "16x16-480x480");
                mapPutStr(env, capMap, putM, "block-count-range", "1-900");
                mapPutStr(env, capMap, putM, "blocks-per-second-range", "1-27000");
                mapPutStr(env, capMap, putM, "bitrate-range", "1-800000");
            }
        } else {
            mapPutStr(env, capMap, putM, "size-range", isAvc ? "16x16-640x640" : "16x16-480x480");
            mapPutStr(env, capMap, putM, "block-count-range", isAvc ? "1-1600" : "1-900");
            mapPutStr(env, capMap, putM, "blocks-per-second-range", isAvc ? "1-48000" : "1-27000");
            mapPutStr(env, capMap, putM, "bitrate-range", isAvc ? "1-1500000" : "1-800000");
        }
        mapPutStr(env, capMap, putM, "frame-rate-range", "1-30");
    } else {
        mapPutStr(env, capMap, putM, "sample-rate-ranges", "8000-48000");
        mapPutStr(env, capMap, putM, "max-channel-count", "2");
        mapPutStr(env, capMap, putM, "bitrate-range", "1-512000");
    }

    jclass ccCls = env->FindClass("android/media/MediaCodecInfo$CodecCapabilities");
    jmethodID ccCtor = env->GetMethodID(ccCls, "<init>",
            "([Landroid/media/MediaCodecInfo$CodecProfileLevel;[IZILjava/util/Map;Ljava/util/Map;)V");
    jobject caps = nullptr;
    if (ccCtor) {
        caps = env->NewObject(ccCls, ccCtor, plArr, colArr, JNI_FALSE, 0, defMap, capMap);
    }
    if (env->ExceptionCheck()) {
        env->ExceptionDescribe();
        env->ExceptionClear();
        caps = nullptr;
    }

    env->DeleteLocalRef(ccCls);
    env->DeleteLocalRef(defMap);
    env->DeleteLocalRef(capMap);
    env->DeleteLocalRef(mapCls);
    env->DeleteLocalRef(plArr);
    env->DeleteLocalRef(colArr);
    return caps;
}

// =========================================================================
// MediaCodec JNI
// =========================================================================

static void mc_native_init(JNIEnv* env, jclass) {
    jclass mcCls = env->FindClass("android/media/MediaCodec");
    if (mcCls) {
        gMcNativeCtx = env->GetFieldID(mcCls, "mNativeContext", "J");
        env->DeleteLocalRef(mcCls);
    }
    jclass sCls = env->FindClass("android/view/Surface");
    if (sCls) {
        gSurfaceCls = reinterpret_cast<jclass>(env->NewGlobalRef(sCls));
        gSurfaceOnVideoFrame = env->GetStaticMethodID(
                gSurfaceCls, "bb10OnVideoFrame",
                "(Landroid/view/Surface;Ljava/nio/ByteBuffer;II)V");
        gSurfaceGetFrame = env->GetStaticMethodID(gSurfaceCls, "bb10GetFrameBitmap",
                "(Landroid/view/Surface;)Landroid/graphics/Bitmap;");
        env->DeleteLocalRef(sCls);
    }
    jclass biCls = env->FindClass("android/media/MediaCodec$BufferInfo");
    if (biCls) {
        gBufferInfoCls = reinterpret_cast<jclass>(env->NewGlobalRef(biCls));
        gBufferInfoSet = env->GetMethodID(gBufferInfoCls, "set", "(IIJI)V");
        env->DeleteLocalRef(biCls);
    }
    jclass bbCls = env->FindClass("java/nio/ByteBuffer");
    if (bbCls) {
        gByteBufferOrder = env->GetMethodID(bbCls, "order", "(Ljava/nio/ByteOrder;)Ljava/nio/ByteBuffer;");
        env->DeleteLocalRef(bbCls);
    }
    jclass boCls = env->FindClass("java/nio/ByteOrder");
    if (boCls) {
        jfieldID leField = env->GetStaticFieldID(boCls, "LITTLE_ENDIAN", "Ljava/nio/ByteOrder;");
        if (leField) {
            jobject le = env->GetStaticObjectField(boCls, leField);
            if (le) {
                gLittleEndian = env->NewGlobalRef(le);
                env->DeleteLocalRef(le);
            }
        }
        env->DeleteLocalRef(boCls);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
}

static void mc_native_setup(JNIEnv* env, jobject thiz, jstring jname, jboolean nameIsType, jboolean encoder) {
    if (!gMcNativeCtx) mc_native_init(env, nullptr);
    if (encoder || !jname) {
        throwCodecError(env, "java/io/IOException", "Encoders not supported on BB10 runtime");
        return;
    }
    const char* str = env->GetStringUTFChars(jname, nullptr);
    const CodecDescriptor* cd = nullptr;
    if (str) {
        cd = nameIsType ? findByMime(str) : findByName(str);
        env->ReleaseStringUTFChars(jname, str);
    }
    if (!cd) {
        throwCodecError(env, "java/io/IOException", "Unsupported codec on BB10 runtime");
        return;
    }
    auto* mc = new Bb10MediaCodec();
    mc->desc = cd;
    mc->codecName = cd->name;
    mc->mimeType = cd->mime;
    mc->isVideo = cd->isVideo;
    env->SetLongField(thiz, gMcNativeCtx, static_cast<jlong>(reinterpret_cast<uintptr_t>(mc)));
}

static void appendByteBufferBytes(JNIEnv* env, jobject jbb, std::vector<uint8_t>& out) {
    if (!jbb) return;
    jclass bbCls = env->FindClass("java/nio/ByteBuffer");
    jmethodID posM = env->GetMethodID(bbCls, "position", "()I");
    jmethodID remM = env->GetMethodID(bbCls, "remaining", "()I");
    jint pos = env->CallIntMethod(jbb, posM);
    jint rem = env->CallIntMethod(jbb, remM);
    if (rem > 0) {
        void* direct = env->GetDirectBufferAddress(jbb);
        if (direct) {
            const uint8_t* p = static_cast<const uint8_t*>(direct) + pos;
            out.insert(out.end(), p, p + rem);
        } else {
            jmethodID hasArrM = env->GetMethodID(bbCls, "hasArray", "()Z");
            if (env->CallBooleanMethod(jbb, hasArrM)) {
                jmethodID arrM = env->GetMethodID(bbCls, "array", "()[B");
                jmethodID offM = env->GetMethodID(bbCls, "arrayOffset", "()I");
                jbyteArray jarr = reinterpret_cast<jbyteArray>(env->CallObjectMethod(jbb, arrM));
                jint off = env->CallIntMethod(jbb, offM);
                if (jarr) {
                    size_t oldSz = out.size();
                    out.resize(oldSz + rem);
                    env->GetByteArrayRegion(jarr, off + pos, rem,
                            reinterpret_cast<jbyte*>(out.data() + oldSz));
                    env->DeleteLocalRef(jarr);
                }
            }
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(bbCls);
}

static void mc_native_configure(JNIEnv* env, jobject thiz, jobjectArray jkeys, jobjectArray jvals,
                                jobject surface, jobject /*crypto*/, jint flags) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc || (flags & 1)) {
        throwCodecError(env, "java/lang/IllegalStateException", "Codec not ready");
        return;
    }

    std::lock_guard<std::mutex> lk(mc->mu);
    if (mc->surfaceRef) {
        env->DeleteGlobalRef(mc->surfaceRef);
        mc->surfaceRef = nullptr;
    }
    if (surface) {
        mc->surfaceRef = env->NewGlobalRef(surface);
    }

    mc->extradata.clear();
    std::vector<uint8_t> csd0, csd1, csd2;

    if (jkeys && jvals) {
        jint n = env->GetArrayLength(jkeys);
        jclass intCls = env->FindClass("java/lang/Integer");
        jmethodID intValM = env->GetMethodID(intCls, "intValue", "()I");
        jclass strCls = env->FindClass("java/lang/String");
        jclass bbCls = env->FindClass("java/nio/ByteBuffer");

        for (jint i = 0; i < n; i++) {
            jstring jk = reinterpret_cast<jstring>(env->GetObjectArrayElement(jkeys, i));
            jobject jv = env->GetObjectArrayElement(jvals, i);
            if (!jk || !jv) {
                if (jk) env->DeleteLocalRef(jk);
                if (jv) env->DeleteLocalRef(jv);
                continue;
            }
            const char* k = env->GetStringUTFChars(jk, nullptr);
            if (k) {
                if (strcmp(k, "width") == 0 && env->IsInstanceOf(jv, intCls)) {
                    mc->width = env->CallIntMethod(jv, intValM);
                } else if (strcmp(k, "height") == 0 && env->IsInstanceOf(jv, intCls)) {
                    mc->height = env->CallIntMethod(jv, intValM);
                } else if (strcmp(k, "sample-rate") == 0 && env->IsInstanceOf(jv, intCls)) {
                    mc->sampleRate = env->CallIntMethod(jv, intValM);
                } else if (strcmp(k, "channel-count") == 0 && env->IsInstanceOf(jv, intCls)) {
                    mc->channelCount = env->CallIntMethod(jv, intValM);
                } else if (strcmp(k, "mime") == 0 && env->IsInstanceOf(jv, strCls)) {
                    const char* ms = env->GetStringUTFChars(reinterpret_cast<jstring>(jv), nullptr);
                    if (ms) {
                        mc->mimeType = ms;
                        env->ReleaseStringUTFChars(reinterpret_cast<jstring>(jv), ms);
                    }
                } else if (strcmp(k, "csd-0") == 0 && env->IsInstanceOf(jv, bbCls)) {
                    appendByteBufferBytes(env, jv, csd0);
                } else if (strcmp(k, "csd-1") == 0 && env->IsInstanceOf(jv, bbCls)) {
                    appendByteBufferBytes(env, jv, csd1);
                } else if (strcmp(k, "csd-2") == 0 && env->IsInstanceOf(jv, bbCls)) {
                    appendByteBufferBytes(env, jv, csd2);
                }
                env->ReleaseStringUTFChars(jk, k);
            }
            env->DeleteLocalRef(jk);
            env->DeleteLocalRef(jv);
        }
        env->DeleteLocalRef(intCls);
        env->DeleteLocalRef(strCls);
        env->DeleteLocalRef(bbCls);
    }

    mc->extradata.insert(mc->extradata.end(), csd0.begin(), csd0.end());
    mc->extradata.insert(mc->extradata.end(), csd1.begin(), csd1.end());
    mc->extradata.insert(mc->extradata.end(), csd2.begin(), csd2.end());

    fprintf(stderr, "MEDIA_JNI configure %s mime=%s %dx%d sr=%d ch=%d csd=%zu surf=%p\n",
            mc->codecName.c_str(), mc->mimeType.c_str(), mc->width, mc->height,
            mc->sampleRate, mc->channelCount, mc->extradata.size(), reinterpret_cast<void*>(mc->surfaceRef));

    if (!mc->openCodecLocked()) {
        throwCodecError(env, "java/lang/IllegalStateException", "FFmpeg avcodec_open2 failed");
    } else if (mc->isVideo && mc->codecCtx) {
        fprintf(stderr, "MEDIA_JNI open %s thr=%d skip_loop=%d compact=%d\n",
                mc->codecName.c_str(), mc->codecCtx->thread_count,
                static_cast<int>(mc->codecCtx->skip_loop_filter),
                isCompactVideoDevice() ? 1 : 0);
    }
}

static void mc_native_start(JNIEnv* env, jobject thiz) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc) return;
    std::lock_guard<std::mutex> lk(mc->mu);
    if (!mc->codecCtx && !mc->openCodecLocked()) {
        throwCodecError(env, "java/lang/IllegalStateException", "Cannot start codec");
        return;
    }
    mc->started = true;
}

static void mc_native_stop(JNIEnv* env, jobject thiz) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc) return;
    std::lock_guard<std::mutex> lk(mc->mu);
    mc->started = false;
    mc->clearQueueAndSlotsLocked();
}

static void mc_native_flush(JNIEnv* env, jobject thiz) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc) return;
    std::lock_guard<std::mutex> lk(mc->mu);
    if (mc->codecCtx) avcodec_flush_buffers(mc->codecCtx);
    mc->clearQueueAndSlotsLocked();
    mc->eosSent = false;
    mc->eosDelivered = false;
}

static void mc_native_reset(JNIEnv* env, jobject thiz) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc) return;
    std::lock_guard<std::mutex> lk(mc->mu);
    mc->started = false;
    mc->closeCodecLocked();
    if (mc->surfaceRef) {
        env->DeleteGlobalRef(mc->surfaceRef);
        mc->surfaceRef = nullptr;
    }
}

static void mc_native_release(JNIEnv* env, jobject thiz) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc) return;
    env->SetLongField(thiz, gMcNativeCtx, 0);
    {
        std::lock_guard<std::mutex> lk(mc->mu);
        mc->released = true;
        mc->started = false;
        if (mc->surfaceRef) {
            env->DeleteGlobalRef(mc->surfaceRef);
            mc->surfaceRef = nullptr;
        }
        mc->closeCodecLocked();
    }
    delete mc;
}

static void mc_native_finalize(JNIEnv* env, jobject thiz) {
    mc_native_release(env, thiz);
}

static void mc_native_setSurface(JNIEnv* env, jobject thiz, jobject surface) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc) return;
    std::lock_guard<std::mutex> lk(mc->mu);
    if (mc->surfaceRef) {
        env->DeleteGlobalRef(mc->surfaceRef);
        mc->surfaceRef = nullptr;
    }
    if (surface) {
        mc->surfaceRef = env->NewGlobalRef(surface);
    }
    fprintf(stderr, "MEDIA_JNI setSurface %s surf=%p\n",
            mc->codecName.c_str(), reinterpret_cast<void*>(mc->surfaceRef));
}

static void mc_native_setCallback(JNIEnv*, jobject, jobject) {}
static void mc_native_enableOnFrameRenderedListener(JNIEnv*, jobject, jboolean) {}
static void mc_setVideoScalingMode(JNIEnv*, jobject, jint) {}
static void mc_setParameters(JNIEnv*, jobject, jobjectArray, jobjectArray) {}

static jstring mc_getName(JNIEnv* env, jobject thiz) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    return env->NewStringUTF(mc ? mc->codecName.c_str() : "OMX.bb10.unknown");
}

static jobject buildFormatMap(JNIEnv* env, Bb10MediaCodec* mc) {
    jclass mapCls = env->FindClass("java/util/HashMap");
    jmethodID ctor = env->GetMethodID(mapCls, "<init>", "()V");
    jmethodID putM = env->GetMethodID(mapCls, "put", "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;");
    jobject mapObj = env->NewObject(mapCls, ctor);
    if (mc) {
        mapPutStr(env, mapObj, putM, "mime", mc->isVideo ? "video/raw" : "audio/raw");
        if (mc->isVideo) {
            int w = mc->outWidth > 0 ? mc->outWidth : (mc->width > 0 ? mc->width : 640);
            int h = mc->outHeight > 0 ? mc->outHeight : (mc->height > 0 ? mc->height : 360);
            mapPutInt(env, mapObj, putM, "width", w);
            mapPutInt(env, mapObj, putM, "height", h);
            mapPutInt(env, mapObj, putM, "stride", w);
            mapPutInt(env, mapObj, putM, "slice-height", h);
            mapPutInt(env, mapObj, putM, "color-format", 19);
        } else {
            int sr = mc->outSampleRate > 0 ? mc->outSampleRate : 48000;
            int ch = mc->outChannels > 0 ? mc->outChannels : 2;
            mapPutInt(env, mapObj, putM, "sample-rate", sr);
            mapPutInt(env, mapObj, putM, "channel-count", ch);
            mapPutInt(env, mapObj, putM, "pcm-encoding", 2); // ENCODING_PCM_16BIT
        }
    }
    env->DeleteLocalRef(mapCls);
    return mapObj;
}

static jobject mc_getFormatNative(JNIEnv* env, jobject thiz, jboolean /*input*/) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc) return buildFormatMap(env, nullptr);
    std::lock_guard<std::mutex> lk(mc->mu);
    return buildFormatMap(env, mc);
}

static jobject mc_getOutputFormatNative(JNIEnv* env, jobject thiz, jint /*index*/) {
    return mc_getFormatNative(env, thiz, JNI_FALSE);
}

static jobject newLittleEndianDirectBuffer(JNIEnv* env, void* ptr, jlong size) {
    jobject dbb = env->NewDirectByteBuffer(ptr, size);
    if (!dbb) return nullptr;
    if (!gByteBufferOrder || !gLittleEndian) {
        jclass bbCls = env->FindClass("java/nio/ByteBuffer");
        if (bbCls) {
            gByteBufferOrder = env->GetMethodID(bbCls, "order", "(Ljava/nio/ByteOrder;)Ljava/nio/ByteBuffer;");
            env->DeleteLocalRef(bbCls);
        }
        jclass boCls = env->FindClass("java/nio/ByteOrder");
        if (boCls) {
            jfieldID leField = env->GetStaticFieldID(boCls, "LITTLE_ENDIAN", "Ljava/nio/ByteOrder;");
            if (leField) {
                jobject le = env->GetStaticObjectField(boCls, leField);
                if (le) {
                    gLittleEndian = env->NewGlobalRef(le);
                    env->DeleteLocalRef(le);
                }
            }
            env->DeleteLocalRef(boCls);
        }
    }
    if (gByteBufferOrder && gLittleEndian) {
        jobject ret = env->CallObjectMethod(dbb, gByteBufferOrder, gLittleEndian);
        if (ret && !env->IsSameObject(ret, dbb)) {
            env->DeleteLocalRef(ret);
        } else if (ret) {
            env->DeleteLocalRef(ret);
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    return dbb;
}

static jobjectArray mc_getBuffers(JNIEnv* env, jobject thiz, jboolean input) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc) return nullptr;
    std::lock_guard<std::mutex> lk(mc->mu);
    jclass bbCls = env->FindClass("java/nio/ByteBuffer");
    jobjectArray arr = env->NewObjectArray(Bb10MediaCodec::kNumSlots, bbCls, nullptr);
    for (int i = 0; i < Bb10MediaCodec::kNumSlots; i++) {
        auto& v = input ? mc->inBufs[i] : mc->outBufs[i];
        jobject dbb = newLittleEndianDirectBuffer(env, v.data(), static_cast<jlong>(v.size()));
        env->SetObjectArrayElement(arr, i, dbb);
        env->DeleteLocalRef(dbb);
    }
    env->DeleteLocalRef(bbCls);
    return arr;
}

static jobject mc_getBuffer(JNIEnv* env, jobject thiz, jboolean input, jint index) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc || index < 0 || index >= Bb10MediaCodec::kNumSlots) return nullptr;
    std::lock_guard<std::mutex> lk(mc->mu);
    auto& v = input ? mc->inBufs[index] : mc->outBufs[index];
    size_t sz = (!input && mc->outSlotSizes[index] > 0) ? mc->outSlotSizes[index] : v.size();
    return newLittleEndianDirectBuffer(env, v.data(), static_cast<jlong>(sz));
}

static jint mc_dequeueInputBuffer(JNIEnv* env, jobject thiz, jlong timeoutUs) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc) return INFO_TRY_AGAIN_LATER;
    std::unique_lock<std::mutex> lk(mc->mu);
    auto findFree = [&]() -> int {
        for (int i = 0; i < Bb10MediaCodec::kNumSlots; i++) {
            if (!mc->inOwnedByClient[i]) return i;
        }
        return -1;
    };
    int idx = findFree();
    if (idx < 0 && timeoutUs != 0 && !mc->released) {
        if (timeoutUs < 0) {
            mc->cv.wait(lk, [&]() { return mc->released || findFree() >= 0; });
        } else {
            mc->cv.wait_for(lk, std::chrono::microseconds(timeoutUs),
                    [&]() { return mc->released || findFree() >= 0; });
        }
        idx = findFree();
    }
    if (idx >= 0) {
        // Cap queued frames so decoder doesn't consume excessive RAM ahead of renderer
        if (mc->outQueue.size() >= 12) return INFO_TRY_AGAIN_LATER;
        mc->inOwnedByClient[idx] = true;
        return idx;
    }
    return INFO_TRY_AGAIN_LATER;
}

static void resampleAudioFrameLocked(Bb10MediaCodec* mc, AVFrame* f, std::vector<uint8_t>& outPcm) {
#if LIBAVCODEC_VERSION_MAJOR >= 59
    int inCh = f->ch_layout.nb_channels > 0 ? f->ch_layout.nb_channels : mc->channelCount;
#else
    int inCh = f->channels > 0 ? f->channels : mc->channelCount;
#endif
    int inRate = f->sample_rate > 0 ? f->sample_rate : mc->sampleRate;
    int outCh = std::min(std::max(inCh, 1), 2);
    int outRate = inRate > 0 ? inRate : 48000;

    if (!mc->swrCtx || mc->swrInRate != inRate || mc->swrInChannels != inCh || mc->swrInFmt != f->format) {
        if (mc->swrCtx) swr_free(&mc->swrCtx);
#if LIBAVCODEC_VERSION_MAJOR >= 59
        AVChannelLayout inLayout {};
        AVChannelLayout outLayout {};
        if (f->ch_layout.nb_channels > 0) av_channel_layout_copy(&inLayout, &f->ch_layout);
        else av_channel_layout_default(&inLayout, inCh);
        av_channel_layout_default(&outLayout, outCh);
        swr_alloc_set_opts2(&mc->swrCtx,
                &outLayout, AV_SAMPLE_FMT_S16, outRate,
                &inLayout, static_cast<AVSampleFormat>(f->format), inRate,
                0, nullptr);
        av_channel_layout_uninit(&inLayout);
        av_channel_layout_uninit(&outLayout);
#else
        int64_t inLayout = av_get_default_channel_layout(inCh);
        int64_t outLayout = av_get_default_channel_layout(outCh);
        mc->swrCtx = swr_alloc_set_opts(nullptr,
                outLayout, AV_SAMPLE_FMT_S16, outRate,
                inLayout, static_cast<AVSampleFormat>(f->format), inRate,
                0, nullptr);
#endif
        if (mc->swrCtx && swr_init(mc->swrCtx) >= 0) {
            mc->swrInRate = inRate;
            mc->swrInChannels = inCh;
            mc->swrInFmt = f->format;
        } else if (mc->swrCtx) {
            swr_free(&mc->swrCtx);
            return;
        }
    }

    if (mc->outSampleRate != outRate || mc->outChannels != outCh) {
        mc->outSampleRate = outRate;
        mc->outChannels = outCh;
        mc->formatChangedPending = true;
    }

    int maxOutSamples = f->nb_samples + 64;
    outPcm.resize(static_cast<size_t>(maxOutSamples) * static_cast<size_t>(outCh) * 2);
    uint8_t* dstPtr = outPcm.data();
    int conv = swr_convert(mc->swrCtx, &dstPtr, maxOutSamples,
            const_cast<const uint8_t**>(f->extended_data), f->nb_samples);
    if (conv > 0) {
        outPcm.resize(static_cast<size_t>(conv) * static_cast<size_t>(outCh) * 2);
    } else {
        outPcm.clear();
    }
}

static void mc_native_queueInputBuffer(JNIEnv* env, jobject thiz, jint index, jint offset,
                                       jint size, jlong presentationTimeUs, jint flags) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc || index < 0 || index >= Bb10MediaCodec::kNumSlots) return;

    std::lock_guard<std::mutex> lk(mc->mu);
    mc->inOwnedByClient[index] = false;
    if (!mc->codecCtx || !mc->avPkt || !mc->avFrame) {
        mc->cv.notify_all();
        return;
    }

    bool isEos = (flags & BUFFER_FLAG_END_OF_STREAM) != 0;
    bool sentData = false;
    if (size > 0 && offset >= 0 && static_cast<size_t>(offset + size) <= mc->inBufs[index].size()) {
        av_packet_unref(mc->avPkt);
        if (av_new_packet(mc->avPkt, size) == 0) {
            memcpy(mc->avPkt->data, mc->inBufs[index].data() + offset, static_cast<size_t>(size));
            mc->avPkt->pts = presentationTimeUs;
            mc->avPkt->dts = presentationTimeUs;
            int sendRc = avcodec_send_packet(mc->codecCtx, mc->avPkt);
            av_packet_unref(mc->avPkt);
            sentData = (sendRc == 0 || sendRc == AVERROR(EAGAIN));
            (void)sentData;
        }
    }

    if (isEos) {
        mc->eosSent = true;
        avcodec_send_packet(mc->codecCtx, nullptr);
    }

    while (true) {
        int rc = avcodec_receive_frame(mc->codecCtx, mc->avFrame);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
            break;
        }
        if (rc < 0) {
            av_frame_unref(mc->avFrame);
            break;
        }
        DecodedItem item;
        item.isVideo = mc->isVideo;
        item.ptsUs = (mc->avFrame->best_effort_timestamp != AV_NOPTS_VALUE)
                ? mc->avFrame->best_effort_timestamp : presentationTimeUs;
        item.flags = 0;

        if (mc->isVideo) {
            if (mc->avFrame->width > 0 && mc->avFrame->height > 0 &&
                (mc->outWidth != mc->avFrame->width || mc->outHeight != mc->avFrame->height)) {
                mc->outWidth = mc->avFrame->width;
                mc->outHeight = mc->avFrame->height;
                mc->formatChangedPending = true;
            }
            item.frame = av_frame_clone(mc->avFrame);
            if (item.frame) {
                mc->outQueue.push_back(std::move(item));
            }
        } else {
            resampleAudioFrameLocked(mc, mc->avFrame, item.pcm);
            if (!item.pcm.empty()) {
                mc->outQueue.push_back(std::move(item));
            }
        }
        av_frame_unref(mc->avFrame);
    }

    mc->cv.notify_all();
}

static jint mc_native_dequeueOutputBuffer(JNIEnv* env, jobject thiz, jobject jinfo, jlong timeoutUs) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc || !jinfo) return INFO_TRY_AGAIN_LATER;

    std::unique_lock<std::mutex> lk(mc->mu);
    if (mc->formatChangedPending && !mc->outQueue.empty()) {
        mc->formatChangedPending = false;
        return INFO_OUTPUT_FORMAT_CHANGED;
    }

    auto findFreeOut = [&]() -> int {
        for (int i = 0; i < Bb10MediaCodec::kNumSlots; i++) {
            if (!mc->outOwnedByClient[i]) return i;
        }
        return -1;
    };

    auto readyToReturn = [&]() -> bool {
        if (mc->released) return true;
        if (findFreeOut() < 0) return false;
        if (!mc->outQueue.empty()) return true;
        if (mc->eosSent && !mc->eosDelivered) return true;
        return false;
    };

    if (!readyToReturn() && timeoutUs > 0) {
        mc->cv.wait_for(lk, std::chrono::microseconds(timeoutUs), readyToReturn);
    } else if (!readyToReturn() && timeoutUs < 0) {
        mc->cv.wait(lk, readyToReturn);
    }

    if (mc->released) return INFO_TRY_AGAIN_LATER;
    if (mc->formatChangedPending && !mc->outQueue.empty()) {
        mc->formatChangedPending = false;
        return INFO_OUTPUT_FORMAT_CHANGED;
    }

    int slot = findFreeOut();
    if (slot < 0) return INFO_TRY_AGAIN_LATER;

    if (!mc->outQueue.empty()) {
        DecodedItem it = std::move(mc->outQueue.front());
        mc->outQueue.pop_front();

        if (mc->outSlotFrames[slot]) {
            av_frame_free(&mc->outSlotFrames[slot]);
        }

        jint outSize = 0;
        if (it.isVideo) {
            mc->outSlotFrames[slot] = it.frame;
            it.frame = nullptr;
            outSize = 0;
            mc->outSlotSizes[slot] = 0;
        } else {
            if (mc->outBufs[slot].size() < it.pcm.size()) {
                mc->outBufs[slot].resize(it.pcm.size());
            }
            if (!it.pcm.empty()) {
                memcpy(mc->outBufs[slot].data(), it.pcm.data(), it.pcm.size());
            }
            outSize = static_cast<jint>(it.pcm.size());
            mc->outSlotSizes[slot] = it.pcm.size();
            if (!mc->loggedFirstAudioFrame) {
                mc->loggedFirstAudioFrame = true;
                fprintf(stderr, "MEDIA_JNI first_audio_frame %s sr=%d ch=%d bytes=%d pts=%lld\n",
                        mc->codecName.c_str(), mc->outSampleRate, mc->outChannels,
                        static_cast<int>(outSize), static_cast<long long>(it.ptsUs));
            }
        }

        mc->outOwnedByClient[slot] = true;
        if (gBufferInfoSet) {
            env->CallVoidMethod(jinfo, gBufferInfoSet, 0, outSize,
                    static_cast<jlong>(it.ptsUs), static_cast<jint>(it.flags));
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
        return slot;
    }

    if (mc->eosSent && !mc->eosDelivered) {
        mc->eosDelivered = true;
        mc->outOwnedByClient[slot] = true;
        if (gBufferInfoSet) {
            env->CallVoidMethod(jinfo, gBufferInfoSet, 0, 0, 0LL, BUFFER_FLAG_END_OF_STREAM);
            if (env->ExceptionCheck()) env->ExceptionClear();
        }
        return slot;
    }

    return INFO_TRY_AGAIN_LATER;
}

static inline uint8_t clampU8(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static bool yuv420pToRgba(const AVFrame* f, uint8_t* dst, int dstW, int dstH) {
    if (!f || !dst || dstW <= 0 || dstH <= 0) return false;
    if (f->format != AV_PIX_FMT_YUV420P && f->format != AV_PIX_FMT_YUVJ420P) {
        return false;
    }
    const int srcW = f->width;
    const int srcH = f->height;
    if (srcW <= 0 || srcH <= 0) return false;
    const uint8_t* yPlane = f->data[0];
    const uint8_t* uPlane = f->data[1];
    const uint8_t* vPlane = f->data[2];
    const int yStride = f->linesize[0];
    const int uStride = f->linesize[1];
    const int vStride = f->linesize[2];
    if (!yPlane || !uPlane || !vPlane || yStride <= 0 || uStride <= 0 || vStride <= 0) {
        return false;
    }

    uint32_t* dstPx = reinterpret_cast<uint32_t*>(dst);
    const int xStepFixed = (srcW << 16) / dstW;

    for (int y = 0; y < dstH; y++) {
        const int sy = (dstH == srcH) ? y : ((y * srcH) / dstH);
        const uint8_t* yRow = yPlane + sy * yStride;
        const uint8_t* uRow = uPlane + (sy >> 1) * uStride;
        const uint8_t* vRow = vPlane + (sy >> 1) * vStride;
        uint32_t* outRow = dstPx + y * dstW;

        if (dstW == srcW) {
            for (int x = 0; x < dstW; x++) {
                const int cx = x >> 1;
                const int c = static_cast<int>(yRow[x]) - 16;
                const int d = static_cast<int>(uRow[cx]) - 128;
                const int e = static_cast<int>(vRow[cx]) - 128;
                const int c298 = 298 * c + 128;
                const uint32_t r = clampU8((c298 + 409 * e) >> 8);
                const uint32_t g = clampU8((c298 - 100 * d - 208 * e) >> 8);
                const uint32_t b = clampU8((c298 + 516 * d) >> 8);
                outRow[x] = 0xFF000000u | (b << 16) | (g << 8) | r;
            }
        } else {
            int xFixed = 0;
            for (int x = 0; x < dstW; x++) {
                const int sx = xFixed >> 16;
                xFixed += xStepFixed;
                const int cx = sx >> 1;
                const int c = static_cast<int>(yRow[sx]) - 16;
                const int d = static_cast<int>(uRow[cx]) - 128;
                const int e = static_cast<int>(vRow[cx]) - 128;
                const int c298 = 298 * c + 128;
                const uint32_t r = clampU8((c298 + 409 * e) >> 8);
                const uint32_t g = clampU8((c298 - 100 * d - 208 * e) >> 8);
                const uint32_t b = clampU8((c298 + 516 * d) >> 8);
                outRow[x] = 0xFF000000u | (b << 16) | (g << 8) | r;
            }
        }
    }
    return true;
}

static void mc_releaseOutputBuffer(JNIEnv* env, jobject thiz, jint index,
                                   jboolean render, jboolean /*updatePts*/, jlong /*timeNs*/) {
    Bb10MediaCodec* mc = getCodec(env, thiz);
    if (!mc || index < 0 || index >= Bb10MediaCodec::kNumSlots) return;

    AVFrame* frameToRender = nullptr;
    jobject surfLocal = nullptr;
    int64_t nowMs = monotonicMs();
    bool doRender = (render != JNI_FALSE);
    bool forcedRender = false;

    {
        std::lock_guard<std::mutex> lk(mc->mu);
        mc->outOwnedByClient[index] = false;
        mc->outSlotSizes[index] = 0;
        frameToRender = mc->outSlotFrames[index];
        mc->outSlotFrames[index] = nullptr;
        if (mc->isVideo && mc->surfaceRef && frameToRender) {
            if (!doRender && (mc->lastRenderMs == 0 || (nowMs - mc->lastRenderMs) >= 55)) {
                doRender = true;
                forcedRender = true;
            }
            if (doRender) {
                mc->lastRenderMs = nowMs;
                surfLocal = env->NewLocalRef(mc->surfaceRef);
                if (forcedRender) {
                    mc->videoFramesForced++;
                }
            } else {
                mc->videoFramesDropped++;
                int total = mc->videoFramesRendered + mc->videoFramesDropped;
                if (total == 1 || total == 5 || total == 15 || (total % 30 == 0)) {
                    fprintf(stderr, "MEDIA_JNI video_stats %s rendered=%d forced=%d dropped=%d %dx%d->drop\n",
                            mc->codecName.c_str(), mc->videoFramesRendered, mc->videoFramesForced,
                            mc->videoFramesDropped, frameToRender->width, frameToRender->height);
                }
            }
        }
    }

    if (doRender && frameToRender && surfLocal && gSurfaceCls && gSurfaceOnVideoFrame) {
        int srcW = frameToRender->width;
        int srcH = frameToRender->height;
        if (srcW > 0 && srcH > 0) {
            int dstW = srcW;
            int dstH = srcH;
            // Keep a small real preview for offscreen draws and texture snapshots.
            // Full-resolution YUV bypasses Java and is consumed on the EGL thread.
            static const YuvSink yuv;
            const bool gpu = gSurfaceGetFrame && bb10_yuv_size(srcW, srcH,
                    frameToRender->data, frameToRender->linesize) != 0
                    && std::max(srcW, srcH) >= kPreviewEdge && yuv.available();
            const int kMaxDim = gpu ? kPreviewEdge : 540;
            if (dstW > kMaxDim || dstH > kMaxDim) {
                if (dstW >= dstH) {
                    dstH = std::max(2, (dstH * kMaxDim / dstW) & ~1);
                    dstW = kMaxDim;
                } else {
                    dstW = std::max(2, (dstW * kMaxDim / dstH) & ~1);
                    dstH = kMaxDim;
                }
            }

            std::unique_lock<std::mutex> lk(mc->mu);
            size_t bytes = static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4;
            mc->rgbaScratch.resize(bytes);
            bool ok = yuv420pToRgba(frameToRender, mc->rgbaScratch.data(), dstW, dstH);
            if (ok) {
                mc->videoFramesRendered++;
                int cnt = mc->videoFramesRendered;
                int total = cnt + mc->videoFramesDropped;
                if (total == 1 || total == 5 || total == 15 || (total % 30 == 0) ||
                    cnt == 1 || cnt == 15 || (cnt % 30 == 0)) {
                    fprintf(stderr, "MEDIA_JNI video_stats %s rendered=%d forced=%d dropped=%d %dx%d->%dx%d\n",
                            mc->codecName.c_str(), cnt, mc->videoFramesForced, mc->videoFramesDropped,
                            srcW, srcH, dstW, dstH);
                }
                mc->loggedFirstVideoFrame = true;
            }
            jobject dbb = ok ? env->NewDirectByteBuffer(mc->rgbaScratch.data(), static_cast<jlong>(bytes)) : nullptr;
            lk.unlock();
            if (dbb) {
                env->CallStaticVoidMethod(gSurfaceCls, gSurfaceOnVideoFrame,
                        surfLocal, dbb, static_cast<jint>(dstW), static_cast<jint>(dstH));
                if (gpu && !env->ExceptionCheck()) {
                    jobject preview = env->CallStaticObjectMethod(gSurfaceCls, gSurfaceGetFrame, surfLocal);
                    if (preview) {
                        BbVideoRange range = frameToRender->color_range == AVCOL_RANGE_JPEG ||
                                frameToRender->format == AV_PIX_FMT_YUVJ420P ? BB_FULL :
                                frameToRender->colorspace == AVCOL_SPC_BT709 ? BB_709 : BB_601;
                        yuv.queue(env, preview, srcW, srcH, range,
                                      frameToRender->data, frameToRender->linesize);
                        env->DeleteLocalRef(preview);
                    }
                }
                if (env->ExceptionCheck()) {
                    env->ExceptionDescribe();
                    env->ExceptionClear();
                }
                env->DeleteLocalRef(dbb);
            }
        }
    }

    if (surfLocal) env->DeleteLocalRef(surfLocal);
    if (frameToRender) av_frame_free(&frameToRender);
    mc->cv.notify_all();
}

static void noop_static(JNIEnv*, jclass) {}
static void noop_instance(JNIEnv*, jobject) {}
static void mp_native_setup(JNIEnv*, jobject, jobject) {}
static void mp_void_obj(JNIEnv*, jobject, jobject) {}
static void mp_void_obj_obj_obj_obj(JNIEnv*, jobject, jobject, jobject, jobject, jobject) {}
static void mp_void_obj_jj(JNIEnv*, jobject, jobject, jlong, jlong) {}
static void mp_void_i(JNIEnv*, jobject, jint) {}
static void mp_void_z(JNIEnv*, jobject, jboolean) {}
static void mp_void_f(JNIEnv*, jobject, jfloat) {}
static void mp_void_ff(JNIEnv*, jobject, jfloat, jfloat) {}
static jint mp_int_zero(JNIEnv*, jobject) { return 0; }
static jint mp_int_stream_music(JNIEnv*, jobject) { return 3; }
static jint mp_int_obj(JNIEnv*, jobject, jobject) { return 0; }
static jint mp_int_obj_obj(JNIEnv*, jobject, jobject, jobject) { return 0; }
static jint mp_int_obj_i(JNIEnv*, jobject, jobject, jint) { return 0; }
static jint mp_static_int_obj(JNIEnv*, jclass, jobject) { return 0; }
static jboolean mp_bool_false(JNIEnv*, jobject) { return JNI_FALSE; }
static jboolean mp_bool_i_obj(JNIEnv*, jobject, jint, jobject) { return JNI_FALSE; }
static jboolean mp_bool_zz_obj(JNIEnv*, jobject, jboolean, jboolean, jobject) { return JNI_FALSE; }
static jobject mp_obj_null(JNIEnv*, jobject) { return nullptr; }

static const JNINativeMethod gNativeInitOnly[] = {
    { const_cast<char*>("native_init"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_static) },
};
static const JNINativeMethod gNativeClassInitOnly[] = {
    { const_cast<char*>("nativeClassInit"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_static) },
};
static const JNINativeMethod gExifInterfaceMethods[] = {
    { const_cast<char*>("nativeInitRaw"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_static) },
};

static const JNINativeMethod gMediaCodecListMethods[] = {
    { const_cast<char*>("native_init"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_static) },
    { const_cast<char*>("native_getCodecCount"), const_cast<char*>("()I"), reinterpret_cast<void*>(&mcl_getCodecCount) },
    { const_cast<char*>("getCodecName"), const_cast<char*>("(I)Ljava/lang/String;"), reinterpret_cast<void*>(&mcl_getCodecName) },
    { const_cast<char*>("isEncoder"), const_cast<char*>("(I)Z"), reinterpret_cast<void*>(&mcl_isEncoder) },
    { const_cast<char*>("getSupportedTypes"), const_cast<char*>("(I)[Ljava/lang/String;"), reinterpret_cast<void*>(&mcl_getSupportedTypes) },
    { const_cast<char*>("getCodecCapabilities"), const_cast<char*>("(ILjava/lang/String;)Landroid/media/MediaCodecInfo$CodecCapabilities;"), reinterpret_cast<void*>(&mcl_getCodecCapabilities) },
    { const_cast<char*>("findCodecByName"), const_cast<char*>("(Ljava/lang/String;)I"), reinterpret_cast<void*>(&mcl_findCodecByName) },
    { const_cast<char*>("native_getGlobalSettings"), const_cast<char*>("()Ljava/util/Map;"), reinterpret_cast<void*>(&mcl_getGlobalSettings) },
};

static const JNINativeMethod gMediaCodecMethods[] = {
    { const_cast<char*>("native_init"), const_cast<char*>("()V"), reinterpret_cast<void*>(&mc_native_init) },
    { const_cast<char*>("native_setup"), const_cast<char*>("(Ljava/lang/String;ZZ)V"), reinterpret_cast<void*>(&mc_native_setup) },
    { const_cast<char*>("native_configure"), const_cast<char*>("([Ljava/lang/String;[Ljava/lang/Object;Landroid/view/Surface;Landroid/media/MediaCrypto;I)V"), reinterpret_cast<void*>(&mc_native_configure) },
    { const_cast<char*>("native_start"), const_cast<char*>("()V"), reinterpret_cast<void*>(&mc_native_start) },
    { const_cast<char*>("native_stop"), const_cast<char*>("()V"), reinterpret_cast<void*>(&mc_native_stop) },
    { const_cast<char*>("native_flush"), const_cast<char*>("()V"), reinterpret_cast<void*>(&mc_native_flush) },
    { const_cast<char*>("native_reset"), const_cast<char*>("()V"), reinterpret_cast<void*>(&mc_native_reset) },
    { const_cast<char*>("native_release"), const_cast<char*>("()V"), reinterpret_cast<void*>(&mc_native_release) },
    { const_cast<char*>("native_finalize"), const_cast<char*>("()V"), reinterpret_cast<void*>(&mc_native_finalize) },
    { const_cast<char*>("native_setSurface"), const_cast<char*>("(Landroid/view/Surface;)V"), reinterpret_cast<void*>(&mc_native_setSurface) },
    { const_cast<char*>("native_setCallback"), const_cast<char*>("(Landroid/media/MediaCodec$Callback;)V"), reinterpret_cast<void*>(&mc_native_setCallback) },
    { const_cast<char*>("native_enableOnFrameRenderedListener"), const_cast<char*>("(Z)V"), reinterpret_cast<void*>(&mc_native_enableOnFrameRenderedListener) },
    { const_cast<char*>("setVideoScalingMode"), const_cast<char*>("(I)V"), reinterpret_cast<void*>(&mc_setVideoScalingMode) },
    { const_cast<char*>("setParameters"), const_cast<char*>("([Ljava/lang/String;[Ljava/lang/Object;)V"), reinterpret_cast<void*>(&mc_setParameters) },
    { const_cast<char*>("getName"), const_cast<char*>("()Ljava/lang/String;"), reinterpret_cast<void*>(&mc_getName) },
    { const_cast<char*>("getFormatNative"), const_cast<char*>("(Z)Ljava/util/Map;"), reinterpret_cast<void*>(&mc_getFormatNative) },
    { const_cast<char*>("getOutputFormatNative"), const_cast<char*>("(I)Ljava/util/Map;"), reinterpret_cast<void*>(&mc_getOutputFormatNative) },
    { const_cast<char*>("getBuffers"), const_cast<char*>("(Z)[Ljava/nio/ByteBuffer;"), reinterpret_cast<void*>(&mc_getBuffers) },
    { const_cast<char*>("getBuffer"), const_cast<char*>("(ZI)Ljava/nio/ByteBuffer;"), reinterpret_cast<void*>(&mc_getBuffer) },
    { const_cast<char*>("native_dequeueInputBuffer"), const_cast<char*>("(J)I"), reinterpret_cast<void*>(&mc_dequeueInputBuffer) },
    { const_cast<char*>("native_queueInputBuffer"), const_cast<char*>("(IIIJI)V"), reinterpret_cast<void*>(&mc_native_queueInputBuffer) },
    { const_cast<char*>("native_dequeueOutputBuffer"), const_cast<char*>("(Landroid/media/MediaCodec$BufferInfo;J)I"), reinterpret_cast<void*>(&mc_native_dequeueOutputBuffer) },
    { const_cast<char*>("releaseOutputBuffer"), const_cast<char*>("(IZZJ)V"), reinterpret_cast<void*>(&mc_releaseOutputBuffer) },
};

static const JNINativeMethod gMediaExtractorMethods[] = {
    { const_cast<char*>("native_init"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_static) },
    { const_cast<char*>("native_setup"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_instance) },
};

static const JNINativeMethod gMediaPlayerMethods[] = {
    { const_cast<char*>("native_init"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_static) },
    { const_cast<char*>("native_setup"), const_cast<char*>("(Ljava/lang/Object;)V"), reinterpret_cast<void*>(&mp_native_setup) },
    { const_cast<char*>("native_finalize"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_instance) },
    { const_cast<char*>("_setVideoSurface"), const_cast<char*>("(Landroid/view/Surface;)V"), reinterpret_cast<void*>(&mp_void_obj) },
    { const_cast<char*>("nativeSetDataSource"), const_cast<char*>("(Landroid/os/IBinder;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)V"), reinterpret_cast<void*>(&mp_void_obj_obj_obj_obj) },
    { const_cast<char*>("_setDataSource"), const_cast<char*>("(Ljava/io/FileDescriptor;JJ)V"), reinterpret_cast<void*>(&mp_void_obj_jj) },
    { const_cast<char*>("_setDataSource"), const_cast<char*>("(Landroid/media/MediaDataSource;)V"), reinterpret_cast<void*>(&mp_void_obj) },
    { const_cast<char*>("_prepare"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_instance) },
    { const_cast<char*>("prepareAsync"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_instance) },
    { const_cast<char*>("_start"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_instance) },
    { const_cast<char*>("_getAudioStreamType"), const_cast<char*>("()I"), reinterpret_cast<void*>(&mp_int_stream_music) },
    { const_cast<char*>("_stop"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_instance) },
    { const_cast<char*>("_pause"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_instance) },
    { const_cast<char*>("getVideoWidth"), const_cast<char*>("()I"), reinterpret_cast<void*>(&mp_int_zero) },
    { const_cast<char*>("getVideoHeight"), const_cast<char*>("()I"), reinterpret_cast<void*>(&mp_int_zero) },
    { const_cast<char*>("isPlaying"), const_cast<char*>("()Z"), reinterpret_cast<void*>(&mp_bool_false) },
    { const_cast<char*>("setPlaybackParams"), const_cast<char*>("(Landroid/media/PlaybackParams;)V"), reinterpret_cast<void*>(&mp_void_obj) },
    { const_cast<char*>("getPlaybackParams"), const_cast<char*>("()Landroid/media/PlaybackParams;"), reinterpret_cast<void*>(&mp_obj_null) },
    { const_cast<char*>("setSyncParams"), const_cast<char*>("(Landroid/media/SyncParams;)V"), reinterpret_cast<void*>(&mp_void_obj) },
    { const_cast<char*>("getSyncParams"), const_cast<char*>("()Landroid/media/SyncParams;"), reinterpret_cast<void*>(&mp_obj_null) },
    { const_cast<char*>("seekTo"), const_cast<char*>("(I)V"), reinterpret_cast<void*>(&mp_void_i) },
    { const_cast<char*>("getCurrentPosition"), const_cast<char*>("()I"), reinterpret_cast<void*>(&mp_int_zero) },
    { const_cast<char*>("getDuration"), const_cast<char*>("()I"), reinterpret_cast<void*>(&mp_int_zero) },
    { const_cast<char*>("setNextMediaPlayer"), const_cast<char*>("(Landroid/media/MediaPlayer;)V"), reinterpret_cast<void*>(&mp_void_obj) },
    { const_cast<char*>("_release"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_instance) },
    { const_cast<char*>("_reset"), const_cast<char*>("()V"), reinterpret_cast<void*>(&noop_instance) },
    { const_cast<char*>("_setAudioStreamType"), const_cast<char*>("(I)V"), reinterpret_cast<void*>(&mp_void_i) },
    { const_cast<char*>("setParameter"), const_cast<char*>("(ILandroid/os/Parcel;)Z"), reinterpret_cast<void*>(&mp_bool_i_obj) },
    { const_cast<char*>("setLooping"), const_cast<char*>("(Z)V"), reinterpret_cast<void*>(&mp_void_z) },
    { const_cast<char*>("isLooping"), const_cast<char*>("()Z"), reinterpret_cast<void*>(&mp_bool_false) },
    { const_cast<char*>("_setVolume"), const_cast<char*>("(FF)V"), reinterpret_cast<void*>(&mp_void_ff) },
    { const_cast<char*>("setAudioSessionId"), const_cast<char*>("(I)V"), reinterpret_cast<void*>(&mp_void_i) },
    { const_cast<char*>("getAudioSessionId"), const_cast<char*>("()I"), reinterpret_cast<void*>(&mp_int_zero) },
    { const_cast<char*>("attachAuxEffect"), const_cast<char*>("(I)V"), reinterpret_cast<void*>(&mp_void_i) },
    { const_cast<char*>("_setAuxEffectSendLevel"), const_cast<char*>("(F)V"), reinterpret_cast<void*>(&mp_void_f) },
    { const_cast<char*>("native_invoke"), const_cast<char*>("(Landroid/os/Parcel;Landroid/os/Parcel;)I"), reinterpret_cast<void*>(&mp_int_obj_obj) },
    { const_cast<char*>("native_getMetadata"), const_cast<char*>("(ZZLandroid/os/Parcel;)Z"), reinterpret_cast<void*>(&mp_bool_zz_obj) },
    { const_cast<char*>("native_setMetadataFilter"), const_cast<char*>("(Landroid/os/Parcel;)I"), reinterpret_cast<void*>(&mp_int_obj) },
    { const_cast<char*>("native_pullBatteryData"), const_cast<char*>("(Landroid/os/Parcel;)I"), reinterpret_cast<void*>(&mp_static_int_obj) },
    { const_cast<char*>("native_setRetransmitEndpoint"), const_cast<char*>("(Ljava/lang/String;I)I"), reinterpret_cast<void*>(&mp_int_obj_i) },
};

} // namespace

extern "C" JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void*) {
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK || !env) {
        return JNI_ERR;
    }

    reg(env, "android/media/MediaCodecList", gMediaCodecListMethods, NELEM(gMediaCodecListMethods));
    reg(env, "android/media/MediaCodec", gMediaCodecMethods, NELEM(gMediaCodecMethods));
    reg(env, "android/media/MediaExtractor", gMediaExtractorMethods, NELEM(gMediaExtractorMethods));
    reg(env, "android/media/MediaPlayer", gMediaPlayerMethods, NELEM(gMediaPlayerMethods));

    static const char* kInitOnlyClasses[] = {
        "android/media/MediaMetadataRetriever",
        "android/media/MediaRecorder",
        "android/media/MediaCrypto",
        "android/media/MediaDrm",
        "android/media/MediaSync",
        "android/media/MediaHTTPConnection",
        "android/media/MediaScanner",
        "android/media/CamcorderProfile",
        "android/media/CameraProfile",
        "android/media/DecoderCapabilities",
        "android/media/EncoderCapabilities",
    };
    for (int i = 0; i < NELEM(kInitOnlyClasses); i++) {
        reg(env, kInitOnlyClasses[i], gNativeInitOnly, NELEM(gNativeInitOnly));
    }

    reg(env, "android/media/ImageReader", gNativeClassInitOnly, NELEM(gNativeClassInitOnly));
    reg(env, "android/media/ImageWriter", gNativeClassInitOnly, NELEM(gNativeClassInitOnly));
    reg(env, "android/media/ExifInterface", gExifInterfaceMethods, NELEM(gExifInterfaceMethods));

    return JNI_VERSION_1_6;
}
