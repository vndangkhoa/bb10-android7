#include <android/log.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static volatile int g_ctor_ran = 0;

__attribute__((constructor, used))
void guest_ctor(void) {
    g_ctor_ran = 1;
}

static pthread_mutex_t g_counter_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_shared_counter = 0;

static void *worker_thread(void *arg) {
    int iters = *(int *)arg;
    for (int i = 0; i < iters; i++) {
        pthread_mutex_lock(&g_counter_lock);
        g_shared_counter++;
        pthread_mutex_unlock(&g_counter_lock);
    }
    return (void *)(intptr_t)iters;
}

__attribute__((visibility("default")))
int guest_get_api_level(void) {
    return __ANDROID_API__;
}

__attribute__((visibility("default")))
int guest_run_selftest(char *out_buf, size_t out_sz) {
    int fail_mask = 0;

    /* 1. Constructor */
    if (g_ctor_ran != 1) fail_mask |= (1 << 0);

    /* 2. Heap allocation */
    char *heap = (char *)malloc(256);
    if (!heap) {
        fail_mask |= (1 << 1);
    } else {
        memset(heap, 'A', 255);
        heap[255] = '\0';
        if (strlen(heap) != 255) fail_mask |= (1 << 1);
        free(heap);
    }

    /* 3. Math (libm) */
    volatile float angle = 0.5f;
    float s = sinf(angle);
    float c = cosf(angle);
    float mval = sqrtf(s * s + c * c);
    if (fabsf(mval - 1.0f) > 0.001f) fail_mask |= (1 << 2);

    /* 4. Bionic errno */
    errno = EINVAL;
    if (errno != EINVAL) fail_mask |= (1 << 3);
    errno = 0;

    /* 5. Monotonic clock */
    struct timespec t0 = {0, 0};
    struct timespec t1 = {0, 0};
    if (clock_gettime(CLOCK_MONOTONIC, &t0) != 0) {
        fail_mask |= (1 << 4);
    }

    /* 6. Pthreads + static PTHREAD_MUTEX_INITIALIZER */
    g_shared_counter = 0;
    int iters = 500;
    pthread_t th1, th2;
    void *r1 = NULL;
    void *r2 = NULL;
    if (pthread_create(&th1, NULL, worker_thread, &iters) != 0 ||
        pthread_create(&th2, NULL, worker_thread, &iters) != 0) {
        fail_mask |= (1 << 5);
    } else {
        pthread_join(th1, &r1);
        pthread_join(th2, &r2);
        if (g_shared_counter != iters * 2 ||
            (int)(intptr_t)r1 != iters ||
            (int)(intptr_t)r2 != iters) {
            fail_mask |= (1 << 5);
        }
    }

    if (clock_gettime(CLOCK_MONOTONIC, &t1) != 0) {
        fail_mask |= (1 << 4);
    }

    /* 7. Android logging */
    __android_log_print(ANDROID_LOG_INFO, "GuestAndroid7",
                        "selftest api=%d ctor=%d math=%.4f counter=%d fail=0x%x",
                        __ANDROID_API__, g_ctor_ran, mval, g_shared_counter, fail_mask);

    if (out_buf && out_sz > 0) {
        snprintf(out_buf, out_sz,
                 "api=%d ctor=%d math=%.4f counter=%d t_ns=%lld fail_mask=0x%x",
                 __ANDROID_API__, g_ctor_ran, mval, g_shared_counter,
                 (long long)((t1.tv_sec - t0.tv_sec) * 1000000000LL + (t1.tv_nsec - t0.tv_nsec)),
                 fail_mask);
    }

    return fail_mask;
}
