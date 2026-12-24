#include <jni.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include <sys/asoundlib.h>
#include <nativehelper/JNIHelp.h>

#ifndef NELEM
#define NELEM(x) (static_cast<int>(sizeof(x) / sizeof((x)[0])))
#endif

namespace {

static int64_t monotonic_ns() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
}

// Dynamic QNX ALSA loader (libasound.so.2)
struct QnxAlsaApi {
    void* lib = nullptr;
    bool attempted = false;
    int (*open_preferred)(snd_pcm_t**, int*, int*, int) = nullptr;
    int (*close_fn)(snd_pcm_t*) = nullptr;
    int (*plugin_info)(snd_pcm_t*, snd_pcm_channel_info_t*) = nullptr;
    int (*plugin_params)(snd_pcm_t*, snd_pcm_channel_params_t*) = nullptr;
    int (*plugin_prepare)(snd_pcm_t*, int) = nullptr;
    ssize_t (*plugin_write)(snd_pcm_t*, const void*, size_t) = nullptr;
    int (*plugin_flush)(snd_pcm_t*, int) = nullptr;
    int (*playback_pause)(snd_pcm_t*) = nullptr;
    int (*playback_resume)(snd_pcm_t*) = nullptr;
    int (*plugin_status)(snd_pcm_t*, snd_pcm_channel_status_t*) = nullptr;
    std::mutex mu;

    bool init() {
        std::lock_guard<std::mutex> lk(mu);
        if (attempted) return lib != nullptr && open_preferred && plugin_write;
        attempted = true;
        lib = dlopen("libasound.so.2", RTLD_LAZY);
        if (!lib) lib = dlopen("libasound.so", RTLD_LAZY);
        if (!lib) {
            fprintf(stderr, "QNX_AUDIO dlopen libasound failed: %s\n", dlerror());
            return false;
        }
        open_preferred = reinterpret_cast<decltype(open_preferred)>(dlsym(lib, "snd_pcm_open_preferred"));
        close_fn = reinterpret_cast<decltype(close_fn)>(dlsym(lib, "snd_pcm_close"));
        plugin_info = reinterpret_cast<decltype(plugin_info)>(dlsym(lib, "snd_pcm_plugin_info"));
        plugin_params = reinterpret_cast<decltype(plugin_params)>(dlsym(lib, "snd_pcm_plugin_params"));
        plugin_prepare = reinterpret_cast<decltype(plugin_prepare)>(dlsym(lib, "snd_pcm_plugin_prepare"));
        plugin_write = reinterpret_cast<decltype(plugin_write)>(dlsym(lib, "snd_pcm_plugin_write"));
        plugin_flush = reinterpret_cast<decltype(plugin_flush)>(dlsym(lib, "snd_pcm_plugin_flush"));
        playback_pause = reinterpret_cast<decltype(playback_pause)>(dlsym(lib, "snd_pcm_playback_pause"));
        playback_resume = reinterpret_cast<decltype(playback_resume)>(dlsym(lib, "snd_pcm_playback_resume"));
        plugin_status = reinterpret_cast<decltype(plugin_status)>(dlsym(lib, "snd_pcm_plugin_status"));
        bool ok = (open_preferred && close_fn && plugin_params && plugin_prepare && plugin_write);
        if (!ok) {
            fprintf(stderr, "QNX_AUDIO dlsym incomplete\n");
        }
        return ok;
    }
};

static QnxAlsaApi gAlsa;
static jfieldID gFieldNativeTrack = nullptr;
static std::atomic<int> gNextSessionId{1};

enum {
    ANDROID_ENCODING_PCM_16BIT = 2,
    ANDROID_ENCODING_PCM_8BIT = 3,
    ANDROID_ENCODING_PCM_FLOAT = 4,
};

struct QnxAudioTrackState {
    std::mutex mu;
    snd_pcm_t* pcm = nullptr;
    int sampleRate = 48000;
    int channels = 2;
    int androidFormat = ANDROID_ENCODING_PCM_16BIT;
    int bufferFrames = 4096;
    float leftVol = 1.0f;
    float rightVol = 1.0f;
    float speed = 1.0f;
    float pitch = 1.0f;

    bool playing = false;
    bool paused = false;
    int64_t framesWritten = 0;
    int64_t framesPlayedBase = 0;
    int64_t playStartNs = 0;
    uint32_t underruns = 0;
    int markerPos = 0;
    int posUpdatePeriod = 0;
    bool released = false;
    bool loggedStart = false;
    bool loggedFirstWrite = false;

    std::vector<int16_t> scratchPcm;
    std::condition_variable cv;
    static constexpr size_t kRingCap = 262144; // 256 KB (~1.5s @ 44.1kHz stereo S16)
    std::vector<uint8_t> ring;
    size_t ringRead = 0;
    size_t ringWrite = 0;
    size_t ringUsed = 0;
    bool needPcmFlush = false;
    bool needPcmPause = false;
    bool needPcmResume = false;
    bool stopThread = false;
    bool writerStarted = false;
    std::thread writerThread;
    int alsaWriteChunks = 0;

    int inputBytesPerFrame() const {
        int bps = 2;
        if (androidFormat == ANDROID_ENCODING_PCM_8BIT) bps = 1;
        else if (androidFormat == ANDROID_ENCODING_PCM_FLOAT) bps = 4;
        return channels * bps;
    }

