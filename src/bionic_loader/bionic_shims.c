#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE
#endif

#include "bionic_loader.h"
#include "bb_safe_printf.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <semaphore.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>
#include <wctype.h>

#if defined(__QNXNTO__) || (defined(__linux__) && (defined(__arm__) || defined(__i386__)))
#include <dirent.h>
#include <dlfcn.h>
#include <fnmatch.h>
#include <poll.h>
#include <pwd.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#ifdef __QNXNTO__
#include <sys/storage.h>
#endif
#define BIONIC_REAL_SHIMS 1
#else
#define BIONIC_REAL_SHIMS 0
#endif

#if defined(BIONIC_USE_SYSTEM_ZLIB) || defined(HAVE_ZLIB)
#define BIONIC_ZLIB_SYSTEM 1
#include <zlib.h>
#endif

static bionic_log_sink_fn g_log_sink = NULL;

void bionic_set_log_sink(bionic_log_sink_fn sink) {
    g_log_sink = sink;
}

typedef struct {
    const char *name;
    void *addr;
} bionic_shim_entry_t;

/* --- Dynamic Symbol Registry (ART / JNI / Framework hooks) --- */

#define MAX_DYNAMIC_SHIMS 512

typedef struct {
    char name[128];
    void *addr;
    int in_use;
} bionic_dyn_shim_t;

static bionic_dyn_shim_t g_dyn_shims[MAX_DYNAMIC_SHIMS];
static size_t g_dyn_shim_count = 0;
static pthread_mutex_t g_dyn_shim_lock = PTHREAD_MUTEX_INITIALIZER;

int bionic_register_symbol(const char *name, void *addr) {
    if (!name || !name[0] || !addr) return -1;
    pthread_mutex_lock(&g_dyn_shim_lock);
    for (size_t i = 0; i < g_dyn_shim_count; i++) {
        if (g_dyn_shims[i].in_use && strcmp(g_dyn_shims[i].name, name) == 0) {
            g_dyn_shims[i].addr = addr;
            pthread_mutex_unlock(&g_dyn_shim_lock);
            return 0;
        }
    }
    if (g_dyn_shim_count >= MAX_DYNAMIC_SHIMS) {
        pthread_mutex_unlock(&g_dyn_shim_lock);
        return -1;
    }
    snprintf(g_dyn_shims[g_dyn_shim_count].name,
             sizeof(g_dyn_shims[g_dyn_shim_count].name), "%s", name);
    g_dyn_shims[g_dyn_shim_count].addr = addr;
    g_dyn_shims[g_dyn_shim_count].in_use = 1;
    g_dyn_shim_count++;
    pthread_mutex_unlock(&g_dyn_shim_lock);
    return 0;
}

#if BIONIC_REAL_SHIMS

/* --- Runtime / Errno / Stack Protector / C++ ABI --- */

static uintptr_t shim_stack_chk_guard = 0x514e5837U; /* "QNX7" */

static int *shim_errno(void) {
    return bionic_linux_errno_cell();
}

static void shim_xlat_errno(void) {
    int e = errno;
    if (e > 34) errno = bionic_errno_to_linux(e);
}

static int g_io_fail_logs = 0;
static void io_fail_log(const char *fn, const char *path, int fd, long rc, int err) {
    if (g_io_fail_logs >= 400) return;
    g_io_fail_logs++;
    fprintf(stderr, "[io_fail] fn=%s %s%s fd=%d rc=%ld errno=%d (%s)\n", fn,
            path ? "path=" : "", path ? path : "", fd, rc, err, strerror(err));
    fflush(stderr);
}

static void shim_abort(void) {
    void *caller = __builtin_return_address(0);
    struct { const char *fn; void *fb; const char *sn; void *sa; } dli;
    if (bionic_dladdr(caller, &dli)) {
        fprintf(stderr, "[bionic_shim] abort() called from %p (%s+0x%x sym=%s+0x%x)\n",
                caller, dli.fn ? dli.fn : "?",
                (unsigned)((uintptr_t)caller - (uintptr_t)dli.fb),
                dli.sn ? dli.sn : "?",
                dli.sa ? (unsigned)((uintptr_t)caller - (uintptr_t)dli.sa) : 0U);
    }
    uintptr_t *sp = (uintptr_t *)__builtin_frame_address(0);
    if (sp) {
        int matches = 0;
        for (int i = 0; i < 512 && matches < 40; i++) {
            uintptr_t v = sp[i];
            if (((v & 1U) || (v & 3U) == 0U) && bionic_dladdr((void *)v, &dli)) {
                fprintf(stderr, "[bionic_shim] abort stack[%d] sp+0x%x = %p (%s+0x%x sym=%s+0x%x)\n",
                        matches, (unsigned)(i * sizeof(uintptr_t)), (void *)v,
                        dli.fn ? dli.fn : "?",
                        (unsigned)(v - (uintptr_t)dli.fb),
                        dli.sn ? dli.sn : "?",
                        dli.sa ? (unsigned)(v - (uintptr_t)dli.sa) : 0U);
                matches++;
            }
        }
    }
    fflush(stderr);
    abort();
}

static void shim_stack_chk_fail(void) {
    void *caller = __builtin_return_address(0);
    struct { const char *fn; void *fb; const char *sn; void *sa; } dli;
    if (bionic_dladdr(caller, &dli)) {
        fprintf(stderr, "[bionic_shim] stack smashing detected! caller=%p (%s+0x%x sym=%s+0x%x)\n",
                caller, dli.fn ? dli.fn : "?",
                (unsigned)((uintptr_t)caller - (uintptr_t)dli.fb),
                dli.sn ? dli.sn : "?",
                dli.sa ? (unsigned)((uintptr_t)caller - (uintptr_t)dli.sa) : 0U);
    } else {
        fprintf(stderr, "[bionic_shim] stack smashing detected! caller=%p\n", caller);
    }
    fflush(stderr);
    abort();
}

typedef struct {
    void (*func)(void *);
    void *arg;
    void *dso;
} cxa_atexit_entry_t;

static cxa_atexit_entry_t g_atexit_list[256];
static size_t g_atexit_count = 0;
static pthread_mutex_t g_atexit_lock = PTHREAD_MUTEX_INITIALIZER;

static int shim_cxa_atexit(void (*func)(void *), void *arg, void *dso) {
    if (!func) return 0;
    pthread_mutex_lock(&g_atexit_lock);
    int rc = -1;
    if (g_atexit_count < 256) {
        g_atexit_list[g_atexit_count].func = func;
        g_atexit_list[g_atexit_count].arg = arg;
        g_atexit_list[g_atexit_count].dso = dso;
        g_atexit_count++;
        rc = 0;
    }
    pthread_mutex_unlock(&g_atexit_lock);
    return rc;
}

static int shim_aeabi_atexit(void *arg, void (*func)(void *), void *dso) {
    return shim_cxa_atexit(func, arg, dso);
}

static int shim_register_atfork(void (*prepare)(void), void (*parent)(void),
                                void (*child)(void), void *dso) {
    (void)prepare;
    (void)parent;
    (void)child;
    (void)dso;
    return 0;
}

static int shim_pthread_atfork(void (*prepare)(void), void (*parent)(void), void (*child)(void)) {
    return shim_register_atfork(prepare, parent, child, NULL);
}

static void shim_cxa_finalize(void *dso) {
    pthread_mutex_lock(&g_atexit_lock);
    for (size_t i = g_atexit_count; i > 0; i--) {
        cxa_atexit_entry_t *e = &g_atexit_list[i - 1];
        if (e->func && (dso == NULL || e->dso == dso)) {
            void (*fn)(void *) = e->func;
            void *arg = e->arg;
            e->func = NULL;
            pthread_mutex_unlock(&g_atexit_lock);
            fn(arg);
            pthread_mutex_lock(&g_atexit_lock);
        }
    }
    pthread_mutex_unlock(&g_atexit_lock);
}

static void shim_cxa_pure_virtual(void) {
    fprintf(stderr, "[bionic_shim] pure virtual method called\n");
    abort();
}

static void shim_cxa_deleted_virtual(void) {
    fprintf(stderr, "[bionic_shim] deleted virtual method called\n");
    abort();
}

static pthread_mutex_t g_cxa_guard_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cxa_guard_cond = PTHREAD_COND_INITIALIZER;

static int shim_cxa_guard_acquire(uint32_t *guard) {
    if (!guard) return 0;
    pthread_mutex_lock(&g_cxa_guard_lock);
    while ((*guard & 0xffU) == 2U) {
        pthread_cond_wait(&g_cxa_guard_cond, &g_cxa_guard_lock);
    }
    if ((*guard & 0xffU) == 1U) {
        pthread_mutex_unlock(&g_cxa_guard_lock);
        return 0;
    }
    *guard = 2U;
    pthread_mutex_unlock(&g_cxa_guard_lock);
    return 1;
}

static void shim_cxa_guard_release(uint32_t *guard) {
    if (!guard) return;
    pthread_mutex_lock(&g_cxa_guard_lock);
    *guard = 1U;
    pthread_cond_broadcast(&g_cxa_guard_cond);
    pthread_mutex_unlock(&g_cxa_guard_lock);
}

static void shim_cxa_guard_abort(uint32_t *guard) {
    if (!guard) return;
    pthread_mutex_lock(&g_cxa_guard_lock);
    *guard = 0U;
    pthread_cond_broadcast(&g_cxa_guard_cond);
    pthread_mutex_unlock(&g_cxa_guard_lock);
}

static void *shim_cxa_allocate_exception(size_t thrown_size) {
    return calloc(1, thrown_size + 64);
}

static void shim_cxa_free_exception(void *thrown_obj) {
    free(thrown_obj);
}

static void shim_cxa_throw(void *thrown_obj, void *tinfo, void (*dest)(void *)) {
    (void)thrown_obj;
    (void)tinfo;
    (void)dest;
    fprintf(stderr, "[bionic_shim] uncaught C++ exception in guest DSO\n");
    abort();
}

static void *shim_cxa_begin_catch(void *exc) { return exc; }
static void shim_cxa_end_catch(void) {}

static char *shim_cxa_demangle(const char *mangled, char *buf, size_t *len, int *status) {
    (void)mangled;
    (void)buf;
    (void)len;
    if (status) *status = -2;
    return NULL;
}

static void *shim_operator_new(unsigned int sz) {
    return malloc(sz ? (size_t)sz : 1U);
}

static void shim_operator_delete(void *ptr) {
    free(ptr);
}

static void shim_operator_delete_sized(void *ptr, unsigned int sz) {
    (void)sz;
    free(ptr);
}

/* --- System Calls / Process Info --- */

static long shim_sysconf(int name) {
    /* Android Bionic _SC_* constants */
    switch (name) {
    case 6:  return sysconf(_SC_CLK_TCK);
    case 11: return sysconf(_SC_OPEN_MAX);
    case 39: /* _SC_PAGESIZE */
    case 40: /* _SC_PAGE_SIZE */
        return 4096L;
    case 96: return sysconf(_SC_NPROCESSORS_CONF);
    case 97: return sysconf(_SC_NPROCESSORS_ONLN);
    case 98: return 262144L; /* _SC_PHYS_PAGES (~1 GiB) */
    case 99: return 131072L; /* _SC_AVPHYS_PAGES (~512 MiB) */
    default: return sysconf(name);
    }
}

static pid_t shim_gettid(void) {
    return (pid_t)(uintptr_t)pthread_self();
}

static char g_prctl_name[16] = "android_thread";
static pthread_mutex_t g_prctl_lock = PTHREAD_MUTEX_INITIALIZER;

static int shim_prctl(int option, unsigned long arg2, unsigned long arg3,
                      unsigned long arg4, unsigned long arg5) {
    (void)arg3;
    (void)arg4;
    (void)arg5;
    switch (option) {
    case 15: /* PR_SET_NAME */
        if (arg2) {
            pthread_mutex_lock(&g_prctl_lock);
            snprintf(g_prctl_name, sizeof(g_prctl_name), "%s", (const char *)(uintptr_t)arg2);
            pthread_mutex_unlock(&g_prctl_lock);
        }
        return 0;
    case 16: /* PR_GET_NAME */
        if (arg2) {
            pthread_mutex_lock(&g_prctl_lock);
            snprintf((char *)(uintptr_t)arg2, 16, "%s", g_prctl_name);
            pthread_mutex_unlock(&g_prctl_lock);
        }
        return 0;
    case 3:  /* PR_GET_DUMPABLE */
        return 1;
    case 4:  /* PR_SET_DUMPABLE */
    case 38: /* PR_SET_NO_NEW_PRIVS */
    case 0x53564d41: /* PR_SET_VMA */
        return 0;
    default:
        return 0;
    }
}

static long shim_syscall(long number, ...) {
    va_list ap;
    va_start(ap, number);
    long ret = -1;

    if (number == 224) {
        /* SYS_gettid on ARM32 & i686 */
        ret = (long)shim_gettid();
    } else if (number == 240) {
        /* SYS_futex(uaddr, op, val, timeout, uaddr2, val3) */
        volatile int32_t *uaddr = va_arg(ap, volatile int32_t *);
        int op = va_arg(ap, int);
        int32_t val = va_arg(ap, int32_t);
        const void *timeout = va_arg(ap, const void *);
        ret = (long)bionic_futex(uaddr, op, val, timeout);
    } else if (number == 270 || number == 268) {
        /* SYS_tgkill(tgid, tid, sig) */
        (void)va_arg(ap, int);
        int tid = va_arg(ap, int);
        int sig = va_arg(ap, int);
        ret = (tid > 0 && sig >= 0) ? 0 : -1;
    } else if (number == 243) {
        /* SYS_set_thread_area on Linux i686 (not available on QNX microkernel) */
        fprintf(stderr, "[bionic_shim] syscall(SYS_set_thread_area=243) invoked (unsupported on QNX x86)\n");
        errno = ENOSYS;
        ret = -1;
    } else if (number == 384 || number == 355) {
        /* SYS_getrandom(buf, buflen, flags) */
        uint8_t *buf = va_arg(ap, uint8_t *);
        size_t len = va_arg(ap, size_t);
        (void)va_arg(ap, unsigned int);
        if (!buf) {
            errno = EFAULT;
            ret = -1;
        } else {
            int fd = open("/dev/urandom", O_RDONLY);
            if (fd >= 0) {
                ssize_t nr = read(fd, buf, len);
                close(fd);
                ret = (long)nr;
            } else {
                uint32_t seed = (uint32_t)time(NULL) ^ (uint32_t)(uintptr_t)buf;
                for (size_t i = 0; i < len; i++) {
                    seed = seed * 1664525U + 1013904223U;
                    buf[i] = (uint8_t)(seed >> 24);
                }
                ret = (long)len;
            }
        }
    } else {
        errno = ENOSYS;
        ret = -1;
    }

    va_end(ap);
    return ret;
}

/* --- Memory & Mmap --- */

static void *shim_memalign(size_t alignment, size_t size) {
    void *ptr = NULL;
    if (alignment < sizeof(void *)) alignment = sizeof(void *);
    if (posix_memalign(&ptr, alignment, size) != 0) return NULL;
    return ptr;
}

static void *shim_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset) {
    if (!(flags & 0x20) && bionic_compat_is_ashmem_fd(fd)) {
        return bionic_compat_mmap_ashmem(fd, len, prot, flags, (long)offset);
    }

    int qprot = PROT_NONE;
    if (prot & 1) qprot |= PROT_READ;
    if (prot & 2) qprot |= PROT_WRITE;
    if (prot & 4) qprot |= PROT_EXEC;

    int qflags = 0;
    if (flags & 0x01) qflags |= MAP_SHARED;
    if (flags & 0x02) qflags |= MAP_PRIVATE;
    if (flags & 0x10) qflags |= MAP_FIXED;
    if (flags & 0x20) {
#ifdef __QNXNTO__
        qflags |= MAP_ANON;
        fd = NOFD;
#else
        qflags |= MAP_ANONYMOUS;
        fd = -1;
#endif
        offset = 0;
    }
    void *res = mmap(addr, len, qprot, qflags, fd, offset);
    if (res == MAP_FAILED) {
        int e = errno;
        io_fail_log("mmap", NULL, fd, -1L, e);
        errno = bionic_errno_to_linux(e);
    }
    return res;
}

static void *shim_mmap64(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) {
    return shim_mmap(addr, len, prot, flags, fd, (off_t)offset);
}

/* Meta Breakpad rewrites gai_strerror() with an inline Linux svc #0; returning
   this static buffer keeps it off read-only host data so mprotect can refuse. */
static const char k_bionic_gai_err[] = "getaddrinfo error";

static int shim_mprotect(void *addr, size_t len, int prot) {
    if ((prot & (2 | 4)) == (2 | 4) && addr != NULL
            && (uintptr_t)addr <= (uintptr_t)k_bionic_gai_err
            && (uintptr_t)addr + len > (uintptr_t)k_bionic_gai_err) {
        errno = EACCES;
        return -1;
    }
    int qprot = PROT_NONE;
    if (prot & 1) qprot |= PROT_READ;
    if (prot & 2) qprot |= PROT_WRITE;
    if (prot & 4) qprot |= PROT_EXEC;
    return mprotect(addr, len, qprot);
}

static int shim_madvise(void *addr, size_t len, int advice) {
    (void)addr;
    (void)len;
    (void)advice;
    return 0;
}

static void *shim_mremap(void *old_address, size_t old_size, size_t new_size, int flags, ...) {
#ifdef __QNXNTO__
    (void)old_address;
    (void)old_size;
    (void)new_size;
    (void)flags;
    errno = ENOSYS;
    return MAP_FAILED;
#else
    if (flags & MREMAP_FIXED) {
        va_list ap;
        va_start(ap, flags);
        void *new_address = va_arg(ap, void *);
        va_end(ap);
        return mremap(old_address, old_size, new_size, flags, new_address);
    }
    return mremap(old_address, old_size, new_size, flags);
#endif
}

/* --- Strings, Formatting & Fortify Helpers --- */

static char *shim_strndup(const char *s, size_t n) {
    if (!s) return NULL;
    size_t len = 0;
    while (len < n && s[len] != '\0') len++;
    char *copy = (char *)malloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, s, len);
    copy[len] = '\0';
    return copy;
}

static size_t shim_strlcpy(char *dst, const char *src, size_t siz) {
    size_t slen = strlen(src);
    if (siz > 0) {
        size_t copy = (slen >= siz) ? (siz - 1) : slen;
        memcpy(dst, src, copy);
        dst[copy] = '\0';
    }
    return slen;
}

static size_t shim_strlcat(char *dst, const char *src, size_t siz) {
    size_t dlen = 0;
    while (dlen < siz && dst[dlen] != '\0') dlen++;
    size_t slen = strlen(src);
    if (dlen == siz) return siz + slen;
    size_t rem = siz - dlen - 1;
    size_t copy = (slen < rem) ? slen : rem;
    if (copy > 0) memcpy(dst + dlen, src, copy);
    dst[dlen + copy] = '\0';
    return dlen + slen;
}

static int shim_vasprintf(char **strp, const char *fmt, va_list ap) {
    if (!strp) return -1;
    if (!fmt) fmt = "";
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int needed = bb_safe_vsnprintf(NULL, 0, fmt, ap_copy);
    va_end(ap_copy);
    if (needed < 0) {
        *strp = NULL;
        return -1;
    }
    char *buf = (char *)malloc((size_t)needed + 1);
    if (!buf) {
        *strp = NULL;
        return -1;
    }
    int written = bb_safe_vsnprintf(buf, (size_t)needed + 1, fmt, ap);
    *strp = buf;
    return written;
}

static int shim_asprintf(char **strp, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = shim_vasprintf(strp, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap) {
    return bb_safe_vsnprintf(buf, size, fmt, ap);
}

static int shim_snprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = bb_safe_vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_vsprintf(char *buf, const char *fmt, va_list ap) {
    return bb_safe_vsnprintf(buf, (size_t)INT_MAX, fmt, ap);
}

static int shim_sprintf(char *buf, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = bb_safe_vsnprintf(buf, (size_t)INT_MAX, fmt, ap);
    va_end(ap);
    return r;
}

static char *shim_stpcpy(char *dst, const char *src) {
    while ((*dst = *src) != '\0') {
        dst++;
        src++;
    }
    return dst;
}

static char *shim_strerror(int errnum) {
    return strerror(bionic_errno_from_linux(errnum));
}

static int shim_strerror_r(int errnum, char *buf, size_t buflen) {
    if (!buf || buflen == 0) return EINVAL;
    const char *msg = strerror(bionic_errno_from_linux(errnum));
    snprintf(buf, buflen, "%s", msg ? msg : "unknown error");
    return 0;
}

static int shim_isalpha(int c) { return isalpha(c); }
static int shim_isdigit(int c) { return isdigit(c); }
static int shim_isalnum(int c) { return isalnum(c); }
static int shim_isspace(int c) { return isspace(c); }
static int shim_isxdigit(int c) { return isxdigit(c); }
static int shim_isprint(int c) { return isprint(c); }
static int shim_islower(int c) { return islower(c); }
static int shim_isupper(int c) { return isupper(c); }
static int shim_tolower(int c) { return tolower(c); }
static int shim_toupper(int c) { return toupper(c); }

static void *shim_memcpy_chk(void *dst, const void *src, size_t len, size_t dst_len) {
    if (len > dst_len) shim_stack_chk_fail();
    return memcpy(dst, src, len);
}

static void *shim_memmove_chk(void *dst, const void *src, size_t len, size_t dst_len) {
    if (len > dst_len) shim_stack_chk_fail();
    return memmove(dst, src, len);
}

static void *shim_memset_chk(void *dst, int c, size_t len, size_t dst_len) {
    if (len > dst_len) shim_stack_chk_fail();
    return memset(dst, c, len);
}

static char *shim_strcpy_chk(char *dst, const char *src, size_t dst_len) {
    size_t n = strlen(src) + 1;
    if (n > dst_len) shim_stack_chk_fail();
    return memcpy(dst, src, n);
}

static char *shim_strncpy_chk(char *dst, const char *src, size_t len, size_t dst_len) {
    if (len > dst_len) shim_stack_chk_fail();
    return strncpy(dst, src, len);
}

static char *shim_strcat_chk(char *dst, const char *src, size_t dst_len) {
    size_t dlen = strlen(dst);
    size_t slen = strlen(src);
    if (dlen + slen + 1 > dst_len) shim_stack_chk_fail();
    memcpy(dst + dlen, src, slen + 1);
    return dst;
}

static size_t shim_strlcpy_chk(char *dst, const char *src, size_t siz, size_t dst_len) {
    if (siz > dst_len) shim_stack_chk_fail();
    return shim_strlcpy(dst, src, siz);
}

static size_t shim_strlcat_chk(char *dst, const char *src, size_t siz, size_t dst_len) {
    if (siz > dst_len) shim_stack_chk_fail();
    return shim_strlcat(dst, src, siz);
}

static size_t shim_strlen_chk(const char *s, size_t s_len) {
    size_t n = strlen(s);
    if (n >= s_len) shim_stack_chk_fail();
    return n;
}

static int shim_vsnprintf_chk(char *dst, size_t size, int flags, size_t dst_len,
                              const char *fmt, va_list ap) {
    (void)flags;
    if (size > dst_len) shim_stack_chk_fail();
    return bb_safe_vsnprintf(dst, size, fmt, ap);
}

static int shim_snprintf_chk(char *dst, size_t size, int flags, size_t dst_len,
                             const char *fmt, ...) {
    (void)flags;
    if (size > dst_len) shim_stack_chk_fail();
    va_list ap;
    va_start(ap, fmt);
    int r = bb_safe_vsnprintf(dst, size, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_vsprintf_chk(char *dst, int flags, size_t dst_len, const char *fmt, va_list ap) {
    (void)flags;
    return bb_safe_vsnprintf(dst, dst_len, fmt, ap);
}

static int shim_sprintf_chk(char *dst, int flags, size_t dst_len, const char *fmt, ...) {
    (void)flags;
    va_list ap;
    va_start(ap, fmt);
    int r = bb_safe_vsnprintf(dst, dst_len, fmt, ap);
    va_end(ap);
    return r;
}

/* --- Stdio / File Descriptors / Ioctl / Stat --- */

static int shim_stdin_tag = 0;
static int shim_stdout_tag = 0;
static int shim_stderr_tag = 0;
static FILE *shim_stdin_ptr = (FILE *)&shim_stdin_tag;
static FILE *shim_stdout_ptr = (FILE *)&shim_stdout_tag;
static FILE *shim_stderr_ptr = (FILE *)&shim_stderr_tag;
static uint8_t shim_bionic_sF[3][84];

typedef struct {
    uint32_t magic;
    int in_use;
    int eof_flag;
    int err_flag;
    int has_unget;
    unsigned char unget_ch;
    void *cookie;
    int (*readfn)(void *, char *, int);
    int (*writefn)(void *, const char *, int);
    long (*seekfn)(void *, long, int);
    int (*closefn)(void *);
} shim_funopen_file_t;

#define SHIM_FUNOPEN_MAGIC 0x46554E4FU
#define SHIM_FUNOPEN_CAP   64
static shim_funopen_file_t g_funopen_pool[SHIM_FUNOPEN_CAP];
static pthread_mutex_t g_funopen_mu = PTHREAD_MUTEX_INITIALIZER;

static shim_funopen_file_t *as_funopen(FILE *f) {
    uintptr_t p = (uintptr_t)f;
    uintptr_t lo = (uintptr_t)&g_funopen_pool[0];
    uintptr_t hi = (uintptr_t)&g_funopen_pool[SHIM_FUNOPEN_CAP];
    if (p < lo || p >= hi) return NULL;
    if (((p - lo) % sizeof(g_funopen_pool[0])) != 0) return NULL;
    shim_funopen_file_t *fo = (shim_funopen_file_t *)p;
    if (!fo->in_use || fo->magic != SHIM_FUNOPEN_MAGIC) return NULL;
    return fo;
}

static size_t funopen_read_bytes(shim_funopen_file_t *fo, uint8_t *dst, size_t total) {
    size_t got = 0;
    if (!fo || total == 0) return 0;
    if (fo->has_unget) {
        dst[got++] = fo->unget_ch;
        fo->has_unget = 0;
    }
    if (!fo->readfn) {
        fo->err_flag = 1;
        errno = EBADF;
        return got;
    }
    while (got < total) {
        size_t rem = total - got;
        int chunk = rem > 65536U ? 65536 : (int)rem;
        int r = fo->readfn(fo->cookie, (char *)(dst + got), chunk);
        if (r > 0) {
            got += (size_t)r;
        } else if (r == 0) {
            fo->eof_flag = 1;
            break;
        } else {
            fo->err_flag = 1;
            break;
        }
    }
    return got;
}

static size_t funopen_write_bytes(shim_funopen_file_t *fo, const uint8_t *src, size_t total) {
    size_t sent = 0;
    if (!fo || total == 0) return 0;
    if (!fo->writefn) {
        fo->err_flag = 1;
        errno = EBADF;
        return 0;
    }
    while (sent < total) {
        size_t rem = total - sent;
        int chunk = rem > 65536U ? 65536 : (int)rem;
        int w = fo->writefn(fo->cookie, (const char *)(src + sent), chunk);
        if (w > 0) {
            sent += (size_t)w;
        } else {
            fo->err_flag = 1;
            break;
        }
    }
    return sent;
}

static FILE *unwrap_file(FILE *f) {
    if (f == shim_stdin_ptr || f == (FILE *)&shim_bionic_sF[0]) return stdin;
    if (f == shim_stdout_ptr || f == (FILE *)&shim_bionic_sF[1]) return stdout;
    if (f == shim_stderr_ptr || f == (FILE *)&shim_bionic_sF[2]) return stderr;
    return f;
}

static int shim_vfprintf(FILE *f, const char *fmt, va_list ap) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        char buf[1024];
        int n = bb_safe_vsnprintf(buf, sizeof(buf), fmt, ap);
        if (n <= 0) return n;
        size_t wlen = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
        return (int)funopen_write_bytes(fo, (const uint8_t *)buf, wlen);
    }
    char *heap_buf = NULL;
    int n = shim_vasprintf(&heap_buf, fmt, ap);
    if (n < 0 || !heap_buf) return -1;
    size_t w = fwrite(heap_buf, 1, (size_t)n, unwrap_file(f));
    free(heap_buf);
    return (w == (size_t)n) ? n : -1;
}

static int shim_fprintf(FILE *f, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = shim_vfprintf(f, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_vprintf(const char *fmt, va_list ap) {
    return shim_vfprintf(stdout, fmt, ap);
}

static int shim_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = shim_vfprintf(stdout, fmt, ap);
    va_end(ap);
    return r;
}

static size_t shim_fread(void *ptr, size_t sz, size_t n, FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        if (sz == 0 || n == 0) return 0;
        size_t got = funopen_read_bytes(fo, (uint8_t *)ptr, sz * n);
        return got / sz;
    }
    return fread(ptr, sz, n, unwrap_file(f));
}

static size_t shim_fwrite(const void *ptr, size_t sz, size_t n, FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        if (sz == 0 || n == 0) return 0;
        size_t sent = funopen_write_bytes(fo, (const uint8_t *)ptr, sz * n);
        return sent / sz;
    }
    return fwrite(ptr, sz, n, unwrap_file(f));
}

