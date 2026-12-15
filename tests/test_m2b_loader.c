#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE
#endif

#include "../src/bionic_loader/bionic_loader.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
            g_failures++;                                                      \
        }                                                                      \
    } while (0)

static int dummy_custom_sym_a(int x) { return x + 1; }
static int dummy_custom_sym_b(int x) { return x + 2; }

static void test_dynamic_symbol_registry(void) {
    size_t base_cnt = bionic_shim_count();
    CHECK(base_cnt >= 120, "expected >=120 built-in Bionic shims");

    CHECK(bionic_resolve_shim("test_m2b_custom_fn") == NULL, "symbol should not exist yet");
    CHECK(bionic_register_symbol("test_m2b_custom_fn", (void *)(uintptr_t)dummy_custom_sym_a) == 0,
          "register custom symbol");
    CHECK(bionic_resolve_shim("test_m2b_custom_fn") == (void *)(uintptr_t)dummy_custom_sym_a,
          "resolve custom symbol");
    CHECK(bionic_shim_count() == base_cnt + 1, "shim count incremented");

    /* Override existing dynamic symbol */
    CHECK(bionic_register_symbol("test_m2b_custom_fn", (void *)(uintptr_t)dummy_custom_sym_b) == 0,
          "override custom symbol");
    CHECK(bionic_resolve_shim("test_m2b_custom_fn") == (void *)(uintptr_t)dummy_custom_sym_b,
          "resolve overridden symbol");
    CHECK(bionic_shim_count() == base_cnt + 1, "override should not duplicate entry");

    /* Verify key M2b shims are registered */
    CHECK(bionic_resolve_shim("epoll_create1") != NULL, "epoll_create1 shim registered");
    CHECK(bionic_resolve_shim("epoll_ctl") != NULL, "epoll_ctl shim registered");
    CHECK(bionic_resolve_shim("epoll_wait") != NULL, "epoll_wait shim registered");
    CHECK(bionic_resolve_shim("epoll_pwait") != NULL, "epoll_pwait shim registered");
    CHECK(bionic_resolve_shim("eventfd") != NULL, "eventfd shim registered");
    CHECK(bionic_resolve_shim("eventfd_read") != NULL, "eventfd_read shim registered");
    CHECK(bionic_resolve_shim("eventfd_write") != NULL, "eventfd_write shim registered");
    CHECK(bionic_resolve_shim("pthread_rwlock_rdlock") != NULL, "pthread_rwlock_rdlock shim");
    CHECK(bionic_resolve_shim("pthread_rwlock_wrlock") != NULL, "pthread_rwlock_wrlock shim");
    CHECK(bionic_resolve_shim("syscall") != NULL, "syscall shim registered");
    CHECK(bionic_resolve_shim("prctl") != NULL, "prctl shim registered");
    CHECK(bionic_resolve_shim("crc32") != NULL, "zlib crc32 shim registered");
    CHECK(bionic_resolve_shim("_Znwj") != NULL, "C++ operator new shim registered");
    CHECK(bionic_resolve_shim("_ZdlPv") != NULL, "C++ operator delete shim registered");
    CHECK(bionic_resolve_shim("strlcpy") != NULL, "strlcpy shim registered");
    CHECK(bionic_resolve_shim("asprintf") != NULL, "asprintf shim registered");
}