    int64_t computedFramesPlayedLocked() const {
        int64_t pos = framesPlayedBase;
        if (playing && !paused && playStartNs > 0) {
            int64_t elapsedNs = monotonic_ns() - playStartNs;
            if (elapsedNs > 0) {
                int64_t advanced = (elapsedNs * static_cast<int64_t>(sampleRate)) / 1000000000LL;
                pos += advanced;
            }
        }
        if (pos > framesWritten) pos = framesWritten;
        return pos;
    }

    void openPcmLocked() {
        if (pcm) return;
        if (!gAlsa.init()) return;
        int card = -1, dev = -1;
        snd_pcm_t* handle = nullptr;
        int rc = gAlsa.open_preferred(&handle, &card, &dev, SND_PCM_OPEN_PLAYBACK);
        if (rc != 0 || !handle) {
            fprintf(stderr, "QNX_AUDIO snd_pcm_open_preferred failed rc=%d\n", rc);
            return;
        }
        if (gAlsa.plugin_info) {
            snd_pcm_channel_info_t info {};
            info.channel = SND_PCM_CHANNEL_PLAYBACK;
            gAlsa.plugin_info(handle, &info);
        }
        snd_pcm_channel_params_t params {};
        params.channel = SND_PCM_CHANNEL_PLAYBACK;
        params.mode = SND_PCM_MODE_BLOCK;
        params.start_mode = SND_PCM_START_DATA;
        params.stop_mode = SND_PCM_STOP_STOP;
        params.format.interleave = 1;
        params.format.format = SND_PCM_SFMT_S16_LE;
        params.format.rate = sampleRate;
        params.format.voices = channels;
        int fragBytes = 4096;
        if (fragBytes < channels * 512) fragBytes = channels * 512;
        params.buf.block.frag_size = fragBytes;
        params.buf.block.frags_min = 1;
        params.buf.block.frags_max = 8;

        rc = gAlsa.plugin_params(handle, &params);
        if (rc != 0) {
            fprintf(stderr, "QNX_AUDIO snd_pcm_plugin_params rate=%d ch=%d failed rc=%d\n",
                    sampleRate, channels, rc);
            gAlsa.close_fn(handle);
            return;
        }
        rc = gAlsa.plugin_prepare(handle, SND_PCM_CHANNEL_PLAYBACK);
        if (rc != 0) {
            fprintf(stderr, "QNX_AUDIO snd_pcm_plugin_prepare failed rc=%d\n", rc);
            gAlsa.close_fn(handle);
            return;
        }
        pcm = handle;
    }

    void closePcmLocked() {
        if (pcm) {
            if (gAlsa.plugin_flush) gAlsa.plugin_flush(pcm, SND_PCM_CHANNEL_PLAYBACK);
            if (gAlsa.close_fn) gAlsa.close_fn(pcm);
            pcm = nullptr;
        }
    }

    void startWriterLocked() {
        if (!writerStarted && pcm && !stopThread) {
            if (ring.size() != kRingCap) ring.resize(kRingCap);
            writerStarted = true;
            writerThread = std::thread([this]() { this->writerLoop(); });
        }
    }

    void stopWriterAndClose() {
        std::thread toJoin;
        {
            std::lock_guard<std::mutex> lk(mu);
            stopThread = true;
            playing = false;
            if (writerStarted && writerThread.joinable()) {
                toJoin = std::move(writerThread);
            }
            writerStarted = false;
            cv.notify_all();
        }
        if (toJoin.joinable()) {
            toJoin.join();
        }
        std::lock_guard<std::mutex> lk(mu);
        closePcmLocked();
        ringRead = 0;
        ringWrite = 0;
        ringUsed = 0;
        needPcmFlush = false;
        needPcmPause = false;
        needPcmResume = false;
        stopThread = false;
    }