static int shim_fflush(FILE *f) {
    if (as_funopen(f)) return 0;
    return fflush(f ? unwrap_file(f) : NULL);
}

static int shim_fputs(const char *s, FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        if (!s) return EOF;
        size_t len = strlen(s);
        return (funopen_write_bytes(fo, (const uint8_t *)s, len) == len) ? 0 : EOF;
    }
    return fputs(s, unwrap_file(f));
}

static char *shim_fgets_chk(char *s, int n, FILE *f, size_t slen) {
    int lim = n;
    if (slen > 0 && (size_t)n > slen) lim = (int)slen;
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        if (!s || lim <= 0) return NULL;
        int idx = 0;
        while (idx < lim - 1) {
            uint8_t ch = 0;
            if (funopen_read_bytes(fo, &ch, 1) != 1) break;
            s[idx++] = (char)ch;
            if (ch == '\n') break;
        }
        if (idx == 0) return NULL;
        s[idx] = '\0';
        return s;
    }
    return fgets(s, lim, unwrap_file(f));
}

static char *shim_fgets(char *s, int n, FILE *f) {
    return shim_fgets_chk(s, n, f, 0);
}

static FILE *shim_fdopen(int fd, const char *mode) {
    return fdopen(fd, mode);
}

static int shim_feof(FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) return fo->eof_flag;
    return feof(unwrap_file(f));
}

static int shim_setvbuf(FILE *f, char *buf, int mode, size_t size) {
    if (as_funopen(f)) return 0;
    return setvbuf(unwrap_file(f), buf, mode, size);
}

static void shim_setbuf(FILE *f, char *buf) {
    if (as_funopen(f)) return;
    setbuf(unwrap_file(f), buf);
}

static FILE *shim_funopen(const void *cookie,
                          int (*readfn)(void *, char *, int),
                          int (*writefn)(void *, const char *, int),
                          long (*seekfn)(void *, long, int),
                          int (*closefn)(void *)) {
    if (!readfn && !writefn) {
        errno = EINVAL;
        return NULL;
    }
    shim_funopen_file_t *slot = NULL;
    pthread_mutex_lock(&g_funopen_mu);
    for (size_t i = 0; i < SHIM_FUNOPEN_CAP; i++) {
        if (!g_funopen_pool[i].in_use) {
            slot = &g_funopen_pool[i];
            memset(slot, 0, sizeof(*slot));
            slot->magic = SHIM_FUNOPEN_MAGIC;
            slot->in_use = 1;
            slot->cookie = (void *)(uintptr_t)cookie;
            slot->readfn = readfn;
            slot->writefn = writefn;
            slot->seekfn = seekfn;
            slot->closefn = closefn;
            break;
        }
    }
    pthread_mutex_unlock(&g_funopen_mu);
    if (!slot) {
        errno = ENOMEM;
        return NULL;
    }
    return (FILE *)slot;
}

static int shim_fclose(FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        int rc = fo->closefn ? fo->closefn(fo->cookie) : 0;
        pthread_mutex_lock(&g_funopen_mu);
        fo->in_use = 0;
        fo->magic = 0;
        pthread_mutex_unlock(&g_funopen_mu);
        return rc;
    }
    return fclose(unwrap_file(f));
}

static int shim_fseek(FILE *f, long off, int whence) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        if (!fo->seekfn) { errno = ESPIPE; return -1; }
        long r = fo->seekfn(fo->cookie, off, whence);
        if (r < 0) { fo->err_flag = 1; return -1; }
        fo->eof_flag = 0;
        fo->has_unget = 0;
        return 0;
    }
    return fseek(unwrap_file(f), off, whence);
}

static long shim_ftell(FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        if (!fo->seekfn) { errno = ESPIPE; return -1L; }
        return fo->seekfn(fo->cookie, 0L, SEEK_CUR);
    }
    return ftell(unwrap_file(f));
}

static int shim_open_impl(const char *path, int bflags, mode_t mode) {
    if (!path) {
        errno = EFAULT;
        return -1;
    }
    if (strcmp(path, "/dev/ashmem") == 0) {
        return bionic_ashmem_open_dev();
    }
    int qflags = bflags & O_ACCMODE;
    if (bflags & 0100) qflags |= O_CREAT;
    if (bflags & 0200) qflags |= O_EXCL;
    if (bflags & 01000) qflags |= O_TRUNC;
    if (bflags & 02000) qflags |= O_APPEND;
    if (bflags & 04000) qflags |= O_NONBLOCK;
#ifdef O_CLOEXEC
    if (bflags & 02000000) qflags |= O_CLOEXEC;
#endif
    if (qflags & O_CREAT) {
        return open(path, qflags, mode);
    }
    return open(path, qflags);
}

static int shim_open(const char *path, int bflags, ...) {
    mode_t mode = 0;
    if (bflags & 0100) {
        va_list ap;
        va_start(ap, bflags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    int fd = shim_open_impl(path, bflags, mode);
    if (fd < 0) {
        int e = errno;
        if (e != ENOENT) io_fail_log("open", path, -1, fd, e);
        errno = bionic_errno_to_linux(e);
    }
    return fd;
}

static int shim_open_2(const char *path, int bflags) {
    int fd = shim_open_impl(path, bflags, 0);
    if (fd < 0) {
        int e = errno;
        if (e != ENOENT) io_fail_log("open_2", path, -1, fd, e);
        errno = bionic_errno_to_linux(e);
    }
    return fd;
}

#ifdef __QNXNTO__
static int web_timerfd_close(int fd); /* defined in bionic_webview_qnx.inc, included below */
#endif

static int shim_close(int fd) {
    #ifdef __QNXNTO__
    return web_timerfd_close(fd);
#else
    return bionic_compat_close(fd);
#endif
}

static ssize_t shim_read(int fd, void *buf, size_t count) {
    ssize_t rc = (ssize_t)bionic_compat_read(fd, buf, count);
    if (rc < 0) shim_xlat_errno();
    return rc;
}

static ssize_t shim_write(int fd, const void *buf, size_t count) {
    ssize_t rc = (ssize_t)bionic_compat_write(fd, buf, count);
    if (rc < 0) shim_xlat_errno();
    return rc;
}

static ssize_t shim_read_chk(int fd, void *buf, size_t count, size_t buf_size) {
    if (count > buf_size) shim_stack_chk_fail();
    return shim_read(fd, buf, count);
}

static ssize_t shim_write_chk(int fd, const void *buf, size_t count, size_t buf_size) {
    if (count > buf_size) shim_stack_chk_fail();
    return shim_write(fd, buf, count);
}

static int shim_ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    va_start(ap, req);
    unsigned long arg = va_arg(ap, unsigned long);
    va_end(ap);

    int rc;
    if (bionic_compat_is_ashmem_fd(fd)) {
        rc = bionic_ashmem_ioctl(fd, req, arg);
    } else {
#ifdef FIONREAD
        if (req == 0x541BUL) {
            rc = ioctl(fd, FIONREAD, (void *)(uintptr_t)arg);
            if (rc < 0) shim_xlat_errno();
            return rc;
        }
#endif
#ifdef FIONBIO
        if (req == 0x5421UL) {
            rc = ioctl(fd, FIONBIO, (void *)(uintptr_t)arg);
            if (rc < 0) shim_xlat_errno();
            return rc;
        }
#endif
        rc = ioctl(fd, (int)req, (void *)(uintptr_t)arg);
    }
    if (rc < 0) shim_xlat_errno();
    return rc;
}

typedef struct {
    int16_t l_type, l_whence;
    int32_t l_start, l_len, l_pid;
} bionic_flock32_t; /* 16 bytes */

typedef struct {
    int16_t l_type, l_whence;
    uint32_t __pad;
    int64_t l_start, l_len;
    int32_t l_pid;
    uint32_t __pad2;
} bionic_flock64_t; /* 32 bytes */

static short lock_type_to_host(int t) {
    return t == 0 ? F_RDLCK : t == 1 ? F_WRLCK : F_UNLCK;
}

static short lock_type_to_bionic(int t) {
    return t == F_RDLCK ? 0 : t == F_WRLCK ? 1 : 2;
}

static int shim_fcntl_lock(int fd, int lcmd, void *p) {
    if (!p) { errno = EFAULT; return -1; }
    int is64 = (lcmd >= 12 && lcmd <= 14) || (lcmd >= 36 && lcmd <= 38);
    int op = is64 ? (lcmd >= 36 ? lcmd - 36 : lcmd - 12) : lcmd - 5; /* 0=GET 1=SET 2=SETW */
    struct flock hl;
    memset(&hl, 0, sizeof(hl));
    if (is64) {
        bionic_flock64_t *b = (bionic_flock64_t *)p;
        hl.l_type = lock_type_to_host(b->l_type);
        hl.l_whence = b->l_whence;
        hl.l_start = (off_t)b->l_start;
        hl.l_len = (off_t)b->l_len;
    } else {
        bionic_flock32_t *b = (bionic_flock32_t *)p;
        hl.l_type = lock_type_to_host(b->l_type);
        hl.l_whence = b->l_whence;
        hl.l_start = (off_t)b->l_start;
        hl.l_len = (off_t)b->l_len;
    }
    int hcmd = op == 0 ? F_GETLK : op == 1 ? F_SETLK : F_SETLKW;
    int rc = fcntl(fd, hcmd, &hl);
    if (rc != 0) {
        int e = errno;
        char fn_buf[32];
        snprintf(fn_buf, sizeof(fn_buf), "fcntl_lock(cmd=%d)", lcmd);
        io_fail_log(fn_buf, NULL, fd, rc, e);
        errno = bionic_errno_to_linux(e);
    }
    if (rc == 0 && op == 0) {
        if (is64) {
            bionic_flock64_t *b = (bionic_flock64_t *)p;
            b->l_type = lock_type_to_bionic(hl.l_type);
            b->l_whence = hl.l_whence;
            b->l_start = hl.l_start;
            b->l_len = hl.l_len;
            b->l_pid = hl.l_pid;
        } else {
            bionic_flock32_t *b = (bionic_flock32_t *)p;
            b->l_type = lock_type_to_bionic(hl.l_type);
            b->l_whence = hl.l_whence;
            b->l_start = (int32_t)hl.l_start;
            b->l_len = (int32_t)hl.l_len;
            b->l_pid = hl.l_pid;
        }
    }
    return rc;
}

static int shim_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    long arg = va_arg(ap, long);
    va_end(ap);
    switch (cmd) {
    case 0: { /* F_DUPFD */
        int rc = fcntl(fd, F_DUPFD, arg);
        if (rc < 0) shim_xlat_errno();
        return rc;
    }
    case 1: { /* F_GETFD */
        int rc = fcntl(fd, F_GETFD, 0);
        if (rc < 0) shim_xlat_errno();
        return rc;
    }
    case 2: { /* F_SETFD */
        int rc = fcntl(fd, F_SETFD, arg);
        if (rc < 0) shim_xlat_errno();
        return rc;
    }
    case 3: { /* F_GETFL */
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl < 0) { shim_xlat_errno(); return fl; }
        return bionic_oflags_to_linux(fl);
    }
    case 4: { /* F_SETFL */
        int cur = fcntl(fd, F_GETFL, 0);
        if (cur < 0) { shim_xlat_errno(); return cur; }
        int rc = fcntl(fd, F_SETFL, bionic_oflags_to_host((int)arg, cur));
        if (rc < 0) shim_xlat_errno();
        return rc;
    }
    case 5: case 6: case 7:
    case 12: case 13: case 14:
    case 36: case 37: case 38:
        return shim_fcntl_lock(fd, cmd, (void *)(uintptr_t)arg);
    case 8: { /* F_SETOWN */
#ifdef F_SETOWN
        int rc = fcntl(fd, F_SETOWN, arg);
        if (rc < 0) shim_xlat_errno();
        return rc;
#else
        return 0;
#endif
    }
    case 9: { /* F_GETOWN */
#ifdef F_GETOWN
        int rc = fcntl(fd, F_GETOWN, 0);
        if (rc < 0) shim_xlat_errno();
        return rc;
#else
        return 0;
#endif
    }
    case 10: /* F_SETSIG */
    case 11: /* F_GETSIG */
        return 0;
    case 1030: { /* F_DUPFD_CLOEXEC */
        int nfd = fcntl(fd, F_DUPFD, arg);
        if (nfd >= 0) (void)fcntl(nfd, F_SETFD, FD_CLOEXEC);
        else shim_xlat_errno();
        return nfd;
    }
    default:
        errno = EINVAL;
        return -1;
    }
}

static int shim_poll(void *fds_raw, unsigned long nfds, int timeout) {
    struct pollfd *fds = (struct pollfd *)fds_raw;
    if (!fds || nfds == 0) {
        int rc = poll(fds, (nfds_t)nfds, timeout);
        if (rc < 0) shim_xlat_errno();
        return rc;
    }
    short stack_ev[64];
    short *orig_ev = (nfds <= 64) ? stack_ev : (short *)malloc(nfds * sizeof(short));
    if (!orig_ev) { errno = ENOMEM; return -1; }
    for (unsigned long i = 0; i < nfds; i++) {
        orig_ev[i] = fds[i].events;
        fds[i].events = bionic_poll_to_host(orig_ev[i]);
        fds[i].revents = 0;
    }
    int rc = poll(fds, (nfds_t)nfds, timeout);
    if (rc < 0) shim_xlat_errno();
    for (unsigned long i = 0; i < nfds; i++) {
        fds[i].events = orig_ev[i];
        fds[i].revents = bionic_poll_to_linux(fds[i].revents);
    }
    if (orig_ev != stack_ev) free(orig_ev);
    return rc;
}

static int shim_pipe2(int pipefd[2], int flags) {
    if (pipe(pipefd) != 0) return -1;
    if (flags & 04000) {
        int fl0 = fcntl(pipefd[0], F_GETFL, 0);
        int fl1 = fcntl(pipefd[1], F_GETFL, 0);
        if (fl0 >= 0) (void)fcntl(pipefd[0], F_SETFL, fl0 | O_NONBLOCK);
        if (fl1 >= 0) (void)fcntl(pipefd[1], F_SETFL, fl1 | O_NONBLOCK);
    }
    if (flags & 02000000) {
        (void)fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
    }
    return 0;
}