static void test_eventfd_and_epoll(void) {
    /* 1. Normal eventfd with nonblock */
    int efd = bionic_eventfd(5, BIONIC_EFD_NONBLOCK | BIONIC_EFD_CLOEXEC);
    CHECK(efd >= 0, "bionic_eventfd create");
    CHECK(bionic_compat_is_eventfd(efd) == 1, "fd recognized as eventfd");

    uint64_t val = 0;
    CHECK(bionic_eventfd_read(efd, &val) == 0 && val == 5, "initial eventfd value == 5");

    /* Empty non-blocking read must return EAGAIN */
    errno = 0;
    CHECK(bionic_eventfd_read(efd, &val) == -1 && errno == EAGAIN, "empty nonblock eventfd EAGAIN");

    /* Write accumulates counter */
    CHECK(bionic_eventfd_write(efd, 10) == 0, "eventfd_write 10");
    CHECK(bionic_eventfd_write(efd, 23) == 0, "eventfd_write 23");

    /* 2. Epoll monitoring eventfd + raw pipe */
    int epfd = bionic_epoll_create1(BIONIC_EPOLL_CLOEXEC);
    CHECK(epfd >= 0, "bionic_epoll_create1");
    CHECK(bionic_compat_is_epoll_fd(epfd) == 1, "fd recognized as epoll");

    bionic_epoll_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = BIONIC_EPOLLIN;
    ev.data.u64 = 0xCAFEBABEULL;
    CHECK(bionic_epoll_ctl(epfd, BIONIC_EPOLL_CTL_ADD, efd, &ev) == 0, "epoll_ctl ADD eventfd");

    /* Duplicate ADD must fail with EEXIST */
    errno = 0;
    CHECK(bionic_epoll_ctl(epfd, BIONIC_EPOLL_CTL_ADD, efd, &ev) == -1 && errno == EEXIST,
          "duplicate epoll_ctl ADD -> EEXIST");

    bionic_epoll_event_t out[4];
    memset(out, 0, sizeof(out));
    int n = bionic_epoll_wait(epfd, out, 4, 50);
    CHECK(n == 1, "epoll_wait wakes immediately for readable eventfd");
    CHECK((out[0].events & BIONIC_EPOLLIN) != 0, "epoll_wait reports EPOLLIN");
    CHECK(out[0].data.u64 == 0xCAFEBABEULL, "epoll_wait preserves data.u64");

    /* Read via compat_read (8 bytes) */
    uint64_t rval = 0;
    CHECK(bionic_compat_read(efd, &rval, sizeof(rval)) == 8 && rval == 33,
          "compat_read drains accumulated eventfd == 33");

    /* Now epoll_wait with timeout=0 must return 0 */
    CHECK(bionic_epoll_pwait(epfd, out, 4, 0, NULL) == 0, "epoll_pwait returns 0 when drained");

    /* Test EPOLLONESHOT via EPOLL_CTL_MOD */
    ev.events = BIONIC_EPOLLIN | BIONIC_EPOLLONESHOT;
    ev.data.u32 = 99;
    CHECK(bionic_epoll_ctl(epfd, BIONIC_EPOLL_CTL_MOD, efd, &ev) == 0, "epoll_ctl MOD oneshot");
    CHECK(bionic_eventfd_write(efd, 1) == 0, "eventfd_write triggers oneshot");
    CHECK(bionic_epoll_wait(epfd, out, 4, 50) == 1 && out[0].data.u32 == 99,
          "oneshot fires once");
    CHECK(bionic_epoll_wait(epfd, out, 4, 10) == 0, "oneshot stays disarmed until MOD");

    /* Delete & close */
    CHECK(bionic_epoll_ctl(epfd, BIONIC_EPOLL_CTL_DEL, efd, NULL) == 0, "epoll_ctl DEL");
    CHECK(bionic_compat_close(epfd) == 0, "close epoll fd");
    CHECK(bionic_compat_close(efd) == 0, "close eventfd");

    /* 3. Semaphore mode eventfd */
    int sfd = bionic_eventfd(3, BIONIC_EFD_SEMAPHORE | BIONIC_EFD_NONBLOCK);
    CHECK(sfd >= 0, "semaphore eventfd create");
    uint64_t sv = 0;
    CHECK(bionic_eventfd_read(sfd, &sv) == 0 && sv == 1, "sem read 1");
    CHECK(bionic_eventfd_read(sfd, &sv) == 0 && sv == 1, "sem read 2");
    CHECK(bionic_eventfd_read(sfd, &sv) == 0 && sv == 1, "sem read 3");
    errno = 0;
    CHECK(bionic_eventfd_read(sfd, &sv) == -1 && errno == EAGAIN, "sem read 4 -> EAGAIN");
    CHECK(bionic_compat_close(sfd) == 0, "close semaphore eventfd");
}