    void writerLoop() {
        uint8_t chunk[4096];
        std::unique_lock<std::mutex> lk(mu);
        while (!stopThread) {
            cv.wait(lk, [&]() {
                return stopThread || needPcmFlush || needPcmPause || needPcmResume ||
                       (pcm && playing && !paused && ringUsed > 0);
            });
            if (stopThread) break;

            if (needPcmFlush) {
                needPcmFlush = false;
                snd_pcm_t* p = pcm;
                lk.unlock();
                if (p && gAlsa.plugin_flush) {
                    gAlsa.plugin_flush(p, SND_PCM_CHANNEL_PLAYBACK);
                    if (gAlsa.plugin_prepare) gAlsa.plugin_prepare(p, SND_PCM_CHANNEL_PLAYBACK);
                }
                lk.lock();
                continue;
            }
            if (needPcmPause) {
                needPcmPause = false;
                snd_pcm_t* p = pcm;
                lk.unlock();
                if (p && gAlsa.playback_pause) {
                    gAlsa.playback_pause(p);
                }
                lk.lock();
                continue;
            }
            if (needPcmResume) {
                needPcmResume = false;
                snd_pcm_t* p = pcm;
                lk.unlock();
                if (p && gAlsa.playback_resume) {
                    gAlsa.playback_resume(p);
                }
                lk.lock();
                continue;
            }
            if (!pcm || !playing || paused || ringUsed == 0) {
                continue;
            }

            size_t frameBytes = static_cast<size_t>(channels) * 2;
            size_t maxN = (sizeof(chunk) / frameBytes) * frameBytes;
            size_t n = std::min(ringUsed, maxN);
            n = (n / frameBytes) * frameBytes;
            if (n == 0) continue;

            size_t first = std::min(n, kRingCap - ringRead);
            memcpy(chunk, ring.data() + ringRead, first);
            if (n > first) {
                memcpy(chunk + first, ring.data(), n - first);
            }
            ringRead = (ringRead + n) % kRingCap;
            ringUsed -= n;
            snd_pcm_t* p = pcm;
            cv.notify_all();
            lk.unlock();

            size_t writtenBytes = 0;
            uint32_t newUnderruns = 0;
            for (int attempt = 0; attempt < 2 && writtenBytes < n; attempt++) {
                ssize_t w = gAlsa.plugin_write(p, chunk + writtenBytes, n - writtenBytes);
                if (w > 0) {
                    writtenBytes += static_cast<size_t>(w);
                }
                if (writtenBytes < n) {
                    if (gAlsa.plugin_status) {
                        snd_pcm_channel_status_t st {};
                        st.channel = SND_PCM_CHANNEL_PLAYBACK;
                        if (gAlsa.plugin_status(p, &st) == 0) {
                            if (st.status == SND_PCM_STATUS_UNDERRUN) newUnderruns++;
                            if (st.status == SND_PCM_STATUS_UNDERRUN ||
                                st.status == SND_PCM_STATUS_ERROR ||
                                st.status == SND_PCM_STATUS_CHANGE ||
                                st.status == SND_PCM_STATUS_READY) {
                                gAlsa.plugin_prepare(p, SND_PCM_CHANNEL_PLAYBACK);
                                continue;
                            }
                        }
                    }
                    break;
                }
            }

            lk.lock();
            underruns += newUnderruns;
            alsaWriteChunks++;
            if (alsaWriteChunks == 1 || alsaWriteChunks == 50 || (alsaWriteChunks % 200 == 0)) {
                fprintf(stderr, "QNX_AUDIO writer chunks=%d underruns=%u\n",
                        alsaWriteChunks, underruns);
            }
        }
    }

    int writeS16FramesLocked(const int16_t* s16, int frames, bool blocking, std::unique_lock<std::mutex>& lk) {
        if (frames <= 0) return 0;
        const size_t frameBytes = static_cast<size_t>(channels) * 2;
        const int16_t* writePtr = s16;

        // Apply software gain only if attenuated
        if (leftVol < 0.999f || rightVol < 0.999f) {
            size_t totalSamples = static_cast<size_t>(frames) * static_cast<size_t>(channels);
            scratchPcm.resize(totalSamples);
            for (int f = 0; f < frames; f++) {
                for (int c = 0; c < channels; c++) {
                    float g = (c == 0) ? leftVol : rightVol;
                    if (channels == 1) g = 0.5f * (leftVol + rightVol);
                    int32_t v = static_cast<int32_t>(s16[f * channels + c] * g);
                    if (v > 32767) v = 32767;
                    if (v < -32768) v = -32768;
                    scratchPcm[f * channels + c] = static_cast<int16_t>(v);
                }
            }
            writePtr = scratchPcm.data();
        }

        if (!pcm) {
            // Silent wall-clock fallback so ExoPlayer A/V clock continues smoothly even if audio hw busy
            framesWritten += frames;
            if (blocking) {
                int64_t aheadFrames = framesWritten - computedFramesPlayedLocked();
                if (aheadFrames > bufferFrames) {
                    int64_t waitUs = ((aheadFrames - bufferFrames) * 1000000LL) / sampleRate;
                    if (waitUs > 50000) waitUs = 50000;
                    if (waitUs > 0) usleep(static_cast<useconds_t>(waitUs));
                }
            }
            return frames;
        }

        startWriterLocked();
        const size_t totalBytes = static_cast<size_t>(frames) * frameBytes;
        const uint8_t* srcBytes = reinterpret_cast<const uint8_t*>(writePtr);

        auto pushToRing = [&](const uint8_t* src, size_t n) {
            size_t first = std::min(n, kRingCap - ringWrite);
            memcpy(ring.data() + ringWrite, src, first);
            if (n > first) {
                memcpy(ring.data(), src + first, n - first);
            }
            ringWrite = (ringWrite + n) % kRingCap;
            ringUsed += n;
        };

        if (!blocking) {
            size_t avail = kRingCap - ringUsed;
            size_t canCopy = std::min(totalBytes, (avail / frameBytes) * frameBytes);
            if (canCopy == 0) return 0;
            pushToRing(srcBytes, canCopy);
            int copiedFrames = static_cast<int>(canCopy / frameBytes);
            framesWritten += copiedFrames;
            cv.notify_all();
            return copiedFrames;
        }

        size_t pushedBytes = 0;
        while (pushedBytes < totalBytes && !released && pcm) {
            size_t avail = kRingCap - ringUsed;
            size_t canCopy = std::min(totalBytes - pushedBytes, (avail / frameBytes) * frameBytes);
            if (canCopy > 0) {
                pushToRing(srcBytes + pushedBytes, canCopy);
                pushedBytes += canCopy;
                framesWritten += static_cast<int64_t>(canCopy / frameBytes);
                cv.notify_all();
            } else {
                cv.wait_for(lk, std::chrono::milliseconds(20));
                if (needPcmFlush || !playing) break;
            }
        }
        return static_cast<int>(pushedBytes / frameBytes);
    }
};

static QnxAudioTrackState* getState(JNIEnv* env, jobject thiz) {
    if (!gFieldNativeTrack || !thiz) return nullptr;
    return reinterpret_cast<QnxAudioTrackState*>(static_cast<uintptr_t>(env->GetLongField(thiz, gFieldNativeTrack)));
}

