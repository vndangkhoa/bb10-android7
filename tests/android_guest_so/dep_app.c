#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

extern int dep_compute(int a, int b);

typedef int (*dep_compute_fn)(int, int);

__attribute__((visibility("default")))
int dep_app_selftest(char *out_buf, size_t out_sz) {
    int fail_mask = 0;

    /* 1. Direct DT_NEEDED call into libdep_math.so: (10*3) + (4*5) + 7 = 57 */
    int direct_res = dep_compute(10, 4);
    if (direct_res != 57) {
        fail_mask |= (1 << 0);
    }

    /* 2. Dynamic dlopen + dlsym into already-loaded libdep_math.so */
    int dyn_res = -1;
    void *h = dlopen("libdep_math.so", RTLD_NOW);
    if (!h) {
        fail_mask |= (1 << 1);
    } else {
        dep_compute_fn fn = (dep_compute_fn)dlsym(h, "dep_compute");
        if (!fn) {
            fail_mask |= (1 << 1);
        } else {
            dyn_res = fn(2, 3); /* (2*3) + (3*5) + 7 = 28 */
            if (dyn_res != 28) fail_mask |= (1 << 1);
        }
        if (dlclose(h) != 0) fail_mask |= (1 << 1);
    }
    (void)dlerror();

    /* 3. eventfd + epoll_create1 + epoll_ctl + epoll_wait */
    int efd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    uint64_t ev_val = 0;
    if (efd < 0 || epfd < 0) {
        fail_mask |= (1 << 2);
    } else {
        struct epoll_event ev;
        memset(&ev, 0, sizeof(ev));
        ev.events = EPOLLIN;
        ev.data.u64 = 0x12345678ULL;
        if (epoll_ctl(epfd, EPOLL_CTL_ADD, efd, &ev) != 0) {
            fail_mask |= (1 << 2);
        } else {
            if (eventfd_write(efd, 42) != 0) {
                fail_mask |= (1 << 2);
            } else {
                struct epoll_event ready;
                memset(&ready, 0, sizeof(ready));
                int n = epoll_wait(epfd, &ready, 1, 100);
                if (n != 1 || !(ready.events & EPOLLIN) || ready.data.u64 != 0x12345678ULL) {
                    fail_mask |= (1 << 2);
                } else if (eventfd_read(efd, &ev_val) != 0 || ev_val != 42) {
                    fail_mask |= (1 << 2);
                }
            }
        }
    }
    if (epfd >= 0) close(epfd);
    if (efd >= 0) close(efd);

    /* 4. pthread_rwlock */
    pthread_rwlock_t rw;
    if (pthread_rwlock_init(&rw, NULL) != 0) {
        fail_mask |= (1 << 3);
    } else {
        if (pthread_rwlock_wrlock(&rw) != 0) fail_mask |= (1 << 3);
        if (pthread_rwlock_unlock(&rw) != 0) fail_mask |= (1 << 3);
        if (pthread_rwlock_rdlock(&rw) != 0) fail_mask |= (1 << 3);
        if (pthread_rwlock_tryrdlock(&rw) != 0) fail_mask |= (1 << 3);
        if (pthread_rwlock_unlock(&rw) != 0) fail_mask |= (1 << 3);
        if (pthread_rwlock_unlock(&rw) != 0) fail_mask |= (1 << 3);
        if (pthread_rwlock_destroy(&rw) != 0) fail_mask |= (1 << 3);
    }

    __android_log_print(ANDROID_LOG_INFO, "DepAppM2b",
                        "direct=%d dyn=%d ev=%llu fail=0x%x",
                        direct_res, dyn_res, (unsigned long long)ev_val, fail_mask);

    if (out_buf && out_sz > 0) {
        snprintf(out_buf, out_sz,
                 "direct=%d dyn=%d ev=%llu fail_mask=0x%x",
                 direct_res, dyn_res, (unsigned long long)ev_val, fail_mask);
    }

    return fail_mask;
}