static void test_ashmem(void) {
    /* 1. Direct helper API */
    int fd = bionic_ashmem_create_region("test_region", 4096);
    CHECK(fd >= 0, "bionic_ashmem_create_region");
    CHECK(bionic_compat_is_ashmem_fd(fd) == 1, "fd recognized as ashmem");
    CHECK(bionic_ashmem_get_size(fd) == 4096, "ashmem size == 4096");

    void *p = bionic_compat_mmap_ashmem(fd, 4096, 1 | 2 /* R|W */, 0x01 /* MAP_SHARED */, 0);
    CHECK(p != MAP_FAILED && p != NULL, "mmap ashmem RW");
    if (p != MAP_FAILED && p != NULL) {
        strcpy((char *)p, "bb10-ashmem-ok");
        CHECK(strcmp((char *)p, "bb10-ashmem-ok") == 0, "ashmem write/read data");
        munmap(p, 4096);
    }

    /* Restrict to read-only and verify RW mmap is rejected */
    CHECK(bionic_ashmem_set_prot(fd, 1 /* PROT_READ */) == 0, "ashmem_set_prot PROT_READ");
    errno = 0;
    void *p2 = bionic_compat_mmap_ashmem(fd, 4096, 1 | 2, 0x01, 0);
    CHECK(p2 == MAP_FAILED && errno == EACCES, "ashmem rejects RW after RO prot restriction");

    void *p3 = bionic_compat_mmap_ashmem(fd, 4096, 1 /* PROT_READ */, 0x01, 0);
    CHECK(p3 != MAP_FAILED && p3 != NULL, "ashmem allows RO mmap");
    if (p3 != MAP_FAILED && p3 != NULL) {
        munmap(p3, 4096);
    }
    CHECK(bionic_compat_close(fd) == 0, "close ashmem region");

    /* 2. /dev/ashmem + ioctl path */
    int dfd = bionic_ashmem_open_dev();
    CHECK(dfd >= 0, "bionic_ashmem_open_dev");
    CHECK(bionic_ashmem_ioctl(dfd, BIONIC_ASHMEM_SET_NAME, (unsigned long)(uintptr_t)"binder_buf") == 0,
          "ASHMEM_SET_NAME");
    char name_out[BIONIC_ASHMEM_NAME_LEN];
    memset(name_out, 0, sizeof(name_out));
    CHECK(bionic_ashmem_ioctl(dfd, BIONIC_ASHMEM_GET_NAME, (unsigned long)(uintptr_t)name_out) == 0 &&
          strcmp(name_out, "binder_buf") == 0, "ASHMEM_GET_NAME");
    CHECK(bionic_ashmem_ioctl(dfd, BIONIC_ASHMEM_SET_SIZE, 8192UL) == 0, "ASHMEM_SET_SIZE");
    CHECK(bionic_ashmem_ioctl(dfd, BIONIC_ASHMEM_GET_SIZE, 0UL) == 8192, "ASHMEM_GET_SIZE");
    CHECK(bionic_ashmem_ioctl(dfd, BIONIC_ASHMEM_GET_PIN_STATUS, 0UL) == 1, "ASHMEM_GET_PIN_STATUS");
    CHECK(bionic_compat_close(dfd) == 0, "close /dev/ashmem fd");
}

typedef struct {
    uint8_t bionic_rw[40];
    int shared_val;
} rw_test_ctx_t;

static void *rw_reader_thread(void *arg) {
    rw_test_ctx_t *ctx = (rw_test_ctx_t *)arg;
    int sum = 0;
    for (int i = 0; i < 200; i++) {
        bionic_pthread_rwlock_rdlock(ctx->bionic_rw);
        sum += ctx->shared_val;
        bionic_pthread_rwlock_unlock(ctx->bionic_rw);
    }
    return (void *)(intptr_t)sum;
}