static jint at_native_setup(JNIEnv* env, jobject thiz, jobject weak_this, jobject /*attributes*/,
                           jintArray jSampleRate, jint channelMask, jint channelIndexMask,
                           jint audioFormat, jint buffSizeInBytes, jint /*mode*/,
                           jintArray jSessionId, jlong nativeTrackInJavaObj) {
    (void)weak_this;
    if (nativeTrackInJavaObj != 0) {
        env->SetLongField(thiz, gFieldNativeTrack, nativeTrackInJavaObj);
        return 0;
    }

    int rate = 48000;
    if (jSampleRate && env->GetArrayLength(jSampleRate) >= 1) {
        jint r = 0;
        env->GetIntArrayRegion(jSampleRate, 0, 1, &r);
        if (r > 0) rate = r;
        else env->SetIntArrayRegion(jSampleRate, 0, 1, &rate);
    }
    int channels = 2;
    if (channelIndexMask != 0) {
        channels = __builtin_popcount(static_cast<uint32_t>(channelIndexMask));
    } else if (channelMask != 0 && channelMask != 1) {
        int bits = __builtin_popcount(static_cast<uint32_t>(channelMask));
        if (bits >= 1 && bits <= 8) channels = bits;
    }
    if (channels < 1) channels = 1;
    if (channels > 2) channels = 2;

    if (jSessionId && env->GetArrayLength(jSessionId) >= 1) {
        jint sid = 0;
        env->GetIntArrayRegion(jSessionId, 0, 1, &sid);
        if (sid <= 0) {
            sid = gNextSessionId.fetch_add(1);
            env->SetIntArrayRegion(jSessionId, 0, 1, &sid);
        }
    }

    auto* st = new QnxAudioTrackState();
    st->sampleRate = rate;
    st->channels = channels;
    st->androidFormat = (audioFormat == ANDROID_ENCODING_PCM_8BIT || audioFormat == ANDROID_ENCODING_PCM_FLOAT)
                        ? audioFormat : ANDROID_ENCODING_PCM_16BIT;
    int bpf = st->inputBytesPerFrame();
    st->bufferFrames = (buffSizeInBytes > 0 && bpf > 0) ? (buffSizeInBytes / bpf) : 4096;
    if (st->bufferFrames < 512) st->bufferFrames = 512;

    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->openPcmLocked();
        fprintf(stderr, "QNX_AUDIO setup rate=%d ch=%d fmt=%d pcm=%p\n",
                st->sampleRate, st->channels, st->androidFormat, reinterpret_cast<void*>(st->pcm));
    }

    env->SetLongField(thiz, gFieldNativeTrack, static_cast<jlong>(reinterpret_cast<uintptr_t>(st)));
    return 0; // SUCCESS
}

static void at_native_release(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st) return;
    env->SetLongField(thiz, gFieldNativeTrack, 0);
    {
        std::lock_guard<std::mutex> lk(st->mu);
        st->released = true;
    }
    st->stopWriterAndClose();
    delete st;
}

static void at_native_finalize(JNIEnv* env, jobject thiz) {
    at_native_release(env, thiz);
}

static void at_native_start(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st) return;
    std::lock_guard<std::mutex> lk(st->mu);
    st->openPcmLocked();
    bool wasPaused = st->paused;
    st->playing = true;
    st->paused = false;
    st->playStartNs = monotonic_ns();
    if (st->writerStarted) {
        if (wasPaused) st->needPcmResume = true;
    } else if (wasPaused && st->pcm && gAlsa.playback_resume) {
        gAlsa.playback_resume(st->pcm);
    }
    st->startWriterLocked();
    st->cv.notify_all();
    if (!st->loggedStart) {
        st->loggedStart = true;
        fprintf(stderr, "QNX_AUDIO start rate=%d ch=%d pcm=%p\n",
                st->sampleRate, st->channels, reinterpret_cast<void*>(st->pcm));
    }
}

static void at_native_stop(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st) return;
    std::lock_guard<std::mutex> lk(st->mu);
    st->playing = false;
    st->paused = false;
    st->framesWritten = 0;
    st->framesPlayedBase = 0;
    st->playStartNs = 0;
    st->ringRead = 0;
    st->ringWrite = 0;
    st->ringUsed = 0;
    if (st->writerStarted) {
        st->needPcmFlush = true;
        st->cv.notify_all();
    } else if (st->pcm && gAlsa.plugin_flush) {
        gAlsa.plugin_flush(st->pcm, SND_PCM_CHANNEL_PLAYBACK);
        if (gAlsa.plugin_prepare) gAlsa.plugin_prepare(st->pcm, SND_PCM_CHANNEL_PLAYBACK);
    }
}

static void at_native_pause(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st) return;
    std::lock_guard<std::mutex> lk(st->mu);
    st->framesPlayedBase = st->computedFramesPlayedLocked();
    st->paused = true;
    st->playStartNs = 0;
    if (st->writerStarted) {
        st->needPcmPause = true;
        st->cv.notify_all();
    } else if (st->pcm && gAlsa.playback_pause) {
        gAlsa.playback_pause(st->pcm);
    }
}