static int shim_ftruncate64(int fd, int64_t len) {
    int rc = ftruncate(fd, (off_t)len);
    if (rc != 0) {
        int e = errno;
        io_fail_log("ftruncate64", NULL, fd, rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static int shim_dbg_ftruncate(int fd, off_t len) {
    int rc = ftruncate(fd, len);
    if (rc != 0) {
        int e = errno;
        io_fail_log("ftruncate", NULL, fd, rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static int shim_dbg_fsync(int fd) {
    int rc = fsync(fd);
    if (rc != 0) {
        int e = errno;
        io_fail_log("fsync", NULL, fd, rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static int shim_dbg_unlink(const char *p) {
    int rc = unlink(p);
    if (rc != 0) {
        int e = errno;
        if (e != ENOENT) io_fail_log("unlink", p, -1, rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static int shim_dbg_rename(const char *oldpath, const char *newpath) {
    int rc = rename(oldpath, newpath);
    if (rc != 0) {
        int e = errno;
        io_fail_log("rename", oldpath, -1, rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static FILE *shim_fopen(const char *path, const char *mode) {
    FILE *fp = fopen(path, mode);
    if (!fp) shim_xlat_errno();
    return fp;
}

static int shim_mkdir(const char *path, mode_t mode) {
    int rc = mkdir(path, mode);
    if (rc != 0) shim_xlat_errno();
    return rc;
}

static int shim_rmdir(const char *path) {
    int rc = rmdir(path);
    if (rc != 0) shim_xlat_errno();
    return rc;
}

/* --- ABI-Safe QNX Pthread Shims (Android 4-byte mutex/cond -> QNX structs) --- */

typedef struct { int32_t value; } bionic_mutex_t;
typedef struct { int32_t value; } bionic_cond_t;
typedef int32_t bionic_once_t;

#define MAX_SHIM_SYNC 1024

typedef struct {
    bionic_mutex_t *key;
    pthread_mutex_t mutex;
    int in_use;
} mutex_slot_t;

typedef struct {
    bionic_cond_t *key;
    pthread_cond_t cond;
    int in_use;
} cond_slot_t;

static mutex_slot_t g_mutex_slots[MAX_SHIM_SYNC];
static cond_slot_t g_cond_slots[MAX_SHIM_SYNC];
static pthread_mutex_t g_sync_table_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_once_cond = PTHREAD_COND_INITIALIZER;

static pthread_mutex_t *resolve_qnx_mutex(bionic_mutex_t *bm, int create_if_missing) {
    if (!bm) return NULL;
    pthread_mutex_lock(&g_sync_table_lock);
    for (size_t i = 0; i < MAX_SHIM_SYNC; i++) {
        if (g_mutex_slots[i].in_use && g_mutex_slots[i].key == bm) {
            pthread_mutex_t *m = &g_mutex_slots[i].mutex;
            pthread_mutex_unlock(&g_sync_table_lock);
            return m;
        }
    }
    if (!create_if_missing) {
        pthread_mutex_unlock(&g_sync_table_lock);
        return NULL;
    }
    for (size_t i = 0; i < MAX_SHIM_SYNC; i++) {
        if (!g_mutex_slots[i].in_use) {
            pthread_mutexattr_t attr;
            pthread_mutexattr_init(&attr);
            int val = bm->value;
            if ((val & 0xc000) == 0x4000) {
                pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
            } else if ((val & 0xc000) == 0x8000) {
                pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
            }
            pthread_mutex_init(&g_mutex_slots[i].mutex, &attr);
            pthread_mutexattr_destroy(&attr);
            g_mutex_slots[i].key = bm;
            g_mutex_slots[i].in_use = 1;
            pthread_mutex_t *m = &g_mutex_slots[i].mutex;
            pthread_mutex_unlock(&g_sync_table_lock);
            return m;
        }
    }
    pthread_mutex_unlock(&g_sync_table_lock);
    return NULL;
}

static int shim_pthread_mutex_init(bionic_mutex_t *bm, const void *battr) {
    if (!bm) return EINVAL;
    if (battr) {
        int attr_val = *(const int *)battr;
        bm->value = (attr_val & 0x3) << 14;
    }
    pthread_mutex_t *m = resolve_qnx_mutex(bm, 1);
    return m ? 0 : ENOMEM;
}

static int shim_pthread_mutex_destroy(bionic_mutex_t *bm) {
    if (!bm) return EINVAL;
    pthread_mutex_lock(&g_sync_table_lock);
    for (size_t i = 0; i < MAX_SHIM_SYNC; i++) {
        if (g_mutex_slots[i].in_use && g_mutex_slots[i].key == bm) {
            int rc = pthread_mutex_destroy(&g_mutex_slots[i].mutex);
            g_mutex_slots[i].in_use = 0;
            g_mutex_slots[i].key = NULL;
            pthread_mutex_unlock(&g_sync_table_lock);
            return rc;
        }
    }
    pthread_mutex_unlock(&g_sync_table_lock);
    return 0;
}

static int shim_pthread_mutex_lock(bionic_mutex_t *bm) {
    pthread_mutex_t *m = resolve_qnx_mutex(bm, 1);
    return m ? pthread_mutex_lock(m) : EINVAL;
}

static int shim_pthread_mutex_trylock(bionic_mutex_t *bm) {
    pthread_mutex_t *m = resolve_qnx_mutex(bm, 1);
    return m ? pthread_mutex_trylock(m) : EINVAL;
}

static int shim_pthread_mutex_unlock(bionic_mutex_t *bm) {
    pthread_mutex_t *m = resolve_qnx_mutex(bm, 0);
    return m ? pthread_mutex_unlock(m) : EINVAL;
}

static int shim_pthread_mutexattr_init(int *attr) {
    if (attr) *attr = 0;
    return 0;
}
static int shim_pthread_mutexattr_destroy(int *attr) {
    (void)attr;
    return 0;
}
static int shim_pthread_mutexattr_settype(int *attr, int type) {
    if (!attr) return EINVAL;
    *attr = (*attr & ~0x3) | (type & 0x3);
    return 0;
}
static int shim_pthread_mutexattr_gettype(const int *attr, int *type) {
    if (!attr || !type) return EINVAL;
    *type = *attr & 0x3;
    return 0;
}

static pthread_cond_t *resolve_qnx_cond(bionic_cond_t *bc, int create_if_missing) {
    if (!bc) return NULL;
    pthread_mutex_lock(&g_sync_table_lock);
    for (size_t i = 0; i < MAX_SHIM_SYNC; i++) {
        if (g_cond_slots[i].in_use && g_cond_slots[i].key == bc) {
            pthread_cond_t *c = &g_cond_slots[i].cond;
            pthread_mutex_unlock(&g_sync_table_lock);
            return c;
        }
    }
    if (!create_if_missing) {
        pthread_mutex_unlock(&g_sync_table_lock);
        return NULL;
    }
    for (size_t i = 0; i < MAX_SHIM_SYNC; i++) {
        if (!g_cond_slots[i].in_use) {
            pthread_cond_init(&g_cond_slots[i].cond, NULL);
            g_cond_slots[i].key = bc;
            g_cond_slots[i].in_use = 1;
            pthread_cond_t *c = &g_cond_slots[i].cond;
            pthread_mutex_unlock(&g_sync_table_lock);
            return c;
        }
    }
    pthread_mutex_unlock(&g_sync_table_lock);
    return NULL;
}

static int shim_pthread_cond_init(bionic_cond_t *bc, const void *attr) {
    (void)attr;
    if (!bc) return EINVAL;
    pthread_cond_t *c = resolve_qnx_cond(bc, 1);
    return c ? 0 : ENOMEM;
}

static int shim_pthread_cond_destroy(bionic_cond_t *bc) {
    if (!bc) return EINVAL;
    pthread_mutex_lock(&g_sync_table_lock);
    for (size_t i = 0; i < MAX_SHIM_SYNC; i++) {
        if (g_cond_slots[i].in_use && g_cond_slots[i].key == bc) {
            int rc = pthread_cond_destroy(&g_cond_slots[i].cond);
            g_cond_slots[i].in_use = 0;
            g_cond_slots[i].key = NULL;
            pthread_mutex_unlock(&g_sync_table_lock);
            return rc;
        }
    }
    pthread_mutex_unlock(&g_sync_table_lock);
    return 0;
}

static int shim_pthread_cond_wait(bionic_cond_t *bc, bionic_mutex_t *bm) {
    pthread_cond_t *c = resolve_qnx_cond(bc, 1);
    pthread_mutex_t *m = resolve_qnx_mutex(bm, 1);
    if (!c || !m) return EINVAL;
    return pthread_cond_wait(c, m);
}

static int shim_pthread_cond_timedwait(bionic_cond_t *bc, bionic_mutex_t *bm,
                                       const struct timespec *abstime) {
    pthread_cond_t *c = resolve_qnx_cond(bc, 1);
    pthread_mutex_t *m = resolve_qnx_mutex(bm, 1);
    if (!c || !m || !abstime) return EINVAL;
    return bionic_errno_to_linux(pthread_cond_timedwait(c, m, abstime));
}

static int shim_pthread_cond_timedwait_relative_np(bionic_cond_t *bc, bionic_mutex_t *bm,
                                                   const struct timespec *reltime) {
    pthread_cond_t *c = resolve_qnx_cond(bc, 1);
    pthread_mutex_t *m = resolve_qnx_mutex(bm, 1);
    if (!c || !m || !reltime) return EINVAL;
    struct timespec abstime;
    if (clock_gettime(CLOCK_REALTIME, &abstime) != 0) return errno ? bionic_errno_to_linux(errno) : EINVAL;
    abstime.tv_sec += reltime->tv_sec;
    abstime.tv_nsec += reltime->tv_nsec;
    if (abstime.tv_nsec >= 1000000000L) {
        abstime.tv_sec += abstime.tv_nsec / 1000000000L;
        abstime.tv_nsec %= 1000000000L;
    }
    return bionic_errno_to_linux(pthread_cond_timedwait(c, m, &abstime));
}

/* POSIX semaphore handle table (32-bit Bionic sem_t is 4 bytes, QNX sem_t is larger) */
#define MAX_SHIM_SEMS 256
typedef struct {
    void *key;
    sem_t sem;
    int in_use;
} sem_slot_t;
static sem_slot_t g_sem_slots[MAX_SHIM_SEMS];

static sem_t *resolve_qnx_sem(void *bs, int create_if_missing, int pshared, unsigned int value) {
    if (!bs) return NULL;
    pthread_mutex_lock(&g_sync_table_lock);
    for (size_t i = 0; i < MAX_SHIM_SEMS; i++) {
        if (g_sem_slots[i].in_use && g_sem_slots[i].key == bs) {
            sem_t *s = &g_sem_slots[i].sem;
            pthread_mutex_unlock(&g_sync_table_lock);
            return s;
        }
    }
    if (!create_if_missing) {
        pthread_mutex_unlock(&g_sync_table_lock);
        return NULL;
    }
    for (size_t i = 0; i < MAX_SHIM_SEMS; i++) {
        if (!g_sem_slots[i].in_use) {
            if (sem_init(&g_sem_slots[i].sem, pshared ? 1 : 0, value) != 0) {
                pthread_mutex_unlock(&g_sync_table_lock);
                return NULL;
            }
            g_sem_slots[i].key = bs;
            g_sem_slots[i].in_use = 1;
            sem_t *s = &g_sem_slots[i].sem;
            pthread_mutex_unlock(&g_sync_table_lock);
            return s;
        }
    }
    pthread_mutex_unlock(&g_sync_table_lock);
    return NULL;
}

static int shim_sem_init(void *bs, int pshared, unsigned int value) {
    if (!bs) { errno = EINVAL; return -1; }
    pthread_mutex_lock(&g_sync_table_lock);
    for (size_t i = 0; i < MAX_SHIM_SEMS; i++) {
        if (g_sem_slots[i].in_use && g_sem_slots[i].key == bs) {
            (void)sem_destroy(&g_sem_slots[i].sem);
            g_sem_slots[i].in_use = 0;
            g_sem_slots[i].key = NULL;
            break;
        }
    }
    pthread_mutex_unlock(&g_sync_table_lock);
    return resolve_qnx_sem(bs, 1, pshared, value) ? 0 : -1;
}

static int shim_sem_destroy(void *bs) {
    if (!bs) { errno = EINVAL; return -1; }
    pthread_mutex_lock(&g_sync_table_lock);
    for (size_t i = 0; i < MAX_SHIM_SEMS; i++) {
        if (g_sem_slots[i].in_use && g_sem_slots[i].key == bs) {
            int rc = sem_destroy(&g_sem_slots[i].sem);
            g_sem_slots[i].in_use = 0;
            g_sem_slots[i].key = NULL;
            pthread_mutex_unlock(&g_sync_table_lock);
            return rc;
        }
    }
    pthread_mutex_unlock(&g_sync_table_lock);
    return 0;
}

/* Bionic ARM32 struct sigaction layout (mirrors bionic_sigaction32_t in bionic_linux_compat.c) */
typedef struct { void *handler; uint32_t flags; void *restorer; uint32_t mask; } bionic_sigaction32_t_compat;

static int shim_sem_wait(void *bs) {
    sem_t *s = resolve_qnx_sem(bs, 1, 0, 0);
    if (!s) { errno = EINVAL; return -1; }
    return sem_wait(s);
}

static int shim_sem_post(void *bs) {
    sem_t *s = resolve_qnx_sem(bs, 1, 0, 0);
    if (!s) { errno = EINVAL; return -1; }
    return sem_post(s);
}

static int shim_pthread_cond_signal(bionic_cond_t *bc) {
    pthread_cond_t *c = resolve_qnx_cond(bc, 1);
    return c ? pthread_cond_signal(c) : EINVAL;
}

static int shim_pthread_cond_broadcast(bionic_cond_t *bc) {
    pthread_cond_t *c = resolve_qnx_cond(bc, 1);
    return c ? pthread_cond_broadcast(c) : EINVAL;
}

static int shim_pthread_condattr_init(int *attr) { if (attr) *attr = 0; return 0; }
static int shim_pthread_condattr_destroy(int *attr) { (void)attr; return 0; }
static int shim_pthread_condattr_setclock(int *attr, int clk) { if (attr) *attr = clk; return 0; }

static int shim_pthread_rwlockattr_init(long *attr) { if (attr) *attr = 0; return 0; }
static int shim_pthread_rwlockattr_destroy(long *attr) { (void)attr; return 0; }
static int shim_pthread_rwlockattr_setpshared(long *attr, int p) { if (attr) *attr = p; return 0; }
static int shim_pthread_rwlockattr_getpshared(const long *attr, int *p) {
    if (!attr || !p) return EINVAL;
    *p = (int)*attr;
    return 0;
}

static int shim_pthread_once(bionic_once_t *once_ctrl, void (*init_routine)(void)) {
    if (!once_ctrl || !init_routine) return EINVAL;
    pthread_mutex_lock(&g_sync_table_lock);
    while (*once_ctrl == 1) {
        pthread_cond_wait(&g_once_cond, &g_sync_table_lock);
    }
    if (*once_ctrl == 0) {
        *once_ctrl = 1;
        pthread_mutex_unlock(&g_sync_table_lock);
        init_routine();
        pthread_mutex_lock(&g_sync_table_lock);
        *once_ctrl = 2;
        pthread_cond_broadcast(&g_once_cond);
        pthread_mutex_unlock(&g_sync_table_lock);
        return 0;
    }
    pthread_mutex_unlock(&g_sync_table_lock);
    return 0;
}

typedef struct {
    void *(*start_fn)(void *);
    void *arg;
} bionic_thread_start_t;

static void *bionic_thread_trampoline(void *raw) {
    bionic_thread_start_t *st = (bionic_thread_start_t *)raw;
    void *(*fn)(void *) = st->start_fn;
    void *arg = st->arg;
    free(st);
    bionic_init_x86_tls_gs();
    return fn(arg);
}

typedef struct {
    uint32_t flags;
    void *stack_base;
    size_t stack_size;
    size_t guard_size;
    int32_t sched_policy;
    int32_t sched_priority;
} bionic_pthread_attr32_t;

static int shim_pthread_create(long *thread_out, const void *battr,
                               void *(*start_fn)(void *), void *arg) {
    bionic_thread_start_t *st = (bionic_thread_start_t *)malloc(sizeof(*st));
    if (!st) return ENOMEM;
    st->start_fn = start_fn;
    st->arg = arg;

    pthread_attr_t qattr;
    pthread_attr_init(&qattr);
    if (battr) {
        const bionic_pthread_attr32_t *ba = (const bionic_pthread_attr32_t *)battr;
        if (ba->stack_size >= 65536U && ba->stack_size <= 16U * 1024U * 1024U) {
            (void)pthread_attr_setstacksize(&qattr, ba->stack_size);
        }
        if (ba->flags & 1U) {
            (void)pthread_attr_setdetachstate(&qattr, PTHREAD_CREATE_DETACHED);
        }
    }

    pthread_t qt = 0;
    int rc = pthread_create(&qt, &qattr, bionic_thread_trampoline, st);
    pthread_attr_destroy(&qattr);
    if (rc != 0) {
        free(st);
        return rc;
    }
    if (thread_out) {
        *thread_out = (long)qt;
    }
    return 0;
}

static int shim_pthread_join(long thread, void **retval) {
    return pthread_join((pthread_t)thread, retval);
}

static int shim_pthread_detach(long thread) {
    return pthread_detach((pthread_t)thread);
}

static long shim_pthread_self(void) {
    return (long)pthread_self();
}

static int shim_pthread_equal(long t1, long t2) {
    return pthread_equal((pthread_t)t1, (pthread_t)t2);
}

static int shim_pthread_attr_init(void *attr) {
    if (!attr) return EINVAL;
    bionic_pthread_attr32_t *ba = (bionic_pthread_attr32_t *)attr;
    memset(ba, 0, sizeof(*ba));
    ba->stack_size = 512U * 1024U;
    ba->guard_size = 4096U;
    return 0;
}

static int shim_pthread_attr_destroy(void *attr) {
    (void)attr;
    return 0;
}

static int shim_pthread_attr_setdetachstate(void *attr, int state) {
    if (!attr) return EINVAL;
    bionic_pthread_attr32_t *ba = (bionic_pthread_attr32_t *)attr;
    if (state) ba->flags |= 1U;
    else ba->flags &= ~1U;
    return 0;
}

static int shim_pthread_attr_setstacksize(void *attr, size_t sz) {
    if (!attr) return EINVAL;
    bionic_pthread_attr32_t *ba = (bionic_pthread_attr32_t *)attr;
    ba->stack_size = sz;
    return 0;
}

static int shim_pthread_attr_setstack(void *attr, void *stackaddr, size_t stacksize) {
    if (!attr) return EINVAL;
    bionic_pthread_attr32_t *ba = (bionic_pthread_attr32_t *)attr;
    ba->stack_base = stackaddr;
    ba->stack_size = stacksize;
    return 0;
}

static int shim_pthread_attr_getstack(const void *attr, void **stackaddr, size_t *stacksize) {
    if (!attr) return EINVAL;
    const bionic_pthread_attr32_t *ba = (const bionic_pthread_attr32_t *)attr;
    if (stackaddr) *stackaddr = ba->stack_base;
    if (stacksize) *stacksize = ba->stack_size;
    return 0;
}

static int shim_pthread_attr_getguardsize(const void *attr, size_t *guardsize) {
    if (!attr || !guardsize) return EINVAL;
    const bionic_pthread_attr32_t *ba = (const bionic_pthread_attr32_t *)attr;
    *guardsize = ba->guard_size ? ba->guard_size : 4096U;
    return 0;
}

static int shim_pthread_getattr_np(long thread, void *attr) {
    if (!attr) return EINVAL;
    (void)thread;
    bionic_pthread_attr32_t *ba = (bionic_pthread_attr32_t *)attr;
    memset(ba, 0, sizeof(*ba));
    ba->guard_size = 4096U;

    volatile char stack_probe = 0;
    uintptr_t sp = (uintptr_t)&stack_probe;
    uintptr_t base = (sp & ~(uintptr_t)4095U) - 256U * 1024U;
    size_t sz = 512U * 1024U;
#ifdef __QNXNTO__
    struct _thread_local_storage *tls = __tls();
    if (tls && tls->__stackaddr) {
        uintptr_t saddr = (uintptr_t)tls->__stackaddr;
        if (saddr < sp && (sp - saddr) < 8U * 1024U * 1024U) {
            base = saddr & ~(uintptr_t)4095U;
            size_t dist = (size_t)((sp - base) + 65536U);
            sz = (dist + 4095U) & ~(size_t)4095U;
            if (sz < 256U * 1024U) sz = 256U * 1024U;
        }
    }
#endif
    ba->stack_base = (void *)base;
    ba->stack_size = sz;
    return 0;
}

static int shim_pthread_getcpuclockid(long thread, clockid_t *clock_id) {
    (void)thread;
    if (!clock_id) return EINVAL;
    *clock_id = 1; /* CLOCK_MONOTONIC in Bionic */
    return 0;
}

static int shim_pthread_getschedparam(long thread, int *policy, struct sched_param *param) {
    return pthread_getschedparam((pthread_t)thread, policy, param);
}

static pid_t shim_pthread_gettid_np(long thread) {
    return (pid_t)(uintptr_t)thread;
}

static int shim_pthread_kill(long thread, int sig) {
    if (sig == 0) return 0;
    return pthread_kill((pthread_t)thread, sig);
}

static int shim_pthread_setname_np(long thread, const char *name) {
    (void)thread;
    if (name) {
        pthread_mutex_lock(&g_prctl_lock);
        snprintf(g_prctl_name, sizeof(g_prctl_name), "%s", name);
        pthread_mutex_unlock(&g_prctl_lock);
    }
    return 0;
}

static int shim_pthread_sigmask(int how, const void *set, void *oldset) {
    return bionic_sigprocmask(how, set, oldset) == 0 ? 0 : errno;
}

static int shim_pthread_key_create(int *key, void (*dtor)(void *)) {
    pthread_key_t qk;
    int rc = pthread_key_create(&qk, dtor);
    if (rc == 0 && key) *key = (int)qk;
    return rc;
}

static int shim_pthread_key_delete(int key) {
    return pthread_key_delete((pthread_key_t)key);
}

static void *shim_pthread_getspecific(int key) {
    return pthread_getspecific((pthread_key_t)key);
}

static int shim_pthread_setspecific(int key, const void *val) {
    return pthread_setspecific((pthread_key_t)key, val);
}

/* --- Time --- */

static int shim_clock_gettime(int bionic_clk_id, struct timespec *tp) {
    clockid_t qclk = CLOCK_REALTIME;
    switch (bionic_clk_id) {
    case 0: qclk = CLOCK_REALTIME; break;
    case 1:
    case 2:
    case 3:
    case 7: qclk = CLOCK_MONOTONIC; break;
    default: qclk = CLOCK_REALTIME; break;
    }
    return clock_gettime(qclk, tp);
}

/* --- Android Logging --- */

static int shim_android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
    char msg[512];
    int n = bb_safe_vsnprintf(msg, sizeof(msg), fmt ? fmt : "", ap);
    if (g_log_sink) {
        g_log_sink(prio, tag ? tag : "Android", msg);
    }
    /* Tee to stderr too: the host sink goes to slog2, which has no reader
     * tool on BB10; guest CHECK/FATAL lines must reach bar_launch.log. */
    fprintf(stderr, "[A/%d/%s] %s\n", prio, tag ? tag : "Android", msg);
    return n;
}

static int shim_android_log_print(int prio, const char *tag, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = shim_android_log_vprint(prio, tag, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_android_log_write(int prio, const char *tag, const char *text) {
    return shim_android_log_print(prio, tag, "%s", text ? text : "");
}

static void shim___assert2(const char *file, int line, const char *function,
                           const char *expr) {
    fprintf(stderr, "bionic assert: %s at %s:%d (%s)\n",
            expr ? expr : "?", file ? file : "?", line, function ? function : "?");
    abort();
}

static void shim___assert(const char *file, int line, const char *expr) {
    shim___assert2(file, line, NULL, expr);
}

static void shim_android_log_assert(const char *cond, const char *tag, const char *fmt, ...) {
    char msg[512];
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        bb_safe_vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
    } else {
        bb_safe_snprintf(msg, sizeof(msg), "assertion failed: %s", cond ? cond : "?");
    }
    shim_android_log_write(7, tag ? tag : "AndroidAssert", msg);
    abort();
}

/* --- Dynamic Loader (libdl) --- */

static void *shim_dlopen(const char *filename, int flag) {
    (void)flag;
    char errbuf[256];
    return bionic_dlopen(filename, errbuf, sizeof(errbuf));
}

static void *shim_dlsym(void *handle, const char *symbol) {
    uintptr_t hval = (uintptr_t)handle;
    /* Android Bionic 32-bit RTLD_DEFAULT = (void*)-1, RTLD_NEXT = (void*)-2, POSIX NULL */
    if (handle == NULL || hval == (uintptr_t)0xffffffffU || hval == (uintptr_t)0xfffffffeU) {
        return bionic_dlsym_global(symbol);
    }
    return bionic_dlsym((bionic_handle_t *)handle, symbol);
}

static int shim_dlclose(void *handle) {
    return bionic_dlclose((bionic_handle_t *)handle);
}

static const char *shim_dlerror(void) {
    return bionic_dlerror();
}

/* --- zlib Shims (forwards to system libz when BIONIC_USE_SYSTEM_ZLIB is set) --- */

#ifndef BIONIC_ZLIB_SYSTEM

static unsigned long shim_crc32(unsigned long crc, const uint8_t *buf, unsigned int len) {
    if (!buf) return 0UL;
    uint32_t c = (uint32_t)crc ^ 0xffffffffU;
    for (unsigned int i = 0; i < len; i++) {
        c ^= (uint32_t)buf[i];
        for (int b = 0; b < 8; b++) {
            c = (c >> 1) ^ (0xedb88320U & (0U - (c & 1U)));
        }
    }
    return (unsigned long)(c ^ 0xffffffffU);
}

static unsigned long shim_adler32(unsigned long adler, const uint8_t *buf, unsigned int len) {
    if (!buf) return 1UL;
    uint32_t s1 = (uint32_t)(adler & 0xffffU);
    uint32_t s2 = (uint32_t)((adler >> 16) & 0xffffU);
    for (unsigned int i = 0; i < len; i++) {
        s1 = (s1 + buf[i]) % 65521U;
        s2 = (s2 + s1) % 65521U;
    }
    return (unsigned long)((s2 << 16) | s1);
}

static const char *shim_zlibVersion(void) { return "1.2.8-bb10"; }
static int shim_inflateInit_(void *strm, const char *ver, int sz) {
    (void)strm; (void)ver; (void)sz;
    return -2; /* Z_STREAM_ERROR */
}
static int shim_inflateInit2_(void *strm, int wbits, const char *ver, int sz) {
    (void)strm; (void)wbits; (void)ver; (void)sz;
    return -2;
}
static int shim_inflate(void *strm, int flush) { (void)strm; (void)flush; return -2; }
static int shim_inflateEnd(void *strm) { (void)strm; return 0; }
static int shim_inflateReset(void *strm) { (void)strm; return 0; }
static int shim_deflateInit_(void *strm, int level, const char *ver, int sz) {
    (void)strm; (void)level; (void)ver; (void)sz;
    return -2;
}
static int shim_deflateInit2_(void *strm, int level, int method, int wbits,
                              int memlevel, int strategy, const char *ver, int sz) {
    (void)strm; (void)level; (void)method; (void)wbits;
    (void)memlevel; (void)strategy; (void)ver; (void)sz;
    return -2;
}
static int shim_deflate(void *strm, int flush) { (void)strm; (void)flush; return -2; }
static int shim_deflateEnd(void *strm) { (void)strm; return 0; }
static int shim_deflateReset(void *strm) { (void)strm; return 0; }
static int shim_uncompress(uint8_t *dst, unsigned long *dstlen,
                           const uint8_t *src, unsigned long srclen) {
    (void)dst; (void)dstlen; (void)src; (void)srclen;
    return -2;
}
static int shim_compress(uint8_t *dst, unsigned long *dstlen,
                         const uint8_t *src, unsigned long srclen) {
    (void)dst; (void)dstlen; (void)src; (void)srclen;
    return -2;
}
static int shim_compress2(uint8_t *dst, unsigned long *dstlen,
                          const uint8_t *src, unsigned long srclen, int level) {
    (void)dst; (void)dstlen; (void)src; (void)srclen; (void)level;
    return -2;
}
static unsigned long shim_compressBound(unsigned long srclen) {
    return srclen + (srclen >> 12) + (srclen >> 14) + (srclen >> 25) + 13UL;
}

static int shim_deflateParams(void *strm, int level, int strategy) {
    (void)strm; (void)level; (void)strategy;
    return -2;
}
static int shim_deflateSetDictionary(void *strm, const uint8_t *dict, unsigned int dictlen) {
    (void)strm; (void)dict; (void)dictlen;
    return -2;
}
static int shim_inflateSetDictionary(void *strm, const uint8_t *dict, unsigned int dictlen) {
    (void)strm; (void)dict; (void)dictlen;
    return -2;
}
static const char *shim_zError(int err) {
    (void)err;
    return "zlib error";
}

#endif /* !BIONIC_ZLIB_SYSTEM */

/* --- Extended AOSP API 25 Bionic/POSIX/C++ Shims --- */

/* Bionic legacy _ctype_ and _tolower_tab_ (used by libcrypto.so) */
static const signed char g_bionic_ctype_data[257] = {
    0,
    0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x28,0x28,0x28,0x28,0x28,0x20,0x20,
    0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,0x20,
    (signed char)0x88,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,0x10,
    0x04,0x04,0x04,0x04,0x04,0x04,0x04,0x04,0x04,0x04,0x10,0x10,0x10,0x10,0x10,0x10,
    0x10,0x41,0x41,0x41,0x41,0x41,0x41,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x10,0x10,0x10,0x10,0x10,
    0x10,0x42,0x42,0x42,0x42,0x42,0x42,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,
    0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x02,0x10,0x10,0x10,0x10,0x20,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};
static const signed char *shim_ctype_ptr = g_bionic_ctype_data;

static const short g_bionic_tolower_data[257] = {
    -1,
    0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,
    16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,
    32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,
    48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,
    64,97,98,99,100,101,102,103,104,105,106,107,108,109,110,111,
    112,113,114,115,116,117,118,119,120,121,122,91,92,93,94,95,
    96,97,98,99,100,101,102,103,104,105,106,107,108,109,110,111,
    112,113,114,115,116,117,118,119,120,121,122,123,124,125,126,127,
    128,129,130,131,132,133,134,135,136,137,138,139,140,141,142,143,
    144,145,146,147,148,149,150,151,152,153,154,155,156,157,158,159,
    160,161,162,163,164,165,166,167,168,169,170,171,172,173,174,175,
    176,177,178,179,180,181,182,183,184,185,186,187,188,189,190,191,
    192,193,194,195,196,197,198,199,200,201,202,203,204,205,206,207,
    208,209,210,211,212,213,214,215,216,217,218,219,220,221,222,223,
    224,225,226,227,228,229,230,231,232,233,234,235,236,237,238,239,
    240,241,242,243,244,245,246,247,248,249,250,251,252,253,254,255
};
static const short *shim_tolower_tab_ptr = g_bionic_tolower_data;

static const uint8_t shim_in6addr_any[16] = { 0 };
static long shim_timezone_val = 0L;
static char shim_tz_utc[] = "UTC";
static char *shim_tzname_arr[2] = { shim_tz_utc, shim_tz_utc };
extern char **environ;

/* Android linker/abort/property/log extensions */
static uint32_t g_app_target_sdk = 25U;

static void shim_android_set_abort_message(const char *msg) {
    fprintf(stderr, "[bionic_abort] %s\n", msg ? msg : "(null)");
    if (g_log_sink && msg) {
        g_log_sink(6, "AndroidAbort", msg);
    }
}

static void shim_android_set_application_target_sdk_version(uint32_t target) {
    g_app_target_sdk = target;
}

static void *shim_android_dlopen_ext(const char *filename, int flag, const void *extinfo) {
    (void)extinfo;
    return shim_dlopen(filename, flag);
}

static void *shim_android_create_namespace(const char *name, const char *ld_lib_path,
                                           const char *default_lib_path, uint64_t type,
                                           const char *permitted_path, void *parent) {
    (void)name; (void)ld_lib_path; (void)default_lib_path;
    (void)type; (void)permitted_path; (void)parent;
    static int dummy_ns = 1;
    return &dummy_ns;
}

static int shim_android_init_namespaces(const char *public_ns_sonames, const char *anon_ns_lib_path) {
    (void)public_ns_sonames;
    (void)anon_ns_lib_path;
    return 1;
}

static void shim_android_get_LD_LIBRARY_PATH(char *buffer, size_t buffer_size) {
    (void)bionic_get_ld_library_path(buffer, buffer_size);
}

static int shim_system_property_get(const char *name, char *value) {
    return bionic_get_system_property(name, value, 92);
}

static int shim_android_log_buf_print(int bufID, int prio, const char *tag, const char *fmt, ...) {
    (void)bufID;
    va_list ap;
    va_start(ap, fmt);
    int r = shim_android_log_vprint(prio, tag, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_android_log_buf_write(int bufID, int prio, const char *tag, const char *text) {
    (void)bufID;
    return shim_android_log_write(prio, tag, text);
}

static int shim_android_log_btwrite(int32_t tag, char type, const void *payload, size_t len) {
    (void)tag; (void)type; (void)payload; (void)len;
    return 0;
}

static int shim_android_log_error_write(int tag, const char *subTag, int32_t uid,
                                        const char *data, uint32_t dataLen) {
    (void)tag; (void)uid;
    return shim_android_log_print(6, subTag ? subTag : "AndroidErr", "%.*s",
                                  (int)(dataLen < 256 ? dataLen : 256), data ? data : "");
}

static int shim_android_log_is_loggable(int prio, const char *tag, int default_prio) {
    (void)tag;
    return prio >= default_prio ? 1 : 0;
}

/* Fortify _chk & GNU helpers */
static int shim_FD_ISSET_chk(int fd, const void *set, size_t set_size) {
    if (!set || fd < 0 || (size_t)(fd / 8) >= set_size) return 0;
    const uint32_t *bits = (const uint32_t *)set;
    return (bits[(unsigned)fd / 32U] & (1U << ((unsigned)fd % 32U))) != 0;
}

static void shim_FD_SET_chk(int fd, void *set, size_t set_size) {
    if (!set || fd < 0 || (size_t)(fd / 8) >= set_size) return;
    uint32_t *bits = (uint32_t *)set;
    bits[(unsigned)fd / 32U] |= (1U << ((unsigned)fd % 32U));
}

static void shim_FD_CLR_chk(int fd, void *set, size_t set_size) {
    if (!set || fd < 0 || (size_t)(fd / 8) >= set_size) return;
    uint32_t *bits = (uint32_t *)set;
    bits[(unsigned)fd / 32U] &= ~(1U << ((unsigned)fd % 32U));
}

static size_t shim_fread_chk(void *buf, size_t buf_sz, size_t sz, size_t n, FILE *f) {
    (void)buf_sz;
    return shim_fread(buf, sz, n, f);
}

static size_t shim_fwrite_chk(const void *buf, size_t buf_sz, size_t sz, size_t n, FILE *f) {
    (void)buf_sz;
    return shim_fwrite(buf, sz, n, f);
}

static char *shim_getcwd_chk(char *buf, size_t len, size_t buf_sz) {
    if (len > buf_sz) shim_stack_chk_fail();
    return getcwd(buf, len);
}

static void *shim_memchr_chk(const void *s, int c, size_t n, size_t buf_sz) {
    if (n > buf_sz) shim_stack_chk_fail();
    return memchr(s, c, n);
}

static int shim_poll_chk(struct pollfd *fds, nfds_t nfds, int timeout, size_t fds_sz) {
    (void)fds_sz;
    return poll(fds, nfds, timeout);
}

static ssize_t shim_pread(int fd, void *buf, size_t count, off_t offset) {
    ssize_t rc = pread(fd, buf, count, offset);
    if (rc < 0) {
        int e = errno;
        io_fail_log("pread", NULL, fd, (long)rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static ssize_t shim_pread64(int fd, void *buf, size_t count, int64_t offset) {
    ssize_t rc = pread(fd, buf, count, (off_t)offset);
    if (rc < 0) {
        int e = errno;
        io_fail_log("pread64", NULL, fd, (long)rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static ssize_t shim_pwrite(int fd, const void *buf, size_t count, off_t offset) {
    ssize_t rc = pwrite(fd, buf, count, offset);
    if (rc < 0) {
        int e = errno;
        io_fail_log("pwrite", NULL, fd, (long)rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static ssize_t shim_pwrite64(int fd, const void *buf, size_t count, int64_t offset) {
    ssize_t rc = pwrite(fd, buf, count, (off_t)offset);
    if (rc < 0) {
        int e = errno;
        io_fail_log("pwrite64", NULL, fd, (long)rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static ssize_t shim_pread_chk(int fd, void *buf, size_t count, off_t offset, size_t buf_sz) {
    if (count > buf_sz) shim_stack_chk_fail();
    return pread(fd, buf, count, offset);
}

static ssize_t shim_pread64_chk(int fd, void *buf, size_t count, int64_t offset, size_t buf_sz) {
    if (count > buf_sz) shim_stack_chk_fail();
    return pread(fd, buf, count, (off_t)offset);
}

static ssize_t shim_pwrite_chk(int fd, const void *buf, size_t count, off_t offset, size_t buf_sz) {
    if (count > buf_sz) shim_stack_chk_fail();
    return pwrite(fd, buf, count, offset);
}

static ssize_t shim_pwrite64_chk(int fd, const void *buf, size_t count, int64_t offset, size_t buf_sz) {
    if (count > buf_sz) shim_stack_chk_fail();
    return pwrite(fd, buf, count, (off_t)offset);
}

static ssize_t shim_readlink_chk(const char *path, char *buf, size_t len, size_t buf_sz) {
    if (len > buf_sz) shim_stack_chk_fail();
    return readlink(path, buf, len);
}

static char *shim_strchr_chk(const char *s, int c, size_t s_len) {
    (void)s_len;
    return strchr(s, c);
}

static char *shim_strrchr_chk(const char *s, int c, size_t s_len) {
    (void)s_len;
    return strrchr(s, c);
}

static char *shim_strncat_chk(char *dst, const char *src, size_t n, size_t dst_len) {
    (void)dst_len;
    return strncat(dst, src, n);
}

static char *shim_strncpy_chk2(char *dst, const char *src, size_t n, size_t dst_len, size_t src_len) {
    (void)src_len;
    if (n > dst_len) shim_stack_chk_fail();
    return strncpy(dst, src, n);
}

static mode_t shim_umask_chk(mode_t mode) {
    return umask(mode);
}

static const char *shim_gnu_basename(const char *path) {
    if (!path) return "";
    const char *p = strrchr(path, '/');
    return p ? (p + 1) : path;
}

static char *shim_basename(char *path) {
    if (!path || !path[0]) {
        static char dot[] = ".";
        return dot;
    }
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        path[--len] = '\0';
    }
    char *slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static char *shim_gnu_strerror_r(int errnum, char *buf, size_t buflen) {
    int host_err = bionic_errno_from_linux(errnum);
    if (buf && buflen > 0) {
        const char *msg = strerror(host_err);
        snprintf(buf, buflen, "%s", msg ? msg : "unknown error");
        return buf;
    }
    return strerror(host_err);
}

static int shim_cxa_thread_atexit_impl(void (*func)(void *), void *arg, void *dso) {
    return shim_cxa_atexit(func, arg, dso);
}

/* Extended stdio / file / process / signal / rlimit / termios shims */
static int64_t shim_lseek64(int fd, int64_t offset, int whence) {
    return (int64_t)lseek(fd, (off_t)offset, whence);
}

static void *shim_AAssetManager_fromJava(void *env, void *assetManager) {
    (void)env;
    (void)assetManager;
    static int g_default_amgr_tag = 1;
    return &g_default_amgr_tag;
}

static void *shim_AAssetManager_open(void *mgr, const char *filename, int mode) {
    (void)mgr;
    (void)filename;
    (void)mode;
    return NULL;
}

static int shim_AAsset_openFileDescriptor(void *asset, off_t *outStart, off_t *outLength) {
    (void)asset;
    (void)outStart;
    (void)outLength;
    errno = ENOENT;
    return -1;
}

static void shim_AAsset_close(void *asset) {
    (void)asset;
}

static int shim_fseeko(FILE *f, off_t off, int whence) {
    if (as_funopen(f)) return shim_fseek(f, (long)off, whence);
    return fseeko(unwrap_file(f), off, whence);
}

static off_t shim_ftello(FILE *f) {
    if (as_funopen(f)) return (off_t)shim_ftell(f);
    return ftello(unwrap_file(f));
}

static int shim_fileno(FILE *f) {
    if (as_funopen(f)) { errno = EBADF; return -1; }
    return fileno(unwrap_file(f));
}

static int shim_ferror(FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) return fo->err_flag;
    return ferror(unwrap_file(f));
}

static void shim_clearerr(FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        fo->eof_flag = 0;
        fo->err_flag = 0;
        return;
    }
    clearerr(unwrap_file(f));
}

static int shim_fputc(int c, FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        uint8_t b = (uint8_t)c;
        return (funopen_write_bytes(fo, &b, 1) == 1) ? b : EOF;
    }
    return fputc(c, unwrap_file(f));
}

static int shim_getc(FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        uint8_t b = 0;
        return (funopen_read_bytes(fo, &b, 1) == 1) ? (int)b : EOF;
    }
    return fgetc(unwrap_file(f));
}

static int shim_ungetc(int c, FILE *f) {
    shim_funopen_file_t *fo = as_funopen(f);
    if (fo) {
        if (c == EOF || fo->has_unget) return EOF;
        fo->unget_ch = (unsigned char)c;
        fo->has_unget = 1;
        fo->eof_flag = 0;
        return fo->unget_ch;
    }
    return ungetc(c, unwrap_file(f));
}

static int shim_putchar(int c) {
    return putchar(c);
}

static void shim_rewind(FILE *f) {
    if (as_funopen(f)) {
        (void)shim_fseek(f, 0L, SEEK_SET);
        shim_clearerr(f);
        return;
    }
    rewind(unwrap_file(f));
}

static int shim_fscanf(FILE *f, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfscanf(unwrap_file(f), fmt, ap);
    va_end(ap);
    return r;
}

static int shim_dprintf(int fd, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = bb_safe_vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    va_end(ap);
    if (n <= 0) return n;
    size_t wlen = (size_t)n < sizeof(buf) ? (size_t)n : (sizeof(buf) - 1U);
    return (int)write(fd, buf, wlen);
}

static ssize_t shim_getline(char **lineptr, size_t *n, FILE *stream) {
    if (!lineptr || !n || !stream) {
        errno = EINVAL;
        return -1;
    }
    FILE *rf = unwrap_file(stream);
    if (!*lineptr || *n == 0) {
        *n = 128;
        *lineptr = (char *)malloc(*n);
        if (!*lineptr) return -1;
    }
    size_t len = 0;
    for (;;) {
        int c = fgetc(rf);
        if (c == EOF) {
            if (len == 0) return -1;
            break;
        }
        if (len + 2 > *n) {
            size_t new_n = (*n) * 2U;
            char *nb = (char *)realloc(*lineptr, new_n);
            if (!nb) return -1;
            *lineptr = nb;
            *n = new_n;
        }
        (*lineptr)[len++] = (char)c;
        if (c == '\n') break;
    }
    (*lineptr)[len] = '\0';
    return (ssize_t)len;
}

static int shim_openat(int dirfd, const char *path, int bflags, ...) {
    (void)dirfd;
    mode_t mode = 0;
    if (bflags & 0100) {
        va_list ap;
        va_start(ap, bflags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    int fd = shim_open_impl(path, bflags, mode);
    if (fd < 0) {
        int e = errno;
        if (e != ENOENT) io_fail_log("openat", path, -1, fd, e);
        errno = bionic_errno_to_linux(e);
    }
    return fd;
}

static int shim_openat_2(int dirfd, const char *path, int bflags) {
    (void)dirfd;
    int fd = shim_open_impl(path, bflags, 0);
    if (fd < 0) {
        int e = errno;
        if (e != ENOENT) io_fail_log("openat_2", path, -1, fd, e);
        errno = bionic_errno_to_linux(e);
    }
    return fd;
}

static int shim_truncate(const char *path, off_t length) {
    return truncate(path, length);
}

static void *shim_fdopendir(int fd) {
    if (fd < 0) {
        errno = EBADF;
        return NULL;
    }
#if defined(__linux__)
    char fdpath[64];
    snprintf(fdpath, sizeof(fdpath), "/proc/self/fd/%d", fd);
    void *d = bionic_opendir(fdpath);
    if (d) {
        close(fd);
        return d;
    }
    return NULL;
#else
    errno = ENOSYS;
    return NULL;
#endif
}

static int shim_unlinkat(int dirfd, const char *pathname, int flags) {
    if (!pathname) {
        errno = EFAULT;
        return -1;
    }
#ifdef __QNXNTO__
    (void)dirfd;
    if (flags & 0x200) { /* Linux AT_REMOVEDIR */
        return rmdir(pathname);
    }
    return unlink(pathname);
#else
    int hflags = (flags & 0x200) ? AT_REMOVEDIR : 0;
    int hdirfd = (dirfd == -100) ? AT_FDCWD : dirfd;
    return unlinkat(hdirfd, pathname, hflags);
#endif
}

static pid_t shim_wait(int *status) {
    return wait(status);
}

static unsigned long shim_getauxval(unsigned long type) {
    if (type == 6UL) { /* AT_PAGESZ */
        return 4096UL;
    }
    errno = ENOENT;
    return 0UL;
}

static int shim_sigsetjmp(void *env, int savemask) {
    if (!env) return 0;
    return sigsetjmp(*(sigjmp_buf *)env, savemask);
}

static void shim_siglongjmp(void *env, int val) {
    if (!env) abort();
    siglongjmp(*(sigjmp_buf *)env, val);
}

static int shim_sigismember(const void *set, int signum) {
    if (!set || signum < 1 || signum > 32) {
        errno = EINVAL;
        return -1;
    }
    return ((*(const uint32_t *)set) & (1U << (unsigned)(signum - 1))) != 0 ? 1 : 0;
}

static int shim_raise(int sig) {
    return raise(sig);
}

typedef struct {
    int32_t ru_utime_sec;
    int32_t ru_utime_usec;
    int32_t ru_stime_sec;
    int32_t ru_stime_usec;
    int32_t ru_maxrss;
    int32_t ru_ixrss;
    int32_t ru_idrss;
    int32_t ru_isrss;
    int32_t ru_minflt;
    int32_t ru_majflt;
    int32_t ru_nswap;
    int32_t ru_inblock;
    int32_t ru_oublock;
    int32_t ru_msgsnd;
    int32_t ru_msgrcv;
    int32_t ru_nsignals;
    int32_t ru_nvcsw;
    int32_t ru_nivcsw;
} bionic_rusage32_t;

static int shim_getrusage(int who, void *usage) {
    if (!usage) {
        errno = EFAULT;
        return -1;
    }
    int hwho = RUSAGE_SELF;
    if (who == -1) {
        hwho = RUSAGE_CHILDREN;
#if defined(RUSAGE_THREAD) && !defined(__QNXNTO__)
    } else if (who == 1) {
        hwho = RUSAGE_THREAD;
#endif
    }
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    if (getrusage(hwho, &ru) != 0) {
        return -1;
    }
    bionic_rusage32_t *out = (bionic_rusage32_t *)usage;
    out->ru_utime_sec  = (int32_t)ru.ru_utime.tv_sec;
    out->ru_utime_usec = (int32_t)ru.ru_utime.tv_usec;
    out->ru_stime_sec  = (int32_t)ru.ru_stime.tv_sec;
    out->ru_stime_usec = (int32_t)ru.ru_stime.tv_usec;
    out->ru_maxrss     = (int32_t)ru.ru_maxrss;
    out->ru_ixrss      = (int32_t)ru.ru_ixrss;
    out->ru_idrss      = (int32_t)ru.ru_idrss;
    out->ru_isrss      = (int32_t)ru.ru_isrss;
    out->ru_minflt     = (int32_t)ru.ru_minflt;
    out->ru_majflt     = (int32_t)ru.ru_majflt;
    out->ru_nswap      = (int32_t)ru.ru_nswap;
    out->ru_inblock    = (int32_t)ru.ru_inblock;
    out->ru_oublock    = (int32_t)ru.ru_oublock;
    out->ru_msgsnd     = (int32_t)ru.ru_msgsnd;
    out->ru_msgrcv     = (int32_t)ru.ru_msgrcv;
    out->ru_nsignals   = (int32_t)ru.ru_nsignals;
    out->ru_nvcsw      = (int32_t)ru.ru_nvcsw;
    out->ru_nivcsw     = (int32_t)ru.ru_nivcsw;
    return 0;
}

static int shim_fnmatch(const char *pattern, const char *string, int bflags) {
    if (!pattern || !string) return FNM_NOMATCH;
    int hflags = 0;
    if (bflags & 0x01) hflags |= FNM_NOESCAPE;
    if (bflags & 0x02) hflags |= FNM_PATHNAME;
    if (bflags & 0x04) hflags |= FNM_PERIOD;
#ifdef FNM_LEADING_DIR
    if (bflags & 0x08) hflags |= FNM_LEADING_DIR;
#endif
#ifdef FNM_CASEFOLD
    if (bflags & 0x10) hflags |= FNM_CASEFOLD;
#endif
    return fnmatch(pattern, string, hflags);
}

static float shim_fminf(float x, float y) { return fminf(x, y); }
static float shim_fmaxf(float x, float y) { return fmaxf(x, y); }
static double shim_trunc(double x) { return trunc(x); }

static wint_t shim_fputwc(wchar_t wc, FILE *f) {
    if (!f || as_funopen(f)) return WEOF;
    return fputwc(wc, unwrap_file(f));
}

static wint_t shim_getwc(FILE *f) {
    if (!f || as_funopen(f)) return WEOF;
    return getwc(unwrap_file(f));
}

static wint_t shim_ungetwc(wint_t wc, FILE *f) {
    if (!f || as_funopen(f)) return WEOF;
    return ungetwc(wc, unwrap_file(f));
}

static const void *shim_memmem(const void *haystack, size_t haystacklen,
                               const void *needle, size_t needlelen) {
    if (needlelen == 0) return haystack;
    if (!haystack || !needle || haystacklen < needlelen) return NULL;
    const uint8_t *h = (const uint8_t *)haystack;
    const uint8_t *n = (const uint8_t *)needle;
    size_t limit = haystacklen - needlelen;
    for (size_t i = 0; i <= limit; i++) {
        if (h[i] == n[0] && memcmp(h + i, n, needlelen) == 0) {
            return (const void *)(h + i);
        }
    }
    return NULL;
}

static void shim_perror(const char *s) {
    const char *msg = strerror(bionic_errno_from_linux(errno));
    if (s && s[0]) {
        fprintf(stderr, "%s: %s\n", s, msg ? msg : "unknown error");
    } else {
        fprintf(stderr, "%s\n", msg ? msg : "unknown error");
    }
}

static int shim_pause(void) {
    return pause();
}

static pid_t shim_wait4(pid_t pid, int *status, int options, void *rusage) {
    if (rusage) {
        memset(rusage, 0, sizeof(bionic_rusage32_t));
    }
    return waitpid(pid, status, options);
}

static int shim_utimensat(int dirfd, const char *pathname, const void *times, int flags) {
    (void)dirfd;
    (void)flags;
    if (!pathname) {
        errno = EFAULT;
        return -1;
    }
#ifdef __QNXNTO__
    if (times) {
        const bionic_timespec32_t *ts = (const bionic_timespec32_t *)times;
        struct timeval tv[2];
        struct timeval now;
        gettimeofday(&now, NULL);
        for (int i = 0; i < 2; i++) {
            if (ts[i].tv_nsec == ((1L << 30) - 1L) || ts[i].tv_nsec == ((1L << 30) - 2L)) {
                tv[i] = now;
            } else {
                tv[i].tv_sec = (time_t)ts[i].tv_sec;
                tv[i].tv_usec = (suseconds_t)(ts[i].tv_nsec / 1000L);
            }
        }
        return utimes(pathname, tv);
    }
    return utimes(pathname, NULL);
#else
    (void)times;
    return 0;
#endif
}

/* Android NDK libjnigraphics.so (AndroidBitmap_*) */
static int shim_AndroidBitmap_getInfo(void *env, void *jbitmap, void *info) {
    (void)env;
    (void)jbitmap;
    if (info) {
        memset(info, 0, 20);
    }
    return -1; /* ANDROID_BITMAP_RESULT_BAD_PARAMETER */
}

static int shim_AndroidBitmap_lockPixels(void *env, void *jbitmap, void **addrPtr) {
    (void)env;
    (void)jbitmap;
    if (addrPtr) {
        *addrPtr = NULL;
    }
    return -1; /* ANDROID_BITMAP_RESULT_BAD_PARAMETER */
}

static int shim_AndroidBitmap_unlockPixels(void *env, void *jbitmap) {
    (void)env;
    (void)jbitmap;
    return -1; /* ANDROID_BITMAP_RESULT_BAD_PARAMETER */
}

static int shim_mkdirat(int dirfd, const char *path, mode_t mode) {
    (void)dirfd;
    return mkdir(path, mode);
}

static int shim_fallocate(int fd, int mode, off_t offset, off_t len) {
    (void)mode;
    struct stat st;
    if (fstat(fd, &st) == 0 && offset + len > st.st_size) {
        int rc = ftruncate(fd, offset + len);
        if (rc != 0) {
            int e = errno;
            io_fail_log("fallocate", NULL, fd, rc, e);
            errno = bionic_errno_to_linux(e);
        }
        return rc;
    }
    return 0;
}

static int shim_posix_fallocate64(int fd, int64_t offset, int64_t len) {
    return shim_fallocate(fd, 0, (off_t)offset, (off_t)len) == 0 ? 0 : errno;
}

static int shim_flock(int fd, int operation) {
    (void)fd; (void)operation;
    return 0;
}

static int shim_fdatasync(int fd) {
    int rc = fsync(fd);
    if (rc != 0) {
        int e = errno;
        io_fail_log("fdatasync", NULL, fd, rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static int shim_mincore(void *addr, size_t length, unsigned char *vec) {
    (void)addr;
    if (vec) {
        size_t pages = (length + 4095U) / 4096U;
        memset(vec, 1, pages);
    }
    return 0;
}

static int shim_msync(void *addr, size_t length, int flags) {
    (void)flags;
    return msync(addr, length, MS_SYNC);
}

static int shim_mlock(const void *addr, size_t len) {
    (void)addr; (void)len;
    return 0;
}

static int shim_munlock(const void *addr, size_t len) {
    (void)addr; (void)len;
    return 0;
}

static int shim_getpagesize(void) {
    long p = sysconf(_SC_PAGESIZE);
    return (p > 0) ? (int)p : 4096;
}

static char *shim_mkdtemp(char *tmpl) {
    if (!tmpl) return NULL;
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return NULL;
    }
    for (int attempt = 0; attempt < 64; attempt++) {
        uint32_t r = (uint32_t)time(NULL) ^ (uint32_t)getpid() ^ (uint32_t)(attempt * 2654435761U);
        for (int i = 0; i < 6; i++) {
            static const char k_chars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
            tmpl[len - 6 + (size_t)i] = k_chars[(r >> (i * 5)) % 36U];
        }
        if (mkdir(tmpl, 0700) == 0) return tmpl;
    }
    errno = EEXIST;
    return NULL;
}

static ssize_t shim_sendfile(int out_fd, int in_fd, off_t *offset, size_t count) {
    uint8_t buf[4096];
    size_t total = 0;
    off_t cur = offset ? *offset : 0;
    while (total < count) {
        size_t chunk = (count - total < sizeof(buf)) ? (count - total) : sizeof(buf);
        ssize_t nr = offset ? pread(in_fd, buf, chunk, cur) : read(in_fd, buf, chunk);
        if (nr <= 0) break;
        ssize_t nw = write(out_fd, buf, (size_t)nr);
        if (nw <= 0) return total > 0 ? (ssize_t)total : -1;
        total += (size_t)nw;
        cur += nw;
    }
    if (offset) *offset = cur;
    return (ssize_t)total;
}

static ssize_t shim_sendfile64(int out_fd, int in_fd, int64_t *offset, size_t count) {
    off_t off = offset ? (off_t)(*offset) : 0;
    ssize_t r = shim_sendfile(out_fd, in_fd, offset ? &off : NULL, count);
    if (offset) *offset = (int64_t)off;
    return r;
}

static ssize_t shim_getxattr(const char *p, const char *n, void *v, size_t s) {
    (void)p; (void)n; (void)v; (void)s;
    errno = ENOSYS;
    return -1;
}
static int shim_setxattr(const char *p, const char *n, const void *v, size_t s, int f) {
    (void)p; (void)n; (void)v; (void)s; (void)f;
    errno = ENOSYS;
    return -1;
}
static int shim_removexattr(const char *p, const char *n) {
    (void)p; (void)n;
    errno = ENOSYS;
    return -1;
}

static FILE *shim_setmntent(const char *filename, const char *type) {
    (void)filename; (void)type;
    return NULL;
}
static void *shim_getmntent(FILE *fp) { (void)fp; return NULL; }
static int shim_endmntent(FILE *fp) { (void)fp; return 1; }

static int shim_libc_current_sigrtmin(void) { return 34; }
static int shim_libc_current_sigrtmax(void) { return 64; }
static int shim_tgkill(int tgid, int tid, int sig) {
    (void)tgid;
    return (tid > 0 && sig >= 0) ? 0 : -1;
}
static char *shim_strsignal(int sig) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "Signal %d", sig);
    return buf;
}

static const char *shim_getprogname(void) {
    return "bb10-android7";
}

static int shim_getrlimit(int resource, void *rlim) {
    if (!rlim) {
        errno = EFAULT;
        return -1;
    }
    uint32_t *out = (uint32_t *)rlim;
    struct rlimit rl;
    int hres = RLIMIT_NOFILE;
    if (resource == 7) hres = RLIMIT_NOFILE;
    else if (resource == 3) hres = RLIMIT_STACK;
    else if (resource == 9) hres = RLIMIT_AS;
    if (getrlimit(hres, &rl) == 0) {
        out[0] = (rl.rlim_cur == RLIM_INFINITY) ? 0xffffffffU : (uint32_t)rl.rlim_cur;
        out[1] = (rl.rlim_max == RLIM_INFINITY) ? 0xffffffffU : (uint32_t)rl.rlim_max;
        return 0;
    }
    out[0] = 1024U;
    out[1] = 4096U;
    return 0;
}

static int shim_setrlimit(int resource, const void *rlim) {
    (void)resource; (void)rlim;
    return 0;
}

static int shim_getpriority(int which, int who) {
    (void)which; (void)who;
    return 0;
}

static int shim_setpriority(int which, int who, int prio) {
    (void)which; (void)who; (void)prio;
    return 0;
}

static int shim_sched_getscheduler(pid_t pid) { (void)pid; return 0; }
static int shim_sched_setscheduler(pid_t pid, int policy, const void *param) {
    (void)pid; (void)policy; (void)param;
    return 0;
}

static long shim_ptrace(int req, pid_t pid, void *addr, void *data) {
    (void)req; (void)pid; (void)addr; (void)data;
    errno = EPERM;
    return -1;
}

static int shim_mount(const char *src, const char *tgt, const char *fstype,
                      unsigned long flags, const void *data) {
    (void)src; (void)tgt; (void)fstype; (void)flags; (void)data;
    errno = EPERM;
    return -1;
}

static int shim_unshare(int flags) {
    (void)flags;
    errno = EPERM;
    return -1;
}

static int shim_reboot(int cmd) {
    (void)cmd;
    errno = EPERM;
    return -1;
}

static int shim_utimes(const char *path, const void *times) {
    (void)path; (void)times;
    return 0;
}

static pid_t shim_vfork(void) {
    return fork();
}

static uint32_t shim_arc4random(void) {
    static uint32_t state = 0x13579bdfU;
    uint32_t v = 0;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        ssize_t n = read(fd, &v, sizeof(v));
        close(fd);
        if (n == (ssize_t)sizeof(v)) return v;
    }
    state = state * 1664525U + 1013904223U;
    return state;
}

static char *shim_strsep(char **stringp, const char *delim) {
    if (!stringp || !*stringp) return NULL;
    char *start = *stringp;
    char *p = strpbrk(start, delim);
    if (p) {
        *p = '\0';
        *stringp = p + 1;
    } else {
        *stringp = NULL;
    }
    return start;
}

static intmax_t shim_strtoimax(const char *nptr, char **endptr, int base) {
    return (intmax_t)strtoll(nptr, endptr, base);
}

static long double shim_strtold(const char *nptr, char **endptr) {
    return (long double)strtod(nptr, endptr);
}

static int shim_isnan(double x) {
    return isnan(x);
}

static void shim_openlog(const char *ident, int option, int facility) {
    (void)ident; (void)option; (void)facility;
}
static void shim_closelog(void) {}
static void shim_syslog(int priority, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    (void)shim_android_log_vprint(priority, "syslog", fmt, ap);
    va_end(ap);
}

static void shim_tzset(void) {
    tzset();
}

static char *shim_strptime(const char *s, const char *fmt, struct tm *tm) {
    (void)fmt;
    if (tm) memset(tm, 0, sizeof(*tm));
    return (char *)(uintptr_t)s;
}

static int shim_getpwnam_r(const char *name, void *pwd, char *buf, size_t buflen, void **result) {
    (void)name; (void)pwd; (void)buf; (void)buflen;
    if (result) *result = NULL;
    return ENOENT;
}

static int shim_getpwuid_r(uid_t uid, void *pwd, char *buf, size_t buflen, void **result) {
    (void)uid; (void)pwd; (void)buf; (void)buflen;
    if (result) *result = NULL;
    return ENOENT;
}

/* Locale & Wide-char shims (libc++.so) */
static size_t shim_ctype_get_mb_cur_max(void) { return 1U; }
static void *shim_newlocale(int mask, const char *locale, void *base) {
    (void)mask; (void)locale; (void)base;
    static int c_loc = 1;
    return &c_loc;
}
static void shim_freelocale(void *loc) { (void)loc; }
static void *shim_uselocale(void *loc) {
    static int c_loc = 1;
    return loc ? loc : &c_loc;
}

static int shim_isdigit_l(int c, void *l) { (void)l; return isdigit(c); }
static int shim_islower_l(int c, void *l) { (void)l; return islower(c); }
static int shim_isupper_l(int c, void *l) { (void)l; return isupper(c); }
static int shim_isxdigit_l(int c, void *l) { (void)l; return isxdigit(c); }
static int shim_tolower_l(int c, void *l) { (void)l; return tolower(c); }
static int shim_toupper_l(int c, void *l) { (void)l; return toupper(c); }

static int shim_iswalpha_l(wint_t c, void *l) { (void)l; return iswalpha(c); }
static int shim_iswblank_l(wint_t c, void *l) { (void)l; return (c == L' ' || c == L'\t'); }
static int shim_iswcntrl_l(wint_t c, void *l) { (void)l; return iswcntrl(c); }
static int shim_iswdigit_l(wint_t c, void *l) { (void)l; return iswdigit(c); }
static int shim_iswlower_l(wint_t c, void *l) { (void)l; return iswlower(c); }
static int shim_iswprint_l(wint_t c, void *l) { (void)l; return iswprint(c); }
static int shim_iswpunct_l(wint_t c, void *l) { (void)l; return iswpunct(c); }
static int shim_iswspace_l(wint_t c, void *l) { (void)l; return iswspace(c); }
static int shim_iswupper_l(wint_t c, void *l) { (void)l; return iswupper(c); }
static int shim_iswxdigit_l(wint_t c, void *l) { (void)l; return iswxdigit(c); }
static wint_t shim_towlower_l(wint_t c, void *l) { (void)l; return towlower(c); }
static wint_t shim_towupper_l(wint_t c, void *l) { (void)l; return towupper(c); }

static int shim_strcoll_l(const char *a, const char *b, void *l) { (void)l; return strcmp(a, b); }
static size_t shim_strxfrm_l(char *dst, const char *src, size_t n, void *l) {
    (void)l;
    return strxfrm(dst, src, n);
}
static size_t shim_strftime_l(char *s, size_t max, const char *fmt, const struct tm *tm, void *l) {
    (void)l;
    return strftime(s, max, fmt, tm);
}
static long double shim_strtold_l(const char *s, char **e, void *l) { (void)l; return shim_strtold(s, e); }
static long long shim_strtoll_l(const char *s, char **e, int b, void *l) { (void)l; return strtoll(s, e, b); }
static unsigned long long shim_strtoull_l(const char *s, char **e, int b, void *l) { (void)l; return strtoull(s, e, b); }
static int shim_wcscoll_l(const wchar_t *a, const wchar_t *b, void *l) { (void)l; return wcscmp(a, b); }
static size_t shim_wcsxfrm_l(wchar_t *dst, const wchar_t *src, size_t n, void *l) {
    (void)l;
    return wcsxfrm(dst, src, n);
}

static wint_t shim_btowc(int c) { return btowc(c); }
static int shim_wctob(wint_t c) { return wctob(c); }
static size_t shim_mbrlen(const char *s, size_t n, mbstate_t *ps) { return mbrlen(s, n, ps); }
static size_t shim_mbrtowc(wchar_t *pwc, const char *s, size_t n, mbstate_t *ps) { return mbrtowc(pwc, s, n, ps); }
static size_t shim_mbsrtowcs(wchar_t *dst, const char **src, size_t len, mbstate_t *ps) { return mbsrtowcs(dst, src, len, ps); }
static size_t shim_mbsnrtowcs(wchar_t *dst, const char **src, size_t nms, size_t len, mbstate_t *ps) {
    (void)ps;
    if (!src || !*src) return 0;
    const char *p = *src;
    size_t i = 0;
    while (i < nms && p[i] != '\0' && (!dst || i < len)) {
        if (dst) dst[i] = (wchar_t)(unsigned char)p[i];
        i++;
    }
    if (dst && i < len && (i == nms || p[i] == '\0')) {
        dst[i] = L'\0';
        *src = NULL;
    } else if (dst) {
        *src = p + i;
    }
    return i;
}
static int shim_mbtowc(wchar_t *pwc, const char *s, size_t n) { return mbtowc(pwc, s, n); }
static size_t shim_wcrtomb(char *s, wchar_t wc, mbstate_t *ps) { return wcrtomb(s, wc, ps); }
static size_t shim_wcsnrtombs(char *dst, const wchar_t **src, size_t nwc, size_t len, mbstate_t *ps) {
    (void)ps;
    if (!src || !*src) return 0;
    const wchar_t *p = *src;
    size_t i = 0;
    while (i < nwc && p[i] != L'\0' && (!dst || i < len)) {
        if (dst) dst[i] = (char)(p[i] & 0xff);
        i++;
    }
    if (dst && i < len && (i == nwc || p[i] == L'\0')) {
        dst[i] = '\0';
        *src = NULL;
    } else if (dst) {
        *src = p + i;
    }
    return i;
}
static size_t shim_wcslen(const wchar_t *s) { return wcslen(s); }
static wchar_t *shim_wmemchr(const wchar_t *s, wchar_t c, size_t n) {
    return (wchar_t *)(uintptr_t)wmemchr(s, c, n);
}
static int shim_wmemcmp(const wchar_t *a, const wchar_t *b, size_t n) { return wmemcmp(a, b, n); }
static wchar_t *shim_wmemcpy(wchar_t *d, const wchar_t *s, size_t n) { return wmemcpy(d, s, n); }
static wchar_t *shim_wmemmove(wchar_t *d, const wchar_t *s, size_t n) { return wmemmove(d, s, n); }
static wchar_t *shim_wmemset(wchar_t *s, wchar_t c, size_t n) { return wmemset(s, c, n); }
static double shim_wcstod(const wchar_t *s, wchar_t **e) { return wcstod(s, e); }
static float shim_wcstof(const wchar_t *s, wchar_t **e) { return wcstof(s, e); }
static long shim_wcstol(const wchar_t *s, wchar_t **e, int b) { return wcstol(s, e, b); }
static long double shim_wcstold(const wchar_t *s, wchar_t **e) { return wcstold(s, e); }
static long long shim_wcstoll(const wchar_t *s, wchar_t **e, int b) { return wcstoll(s, e, b); }
static unsigned long shim_wcstoul(const wchar_t *s, wchar_t **e, int b) { return wcstoul(s, e, b); }
static unsigned long long shim_wcstoull(const wchar_t *s, wchar_t **e, int b) { return wcstoull(s, e, b); }
static int shim_swprintf(wchar_t *ws, size_t n, const wchar_t *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vswprintf(ws, n, fmt, ap);
    va_end(ap);
    return r;
}

/* Lazy socket dispatch via dlopen("libsocket.so.3") on QNX so callers do not require -lsocket */
static void *resolve_host_sock_sym(const char *name) {
    static void *s_sock_handle = NULL;
    static int s_tried = 0;
    if (!s_tried) {
        s_tried = 1;
#ifdef __QNXNTO__
        s_sock_handle = dlopen("libsocket.so.3", RTLD_LAZY);
        if (!s_sock_handle) s_sock_handle = dlopen("libsocket.so", RTLD_LAZY);
#else
        s_sock_handle = RTLD_DEFAULT;
#endif
    }
    if (!s_sock_handle) return NULL;
    return dlsym(s_sock_handle, name);
}

typedef struct {
    void *msg_name;
    uint32_t msg_namelen;
    struct iovec *msg_iov;
    int msg_iovlen;
    void *msg_control;
    uint32_t msg_controllen;
    int msg_flags;
} host_msghdr_t;

static void shim_cmsg_rewrite_level(void *ctrl, uint32_t ctrllen, int from_lvl, int to_lvl) {
    if (!ctrl || ctrllen < 12) return;
    uint8_t *p = (uint8_t *)ctrl;
    uint8_t *end = p + ctrllen;
    while (p + 12 <= end) {
        uint32_t clen = *(uint32_t *)p;
        if (clen < 12 || p + clen > end) break;
        int *lvl = (int *)(p + 4);
        if (*lvl == from_lvl) *lvl = to_lvl;
        uint32_t step = (clen + 3U) & ~3U;
        if (step == 0 || p + step > end) break;
        p += step;
    }
}

static void apply_fd_flags(int fd, int nb, int ce) {
    if (fd < 0) return;
    if (nb) {
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    if (ce) (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
}

static int shim_socket(int domain, int type, int protocol) {
    if (domain == 16 /* AF_NETLINK */ || domain == 17 /* AF_PACKET */) {
        errno = bionic_errno_to_linux(EAFNOSUPPORT);
        return -1;
    }
    typedef int (*fn_t)(int, int, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("socket");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    int nb = type & 04000;
    int ce = type & 02000000;
    int fd = fn(bionic_af_to_host(domain), type & 0xff, protocol);
    if (fd < 0) { shim_xlat_errno(); return fd; }
    apply_fd_flags(fd, nb, ce);
    return fd;
}
static int shim_connect(int fd, const void *addr, uint32_t len) {
    typedef int (*fn_t)(int, const void *, uint32_t);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("connect");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    uint8_t hb[128];
    uint32_t hl = bionic_sa_to_host(addr, len, hb);
    int rc = fn(fd, hl ? (const void *)hb : addr, hl ? hl : len);
    if (rc < 0) shim_xlat_errno();
    return rc;
}
static int shim_bind(int fd, const void *addr, uint32_t len) {
    typedef int (*fn_t)(int, const void *, uint32_t);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("bind");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    uint8_t hb[128];
    uint32_t hl = bionic_sa_to_host(addr, len, hb);
    int rc = fn(fd, hl ? (const void *)hb : addr, hl ? hl : len);
    if (rc < 0) shim_xlat_errno();
    return rc;
}
static int shim_listen(int fd, int backlog) {
    typedef int (*fn_t)(int, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("listen");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    int rc = fn(fd, backlog);
    if (rc < 0) shim_xlat_errno();
    return rc;
}
static int shim_accept4(int fd, void *addr, uint32_t *len, int flags) {
    typedef int (*fn_t)(int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("accept");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    uint8_t hb[128];
    uint32_t hl = sizeof(hb);
    int cfd = fn(fd, addr ? (void *)hb : NULL, addr ? &hl : NULL);
    if (cfd >= 0) {
        if (addr && len) bionic_sa_to_linux(hb, hl, addr, len);
        apply_fd_flags(cfd, flags & 04000, flags & 02000000);
    } else {
        shim_xlat_errno();
    }
    return cfd;
}
static int shim_accept(int fd, void *addr, uint32_t *len) {
    return shim_accept4(fd, addr, len, 0);
}
static int shim_shutdown(int fd, int how) {
    typedef int (*fn_t)(int, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("shutdown");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    int rc = fn(fd, how);
    if (rc < 0) shim_xlat_errno();
    return rc;
}
static ssize_t shim_send(int fd, const void *buf, size_t len, int flags) {
    typedef ssize_t (*fn_t)(int, const void *, size_t, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("send");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    ssize_t rc = fn(fd, buf, len, bionic_msgflags_to_host(flags));
    if (rc < 0) shim_xlat_errno();
    return rc;
}
static ssize_t shim_sendto(int fd, const void *buf, size_t len, int flags,
                           const void *addr, uint32_t addrlen) {
    typedef ssize_t (*fn_t)(int, const void *, size_t, int, const void *, uint32_t);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("sendto");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    uint8_t hb[128];
    uint32_t hl = addr ? bionic_sa_to_host(addr, addrlen, hb) : 0;
    ssize_t rc = fn(fd, buf, len, bionic_msgflags_to_host(flags),
                    hl ? (const void *)hb : addr, hl ? hl : addrlen);
    if (rc < 0) shim_xlat_errno();
    return rc;
}
static ssize_t shim_sendmsg(int fd, const void *msg, int flags) {
    typedef ssize_t (*fn_t)(int, const void *, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("sendmsg");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    if (!msg) {
        ssize_t rc = fn(fd, msg, bionic_msgflags_to_host(flags));
        if (rc < 0) shim_xlat_errno();
        return rc;
    }
    host_msghdr_t hm;
    memcpy(&hm, msg, sizeof(hm));
    uint8_t hb[128];
    if (hm.msg_name && hm.msg_namelen >= 2) {
        uint32_t hl = bionic_sa_to_host(hm.msg_name, hm.msg_namelen, hb);
        if (hl) {
            hm.msg_name = hb;
            hm.msg_namelen = hl;
        }
    }
    int sol = bionic_host_sol_socket();
    shim_cmsg_rewrite_level(hm.msg_control, hm.msg_controllen, 1, sol);
    ssize_t rc = fn(fd, &hm, bionic_msgflags_to_host(flags));
    if (rc < 0) {
        int e = errno;
        shim_cmsg_rewrite_level(hm.msg_control, hm.msg_controllen, sol, 1);
        errno = bionic_errno_to_linux(e);
    } else {
        shim_cmsg_rewrite_level(hm.msg_control, hm.msg_controllen, sol, 1);
    }
    return rc;
}
static ssize_t shim_recv(int fd, void *buf, size_t len, int flags) {
    typedef ssize_t (*fn_t)(int, void *, size_t, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("recv");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    ssize_t rc = fn(fd, buf, len, bionic_msgflags_to_host(flags));
    if (rc < 0) shim_xlat_errno();
    return rc;
}
static ssize_t shim_recvfrom_chk(int fd, void *buf, size_t len, size_t buf_sz, int flags,
                                 void *addr, uint32_t *addrlen) {
    if (len > buf_sz) shim_stack_chk_fail();
    typedef ssize_t (*fn_t)(int, void *, size_t, int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("recvfrom");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    uint8_t hb[128];
    uint32_t hl = sizeof(hb);
    ssize_t rc = fn(fd, buf, len, bionic_msgflags_to_host(flags),
                    addr ? (void *)hb : NULL, addr ? &hl : NULL);
    if (rc >= 0 && addr && addrlen) bionic_sa_to_linux(hb, hl, addr, addrlen);
    else if (rc < 0) shim_xlat_errno();
    return rc;
}
static ssize_t shim_recvmsg(int fd, void *msg, int flags) {
    typedef ssize_t (*fn_t)(int, void *, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("recvmsg");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    if (!msg) {
        ssize_t rc = fn(fd, msg, bionic_msgflags_to_host(flags));
        if (rc < 0) shim_xlat_errno();
        return rc;
    }
    host_msghdr_t *lin = (host_msghdr_t *)msg;
    host_msghdr_t hm = *lin;
    uint8_t hb[128];
    void *orig_name = lin->msg_name;
    uint32_t orig_namelen = lin->msg_namelen;
    if (orig_name) {
        hm.msg_name = hb;
        hm.msg_namelen = sizeof(hb);
    }
    ssize_t rc = fn(fd, &hm, bionic_msgflags_to_host(flags));
    if (rc >= 0) {
        if (orig_name) {
            uint32_t lcap = orig_namelen;
            bionic_sa_to_linux(hb, hm.msg_namelen, orig_name, &lcap);
            lin->msg_namelen = lcap;
        }
        lin->msg_controllen = hm.msg_controllen;
        shim_cmsg_rewrite_level(lin->msg_control, lin->msg_controllen, bionic_host_sol_socket(), 1);
        lin->msg_flags = bionic_msgflags_to_linux(hm.msg_flags);
    } else {
        shim_xlat_errno();
    }
    return rc;
}
static int shim_setsockopt(int fd, int level, int optname, const void *val, uint32_t len) {
    typedef int (*fn_t)(int, int, int, const void *, uint32_t);
    int hl = 0, ho = 0, ec = 0;
    if (bionic_sockopt_to_host(level, optname, &hl, &ho, &ec) != 0) {
        return 0; /* Unsupported socket option: treat as no-op */
    }
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("setsockopt");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    int rc = fn(fd, hl, ho, val, len);
    if (rc < 0) shim_xlat_errno();
    return rc;
}
static int shim_getsockopt(int fd, int level, int optname, void *val, uint32_t *len) {
    typedef int (*fn_t)(int, int, int, void *, uint32_t *);
    int hl = 0, ho = 0, ec = 0;
    if (bionic_sockopt_to_host(level, optname, &hl, &ho, &ec) != 0) {
        errno = bionic_errno_to_linux(ENOPROTOOPT);
        return -1;
    }
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("getsockopt");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    int rc = fn(fd, hl, ho, val, len);
    if (rc == 0 && ec && val && len && *len >= 4) {
        *(int *)val = bionic_errno_to_linux(*(int *)val);
    } else if (rc < 0) {
        shim_xlat_errno();
    }
    return rc;
}
static int shim_getsockname(int fd, void *addr, uint32_t *len) {
    typedef int (*fn_t)(int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("getsockname");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    uint8_t hb[128];
    uint32_t hl = sizeof(hb);
    int rc = fn(fd, hb, &hl);
    if (rc == 0 && addr && len) bionic_sa_to_linux(hb, hl, addr, len);
    else if (rc < 0) shim_xlat_errno();
    return rc;
}
static int shim_getpeername(int fd, void *addr, uint32_t *len) {
    typedef int (*fn_t)(int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("getpeername");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    uint8_t hb[128];
    uint32_t hl = sizeof(hb);
    int rc = fn(fd, hb, &hl);
    if (rc == 0 && addr && len) bionic_sa_to_linux(hb, hl, addr, len);
    else if (rc < 0) shim_xlat_errno();
    return rc;
}
static int shim_socketpair(int domain, int type, int protocol, int sv[2]) {
    if (domain == 16 /* AF_NETLINK */ || domain == 17 /* AF_PACKET */) {
        errno = bionic_errno_to_linux(EAFNOSUPPORT);
        return -1;
    }
    typedef int (*fn_t)(int, int, int, int[2]);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("socketpair");
    int nb = type & 04000;
    int ce = type & 02000000;
    int rc = fn ? fn(bionic_af_to_host(domain), type & 0xff, protocol, sv) : pipe(sv);
    if (rc == 0) {
        apply_fd_flags(sv[0], nb, ce);
        apply_fd_flags(sv[1], nb, ce);
    } else {
        shim_xlat_errno();
    }
    return rc;
}
static int shim_getaddrinfo(const char *node, const char *svc, const void *hints, void **res) {
    return bionic_getaddrinfo_linux(node, svc, hints, res);
}
static int shim_android_getaddrinfofornet(const char *node, const char *svc, const void *hints,
                                          unsigned netid, unsigned mark, void **res) {
    (void)netid; (void)mark;
    return bionic_getaddrinfo_linux(node, svc, hints, res);
}
static void shim_freeaddrinfo(void *res) {
    bionic_freeaddrinfo_linux(res);
}
static const char *shim_gai_strerror(int err) {
    (void)err;
    return k_bionic_gai_err;
}
static int shim_getnameinfo(const void *sa, uint32_t salen, char *host, size_t hostlen,
                            char *serv, size_t servlen, int flags) {
    typedef int (*fn_t)(const void *, uint32_t, char *, size_t, char *, size_t, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("getnameinfo");
    if (!fn) return 11; /* Bionic EAI_SYSTEM */
    uint8_t hb[128];
    uint32_t hl = bionic_sa_to_host(sa, salen, hb);
    int rc = fn(hl ? (const void *)hb : sa, hl ? hl : salen, host, hostlen, serv, servlen,
                bionic_ni_flags_to_host(flags));
    return bionic_eai_to_linux(rc);
}
static int shim_gethostbyname_r(const char *name, void *ret, char *buf, size_t buflen,
                                void **result, int *h_errnop) {
    (void)name; (void)ret; (void)buf; (void)buflen;
    if (result) *result = NULL;
    if (h_errnop) *h_errnop = 1;
    return -1;
}
static const char *shim_hstrerror(int err) {
    (void)err;
    return "host lookup error";
}
static int shim_inet_aton(const char *cp, void *inp) {
    typedef int (*fn_t)(const char *, void *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("inet_aton");
    return fn ? fn(cp, inp) : 0;
}
static char *shim_inet_ntoa(uint32_t in_addr) {
    static char buf[32];
    const uint8_t *b = (const uint8_t *)&in_addr;
    snprintf(buf, sizeof(buf), "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
    return buf;
}
static int shim_inet_pton(int af, const char *src, void *dst) {
    typedef int (*fn_t)(int, const char *, void *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("inet_pton");
    return fn ? fn(bionic_af_to_host(af), src, dst) : -1;
}
/* ---- Batch: libc symbols needed by Facebook Lite's fizz/msys/profilo modules ---- */
static ssize_t shim_recvfrom(int fd, void *buf, size_t len, int flags, void *addr, uint32_t *addrlen) {
    typedef ssize_t (*fn_t)(int, void *, size_t, int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("recvfrom");
    if (!fn) { errno = bionic_errno_to_linux(ENOSYS); return -1; }
    uint8_t hb[128];
    uint32_t hl = sizeof(hb);
    ssize_t rc = fn(fd, buf, len, bionic_msgflags_to_host(flags),
                    addr ? (void *)hb : NULL, addr ? &hl : NULL);
    if (rc >= 0 && addr && addrlen) bionic_sa_to_linux(hb, hl, addr, addrlen);
    else if (rc < 0) shim_xlat_errno();
    return rc;
}
/* Linux 32-bit struct mmsghdr = { struct msghdr (28 bytes); unsigned msg_len; } */
typedef struct { uint8_t hdr[28]; uint32_t msg_len; } bionic_mmsghdr32_t;
static int shim_sendmmsg(int fd, void *vec, unsigned vlen, int flags) {
    bionic_mmsghdr32_t *m = (bionic_mmsghdr32_t *)vec; unsigned i;
    for (i = 0; i < vlen; i++) {
        ssize_t r = shim_sendmsg(fd, m[i].hdr, flags);
        if (r < 0) return i ? (int)i : -1;
        m[i].msg_len = (uint32_t)r;
    }
    return (int)i;
}
static int shim_recvmmsg(int fd, void *vec, unsigned vlen, int flags, void *timeout) {
    (void)timeout; bionic_mmsghdr32_t *m = (bionic_mmsghdr32_t *)vec; unsigned i;
    for (i = 0; i < vlen; i++) {
        ssize_t r = shim_recvmsg(fd, m[i].hdr, i ? (flags | 0x40) : flags); /* 0x40 = Linux MSG_DONTWAIT */
        if (r < 0) return i ? (int)i : -1;
        m[i].msg_len = (uint32_t)r;
    }
    return (int)i;
}
static void *shim_cmsg_nxthdr(void *mhdr, void *cmsg) {
    /* Linux 32-bit msghdr: msg_control @16, msg_controllen @20; cmsghdr = {len,level,type} (12 bytes) */
    uint8_t *mh = (uint8_t *)mhdr; uint8_t *ctl = *(uint8_t **)(mh + 16); uint32_t ctllen = *(uint32_t *)(mh + 20);
    uint32_t clen = *(uint32_t *)cmsg;
    if (clen < 12) return NULL;
    uint8_t *next = (uint8_t *)cmsg + ((clen + 3U) & ~3U);
    if (next + 12 > ctl + ctllen) return NULL;
    uint32_t nlen = *(uint32_t *)next;
    if (next + ((nlen + 3U) & ~3U) > ctl + ctllen) return NULL;
    return next;
}
static uint32_t shim_inet_addr(const char *cp) {
    uint32_t a = 0xFFFFFFFFu;
    if (shim_inet_pton(2, cp, &a) != 1) return 0xFFFFFFFFu;
    return a;
}
static const char *shim_inet_ntop(int af, const void *src, char *dst, uint32_t size) {
    typedef const char *(*fn_t)(int, const void *, char *, uint32_t);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("inet_ntop");
    if (fn) return fn(bionic_af_to_host(af), src, dst, size);
    if (af == 2 && size >= 16) { const uint8_t *b = (const uint8_t *)src;
        snprintf(dst, size, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]); return dst; }
    errno = EAFNOSUPPORT; return NULL;
}
static int fill_random(void *buf, size_t len) {
    static int fd = -1;
    if (fd < 0) fd = open("/dev/urandom", O_RDONLY);
    uint8_t *p = (uint8_t *)buf;
    while (len > 0) {
        ssize_t r = fd >= 0 ? read(fd, p, len) : -1;
        if (r <= 0) { for (size_t i = 0; i < len; i++) p[i] = (uint8_t)rand(); return 0; }
        p += r; len -= (size_t)r;
    }
    return 0;
}
static ssize_t shim_getrandom(void *buf, size_t len, unsigned flags) { (void)flags; fill_random(buf, len); return (ssize_t)len; }
static int shim_getentropy(void *buf, size_t len) { if (len > 256) { errno = EIO; return -1; } return fill_random(buf, len); }
static void shim_arc4random_buf(void *buf, size_t len) { fill_random(buf, len); }
static uint32_t shim_arc4random_uniform(uint32_t ub) {
    if (ub < 2) return 0;
    uint32_t min = (0u - ub) % ub, r;
    do { fill_random(&r, sizeof(r)); } while (r < min);
    return r % ub;
}
static long shim_random(void) { uint32_t r; fill_random(&r, sizeof(r)); return (long)(r & 0x7FFFFFFF); }
static long shim_clock(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return -1;
    return (long)(ts.tv_sec * 1000000L + ts.tv_nsec / 1000L); /* Bionic CLOCKS_PER_SEC = 1000000 */
}
static void shim_sincos(double x, double *s, double *c) { *s = sin(x); *c = cos(x); }
static void shim_sincosf(float x, float *s, float *c) { *s = sinf(x); *c = cosf(x); }
static int shim_linkat(int ofd, const char *op, int nfd, const char *np, int flags) {
    (void)ofd; (void)nfd; (void)flags; return link(op, np);
}
static int shim_pthread_setschedparam(long thread, int policy, const struct sched_param *p) {
    (void)thread; (void)policy; (void)p; return 0; /* Linux/QNX policy numbering differs */
}
static int shim_sched_get_priority_max(int policy) { return policy == 0 ? 0 : 99; }
static void *shim_signal(int sig, void *handler) {
    bionic_sigaction32_t_compat act, old;
    memset(&act, 0, sizeof(act)); memset(&old, 0, sizeof(old));
    act.handler = handler; act.flags = 0x10000000u; /* Linux SA_RESTART */
    if (bionic_sigaction(sig, &act, &old) != 0) return (void *)-1; /* SIG_ERR */
    return old.handler;
}
static int shim_sem_timedwait(void *bs, const struct timespec *abst) {
    sem_t *s = resolve_qnx_sem(bs, 1, 0, 0);
    if (!s) { errno = EINVAL; return -1; }
    return sem_timedwait(s, abst);
}

static char *shim_if_indextoname(unsigned int ifindex, char *ifname) {
    (void)ifindex; (void)ifname;
    errno = ENXIO;
    return NULL;
}
static int shim_getifaddrs(void **ifap) {
    if (ifap) *ifap = NULL;
    return 0;
}
static void shim_freeifaddrs(void *ifa) { (void)ifa; }

/* AOSP libsigchain host implementation (normally linked statically into dalvikvm/app_process) */
static void shim_InitializeSignalChain(void) {}
static void shim_ClaimSignalChain(int signal_num, void *oldaction) {
    (void)signal_num;
    if (oldaction) memset(oldaction, 0, 16);
}
static void shim_UnclaimSignalChain(int signal_num) { (void)signal_num; }
static void shim_InvokeUserSignalHandler(int sig, void *info, void *context) {
    (void)sig; (void)info; (void)context;
}
static void shim_EnsureFrontOfChain(int signal_num, void *expected_action) {
    (void)signal_num; (void)expected_action;
}
static void shim_SetSpecialSignalHandlerFn(int signal_num, void *fn) {
    (void)signal_num; (void)fn;
}

/* --- ARM EABI Runtime Helpers --- */

static void *shim_aeabi_memcpy(void *d, const void *s, size_t n) { return memcpy(d, s, n); }
static void *shim_aeabi_memmove(void *d, const void *s, size_t n) { return memmove(d, s, n); }
static void *shim_aeabi_memset(void *d, size_t n, int c) { return memset(d, c, n); }
static void *shim_aeabi_memclr(void *d, size_t n) { return memset(d, 0, n); }
static int shim_aeabi_idiv(int a, int b) { return a / b; }
static unsigned int shim_aeabi_uidiv(unsigned int a, unsigned int b) { return a / b; }

static uint64_t shim_aeabi_idivmod(int a, int b) {
    int q = a / b;
    int r = a % b;
    return ((uint64_t)(uint32_t)r << 32) | (uint32_t)q;
}

static uint64_t shim_aeabi_uidivmod(unsigned int a, unsigned int b) {
    unsigned int q = a / b;
    unsigned int r = a % b;
    return ((uint64_t)r << 32) | q;
}

/* --- Additional libc/libm shims (FB Lite / msys / rtc) --- */

static double shim_fmax(double a, double b) { return fmax(a, b); }
static double shim_fmin(double a, double b) { return fmin(a, b); }
static double shim_log2(double x) { return log2(x); }
static double shim_ldexp(double x, int exp) { return ldexp(x, exp); }
static long long shim_llround(double x) { return llround(x); }
static long shim_lrint(double x) { return lrint(x); }
static long shim_lround(double x) { return lround(x); }
static long shim_lroundf(float x) { return lroundf(x); }
static float shim_rintf(float x) { return rintf(x); }
static float shim_asinf(float x) { return asinf(x); }
static float shim_atanf(float x) { return atanf(x); }
static double shim_nan(const char *tagp) { return nan(tagp); }
static lldiv_t shim_lldiv(long long a, long long b) { return lldiv(a, b); }

static int shim_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    (void)olddirfd;
    (void)newdirfd;
    int rc = rename(oldpath, newpath);
    if (rc != 0) {
        int e = errno;
        io_fail_log("renameat", oldpath, -1, rc, e);
        errno = bionic_errno_to_linux(e);
    }
    return rc;
}

static ssize_t shim_readlink(const char *path, char *buf, size_t bufsiz) {
    return readlink(path, buf, bufsiz);
}

static char *shim_dirname(char *path) {
    static char dot[] = ".";
    static char slash[] = "/";
    if (!path || !path[0]) return dot;
    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/') {
        path[--len] = '\0';
    }
    if (len == 1 && path[0] == '/') return slash;
    char *last = strrchr(path, '/');
    if (!last) return dot;
    if (last == path) return slash;
    *last = '\0';
    len = (size_t)(last - path);
    while (len > 1 && path[len - 1] == '/') {
        path[--len] = '\0';
    }
    if (len == 1 && path[0] == '/') return slash;
    return path;
}

static void shim_srandom(unsigned int seed) { (void)seed; }
static int shim_sched_get_priority_min(int policy) { return policy == 0 ? 0 : 1; }

static long shim_timegm(struct tm *tm) {
    if (!tm) return -1;
    int64_t y = (int64_t)tm->tm_year + 1900LL;
    int m = tm->tm_mon;
    if (m < 0) {
        int adj = (-m + 11) / 12;
        y -= adj;
        m += adj * 12;
    } else if (m >= 12) {
        y += m / 12;
        m %= 12;
    }
    unsigned int mon = (unsigned int)(m + 1);
    y -= (mon <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned int yoe = (unsigned int)(y - era * 400);
    unsigned int doy = (153 * (mon + (mon > 2 ? (unsigned int)-3 : 9)) + 2) / 5;
    unsigned int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + (int64_t)doe - 719468;
    days += (int64_t)(tm->tm_mday - 1);
    return (long)(days * 86400LL + (int64_t)tm->tm_hour * 3600LL +
                  (int64_t)tm->tm_min * 60LL + (int64_t)tm->tm_sec);
}

/* Graphics/audio unavailable on BB10 bridge */

static long shim_unavail_zero(void) { return 0; }

static int shim_anw_lock(void *w, void *buf, void *rect) {
    (void)w;
    (void)buf;
    (void)rect;
    return -22;
}

static unsigned int shim_slCreateEngine(void **pEngine, unsigned int n, const void *opts,
                                        unsigned int m, const void *ids, const void *req) {
    (void)n;
    (void)opts;
    (void)m;
    (void)ids;
    (void)req;
    if (pEngine) *pEngine = NULL;
    return 0x0Cu; /* SL_RESULT_FEATURE_UNSUPPORTED */
}

static const unsigned char g_sl_iid_androidconfiguration_obj[16] = { 1 };
static const void *g_sl_iid_androidconfiguration = g_sl_iid_androidconfiguration_obj;
static const unsigned char g_sl_iid_androidsimplebufferqueue_obj[16] = { 2 };
static const void *g_sl_iid_androidsimplebufferqueue = g_sl_iid_androidsimplebufferqueue_obj;
static const unsigned char g_sl_iid_bufferqueue_obj[16] = { 3 };
static const void *g_sl_iid_bufferqueue = g_sl_iid_bufferqueue_obj;
static const unsigned char g_sl_iid_engine_obj[16] = { 4 };
static const void *g_sl_iid_engine = g_sl_iid_engine_obj;
static const unsigned char g_sl_iid_play_obj[16] = { 5 };
static const void *g_sl_iid_play = g_sl_iid_play_obj;
static const unsigned char g_sl_iid_record_obj[16] = { 6 };
static const void *g_sl_iid_record = g_sl_iid_record_obj;
static const unsigned char g_sl_iid_volume_obj[16] = { 7 };
static const void *g_sl_iid_volume = g_sl_iid_volume_obj;

#ifdef __QNXNTO__
#include "bionic_webview_qnx.inc"
#endif
#define SHIM_FN(fn) ((void *)(uintptr_t)(fn))
#define SHIM_DATA(sym) ((void *)(&(sym)))

#else /* Host x86_64 symbol-coverage registry only */

static int g_host_dummy = 0;
#define SHIM_FN(fn) ((void *)&g_host_dummy)
#define SHIM_DATA(sym) ((void *)&g_host_dummy)

#endif /* BIONIC_REAL_SHIMS */

static const bionic_shim_entry_t g_shims[] = {
#ifdef __QNXNTO__
    { "timerfd_create", SHIM_FN(web_timerfd_create) },
    { "timerfd_settime", SHIM_FN(web_timerfd_settime) },
    { "__mmap2", SHIM_FN(web_mmap2) },
    { "__sched_cpucount", SHIM_FN(web_sched_cpucount) },
    { "dirfd", SHIM_FN(web_dirfd) },
    { "posix_fadvise", SHIM_FN(web_posix_fadvise) },
    { "sched_getaffinity", SHIM_FN(web_sched_getaffinity) },
    { "sched_setaffinity", SHIM_FN(web_sched_setaffinity) },
    { "timer_delete", SHIM_FN(timer_delete) },
    { "getopt_long", SHIM_FN(getopt_long) },
    { "div", SHIM_FN(div) },
    { "getgrgid", SHIM_FN(getgrgid) },
    { "if_nametoindex", SHIM_FN(if_nametoindex) },
    { "pthread_attr_getstacksize", SHIM_FN(pthread_attr_getstacksize) },
    { "sched_getparam", SHIM_FN(sched_getparam) },
    { "sigaltstack", SHIM_FN(sigaltstack) },
    { "daylight", SHIM_DATA(web_daylight) },
    { "nanf", SHIM_FN(web_nanf) },
    { "erff", SHIM_FN(erff) },
    { "fma", SHIM_FN(fma) },
    { "fmaf", SHIM_FN(fmaf) },
    { "ilogbf", SHIM_FN(ilogbf) },
    { "ldexpf", SHIM_FN(ldexpf) },
    { "llroundf", SHIM_FN(llroundf) },
    { "iswspace", SHIM_FN(iswspace) },
    { "optarg", SHIM_DATA(web_optarg) },
    { "optind", SHIM_DATA(web_optind) },
    { "__page_size", SHIM_DATA(web_pagesize) },
    { "_toupper_tab_", SHIM_DATA(web_upper) },
    { "__fpclassifyd", SHIM_FN(web_fpclassify) },
    { "__gnu_Unwind_Find_exidx", SHIM_FN(bionic_guest_exidx) },
    { "__isfinite", SHIM_FN(web_finite) },
    { "__isfinitef", SHIM_FN(web_finitef) },
    { "__isinf", SHIM_FN(web_inf) },
    { "__isinff", SHIM_FN(web_inff) },
    { "__signbit", SHIM_FN(web_sign) },
    { "__signbitf", SHIM_FN(web_signf) },
    { "acosh", SHIM_FN(acosh) },
    { "acoshf", SHIM_FN(acoshf) },
    { "asctime", SHIM_FN(asctime) },
    { "asinh", SHIM_FN(asinh) },
    { "asinhf", SHIM_FN(asinhf) },
    { "atanh", SHIM_FN(atanh) },
    { "atanhf", SHIM_FN(atanhf) },
    { "bcopy", SHIM_FN(web_bcopy) },
    { "bsd_signal", SHIM_FN(shim_signal) },
    { "cbrtf", SHIM_FN(cbrtf) },
    { "coshf", SHIM_FN(coshf) },
    { "creat", SHIM_FN(creat) },
    { "ctime_r", SHIM_FN(ctime_r) },
    { "erf", SHIM_FN(erf) },
    { "erfc", SHIM_FN(erfc) },
    { "freopen", SHIM_FN(web_freopen) },
    { "getpwuid", SHIM_FN(web_getpwuid) },
    { "gmtime64_r", SHIM_FN(web_gmtime) },
    { "hypotf", SHIM_FN(hypotf) },
    { "inotify_add_watch", SHIM_FN(inotify_add_watch) },
    { "inotify_init", SHIM_FN(inotify_init) },
    { "inotify_rm_watch", SHIM_FN(inotify_rm_watch) },
    { "isblank", SHIM_FN(web_blank) },
    { "j0", SHIM_FN(web_j0) },
    { "lgamma", SHIM_FN(lgamma) },
    { "llrint", SHIM_FN(llrint) },
    { "localtime64_r", SHIM_FN(web_localtime) },
    { "logb", SHIM_FN(logb) },
    { "logbf", SHIM_FN(logbf) },
    { "lrand48", SHIM_FN(lrand48) },
    { "mallinfo", SHIM_FN(web_mallinfo) },
    { "memrchr", SHIM_FN(web_memrchr) },
    { "mktime64", SHIM_FN(web_mktime) },
    { "modff", SHIM_FN(modff) },
    { "nearbyint", SHIM_FN(nearbyint) },
    { "nearbyintf", SHIM_FN(nearbyintf) },
    { "pathconf", SHIM_FN(web_pathconf) },
    { "pthread_cond_timedwait_monotonic_np", SHIM_FN(web_cond_wait) },
    { "remquo", SHIM_FN(remquo) },
    { "scalbn", SHIM_FN(scalbn) },
    { "scalbnf", SHIM_FN(scalbnf) },
    { "scalbnl", SHIM_FN(scalbnl) },
    { "sinhf", SHIM_FN(sinhf) },
    { "srand48", SHIM_FN(srand48) },
    { "statfs", SHIM_FN(web_statfs) },
    { "tgamma", SHIM_FN(tgamma) },
    { "timegm64", SHIM_FN(web_timegm) },
    { "tmpfile", SHIM_FN(tmpfile) },
    { "truncf", SHIM_FN(truncf) },
    { "waitid", SHIM_FN(web_waitid) },
    { "wcscmp", SHIM_FN(wcscmp) },
#endif
    /* Bionic runtime & C++ ABI */
    { "__errno", SHIM_FN(shim_errno) },
    { "__cxa_atexit", SHIM_FN(shim_cxa_atexit) },
    { "__cxa_finalize", SHIM_FN(shim_cxa_finalize) },
    { "__aeabi_atexit", SHIM_FN(shim_aeabi_atexit) },
    { "__cxa_pure_virtual", SHIM_FN(shim_cxa_pure_virtual) },
    { "__cxa_deleted_virtual", SHIM_FN(shim_cxa_deleted_virtual) },
    { "__cxa_guard_acquire", SHIM_FN(shim_cxa_guard_acquire) },
    { "__cxa_guard_release", SHIM_FN(shim_cxa_guard_release) },
    { "__cxa_guard_abort", SHIM_FN(shim_cxa_guard_abort) },
    { "__cxa_allocate_exception", SHIM_FN(shim_cxa_allocate_exception) },
    { "__cxa_free_exception", SHIM_FN(shim_cxa_free_exception) },
    { "__cxa_throw", SHIM_FN(shim_cxa_throw) },
    { "__cxa_begin_catch", SHIM_FN(shim_cxa_begin_catch) },
    { "__cxa_end_catch", SHIM_FN(shim_cxa_end_catch) },
    { "__cxa_demangle", SHIM_FN(shim_cxa_demangle) },
    { "_Znwj", SHIM_FN(shim_operator_new) },
    { "_Znaj", SHIM_FN(shim_operator_new) },
    { "_ZdlPv", SHIM_FN(shim_operator_delete) },
    { "_ZdaPv", SHIM_FN(shim_operator_delete) },
    { "_ZdlPvj", SHIM_FN(shim_operator_delete_sized) },
    { "_ZdaPvj", SHIM_FN(shim_operator_delete_sized) },
    { "__register_atfork", SHIM_FN(shim_register_atfork) },
    { "pthread_atfork", SHIM_FN(shim_pthread_atfork) },
    { "__stack_chk_fail", SHIM_FN(shim_stack_chk_fail) },
    { "__assert", SHIM_FN(shim___assert) },
    { "__assert2", SHIM_FN(shim___assert2) },
    { "__stack_chk_guard", SHIM_DATA(shim_stack_chk_guard) },
    { "abort", SHIM_FN(shim_abort) },
    { "exit", SHIM_FN(exit) },
    { "_exit", SHIM_FN(_exit) },
    { "getenv", SHIM_FN(getenv) },
    { "setenv", SHIM_FN(setenv) },
    { "unsetenv", SHIM_FN(unsetenv) },
    { "sysconf", SHIM_FN(shim_sysconf) },
    { "getpid", SHIM_FN(getpid) },
    { "getppid", SHIM_FN(getppid) },
    { "getuid", SHIM_FN(getuid) },
    { "geteuid", SHIM_FN(geteuid) },
    { "getgid", SHIM_FN(getgid) },
    { "getegid", SHIM_FN(getegid) },
    { "gettid", SHIM_FN(shim_gettid) },
    { "syscall", SHIM_FN(shim_syscall) },
    { "prctl", SHIM_FN(shim_prctl) },
    { "sched_yield", SHIM_FN(sched_yield) },

    /* Memory */
    { "malloc", SHIM_FN(malloc) },
    { "calloc", SHIM_FN(calloc) },
    { "realloc", SHIM_FN(realloc) },
    { "free", SHIM_FN(free) },
    { "memalign", SHIM_FN(shim_memalign) },
    { "posix_memalign", SHIM_FN(posix_memalign) },
    { "mmap", SHIM_FN(shim_mmap) },
    { "mmap64", SHIM_FN(shim_mmap64) },
    { "munmap", SHIM_FN(munmap) },
    { "mprotect", SHIM_FN(shim_mprotect) },
    { "madvise", SHIM_FN(shim_madvise) },
    { "mremap", SHIM_FN(shim_mremap) },

    /* Strings, formatting, stdlib & ctype */
    { "memcpy", SHIM_FN(memcpy) },
    { "memmove", SHIM_FN(memmove) },
    { "memset", SHIM_FN(memset) },
    { "memcmp", SHIM_FN(memcmp) },
    { "memchr", SHIM_FN(memchr) },
    { "strlen", SHIM_FN(strlen) },
    { "strnlen", SHIM_FN(strnlen) },
    { "strcmp", SHIM_FN(strcmp) },
    { "strncmp", SHIM_FN(strncmp) },
    { "strcasecmp", SHIM_FN(strcasecmp) },
    { "strncasecmp", SHIM_FN(strncasecmp) },
    { "strcpy", SHIM_FN(strcpy) },
    { "strncpy", SHIM_FN(strncpy) },
    { "stpcpy", SHIM_FN(shim_stpcpy) },
    { "strcat", SHIM_FN(strcat) },
    { "strncat", SHIM_FN(strncat) },
    { "strlcpy", SHIM_FN(shim_strlcpy) },
    { "strlcat", SHIM_FN(shim_strlcat) },
    { "strchr", SHIM_FN(strchr) },
    { "strrchr", SHIM_FN(strrchr) },
    { "strstr", SHIM_FN(strstr) },
    { "strcspn", SHIM_FN(strcspn) },
    { "strspn", SHIM_FN(strspn) },
    { "strpbrk", SHIM_FN(strpbrk) },
    { "strtok", SHIM_FN(strtok) },
    { "strtok_r", SHIM_FN(strtok_r) },
    { "strdup", SHIM_FN(strdup) },
    { "strndup", SHIM_FN(shim_strndup) },
    { "strerror", SHIM_FN(shim_strerror) },
    { "strerror_r", SHIM_FN(shim_strerror_r) },
    { "strtol", SHIM_FN(strtol) },
    { "strtoul", SHIM_FN(strtoul) },
    { "strtoll", SHIM_FN(strtoll) },
    { "strtoull", SHIM_FN(strtoull) },
    { "strtod", SHIM_FN(strtod) },
    { "strtof", SHIM_FN(strtof) },
    { "atoi", SHIM_FN(atoi) },
    { "atol", SHIM_FN(atol) },
    { "atoll", SHIM_FN(atoll) },
    { "atof", SHIM_FN(atof) },
    { "qsort", SHIM_FN(qsort) },
    { "bsearch", SHIM_FN(bsearch) },
    { "snprintf", SHIM_FN(shim_snprintf) },
    { "vsnprintf", SHIM_FN(shim_vsnprintf) },
    { "sprintf", SHIM_FN(shim_sprintf) },
    { "vsprintf", SHIM_FN(shim_vsprintf) },
    { "asprintf", SHIM_FN(shim_asprintf) },
    { "vasprintf", SHIM_FN(shim_vasprintf) },
    { "sscanf", SHIM_FN(sscanf) },
    { "vsscanf", SHIM_FN(vsscanf) },
    { "isalpha", SHIM_FN(shim_isalpha) },
    { "isdigit", SHIM_FN(shim_isdigit) },
    { "isalnum", SHIM_FN(shim_isalnum) },
    { "isspace", SHIM_FN(shim_isspace) },
    { "isxdigit", SHIM_FN(shim_isxdigit) },
    { "isprint", SHIM_FN(shim_isprint) },
    { "islower", SHIM_FN(shim_islower) },
    { "isupper", SHIM_FN(shim_isupper) },
    { "tolower", SHIM_FN(shim_tolower) },
    { "toupper", SHIM_FN(shim_toupper) },
    { "__memcpy_chk", SHIM_FN(shim_memcpy_chk) },
    { "__memmove_chk", SHIM_FN(shim_memmove_chk) },
    { "__memset_chk", SHIM_FN(shim_memset_chk) },
    { "__strcpy_chk", SHIM_FN(shim_strcpy_chk) },
    { "__strncpy_chk", SHIM_FN(shim_strncpy_chk) },
    { "__strcat_chk", SHIM_FN(shim_strcat_chk) },
    { "__strlcpy_chk", SHIM_FN(shim_strlcpy_chk) },
    { "__strlcat_chk", SHIM_FN(shim_strlcat_chk) },
    { "__strlen_chk", SHIM_FN(shim_strlen_chk) },
    { "__vsnprintf_chk", SHIM_FN(shim_vsnprintf_chk) },
    { "__snprintf_chk", SHIM_FN(shim_snprintf_chk) },
    { "__vsprintf_chk", SHIM_FN(shim_vsprintf_chk) },
    { "__sprintf_chk", SHIM_FN(shim_sprintf_chk) },

    /* Linux epoll / eventfd / ashmem */
    { "epoll_create", SHIM_FN(bionic_epoll_create) },
    { "epoll_create1", SHIM_FN(bionic_epoll_create1) },
    { "epoll_ctl", SHIM_FN(bionic_epoll_ctl) },
    { "epoll_wait", SHIM_FN(bionic_epoll_wait) },
    { "epoll_pwait", SHIM_FN(bionic_epoll_pwait) },
    { "eventfd", SHIM_FN(bionic_eventfd) },
    { "eventfd_read", SHIM_FN(bionic_eventfd_read) },
    { "eventfd_write", SHIM_FN(bionic_eventfd_write) },
    { "ashmem_create_region", SHIM_FN(bionic_ashmem_create_region) },
    { "ashmem_set_prot_region", SHIM_FN(bionic_ashmem_set_prot) },
    { "ashmem_get_size_region", SHIM_FN(bionic_ashmem_get_size) },

    /* File descriptors, stat & stdio */
    { "open", SHIM_FN(shim_open) },
    { "open64", SHIM_FN(shim_open) },
    { "__open_2", SHIM_FN(shim_open_2) },
    { "close", SHIM_FN(shim_close) },
    { "read", SHIM_FN(shim_read) },
    { "write", SHIM_FN(shim_write) },
    { "__read_chk", SHIM_FN(shim_read_chk) },
    { "__write_chk", SHIM_FN(shim_write_chk) },
    { "ioctl", SHIM_FN(shim_ioctl) },
    { "fcntl", SHIM_FN(shim_fcntl) },
    { "pipe", SHIM_FN(pipe) },
    { "pipe2", SHIM_FN(shim_pipe2) },
    { "dup", SHIM_FN(dup) },
    { "dup2", SHIM_FN(dup2) },
    { "poll", SHIM_FN(shim_poll) },
    { "lseek", SHIM_FN(lseek) },
    { "ftruncate", SHIM_FN(shim_dbg_ftruncate) },
    { "ftruncate64", SHIM_FN(shim_ftruncate64) },
    { "stat", SHIM_FN(bionic_stat_path) },
    { "stat64", SHIM_FN(bionic_stat_path) },
    { "lstat", SHIM_FN(bionic_lstat_path) },
    { "lstat64", SHIM_FN(bionic_lstat_path) },
    { "fstat", SHIM_FN(bionic_fstat_fd) },
    { "fstat64", SHIM_FN(bionic_fstat_fd) },
    { "unlink", SHIM_FN(shim_dbg_unlink) },
    { "access", SHIM_FN(access) },
    { "mkdir", SHIM_FN(shim_mkdir) },
    { "rmdir", SHIM_FN(shim_rmdir) },
    { "rename", SHIM_FN(shim_dbg_rename) },
    { "getcwd", SHIM_FN(getcwd) },
    { "chdir", SHIM_FN(chdir) },
    { "stdin", SHIM_DATA(shim_stdin_ptr) },
    { "stdout", SHIM_DATA(shim_stdout_ptr) },
    { "stderr", SHIM_DATA(shim_stderr_ptr) },
    { "fopen", SHIM_FN(shim_fopen) },
    { "fdopen", SHIM_FN(shim_fdopen) },
    { "fclose", SHIM_FN(shim_fclose) },
    { "fread", SHIM_FN(shim_fread) },
    { "fwrite", SHIM_FN(shim_fwrite) },
    { "fseek", SHIM_FN(shim_fseek) },
    { "ftell", SHIM_FN(shim_ftell) },
    { "fflush", SHIM_FN(shim_fflush) },
    { "feof", SHIM_FN(shim_feof) },
    { "setvbuf", SHIM_FN(shim_setvbuf) },
    { "setbuf", SHIM_FN(shim_setbuf) },
    { "recvfrom", SHIM_FN(shim_recvfrom) },
    { "sendmmsg", SHIM_FN(shim_sendmmsg) },
    { "recvmmsg", SHIM_FN(shim_recvmmsg) },
    { "__cmsg_nxthdr", SHIM_FN(shim_cmsg_nxthdr) },
    { "inet_addr", SHIM_FN(shim_inet_addr) },
    { "inet_ntop", SHIM_FN(shim_inet_ntop) },
    { "getrandom", SHIM_FN(shim_getrandom) },
    { "getentropy", SHIM_FN(shim_getentropy) },
    { "arc4random_buf", SHIM_FN(shim_arc4random_buf) },
    { "arc4random_uniform", SHIM_FN(shim_arc4random_uniform) },
    { "random", SHIM_FN(shim_random) },
    { "clock", SHIM_FN(shim_clock) },
    { "sincos", SHIM_FN(shim_sincos) },
    { "sincosf", SHIM_FN(shim_sincosf) },
    { "exp2f", SHIM_FN(exp2f) },
    { "log10f", SHIM_FN(log10f) },
    { "log2f", SHIM_FN(log2f) },
    { "lrintf", SHIM_FN(lrintf) },
    { "round", SHIM_FN(round) },
    { "roundf", SHIM_FN(roundf) },
    { "tanhf", SHIM_FN(tanhf) },
    { "tgammaf", SHIM_FN(tgammaf) },
    { "linkat", SHIM_FN(shim_linkat) },
    { "pthread_setschedparam", SHIM_FN(shim_pthread_setschedparam) },
    { "sched_get_priority_max", SHIM_FN(shim_sched_get_priority_max) },
    { "signal", SHIM_FN(shim_signal) },
    { "sem_timedwait", SHIM_FN(shim_sem_timedwait) },
    { "funopen", SHIM_FN(shim_funopen) },
    { "fgets", SHIM_FN(shim_fgets) },
    { "__fgets_chk", SHIM_FN(shim_fgets_chk) },
    { "fputs", SHIM_FN(shim_fputs) },
    { "fprintf", SHIM_FN(shim_fprintf) },
    { "vfprintf", SHIM_FN(shim_vfprintf) },
    { "printf", SHIM_FN(shim_printf) },
    { "puts", SHIM_FN(puts) },

    /* Pthreads */
    { "pthread_create", SHIM_FN(shim_pthread_create) },
    { "pthread_join", SHIM_FN(shim_pthread_join) },
    { "pthread_detach", SHIM_FN(shim_pthread_detach) },
    { "pthread_self", SHIM_FN(shim_pthread_self) },
    { "pthread_equal", SHIM_FN(shim_pthread_equal) },
    { "pthread_attr_init", SHIM_FN(shim_pthread_attr_init) },
    { "pthread_attr_destroy", SHIM_FN(shim_pthread_attr_destroy) },
    { "pthread_attr_setdetachstate", SHIM_FN(shim_pthread_attr_setdetachstate) },
    { "pthread_attr_setstacksize", SHIM_FN(shim_pthread_attr_setstacksize) },
    { "pthread_mutex_init", SHIM_FN(shim_pthread_mutex_init) },
    { "pthread_mutex_destroy", SHIM_FN(shim_pthread_mutex_destroy) },
    { "pthread_mutex_lock", SHIM_FN(shim_pthread_mutex_lock) },
    { "pthread_mutex_trylock", SHIM_FN(shim_pthread_mutex_trylock) },
    { "pthread_mutex_unlock", SHIM_FN(shim_pthread_mutex_unlock) },
    { "pthread_mutexattr_init", SHIM_FN(shim_pthread_mutexattr_init) },
    { "pthread_mutexattr_destroy", SHIM_FN(shim_pthread_mutexattr_destroy) },
    { "pthread_mutexattr_settype", SHIM_FN(shim_pthread_mutexattr_settype) },
    { "pthread_mutexattr_gettype", SHIM_FN(shim_pthread_mutexattr_gettype) },
    { "pthread_cond_init", SHIM_FN(shim_pthread_cond_init) },
    { "pthread_cond_destroy", SHIM_FN(shim_pthread_cond_destroy) },
    { "pthread_cond_wait", SHIM_FN(shim_pthread_cond_wait) },
    { "pthread_cond_timedwait", SHIM_FN(shim_pthread_cond_timedwait) },
    { "pthread_cond_timedwait_relative_np", SHIM_FN(shim_pthread_cond_timedwait_relative_np) },
    { "sem_init", SHIM_FN(shim_sem_init) },
    { "sem_destroy", SHIM_FN(shim_sem_destroy) },
    { "sem_wait", SHIM_FN(shim_sem_wait) },
    { "sem_post", SHIM_FN(shim_sem_post) },
    { "pthread_cond_signal", SHIM_FN(shim_pthread_cond_signal) },
    { "pthread_cond_broadcast", SHIM_FN(shim_pthread_cond_broadcast) },
    { "pthread_condattr_init", SHIM_FN(shim_pthread_condattr_init) },
    { "pthread_condattr_destroy", SHIM_FN(shim_pthread_condattr_destroy) },
    { "pthread_condattr_setclock", SHIM_FN(shim_pthread_condattr_setclock) },
    { "pthread_rwlock_init", SHIM_FN(bionic_pthread_rwlock_init) },
    { "pthread_rwlock_destroy", SHIM_FN(bionic_pthread_rwlock_destroy) },
    { "pthread_rwlock_rdlock", SHIM_FN(bionic_pthread_rwlock_rdlock) },
    { "pthread_rwlock_tryrdlock", SHIM_FN(bionic_pthread_rwlock_tryrdlock) },
    { "pthread_rwlock_wrlock", SHIM_FN(bionic_pthread_rwlock_wrlock) },
    { "pthread_rwlock_trywrlock", SHIM_FN(bionic_pthread_rwlock_trywrlock) },
    { "pthread_rwlock_unlock", SHIM_FN(bionic_pthread_rwlock_unlock) },
    { "pthread_rwlockattr_init", SHIM_FN(shim_pthread_rwlockattr_init) },
    { "pthread_rwlockattr_destroy", SHIM_FN(shim_pthread_rwlockattr_destroy) },
    { "pthread_rwlockattr_setpshared", SHIM_FN(shim_pthread_rwlockattr_setpshared) },
    { "pthread_rwlockattr_getpshared", SHIM_FN(shim_pthread_rwlockattr_getpshared) },
    { "pthread_once", SHIM_FN(shim_pthread_once) },
    { "pthread_key_create", SHIM_FN(shim_pthread_key_create) },
    { "pthread_key_delete", SHIM_FN(shim_pthread_key_delete) },
    { "pthread_getspecific", SHIM_FN(shim_pthread_getspecific) },
    { "pthread_setspecific", SHIM_FN(shim_pthread_setspecific) },

    /* Time */
    { "clock_gettime", SHIM_FN(shim_clock_gettime) },
    { "gettimeofday", SHIM_FN(gettimeofday) },
    { "time", SHIM_FN(time) },
    { "usleep", SHIM_FN(usleep) },
    { "nanosleep", SHIM_FN(nanosleep) },
    { "sleep", SHIM_FN(sleep) },

    /* Math (libm) */
    { "sin", SHIM_FN(sin) },
    { "cos", SHIM_FN(cos) },
    { "tan", SHIM_FN(tan) },
    { "sinf", SHIM_FN(sinf) },
    { "cosf", SHIM_FN(cosf) },
    { "tanf", SHIM_FN(tanf) },
    { "sqrt", SHIM_FN(sqrt) },
    { "sqrtf", SHIM_FN(sqrtf) },
    { "pow", SHIM_FN(pow) },
    { "powf", SHIM_FN(powf) },
    { "floor", SHIM_FN(floor) },
    { "floorf", SHIM_FN(floorf) },
    { "ceil", SHIM_FN(ceil) },
    { "ceilf", SHIM_FN(ceilf) },
    { "fabs", SHIM_FN(fabs) },
    { "fabsf", SHIM_FN(fabsf) },
    { "atan2", SHIM_FN(atan2) },
    { "atan2f", SHIM_FN(atan2f) },
    { "log", SHIM_FN(log) },
    { "logf", SHIM_FN(logf) },
    { "exp", SHIM_FN(exp) },
    { "expf", SHIM_FN(expf) },
    { "acosf", SHIM_FN(acosf) },
    { "exp2", SHIM_FN(exp2) },
    { "frexp", SHIM_FN(frexp) },
    { "nextafterf", SHIM_FN(nextafterf) },
    { "gmtime", SHIM_FN(gmtime) },
    { "localtime", SHIM_FN(localtime) },
    { "vprintf", SHIM_FN(shim_vprintf) },

    /* zlib (libz) */
#ifdef BIONIC_ZLIB_SYSTEM
    { "crc32", SHIM_FN(crc32) },
    { "adler32", SHIM_FN(adler32) },
    { "zlibVersion", SHIM_FN(zlibVersion) },
    { "inflateInit_", SHIM_FN(inflateInit_) },
    { "inflateInit2_", SHIM_FN(inflateInit2_) },
    { "inflate", SHIM_FN(inflate) },
    { "inflateEnd", SHIM_FN(inflateEnd) },
    { "inflateReset", SHIM_FN(inflateReset) },
    { "deflateInit_", SHIM_FN(deflateInit_) },
    { "deflateInit2_", SHIM_FN(deflateInit2_) },
    { "deflate", SHIM_FN(deflate) },
    { "deflateEnd", SHIM_FN(deflateEnd) },
    { "deflateReset", SHIM_FN(deflateReset) },
    { "uncompress", SHIM_FN(uncompress) },
    { "compress", SHIM_FN(compress) },
    { "compress2", SHIM_FN(compress2) },
    { "compressBound", SHIM_FN(compressBound) },
    { "deflateParams", SHIM_FN(deflateParams) },
    { "deflateSetDictionary", SHIM_FN(deflateSetDictionary) },
    { "inflateSetDictionary", SHIM_FN(inflateSetDictionary) },
    { "zError", SHIM_FN(zError) },
#else
    { "crc32", SHIM_FN(shim_crc32) },
    { "adler32", SHIM_FN(shim_adler32) },
    { "zlibVersion", SHIM_FN(shim_zlibVersion) },
    { "inflateInit_", SHIM_FN(shim_inflateInit_) },
    { "inflateInit2_", SHIM_FN(shim_inflateInit2_) },
    { "inflate", SHIM_FN(shim_inflate) },
    { "inflateEnd", SHIM_FN(shim_inflateEnd) },
    { "inflateReset", SHIM_FN(shim_inflateReset) },
    { "deflateInit_", SHIM_FN(shim_deflateInit_) },
    { "deflateInit2_", SHIM_FN(shim_deflateInit2_) },
    { "deflate", SHIM_FN(shim_deflate) },
    { "deflateEnd", SHIM_FN(shim_deflateEnd) },
    { "deflateReset", SHIM_FN(shim_deflateReset) },
    { "uncompress", SHIM_FN(shim_uncompress) },
    { "compress", SHIM_FN(shim_compress) },
    { "compress2", SHIM_FN(shim_compress2) },
    { "compressBound", SHIM_FN(shim_compressBound) },
    { "deflateParams", SHIM_FN(shim_deflateParams) },
    { "deflateSetDictionary", SHIM_FN(shim_deflateSetDictionary) },
    { "inflateSetDictionary", SHIM_FN(shim_inflateSetDictionary) },
    { "zError", SHIM_FN(shim_zError) },
#endif

    /* Android logging (liblog) & NDK AssetManager (libandroid) */
    { "__android_log_print", SHIM_FN(shim_android_log_print) },
    { "__android_log_vprint", SHIM_FN(shim_android_log_vprint) },
    { "__android_log_write", SHIM_FN(shim_android_log_write) },
    { "__android_log_assert", SHIM_FN(shim_android_log_assert) },
    { "__android_log_buf_print", SHIM_FN(shim_android_log_buf_print) },
    { "__android_log_buf_write", SHIM_FN(shim_android_log_buf_write) },
    { "__android_log_btwrite", SHIM_FN(shim_android_log_btwrite) },
    { "__android_log_error_write", SHIM_FN(shim_android_log_error_write) },
    { "__android_log_is_loggable", SHIM_FN(shim_android_log_is_loggable) },
    { "AAssetManager_fromJava", SHIM_FN(shim_AAssetManager_fromJava) },
    { "AAssetManager_open", SHIM_FN(shim_AAssetManager_open) },
    { "AAsset_openFileDescriptor", SHIM_FN(shim_AAsset_openFileDescriptor) },
    { "AAsset_close", SHIM_FN(shim_AAsset_close) },
    { "AndroidBitmap_getInfo", SHIM_FN(shim_AndroidBitmap_getInfo) },
    { "AndroidBitmap_lockPixels", SHIM_FN(shim_AndroidBitmap_lockPixels) },
    { "AndroidBitmap_unlockPixels", SHIM_FN(shim_AndroidBitmap_unlockPixels) },

    /* Dynamic linker (libdl) & Android linker extensions */
    { "dlopen", SHIM_FN(shim_dlopen) },
    { "dlsym", SHIM_FN(shim_dlsym) },
    { "dlclose", SHIM_FN(shim_dlclose) },
    { "dlerror", SHIM_FN(shim_dlerror) },
    { "dladdr", SHIM_FN(bionic_dladdr) },
    { "dl_iterate_phdr", SHIM_FN(bionic_dl_iterate_phdr) },
    { "dl_unwind_find_exidx", SHIM_FN(bionic_dl_unwind_find_exidx) },
    { "fputwc", SHIM_FN(shim_fputwc) },
    { "getwc", SHIM_FN(shim_getwc) },
    { "ungetwc", SHIM_FN(shim_ungetwc) },
    { "memmem", SHIM_FN(shim_memmem) },
    { "perror", SHIM_FN(shim_perror) },
    { "pause", SHIM_FN(shim_pause) },
    { "wait4", SHIM_FN(shim_wait4) },
    { "utimensat", SHIM_FN(shim_utimensat) },
    { "android_dlopen_ext", SHIM_FN(shim_android_dlopen_ext) },
    { "android_create_namespace", SHIM_FN(shim_android_create_namespace) },
    { "android_init_namespaces", SHIM_FN(shim_android_init_namespaces) },
    { "android_get_LD_LIBRARY_PATH", SHIM_FN(shim_android_get_LD_LIBRARY_PATH) },
    { "android_set_abort_message", SHIM_FN(shim_android_set_abort_message) },
    { "android_set_application_target_sdk_version", SHIM_FN(shim_android_set_application_target_sdk_version) },

    /* AOSP libsigchain host symbols */
    { "InitializeSignalChain", SHIM_FN(shim_InitializeSignalChain) },
    { "ClaimSignalChain", SHIM_FN(shim_ClaimSignalChain) },
    { "UnclaimSignalChain", SHIM_FN(shim_UnclaimSignalChain) },
    { "InvokeUserSignalHandler", SHIM_FN(shim_InvokeUserSignalHandler) },
    { "EnsureFrontOfChain", SHIM_FN(shim_EnsureFrontOfChain) },
    { "SetSpecialSignalHandlerFn", SHIM_FN(shim_SetSpecialSignalHandlerFn) },

    /* System property service */
    { "__system_property_get", SHIM_FN(shim_system_property_get) },
    { "__system_property_find", SHIM_FN(bionic_system_property_find) },
    { "__system_property_read", SHIM_FN(bionic_system_property_read) },
    { "__system_property_set", SHIM_FN(bionic_set_system_property) },
    { "__system_property_foreach", SHIM_FN(bionic_system_property_foreach) },
    { "__system_property_serial", SHIM_FN(bionic_system_property_serial) },
    { "__system_property_area_serial", SHIM_FN(bionic_system_property_area_serial) },

    /* Bionic legacy globals & fortify _chk helpers */
    { "__sF", SHIM_DATA(shim_bionic_sF) },
    { "_ctype_", SHIM_DATA(shim_ctype_ptr) },
    { "_tolower_tab_", SHIM_DATA(shim_tolower_tab_ptr) },
    { "environ", SHIM_DATA(environ) },
    { "in6addr_any", SHIM_DATA(shim_in6addr_any) },
    { "timezone", SHIM_DATA(shim_timezone_val) },
    { "tzname", SHIM_DATA(shim_tzname_arr) },
    { "__FD_ISSET_chk", SHIM_FN(shim_FD_ISSET_chk) },
    { "__FD_SET_chk", SHIM_FN(shim_FD_SET_chk) },
    { "__FD_CLR_chk", SHIM_FN(shim_FD_CLR_chk) },
    { "__fread_chk", SHIM_FN(shim_fread_chk) },
    { "__fwrite_chk", SHIM_FN(shim_fwrite_chk) },
    { "__getcwd_chk", SHIM_FN(shim_getcwd_chk) },
    { "__memchr_chk", SHIM_FN(shim_memchr_chk) },
    { "__poll_chk", SHIM_FN(shim_poll_chk) },
    { "__pread_chk", SHIM_FN(shim_pread_chk) },
    { "__pread64_chk", SHIM_FN(shim_pread64_chk) },
    { "__pwrite_chk", SHIM_FN(shim_pwrite_chk) },
    { "__pwrite64_chk", SHIM_FN(shim_pwrite64_chk) },
    { "__readlink_chk", SHIM_FN(shim_readlink_chk) },
    { "__recvfrom_chk", SHIM_FN(shim_recvfrom_chk) },
    { "__strchr_chk", SHIM_FN(shim_strchr_chk) },
    { "__strrchr_chk", SHIM_FN(shim_strrchr_chk) },
    { "__strncat_chk", SHIM_FN(shim_strncat_chk) },
    { "__strncpy_chk2", SHIM_FN(shim_strncpy_chk2) },
    { "__umask_chk", SHIM_FN(shim_umask_chk) },
    { "__gnu_basename", SHIM_FN(shim_gnu_basename) },
    { "basename", SHIM_FN(shim_basename) },
    { "__gnu_strerror_r", SHIM_FN(shim_gnu_strerror_r) },
    { "__cxa_thread_atexit_impl", SHIM_FN(shim_cxa_thread_atexit_impl) },

    /* Extended Pthreads & Signals */
    { "pthread_attr_getguardsize", SHIM_FN(shim_pthread_attr_getguardsize) },
    { "pthread_attr_getstack", SHIM_FN(shim_pthread_attr_getstack) },
    { "pthread_attr_setstack", SHIM_FN(shim_pthread_attr_setstack) },
    { "pthread_getattr_np", SHIM_FN(shim_pthread_getattr_np) },
    { "pthread_getcpuclockid", SHIM_FN(shim_pthread_getcpuclockid) },
    { "pthread_getschedparam", SHIM_FN(shim_pthread_getschedparam) },
    { "pthread_gettid_np", SHIM_FN(shim_pthread_gettid_np) },
    { "pthread_kill", SHIM_FN(shim_pthread_kill) },
    { "pthread_setname_np", SHIM_FN(shim_pthread_setname_np) },
    { "pthread_sigmask", SHIM_FN(shim_pthread_sigmask) },
    { "sigaction", SHIM_FN(bionic_sigaction) },
    { "sigemptyset", SHIM_FN(bionic_sigemptyset) },
    { "sigfillset", SHIM_FN(bionic_sigfillset) },
    { "sigaddset", SHIM_FN(bionic_sigaddset) },
    { "sigismember", SHIM_FN(shim_sigismember) },
    { "sigprocmask", SHIM_FN(bionic_sigprocmask) },
    { "sigwait", SHIM_FN(bionic_sigwait) },
    { "raise", SHIM_FN(shim_raise) },
    { "__libc_current_sigrtmin", SHIM_FN(shim_libc_current_sigrtmin) },
    { "__libc_current_sigrtmax", SHIM_FN(shim_libc_current_sigrtmax) },
    { "kill", SHIM_FN(kill) },
    { "tgkill", SHIM_FN(shim_tgkill) },
    { "strsignal", SHIM_FN(shim_strsignal) },
    { "alarm", SHIM_FN(alarm) },

    /* Directories, File I/O, FS, Process, Termios */
    { "opendir", SHIM_FN(bionic_opendir) },
    { "fdopendir", SHIM_FN(shim_fdopendir) },
    { "readdir", SHIM_FN(bionic_readdir) },
    { "readdir64", SHIM_FN(bionic_readdir) },
    { "readdir_r", SHIM_FN(bionic_readdir_r) },
    { "readdir64_r", SHIM_FN(bionic_readdir_r) },
    { "closedir", SHIM_FN(bionic_closedir) },
    { "lseek64", SHIM_FN(shim_lseek64) },
    { "pread", SHIM_FN(shim_pread) },
    { "pread64", SHIM_FN(shim_pread64) },
    { "pwrite", SHIM_FN(shim_pwrite) },
    { "pwrite64", SHIM_FN(shim_pwrite64) },
    { "readv", SHIM_FN(readv) },
    { "writev", SHIM_FN(writev) },
    { "fseeko", SHIM_FN(shim_fseeko) },
    { "ftello", SHIM_FN(shim_ftello) },
    { "fileno", SHIM_FN(shim_fileno) },
    { "ferror", SHIM_FN(shim_ferror) },
    { "clearerr", SHIM_FN(shim_clearerr) },
    { "fputc", SHIM_FN(shim_fputc) },
    { "fgetc", SHIM_FN(shim_getc) },
    { "getc", SHIM_FN(shim_getc) },
    { "ungetc", SHIM_FN(shim_ungetc) },
    { "putchar", SHIM_FN(shim_putchar) },
    { "rewind", SHIM_FN(shim_rewind) },
    { "fscanf", SHIM_FN(shim_fscanf) },
    { "dprintf", SHIM_FN(shim_dprintf) },
    { "getline", SHIM_FN(shim_getline) },
    { "chmod", SHIM_FN(chmod) },
    { "fchmod", SHIM_FN(fchmod) },
    { "chown", SHIM_FN(chown) },
    { "fchown", SHIM_FN(fchown) },
    { "lchown", SHIM_FN(lchown) },
    { "fdatasync", SHIM_FN(shim_fdatasync) },
    { "fsync", SHIM_FN(shim_dbg_fsync) },
    { "sync", SHIM_FN(sync) },
    { "flock", SHIM_FN(shim_flock) },
    { "fallocate", SHIM_FN(shim_fallocate) },
    { "posix_fallocate64", SHIM_FN(shim_posix_fallocate64) },
    { "fstatat", SHIM_FN(bionic_fstatat_path) },
    { "openat", SHIM_FN(shim_openat) },
    { "__openat_2", SHIM_FN(shim_openat_2) },
    { "mkdirat", SHIM_FN(shim_mkdirat) },
    { "unlinkat", SHIM_FN(shim_unlinkat) },
    { "truncate", SHIM_FN(shim_truncate) },
    { "fnmatch", SHIM_FN(shim_fnmatch) },
    { "mkstemp", SHIM_FN(mkstemp) },
    { "mkdtemp", SHIM_FN(shim_mkdtemp) },
    { "mkfifo", SHIM_FN(mkfifo) },
    { "mknod", SHIM_FN(mknod) },
    { "link", SHIM_FN(link) },
    { "symlink", SHIM_FN(symlink) },
    { "remove", SHIM_FN(remove) },
    { "realpath", SHIM_FN(realpath) },
    { "isatty", SHIM_FN(isatty) },
    { "utimes", SHIM_FN(shim_utimes) },
    { "statvfs", SHIM_FN(bionic_statvfs_path) },
    { "statvfs64", SHIM_FN(bionic_statvfs_path) },
    { "fstatvfs", SHIM_FN(bionic_fstatvfs_fd) },
    { "getxattr", SHIM_FN(shim_getxattr) },
    { "setxattr", SHIM_FN(shim_setxattr) },
    { "removexattr", SHIM_FN(shim_removexattr) },
    { "sendfile", SHIM_FN(shim_sendfile) },
    { "sendfile64", SHIM_FN(shim_sendfile64) },
    { "mincore", SHIM_FN(shim_mincore) },
    { "msync", SHIM_FN(shim_msync) },
    { "mlock", SHIM_FN(shim_mlock) },
    { "munlock", SHIM_FN(shim_munlock) },
    { "getpagesize", SHIM_FN(shim_getpagesize) },
    { "setmntent", SHIM_FN(shim_setmntent) },
    { "getmntent", SHIM_FN(shim_getmntent) },
    { "endmntent", SHIM_FN(shim_endmntent) },
    { "popen", SHIM_FN(popen) },
    { "pclose", SHIM_FN(pclose) },
    { "fork", SHIM_FN(fork) },
    { "vfork", SHIM_FN(shim_vfork) },
    { "execv", SHIM_FN(execv) },
    { "execve", SHIM_FN(execve) },
    { "execvp", SHIM_FN(execvp) },
    { "wait", SHIM_FN(shim_wait) },
    { "waitpid", SHIM_FN(waitpid) },
    { "getauxval", SHIM_FN(shim_getauxval) },
    { "getrusage", SHIM_FN(shim_getrusage) },
    { "getpriority", SHIM_FN(shim_getpriority) },
    { "setpriority", SHIM_FN(shim_setpriority) },
    { "getrlimit", SHIM_FN(shim_getrlimit) },
    { "setrlimit", SHIM_FN(shim_setrlimit) },
    { "getgroups", SHIM_FN(getgroups) },
    { "getpgid", SHIM_FN(getpgid) },
    { "setpgid", SHIM_FN(setpgid) },
    { "setsid", SHIM_FN(setsid) },
    { "setuid", SHIM_FN(setuid) },
    { "seteuid", SHIM_FN(seteuid) },
    { "setreuid", SHIM_FN(setreuid) },
    { "setgid", SHIM_FN(setgid) },
    { "setegid", SHIM_FN(setegid) },
    { "setregid", SHIM_FN(setregid) },
    { "getprogname", SHIM_FN(shim_getprogname) },
    { "gethostname", SHIM_FN(gethostname) },
    { "uname", SHIM_FN(bionic_uname) },
    { "sched_getscheduler", SHIM_FN(shim_sched_getscheduler) },
    { "sched_setscheduler", SHIM_FN(shim_sched_setscheduler) },
    { "ptrace", SHIM_FN(shim_ptrace) },
    { "mount", SHIM_FN(shim_mount) },
    { "unshare", SHIM_FN(shim_unshare) },
    { "reboot", SHIM_FN(shim_reboot) },
    { "tcdrain", SHIM_FN(tcdrain) },
    { "tcsendbreak", SHIM_FN(tcsendbreak) },
    { "tcgetattr", SHIM_FN(tcgetattr) },
    { "tcsetattr", SHIM_FN(tcsetattr) },
    { "getpwnam_r", SHIM_FN(shim_getpwnam_r) },
    { "getpwuid_r", SHIM_FN(shim_getpwuid_r) },
    { "setjmp", SHIM_FN(_setjmp) },
    { "longjmp", SHIM_FN(_longjmp) },
    { "sigsetjmp", SHIM_FN(shim_sigsetjmp) },
    { "siglongjmp", SHIM_FN(shim_siglongjmp) },

    /* Extended Math, Time, Stdlib & Syslog */
    { "acos", SHIM_FN(acos) },
    { "asin", SHIM_FN(asin) },
    { "atan", SHIM_FN(atan) },
    { "cbrt", SHIM_FN(cbrt) },
    { "cosh", SHIM_FN(cosh) },
    { "expm1", SHIM_FN(expm1) },
    { "fmod", SHIM_FN(fmod) },
    { "fmodf", SHIM_FN(fmodf) },
    { "fminf", SHIM_FN(shim_fminf) },
    { "fmaxf", SHIM_FN(shim_fmaxf) },
    { "trunc", SHIM_FN(shim_trunc) },
    { "hypot", SHIM_FN(hypot) },
    { "isnan", SHIM_FN(shim_isnan) },
    { "log10", SHIM_FN(log10) },
    { "log1p", SHIM_FN(log1p) },
    { "modf", SHIM_FN(modf) },
    { "nextafter", SHIM_FN(nextafter) },
    { "remainder", SHIM_FN(remainder) },
    { "rint", SHIM_FN(rint) },
    { "sinh", SHIM_FN(sinh) },
    { "tanh", SHIM_FN(tanh) },
    { "gmtime_r", SHIM_FN(gmtime_r) },
    { "localtime_r", SHIM_FN(localtime_r) },
    { "mktime", SHIM_FN(mktime) },
    { "strftime", SHIM_FN(strftime) },
    { "strptime", SHIM_FN(shim_strptime) },
    { "tzset", SHIM_FN(shim_tzset) },
    { "arc4random", SHIM_FN(shim_arc4random) },
    { "rand", SHIM_FN(rand) },
    { "srand", SHIM_FN(srand) },
    { "nrand48", SHIM_FN(nrand48) },
    { "strsep", SHIM_FN(shim_strsep) },
    { "strtoimax", SHIM_FN(shim_strtoimax) },
    { "strtold", SHIM_FN(shim_strtold) },
    { "openlog", SHIM_FN(shim_openlog) },
    { "syslog", SHIM_FN(shim_syslog) },
    { "closelog", SHIM_FN(shim_closelog) },

    /* Locale & Wide-char (libc++.so) */
    { "__ctype_get_mb_cur_max", SHIM_FN(shim_ctype_get_mb_cur_max) },
    { "localeconv", SHIM_FN(localeconv) },
    { "setlocale", SHIM_FN(setlocale) },
    { "newlocale", SHIM_FN(shim_newlocale) },
    { "freelocale", SHIM_FN(shim_freelocale) },
    { "uselocale", SHIM_FN(shim_uselocale) },
    { "isdigit_l", SHIM_FN(shim_isdigit_l) },
    { "islower_l", SHIM_FN(shim_islower_l) },
    { "isupper_l", SHIM_FN(shim_isupper_l) },
    { "isxdigit_l", SHIM_FN(shim_isxdigit_l) },
    { "tolower_l", SHIM_FN(shim_tolower_l) },
    { "toupper_l", SHIM_FN(shim_toupper_l) },
    { "iswalpha_l", SHIM_FN(shim_iswalpha_l) },
    { "iswblank_l", SHIM_FN(shim_iswblank_l) },
    { "iswcntrl_l", SHIM_FN(shim_iswcntrl_l) },
    { "iswdigit_l", SHIM_FN(shim_iswdigit_l) },
    { "iswlower_l", SHIM_FN(shim_iswlower_l) },
    { "iswprint_l", SHIM_FN(shim_iswprint_l) },
    { "iswpunct_l", SHIM_FN(shim_iswpunct_l) },
    { "iswspace_l", SHIM_FN(shim_iswspace_l) },
    { "iswupper_l", SHIM_FN(shim_iswupper_l) },
    { "iswxdigit_l", SHIM_FN(shim_iswxdigit_l) },
    { "towlower_l", SHIM_FN(shim_towlower_l) },
    { "towupper_l", SHIM_FN(shim_towupper_l) },
    { "strcoll_l", SHIM_FN(shim_strcoll_l) },
    { "strxfrm_l", SHIM_FN(shim_strxfrm_l) },
    { "strftime_l", SHIM_FN(shim_strftime_l) },
    { "strtold_l", SHIM_FN(shim_strtold_l) },
    { "strtoll_l", SHIM_FN(shim_strtoll_l) },
    { "strtoull_l", SHIM_FN(shim_strtoull_l) },
    { "wcscoll_l", SHIM_FN(shim_wcscoll_l) },
    { "wcsxfrm_l", SHIM_FN(shim_wcsxfrm_l) },
    { "btowc", SHIM_FN(shim_btowc) },
    { "wctob", SHIM_FN(shim_wctob) },
    { "mbrlen", SHIM_FN(shim_mbrlen) },
    { "mbrtowc", SHIM_FN(shim_mbrtowc) },
    { "mbsrtowcs", SHIM_FN(shim_mbsrtowcs) },
    { "mbsnrtowcs", SHIM_FN(shim_mbsnrtowcs) },
    { "mbtowc", SHIM_FN(shim_mbtowc) },
    { "wcrtomb", SHIM_FN(shim_wcrtomb) },
    { "wcsnrtombs", SHIM_FN(shim_wcsnrtombs) },
    { "wcslen", SHIM_FN(shim_wcslen) },
    { "wmemchr", SHIM_FN(shim_wmemchr) },
    { "wmemcmp", SHIM_FN(shim_wmemcmp) },
    { "wmemcpy", SHIM_FN(shim_wmemcpy) },
    { "wmemmove", SHIM_FN(shim_wmemmove) },
    { "wmemset", SHIM_FN(shim_wmemset) },
    { "wcstod", SHIM_FN(shim_wcstod) },
    { "wcstof", SHIM_FN(shim_wcstof) },
    { "wcstol", SHIM_FN(shim_wcstol) },
    { "wcstold", SHIM_FN(shim_wcstold) },
    { "wcstoll", SHIM_FN(shim_wcstoll) },
    { "wcstoul", SHIM_FN(shim_wcstoul) },
    { "wcstoull", SHIM_FN(shim_wcstoull) },
    { "swprintf", SHIM_FN(shim_swprintf) },

    /* Sockets & Network (lazy libsocket dispatch) */
    { "socket", SHIM_FN(shim_socket) },
    { "connect", SHIM_FN(shim_connect) },
    { "bind", SHIM_FN(shim_bind) },
    { "listen", SHIM_FN(shim_listen) },
    { "accept", SHIM_FN(shim_accept) },
    { "accept4", SHIM_FN(shim_accept4) },
    { "shutdown", SHIM_FN(shim_shutdown) },
    { "send", SHIM_FN(shim_send) },
    { "sendto", SHIM_FN(shim_sendto) },
    { "sendmsg", SHIM_FN(shim_sendmsg) },
    { "recv", SHIM_FN(shim_recv) },
    { "recvmsg", SHIM_FN(shim_recvmsg) },
    { "setsockopt", SHIM_FN(shim_setsockopt) },
    { "getsockopt", SHIM_FN(shim_getsockopt) },
    { "getsockname", SHIM_FN(shim_getsockname) },
    { "getpeername", SHIM_FN(shim_getpeername) },
    { "socketpair", SHIM_FN(shim_socketpair) },
    { "select", SHIM_FN(select) },
    { "getaddrinfo", SHIM_FN(shim_getaddrinfo) },
    { "android_getaddrinfofornet", SHIM_FN(shim_android_getaddrinfofornet) },
    { "freeaddrinfo", SHIM_FN(shim_freeaddrinfo) },
    { "gai_strerror", SHIM_FN(shim_gai_strerror) },
    { "getnameinfo", SHIM_FN(shim_getnameinfo) },
    { "gethostbyname_r", SHIM_FN(shim_gethostbyname_r) },
    { "hstrerror", SHIM_FN(shim_hstrerror) },
    { "inet_aton", SHIM_FN(shim_inet_aton) },
    { "inet_ntoa", SHIM_FN(shim_inet_ntoa) },
    { "inet_pton", SHIM_FN(shim_inet_pton) },
    { "if_indextoname", SHIM_FN(shim_if_indextoname) },
    { "getifaddrs", SHIM_FN(shim_getifaddrs) },
    { "freeifaddrs", SHIM_FN(shim_freeifaddrs) },

    /* ARM EABI */
    { "__aeabi_memcpy", SHIM_FN(shim_aeabi_memcpy) },
    { "__aeabi_memcpy4", SHIM_FN(shim_aeabi_memcpy) },
    { "__aeabi_memcpy8", SHIM_FN(shim_aeabi_memcpy) },
    { "__aeabi_memmove", SHIM_FN(shim_aeabi_memmove) },
    { "__aeabi_memmove4", SHIM_FN(shim_aeabi_memmove) },
    { "__aeabi_memmove8", SHIM_FN(shim_aeabi_memmove) },
    { "__aeabi_memset", SHIM_FN(shim_aeabi_memset) },
    { "__aeabi_memset4", SHIM_FN(shim_aeabi_memset) },
    { "__aeabi_memset8", SHIM_FN(shim_aeabi_memset) },
    { "__aeabi_memclr", SHIM_FN(shim_aeabi_memclr) },
    { "__aeabi_memclr4", SHIM_FN(shim_aeabi_memclr) },
    { "__aeabi_memclr8", SHIM_FN(shim_aeabi_memclr) },
    { "__aeabi_idiv", SHIM_FN(shim_aeabi_idiv) },
    { "__aeabi_uidiv", SHIM_FN(shim_aeabi_uidiv) },
    { "__aeabi_idivmod", SHIM_FN(shim_aeabi_idivmod) },
    { "__aeabi_uidivmod", SHIM_FN(shim_aeabi_uidivmod) },

    /* Additional libc/libm shims (FB Lite / msys / rtc) */
    { "fmax", SHIM_FN(shim_fmax) },
    { "fmin", SHIM_FN(shim_fmin) },
    { "log2", SHIM_FN(shim_log2) },
    { "ldexp", SHIM_FN(shim_ldexp) },
    { "llround", SHIM_FN(shim_llround) },
    { "lrint", SHIM_FN(shim_lrint) },
    { "lround", SHIM_FN(shim_lround) },
    { "lroundf", SHIM_FN(shim_lroundf) },
    { "rintf", SHIM_FN(shim_rintf) },
    { "asinf", SHIM_FN(shim_asinf) },
    { "atanf", SHIM_FN(shim_atanf) },
    { "nan", SHIM_FN(shim_nan) },
    { "lldiv", SHIM_FN(shim_lldiv) },
    { "renameat", SHIM_FN(shim_renameat) },
    { "readlink", SHIM_FN(shim_readlink) },
    { "dirname", SHIM_FN(shim_dirname) },
    { "srandom", SHIM_FN(shim_srandom) },
    { "sched_get_priority_min", SHIM_FN(shim_sched_get_priority_min) },
    { "timegm", SHIM_FN(shim_timegm) },

    /* Graphics/audio unavailable on BB10 bridge */
    { "ANativeWindow_acquire", SHIM_FN(shim_unavail_zero) },
    { "ANativeWindow_fromSurface", SHIM_FN(shim_unavail_zero) },
    { "ANativeWindow_getFormat", SHIM_FN(shim_unavail_zero) },
    { "ANativeWindow_getHeight", SHIM_FN(shim_unavail_zero) },
    { "ANativeWindow_getWidth", SHIM_FN(shim_unavail_zero) },
    { "ANativeWindow_lock", SHIM_FN(shim_anw_lock) },
    { "ANativeWindow_release", SHIM_FN(shim_unavail_zero) },
    { "ANativeWindow_setBuffersGeometry", SHIM_FN(shim_unavail_zero) },
    { "ANativeWindow_unlockAndPost", SHIM_FN(shim_unavail_zero) },
    { "slCreateEngine", SHIM_FN(shim_slCreateEngine) },
    { "SL_IID_ANDROIDCONFIGURATION", SHIM_DATA(g_sl_iid_androidconfiguration) },
    { "SL_IID_ANDROIDSIMPLEBUFFERQUEUE", SHIM_DATA(g_sl_iid_androidsimplebufferqueue) },
    { "SL_IID_BUFFERQUEUE", SHIM_DATA(g_sl_iid_bufferqueue) },
    { "SL_IID_ENGINE", SHIM_DATA(g_sl_iid_engine) },
    { "SL_IID_PLAY", SHIM_DATA(g_sl_iid_play) },
    { "SL_IID_RECORD", SHIM_DATA(g_sl_iid_record) },
    { "SL_IID_VOLUME", SHIM_DATA(g_sl_iid_volume) },
    { "eglChooseConfig", SHIM_FN(shim_unavail_zero) },
    { "eglCreateContext", SHIM_FN(shim_unavail_zero) },
    { "eglCreatePbufferSurface", SHIM_FN(shim_unavail_zero) },
    { "eglCreateWindowSurface", SHIM_FN(shim_unavail_zero) },
    { "eglDestroyContext", SHIM_FN(shim_unavail_zero) },
    { "eglDestroySurface", SHIM_FN(shim_unavail_zero) },
    { "eglGetConfigAttrib", SHIM_FN(shim_unavail_zero) },
    { "eglGetCurrentContext", SHIM_FN(shim_unavail_zero) },
    { "eglGetDisplay", SHIM_FN(shim_unavail_zero) },
    { "eglGetError", SHIM_FN(shim_unavail_zero) },
    { "eglGetProcAddress", SHIM_FN(shim_unavail_zero) },
    { "eglInitialize", SHIM_FN(shim_unavail_zero) },
    { "eglMakeCurrent", SHIM_FN(shim_unavail_zero) },
    { "eglQueryString", SHIM_FN(shim_unavail_zero) },
    { "eglQuerySurface", SHIM_FN(shim_unavail_zero) },
    { "eglSwapBuffers", SHIM_FN(shim_unavail_zero) },
    { "glActiveTexture", SHIM_FN(shim_unavail_zero) },
    { "glAttachShader", SHIM_FN(shim_unavail_zero) },
    { "glBindBuffer", SHIM_FN(shim_unavail_zero) },
    { "glBindFramebuffer", SHIM_FN(shim_unavail_zero) },
    { "glBindTexture", SHIM_FN(shim_unavail_zero) },
    { "glBufferData", SHIM_FN(shim_unavail_zero) },
    { "glCheckFramebufferStatus", SHIM_FN(shim_unavail_zero) },
    { "glClear", SHIM_FN(shim_unavail_zero) },
    { "glClearColor", SHIM_FN(shim_unavail_zero) },
    { "glClientWaitSync", SHIM_FN(shim_unavail_zero) },
    { "glCompileShader", SHIM_FN(shim_unavail_zero) },
    { "glCreateProgram", SHIM_FN(shim_unavail_zero) },
    { "glCreateShader", SHIM_FN(shim_unavail_zero) },
    { "glDeleteBuffers", SHIM_FN(shim_unavail_zero) },
    { "glDeleteFramebuffers", SHIM_FN(shim_unavail_zero) },
    { "glDeleteProgram", SHIM_FN(shim_unavail_zero) },
    { "glDeleteShader", SHIM_FN(shim_unavail_zero) },
    { "glDeleteSync", SHIM_FN(shim_unavail_zero) },
    { "glDeleteTextures", SHIM_FN(shim_unavail_zero) },
    { "glDetachShader", SHIM_FN(shim_unavail_zero) },
    { "glDrawArrays", SHIM_FN(shim_unavail_zero) },
    { "glEnableVertexAttribArray", SHIM_FN(shim_unavail_zero) },
    { "glFenceSync", SHIM_FN(shim_unavail_zero) },
    { "glFinish", SHIM_FN(shim_unavail_zero) },
    { "glFlush", SHIM_FN(shim_unavail_zero) },
    { "glFramebufferTexture2D", SHIM_FN(shim_unavail_zero) },
    { "glGenBuffers", SHIM_FN(shim_unavail_zero) },
    { "glGenFramebuffers", SHIM_FN(shim_unavail_zero) },
    { "glGenTextures", SHIM_FN(shim_unavail_zero) },
    { "glGetAttribLocation", SHIM_FN(shim_unavail_zero) },
    { "glGetError", SHIM_FN(shim_unavail_zero) },
    { "glGetIntegerv", SHIM_FN(shim_unavail_zero) },
    { "glGetProgramBinary", SHIM_FN(shim_unavail_zero) },
    { "glGetProgramInfoLog", SHIM_FN(shim_unavail_zero) },
    { "glGetProgramiv", SHIM_FN(shim_unavail_zero) },
    { "glGetShaderInfoLog", SHIM_FN(shim_unavail_zero) },
    { "glGetShaderiv", SHIM_FN(shim_unavail_zero) },
    { "glGetString", SHIM_FN(shim_unavail_zero) },
    { "glGetUniformLocation", SHIM_FN(shim_unavail_zero) },
    { "glIsProgram", SHIM_FN(shim_unavail_zero) },
    { "glIsShader", SHIM_FN(shim_unavail_zero) },
    { "glLinkProgram", SHIM_FN(shim_unavail_zero) },
    { "glMapBufferRange", SHIM_FN(shim_unavail_zero) },
    { "glPixelStorei", SHIM_FN(shim_unavail_zero) },
    { "glProgramBinary", SHIM_FN(shim_unavail_zero) },
    { "glShaderSource", SHIM_FN(shim_unavail_zero) },
    { "glTexImage2D", SHIM_FN(shim_unavail_zero) },
    { "glTexParameteri", SHIM_FN(shim_unavail_zero) },
    { "glTexSubImage2D", SHIM_FN(shim_unavail_zero) },
    { "glUniform1f", SHIM_FN(shim_unavail_zero) },
    { "glUniform1fv", SHIM_FN(shim_unavail_zero) },
    { "glUniform1i", SHIM_FN(shim_unavail_zero) },
    { "glUniform2f", SHIM_FN(shim_unavail_zero) },
    { "glUniform3fv", SHIM_FN(shim_unavail_zero) },
    { "glUniformMatrix3fv", SHIM_FN(shim_unavail_zero) },
    { "glUnmapBuffer", SHIM_FN(shim_unavail_zero) },
    { "glUseProgram", SHIM_FN(shim_unavail_zero) },
    { "glVertexAttribPointer", SHIM_FN(shim_unavail_zero) },
    { "glViewport", SHIM_FN(shim_unavail_zero) },
};

void *bionic_resolve_shim(const char *symbol) {
    if (!symbol) return NULL;

    /* Check dynamically registered symbols first (allows ART/JNI/Framework overrides) */
    pthread_mutex_lock(&g_dyn_shim_lock);
    for (size_t i = 0; i < g_dyn_shim_count; i++) {
        if (g_dyn_shims[i].in_use && strcmp(g_dyn_shims[i].name, symbol) == 0) {
            void *addr = g_dyn_shims[i].addr;
            pthread_mutex_unlock(&g_dyn_shim_lock);
            return addr;
        }
    }
    pthread_mutex_unlock(&g_dyn_shim_lock);

    size_t n = sizeof(g_shims) / sizeof(g_shims[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(g_shims[i].name, symbol) == 0) {
            return g_shims[i].addr;
        }
    }
    return NULL;
}

size_t bionic_shim_count(void) {
    pthread_mutex_lock(&g_dyn_shim_lock);
    size_t dyn = g_dyn_shim_count;
    pthread_mutex_unlock(&g_dyn_shim_lock);
    return (sizeof(g_shims) / sizeof(g_shims[0])) + dyn;
}