static void test_rwlock(void) {
    rw_test_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.shared_val = 7;

    CHECK(bionic_pthread_rwlock_init(ctx.bionic_rw, NULL) == 0, "rwlock init");
    CHECK(bionic_pthread_rwlock_wrlock(ctx.bionic_rw) == 0, "rwlock wrlock");
    CHECK(bionic_pthread_rwlock_trywrlock(ctx.bionic_rw) == EBUSY, "rwlock trywrlock EBUSY");
    ctx.shared_val = 11;
    CHECK(bionic_pthread_rwlock_unlock(ctx.bionic_rw) == 0, "rwlock unlock after write");

    pthread_t t1, t2;
    void *r1 = NULL, *r2 = NULL;
    CHECK(pthread_create(&t1, NULL, rw_reader_thread, &ctx) == 0, "spawn rw reader 1");
    CHECK(pthread_create(&t2, NULL, rw_reader_thread, &ctx) == 0, "spawn rw reader 2");
    pthread_join(t1, &r1);
    pthread_join(t2, &r2);
    CHECK((int)(intptr_t)r1 == 2200 && (int)(intptr_t)r2 == 2200, "concurrent rwlock readers");
    CHECK(bionic_pthread_rwlock_destroy(ctx.bionic_rw) == 0, "rwlock destroy");

    /* Static-zero-initialized lazy rwlock */
    uint8_t static_rw[40];
    memset(static_rw, 0, sizeof(static_rw));
    CHECK(bionic_pthread_rwlock_rdlock(static_rw) == 0, "lazy static rwlock rdlock");
    CHECK(bionic_pthread_rwlock_unlock(static_rw) == 0, "lazy static rwlock unlock");
    CHECK(bionic_pthread_rwlock_destroy(static_rw) == 0, "lazy static rwlock destroy");
}

typedef struct {
    volatile int32_t word;
    int woke;
} futex_test_ctx_t;

static void *futex_waiter_thread(void *arg) {
    futex_test_ctx_t *ctx = (futex_test_ctx_t *)arg;
    struct timespec ts = { 2, 0 };
    if (bionic_futex(&ctx->word, BIONIC_FUTEX_WAIT | BIONIC_FUTEX_PRIVATE_FLAG, 0, &ts) == 0) {
        ctx->woke = 1;
    }
    return NULL;
}

static void test_futex_and_stat(void) {
    /* Futex value mismatch -> immediate EAGAIN */
    volatile int32_t w = 5;
    errno = 0;
    CHECK(bionic_futex(&w, BIONIC_FUTEX_WAIT, 0, NULL) == -1 && errno == EAGAIN,
          "futex wait mismatch -> EAGAIN");

    /* Futex timed wait -> ETIMEDOUT */
    struct timespec short_ts = { 0, 20000000L }; /* 20 ms */
    errno = 0;
    CHECK(bionic_futex(&w, BIONIC_FUTEX_WAIT, 5, &short_ts) == -1 && errno == ETIMEDOUT,
          "futex timed wait -> ETIMEDOUT");

    /* Futex wait + wake across threads */
    futex_test_ctx_t fctx = { 0, 0 };
    pthread_t ft;
    CHECK(pthread_create(&ft, NULL, futex_waiter_thread, &fctx) == 0, "spawn futex waiter");
    struct timespec nap = { 0, 20000000L };
    nanosleep(&nap, NULL);
    fctx.word = 1;
    (void)bionic_futex(&fctx.word, BIONIC_FUTEX_WAKE | BIONIC_FUTEX_PRIVATE_FLAG, 1, NULL);
    pthread_join(ft, NULL);
    CHECK(fctx.woke == 1, "futex wake unblocked waiter thread");

    /* Stat translation helper on /dev/null or current directory */
    bionic_stat32_t bst;
    CHECK(bionic_stat_path(".", &bst) == 0, "bionic_stat_path('.')");
    CHECK(S_ISDIR(bst.st_mode), "bionic_stat_path('.') reports directory mode");
}