static void at_native_flush(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st) return;
    std::lock_guard<std::mutex> lk(st->mu);
    st->framesWritten = 0;
    st->framesPlayedBase = 0;
    st->playStartNs = st->playing && !st->paused ? monotonic_ns() : 0;
    st->ringRead = 0;
    st->ringWrite = 0;
    st->ringUsed = 0;
    if (st->writerStarted) {
        st->needPcmFlush = true;
        st->cv.notify_all();
    } else if (st->pcm && gAlsa.plugin_flush) {
        gAlsa.plugin_flush(st->pcm, SND_PCM_CHANNEL_PLAYBACK);
        if (gAlsa.plugin_prepare) gAlsa.plugin_prepare(st->pcm, SND_PCM_CHANNEL_PLAYBACK);
    }
}

static int convertAndWriteBytes(QnxAudioTrackState* st, const uint8_t* raw, int sizeBytes,
                                int audioFormat, bool blocking, std::unique_lock<std::mutex>& lk) {
    int ch = st->channels;
    if (audioFormat == ANDROID_ENCODING_PCM_16BIT) {
        int frames = sizeBytes / (ch * 2);
        int writtenFrames = st->writeS16FramesLocked(reinterpret_cast<const int16_t*>(raw), frames, blocking, lk);
        return writtenFrames * ch * 2;
    } else if (audioFormat == ANDROID_ENCODING_PCM_8BIT) {
        int frames = sizeBytes / ch;
        std::vector<int16_t> tmp(static_cast<size_t>(frames) * static_cast<size_t>(ch));
        for (int i = 0; i < frames * ch; i++) {
            tmp[i] = static_cast<int16_t>((static_cast<int>(raw[i]) - 128) << 8);
        }
        int writtenFrames = st->writeS16FramesLocked(tmp.data(), frames, blocking, lk);
        return writtenFrames * ch;
    } else if (audioFormat == ANDROID_ENCODING_PCM_FLOAT) {
        int frames = sizeBytes / (ch * 4);
        const float* f = reinterpret_cast<const float*>(raw);
        std::vector<int16_t> tmp(static_cast<size_t>(frames) * static_cast<size_t>(ch));
        for (int i = 0; i < frames * ch; i++) {
            float v = f[i] * 32767.0f;
            if (v > 32767.0f) v = 32767.0f;
            if (v < -32768.0f) v = -32768.0f;
            tmp[i] = static_cast<int16_t>(v);
        }
        int writtenFrames = st->writeS16FramesLocked(tmp.data(), frames, blocking, lk);
        return writtenFrames * ch * 4;
    }
    return -2;
}

static jint at_native_write_byte(JNIEnv* env, jobject thiz, jbyteArray jdata,
                                 jint offsetInBytes, jint sizeInBytes, jint audioFormat, jboolean isBlocking) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st || !jdata || offsetInBytes < 0 || sizeInBytes <= 0) return -2;
    std::vector<uint8_t> buf(static_cast<size_t>(sizeInBytes));
    env->GetByteArrayRegion(jdata, offsetInBytes, sizeInBytes, reinterpret_cast<jbyte*>(buf.data()));
    std::unique_lock<std::mutex> lk(st->mu);
    int rc = convertAndWriteBytes(st, buf.data(), sizeInBytes, audioFormat, isBlocking != JNI_FALSE, lk);
    if (!st->loggedFirstWrite) {
        st->loggedFirstWrite = true;
        fprintf(stderr, "QNX_AUDIO first_write byte size=%d fmt=%d block=%d rc=%d\n",
                sizeInBytes, audioFormat, isBlocking ? 1 : 0, rc);
    }
    return rc;
}

static jint at_native_write_short(JNIEnv* env, jobject thiz, jshortArray jdata,
                                  jint offsetInShorts, jint sizeInShorts, jint /*audioFormat*/, jboolean isBlocking) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st || !jdata || offsetInShorts < 0 || sizeInShorts <= 0) return -2;
    std::vector<int16_t> buf(static_cast<size_t>(sizeInShorts));
    env->GetShortArrayRegion(jdata, offsetInShorts, sizeInShorts, buf.data());
    std::unique_lock<std::mutex> lk(st->mu);
    int frames = sizeInShorts / st->channels;
    int writtenFrames = st->writeS16FramesLocked(buf.data(), frames, isBlocking != JNI_FALSE, lk);
    return writtenFrames * st->channels;
}

static jint at_native_write_float(JNIEnv* env, jobject thiz, jfloatArray jdata,
                                  jint offsetInFloats, jint sizeInFloats, jint /*audioFormat*/, jboolean isBlocking) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st || !jdata || offsetInFloats < 0 || sizeInFloats <= 0) return -2;
    std::vector<float> fbuf(static_cast<size_t>(sizeInFloats));
    env->GetFloatArrayRegion(jdata, offsetInFloats, sizeInFloats, fbuf.data());
    std::vector<int16_t> s16(static_cast<size_t>(sizeInFloats));
    for (int i = 0; i < sizeInFloats; i++) {
        float v = fbuf[i] * 32767.0f;
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        s16[i] = static_cast<int16_t>(v);
    }
    std::unique_lock<std::mutex> lk(st->mu);
    int frames = sizeInFloats / st->channels;
    int writtenFrames = st->writeS16FramesLocked(s16.data(), frames, isBlocking != JNI_FALSE, lk);
    return writtenFrames * st->channels;
}

static jint at_native_write_native_bytes(JNIEnv* env, jobject thiz, jobject jbuf,
                                         jint positionInBytes, jint sizeInBytes, jint audioFormat, jboolean isBlocking) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st || !jbuf || positionInBytes < 0 || sizeInBytes <= 0) return -2;
    const uint8_t* ptr = static_cast<const uint8_t*>(env->GetDirectBufferAddress(jbuf));
    jlong cap = env->GetDirectBufferCapacity(jbuf);
    if (!ptr || cap < static_cast<jlong>(positionInBytes) + sizeInBytes) return -2;
    std::unique_lock<std::mutex> lk(st->mu);
    int rc = convertAndWriteBytes(st, ptr + positionInBytes, sizeInBytes, audioFormat, isBlocking != JNI_FALSE, lk);
    if (!st->loggedFirstWrite) {
        st->loggedFirstWrite = true;
        fprintf(stderr, "QNX_AUDIO first_write direct size=%d fmt=%d block=%d rc=%d\n",
                sizeInBytes, audioFormat, isBlocking ? 1 : 0, rc);
    }
    return rc;
}

static jint at_native_reload_static(JNIEnv*, jobject) { return 0; }

static jint at_native_get_buffer_size_frames(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    return st ? st->bufferFrames : 4096;
}

static jint at_native_set_buffer_size_frames(JNIEnv* env, jobject thiz, jint frames) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st) return -3;
    if (frames > 0) st->bufferFrames = frames;
    return st->bufferFrames;
}

static jint at_native_get_buffer_capacity_frames(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    return st ? st->bufferFrames : 4096;
}

static void at_native_setVolume(JNIEnv* env, jobject thiz, jfloat left, jfloat right) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st) return;
    std::lock_guard<std::mutex> lk(st->mu);
    st->leftVol = left < 0.0f ? 0.0f : (left > 1.0f ? 1.0f : left);
    st->rightVol = right < 0.0f ? 0.0f : (right > 1.0f ? 1.0f : right);
}

static jint at_native_set_playback_rate(JNIEnv* env, jobject thiz, jint rate) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st || rate <= 0) return -2;
    bool needReopen = false;
    bool wasPlaying = false;
    {
        std::lock_guard<std::mutex> lk(st->mu);
        needReopen = (st->sampleRate != rate);
        wasPlaying = st->playing;
    }
    if (needReopen) {
        st->stopWriterAndClose();
        std::lock_guard<std::mutex> lk(st->mu);
        st->framesPlayedBase = st->computedFramesPlayedLocked();
        st->playing = wasPlaying;
        if (st->playing && !st->paused) st->playStartNs = monotonic_ns();
        st->sampleRate = rate;
        st->openPcmLocked();
        if (st->playing) st->startWriterLocked();
    }
    return 0;
}

static jint at_native_get_playback_rate(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    return st ? st->sampleRate : 48000;
}

static void at_native_set_playback_params(JNIEnv* env, jobject thiz, jobject params) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st || !params) return;
    jclass cls = env->GetObjectClass(params);
    if (!cls) return;
    jfieldID fSpeed = env->GetFieldID(cls, "mSpeed", "F");
    jfieldID fPitch = env->GetFieldID(cls, "mPitch", "F");
    if (fSpeed && fPitch) {
        st->speed = env->GetFloatField(params, fSpeed);
        st->pitch = env->GetFloatField(params, fPitch);
    } else {
        env->ExceptionClear();
    }
    env->DeleteLocalRef(cls);
}

static jobject at_native_get_playback_params(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    jclass cls = env->FindClass("android/media/PlaybackParams");
    if (!cls) { env->ExceptionClear(); return nullptr; }
    jmethodID ctor = env->GetMethodID(cls, "<init>", "()V");
    jmethodID allow = env->GetMethodID(cls, "allowDefaults", "()Landroid/media/PlaybackParams;");
    jobject obj = ctor ? env->NewObject(cls, ctor) : nullptr;
    if (obj && allow) {
        jobject r = env->CallObjectMethod(obj, allow);
        if (r) env->DeleteLocalRef(r);
        if (st) {
            jfieldID fSpeed = env->GetFieldID(cls, "mSpeed", "F");
            jfieldID fPitch = env->GetFieldID(cls, "mPitch", "F");
            if (fSpeed) env->SetFloatField(obj, fSpeed, st->speed);
            if (fPitch) env->SetFloatField(obj, fPitch, st->pitch);
        }
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    return obj;
}

static jint at_native_set_marker_pos(JNIEnv* env, jobject thiz, jint marker) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (st) st->markerPos = marker;
    return 0;
}
static jint at_native_get_marker_pos(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    return st ? st->markerPos : 0;
}
static jint at_native_set_pos_update_period(JNIEnv* env, jobject thiz, jint period) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (st) st->posUpdatePeriod = period;
    return 0;
}
static jint at_native_get_pos_update_period(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    return st ? st->posUpdatePeriod : 0;
}
static jint at_native_set_position(JNIEnv* env, jobject thiz, jint pos) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st) return -3;
    std::lock_guard<std::mutex> lk(st->mu);
    st->framesPlayedBase = pos;
    st->playStartNs = (st->playing && !st->paused) ? monotonic_ns() : 0;
    return 0;
}

static jint at_native_get_position(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st) return 0;
    std::lock_guard<std::mutex> lk(st->mu);
    return static_cast<jint>(st->computedFramesPlayedLocked() & 0xFFFFFFFFLL);
}

static jint at_native_get_latency(JNIEnv*, jobject) {
    return 40;
}