static void test_multi_dso_inspection(const char *search_dir, const char *dep_math_so,
                                      const char *dep_app_so) {
    bionic_clear_search_paths();
    bionic_add_search_path(search_dir);

    /* Verify dlerror clears after read */
    char errbuf[128] = {0};
    bionic_handle_t *bad = bionic_dlopen("/nonexistent/path/libnope.so", errbuf, sizeof(errbuf));
    CHECK(bad == NULL, "dlopen nonexistent fails");
    const char *e1 = bionic_dlerror();
    const char *e2 = bionic_dlerror();
    CHECK(e1 != NULL && e1[0] != '\0', "bionic_dlerror returns error string");
    CHECK(e2 == NULL, "bionic_dlerror clears after first read");

    if (!dep_math_so || !dep_app_so) return;

    CHECK(bionic_elf_has_export(dep_math_so, "dep_compute") == 1,
          "libdep_math.so exports dep_compute");
    CHECK(bionic_elf_has_export(dep_app_so, "dep_app_selftest") == 1,
          "libdep_app.so exports dep_app_selftest");

    bionic_elf_info_t info;
    CHECK(bionic_elf_inspect_file(dep_app_so, &info) == 0 && info.valid,
          "inspect libdep_app.so valid");

    int found_needed_math = 0;
    for (size_t i = 0; i < info.needed_count; i++) {
        if (strcmp(info.needed[i], "libdep_math.so") == 0) {
            found_needed_math = 1;
            break;
        }
    }
    CHECK(found_needed_math == 1, "libdep_app.so declares DT_NEEDED libdep_math.so");

    if (info.unresolved_required > 0) {
        fprintf(stderr, "Unresolved symbols in %s:\n", dep_app_so);
        for (size_t i = 0; i < info.import_count; i++) {
            if (!info.imports[i].resolved) {
                fprintf(stderr, "  MISSING: %s (bind=%u)\n",
                        info.imports[i].name, info.imports[i].bind);
            }
        }
    }
    CHECK(info.unresolved_required == 0,
          "100% of libdep_app.so symbols resolved across libdep_math.so + shims");

#if defined(__QNXNTO__) || (defined(__linux__) && (defined(__arm__) || defined(__i386__)))
    /* On native 32-bit target, actually load & execute multi-DSO graph + verify refcounting */
    bionic_handle_t *h1 = bionic_dlopen(dep_app_so, errbuf, sizeof(errbuf));
    CHECK(h1 != NULL, "native bionic_dlopen(libdep_app.so)");
    if (h1) {
        bionic_handle_t *h2 = bionic_dlopen(dep_app_so, errbuf, sizeof(errbuf));
        CHECK(h2 == h1, "second bionic_dlopen returns same handle (refcounted)");
        CHECK(bionic_loaded_count() >= 2, "registry holds both libdep_app.so and libdep_math.so");

        typedef int (*selftest_fn)(char *, size_t);
        selftest_fn fn = (selftest_fn)(uintptr_t)bionic_dlsym(h1, "dep_app_selftest");
        CHECK(fn != NULL, "dlsym dep_app_selftest");
        if (fn) {
            char detail[256] = {0};
            int rc = fn(detail, sizeof(detail));
            printf("Native dep_app_selftest() = %d (%s)\n", rc, detail);
            CHECK(rc == 0, "dep_app_selftest passed");
        }
        CHECK(bionic_dlclose(h2) == 0, "first dlclose decrements refcount");
        CHECK(bionic_dlclose(h1) == 0, "second dlclose unmaps module & deps");
    }
#endif

    bionic_clear_search_paths();
}

int main(int argc, char **argv) {
    printf("=== M2b Bionic Multi-DSO & Linux Compat Test Suite ===\n");

    test_dynamic_symbol_registry();
    test_eventfd_and_epoll();
    test_ashmem();
    test_rwlock();
    test_futex_and_stat();

    if (argc >= 4) {
        printf("Inspecting multi-DSO pair: %s + %s (search=%s)\n", argv[2], argv[3], argv[1]);
        test_multi_dso_inspection(argv[1], argv[2], argv[3]);
    } else if (argc == 2) {
        char math_p[512], app_p[512];
        snprintf(math_p, sizeof(math_p), "%s/libdep_math.so", argv[1]);
        snprintf(app_p, sizeof(app_p), "%s/libdep_app.so", argv[1]);
        test_multi_dso_inspection(argv[1], math_p, app_p);
    } else {
        test_multi_dso_inspection(".", NULL, NULL);
    }

    if (g_failures > 0) {
        fprintf(stderr, "M2b TESTS FAILED: %d failure(s)\n", g_failures);
        return 1;
    }

    printf("PASS: All M2b multi-DSO & Linux compat tests passed (shims=%zu).\n",
           bionic_shim_count());
    return 0;
}