static jint at_native_get_underrun_count(JNIEnv* env, jobject thiz) {
    QnxAudioTrackState* st = getState(env, thiz);
    return st ? static_cast<jint>(st->underruns) : 0;
}

static jint at_native_get_timestamp(JNIEnv* env, jobject thiz, jlongArray jArr) {
    QnxAudioTrackState* st = getState(env, thiz);
    if (!st || !jArr || env->GetArrayLength(jArr) < 2) return -1;
    std::lock_guard<std::mutex> lk(st->mu);
    if (!st->playing) return -7; // ERROR_WOULD_BLOCK when not playing
    jlong vals[2] = { st->computedFramesPlayedLocked(), monotonic_ns() };
    env->SetLongArrayRegion(jArr, 0, 2, vals);
    return 0;
}

static jint at_native_set_loop(JNIEnv*, jobject, jint, jint, jint) { return 0; }
static jint at_native_get_output_sample_rate(JNIEnv*, jclass, jint) { return 48000; }

static jint at_native_get_min_buff_size(JNIEnv*, jclass, jint sampleRate, jint channelCount, jint audioFormat) {
    if (sampleRate <= 0 || channelCount <= 0) return -2;
    int bps = 2;
    if (audioFormat == ANDROID_ENCODING_PCM_8BIT) bps = 1;
    else if (audioFormat == ANDROID_ENCODING_PCM_FLOAT) bps = 4;
    int minFrames = (sampleRate * 40) / 1000; // ~40ms buffer
    if (minFrames < 512) minFrames = 512;
    return minFrames * channelCount * bps;
}

static jint at_native_attachAuxEffect(JNIEnv*, jobject, jint) { return 0; }
static jint at_native_setAuxEffectSendLevel(JNIEnv*, jobject, jfloat) { return 0; }
static jboolean at_native_setOutputDevice(JNIEnv*, jobject, jint) { return JNI_TRUE; }
static jint at_native_getRoutedDeviceId(JNIEnv*, jobject) { return 1; }
static void at_native_enableDeviceCallback(JNIEnv*, jobject) {}
static void at_native_disableDeviceCallback(JNIEnv*, jobject) {}
static jint at_native_get_FCC_8(JNIEnv*, jclass) { return 8; }

static const JNINativeMethod gAudioTrackMethods[] = {
    { "native_setup", "(Ljava/lang/Object;Ljava/lang/Object;[IIIIII[IJ)I", reinterpret_cast<void*>(&at_native_setup) },
    { "native_finalize", "()V", reinterpret_cast<void*>(&at_native_finalize) },
    { "native_release", "()V", reinterpret_cast<void*>(&at_native_release) },
    { "native_start", "()V", reinterpret_cast<void*>(&at_native_start) },
    { "native_stop", "()V", reinterpret_cast<void*>(&at_native_stop) },
    { "native_pause", "()V", reinterpret_cast<void*>(&at_native_pause) },
    { "native_flush", "()V", reinterpret_cast<void*>(&at_native_flush) },
    { "native_write_byte", "([BIIIZ)I", reinterpret_cast<void*>(&at_native_write_byte) },
    { "native_write_short", "([SIIIZ)I", reinterpret_cast<void*>(&at_native_write_short) },
    { "native_write_float", "([FIIIZ)I", reinterpret_cast<void*>(&at_native_write_float) },
    { "native_write_native_bytes", "(Ljava/lang/Object;IIIZ)I", reinterpret_cast<void*>(&at_native_write_native_bytes) },
    { "native_reload_static", "()I", reinterpret_cast<void*>(&at_native_reload_static) },
    { "native_get_buffer_size_frames", "()I", reinterpret_cast<void*>(&at_native_get_buffer_size_frames) },
    { "native_set_buffer_size_frames", "(I)I", reinterpret_cast<void*>(&at_native_set_buffer_size_frames) },
    { "native_get_buffer_capacity_frames", "()I", reinterpret_cast<void*>(&at_native_get_buffer_capacity_frames) },
    { "native_setVolume", "(FF)V", reinterpret_cast<void*>(&at_native_setVolume) },
    { "native_set_playback_rate", "(I)I", reinterpret_cast<void*>(&at_native_set_playback_rate) },
    { "native_get_playback_rate", "()I", reinterpret_cast<void*>(&at_native_get_playback_rate) },
    { "native_set_playback_params", "(Landroid/media/PlaybackParams;)V", reinterpret_cast<void*>(&at_native_set_playback_params) },
    { "native_get_playback_params", "()Landroid/media/PlaybackParams;", reinterpret_cast<void*>(&at_native_get_playback_params) },
    { "native_set_marker_pos", "(I)I", reinterpret_cast<void*>(&at_native_set_marker_pos) },
    { "native_get_marker_pos", "()I", reinterpret_cast<void*>(&at_native_get_marker_pos) },
    { "native_set_pos_update_period", "(I)I", reinterpret_cast<void*>(&at_native_set_pos_update_period) },
    { "native_get_pos_update_period", "()I", reinterpret_cast<void*>(&at_native_get_pos_update_period) },
    { "native_set_position", "(I)I", reinterpret_cast<void*>(&at_native_set_position) },
    { "native_get_position", "()I", reinterpret_cast<void*>(&at_native_get_position) },
    { "native_get_latency", "()I", reinterpret_cast<void*>(&at_native_get_latency) },
    { "native_get_underrun_count", "()I", reinterpret_cast<void*>(&at_native_get_underrun_count) },
    { "native_get_timestamp", "([J)I", reinterpret_cast<void*>(&at_native_get_timestamp) },
    { "native_set_loop", "(III)I", reinterpret_cast<void*>(&at_native_set_loop) },
    { "native_get_output_sample_rate", "(I)I", reinterpret_cast<void*>(&at_native_get_output_sample_rate) },
    { "native_get_min_buff_size", "(III)I", reinterpret_cast<void*>(&at_native_get_min_buff_size) },
    { "native_attachAuxEffect", "(I)I", reinterpret_cast<void*>(&at_native_attachAuxEffect) },
    { "native_setAuxEffectSendLevel", "(F)I", reinterpret_cast<void*>(&at_native_setAuxEffectSendLevel) },
    { "native_setOutputDevice", "(I)Z", reinterpret_cast<void*>(&at_native_setOutputDevice) },
    { "native_getRoutedDeviceId", "()I", reinterpret_cast<void*>(&at_native_getRoutedDeviceId) },
    { "native_enableDeviceCallback", "()V", reinterpret_cast<void*>(&at_native_enableDeviceCallback) },
    { "native_disableDeviceCallback", "()V", reinterpret_cast<void*>(&at_native_disableDeviceCallback) },
    { "native_get_FCC_8", "()I", reinterpret_cast<void*>(&at_native_get_FCC_8) },
};

// AudioSystem minimal JNI methods used by ExoPlayer / AudioManager / AudioTrack
static jint as_newAudioSessionId(JNIEnv*, jclass) { return gNextSessionId.fetch_add(1); }
static jint as_getOutputLatency(JNIEnv*, jclass, jint) { return 40; }
static jint as_getPrimaryOutputSamplingRate(JNIEnv*, jclass) { return 48000; }
static jint as_getPrimaryOutputFrameCount(JNIEnv*, jclass) { return 1024; }
static jint as_checkAudioFlinger(JNIEnv*, jclass) { return 0; }
static jint as_setParameters(JNIEnv*, jclass, jstring) { return 0; }
static jstring as_getParameters(JNIEnv* env, jclass, jstring) { return env->NewStringUTF(""); }
static jboolean as_isStreamActive(JNIEnv*, jclass, jint, jint) { return JNI_FALSE; }
static jint as_getDevicesForStream(JNIEnv*, jclass, jint) { return 2; } // DEVICE_OUT_SPEAKER
// The QNX mixer handles headset routing. Only the default speaker is
// exposed as an Android endpoint, matching getDevicesForStream above.
static jint as_getDeviceConnectionState(JNIEnv*, jclass, jint device, jstring) {
    return device == 2 ? 1 : 0;
}
static jint as_getAudioHwSyncForSession(JNIEnv*, jclass, jint) { return 0; }
static void as_noop_void(JNIEnv*, jclass) {}

static const JNINativeMethod gAudioSystemMethods[] = {
    { "newAudioSessionId", "()I", reinterpret_cast<void*>(&as_newAudioSessionId) },
    { "getOutputLatency", "(I)I", reinterpret_cast<void*>(&as_getOutputLatency) },
    { "getPrimaryOutputSamplingRate", "()I", reinterpret_cast<void*>(&as_getPrimaryOutputSamplingRate) },
    { "getPrimaryOutputFrameCount", "()I", reinterpret_cast<void*>(&as_getPrimaryOutputFrameCount) },
    { "checkAudioFlinger", "()I", reinterpret_cast<void*>(&as_checkAudioFlinger) },
    { "setParameters", "(Ljava/lang/String;)I", reinterpret_cast<void*>(&as_setParameters) },
    { "getParameters", "(Ljava/lang/String;)Ljava/lang/String;", reinterpret_cast<void*>(&as_getParameters) },
    { "isStreamActive", "(II)Z", reinterpret_cast<void*>(&as_isStreamActive) },
    { "getDeviceConnectionState", "(ILjava/lang/String;)I", reinterpret_cast<void*>(&as_getDeviceConnectionState) },
    { "getDevicesForStream", "(I)I", reinterpret_cast<void*>(&as_getDevicesForStream) },
    { "getAudioHwSyncForSession", "(I)I", reinterpret_cast<void*>(&as_getAudioHwSyncForSession) },
    { "native_register_dynamic_policy_callback", "()V", reinterpret_cast<void*>(&as_noop_void) },
    { "native_register_recording_callback", "()V", reinterpret_cast<void*>(&as_noop_void) },
};

} // namespace

int register_android_media_AudioTrack(JNIEnv* env) {
    jclass cls = env->FindClass("android/media/AudioTrack");
    if (!cls) {
        env->ExceptionClear();
        return -1;
    }
    int rc = env->RegisterNatives(cls, gAudioTrackMethods, NELEM(gAudioTrackMethods));
    if (rc != 0) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return rc;
    }
    // GetFieldID initializes AudioTrack (<clinit>), which invokes native_get_FCC_8(),
    // so native methods must be registered first.
    gFieldNativeTrack = env->GetFieldID(cls, "mNativeTrackInJavaObj", "J");
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    return rc;
}

int register_android_media_AudioSystem(JNIEnv* env) {
    jclass cls = env->FindClass("android/media/AudioSystem");
    if (!cls) {
        env->ExceptionClear();
        return 0;
    }
    int rc = env->RegisterNatives(cls, gAudioSystemMethods, NELEM(gAudioSystemMethods));
    env->DeleteLocalRef(cls);
    return rc;
}
