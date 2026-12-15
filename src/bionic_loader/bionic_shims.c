#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE
#endif

#include "bionic_loader.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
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
#include <dlfcn.h>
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
    return &errno;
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
    return mmap(addr, len, qprot, qflags, fd, offset);
}

static void *shim_mmap64(void *addr, size_t len, int prot, int flags, int fd, int64_t offset) {
    return shim_mmap(addr, len, prot, flags, fd, (off_t)offset);
}

static int shim_mprotect(void *addr, size_t len, int prot) {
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
    if (!strp || !fmt) return -1;
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int needed = vsnprintf(NULL, 0, fmt, ap_copy);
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
    int written = vsnprintf(buf, (size_t)needed + 1, fmt, ap);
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

static char *shim_stpcpy(char *dst, const char *src) {
    while ((*dst = *src) != '\0') {
        dst++;
        src++;
    }
    return dst;
}

static int shim_strerror_r(int errnum, char *buf, size_t buflen) {
    if (!buf || buflen == 0) return EINVAL;
    const char *msg = strerror(errnum);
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
    return vsnprintf(dst, size, fmt, ap);
}

static int shim_snprintf_chk(char *dst, size_t size, int flags, size_t dst_len,
                             const char *fmt, ...) {
    (void)flags;
    if (size > dst_len) shim_stack_chk_fail();
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(dst, size, fmt, ap);
    va_end(ap);
    return r;
}

static int shim_vsprintf_chk(char *dst, int flags, size_t dst_len, const char *fmt, va_list ap) {
    (void)flags;
    return vsnprintf(dst, dst_len, fmt, ap);
}

static int shim_sprintf_chk(char *dst, int flags, size_t dst_len, const char *fmt, ...) {
    (void)flags;
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(dst, dst_len, fmt, ap);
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

static FILE *unwrap_file(FILE *f) {
    if (f == shim_stdin_ptr || f == (FILE *)&shim_bionic_sF[0]) return stdin;
    if (f == shim_stdout_ptr || f == (FILE *)&shim_bionic_sF[1]) return stdout;
    if (f == shim_stderr_ptr || f == (FILE *)&shim_bionic_sF[2]) return stderr;
    return f;
}

static int shim_vfprintf(FILE *f, const char *fmt, va_list ap) {
    return vfprintf(unwrap_file(f), fmt, ap);
}

static int shim_fprintf(FILE *f, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vfprintf(unwrap_file(f), fmt, ap);
    va_end(ap);
    return r;
}

static size_t shim_fread(void *ptr, size_t sz, size_t n, FILE *f) {
    return fread(ptr, sz, n, unwrap_file(f));
}

static size_t shim_fwrite(const void *ptr, size_t sz, size_t n, FILE *f) {
    return fwrite(ptr, sz, n, unwrap_file(f));
}

static int shim_fflush(FILE *f) {
    return fflush(f ? unwrap_file(f) : NULL);
}

static int shim_fputs(const char *s, FILE *f) {
    return fputs(s, unwrap_file(f));
}

static char *shim_fgets(char *s, int n, FILE *f) {
    return fgets(s, n, unwrap_file(f));
}

static int shim_fclose(FILE *f) {
    return fclose(unwrap_file(f));
}

static int shim_fseek(FILE *f, long off, int whence) {
    return fseek(unwrap_file(f), off, whence);
}

static long shim_ftell(FILE *f) {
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
    return shim_open_impl(path, bflags, mode);
}

static int shim_open_2(const char *path, int bflags) {
    return shim_open_impl(path, bflags, 0);
}

static int shim_close(int fd) {
    return bionic_compat_close(fd);
}

static ssize_t shim_read(int fd, void *buf, size_t count) {
    return (ssize_t)bionic_compat_read(fd, buf, count);
}

static ssize_t shim_write(int fd, const void *buf, size_t count) {
    return (ssize_t)bionic_compat_write(fd, buf, count);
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

    if (bionic_compat_is_ashmem_fd(fd)) {
        return bionic_ashmem_ioctl(fd, req, arg);
    }
    return ioctl(fd, (int)req, (void *)(uintptr_t)arg);
}

static int shim_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    long arg = va_arg(ap, long);
    va_end(ap);
    return fcntl(fd, cmd, arg);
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
    return ftruncate(fd, (off_t)len);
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
    return pthread_cond_timedwait(c, m, abstime);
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
    int n = vsnprintf(msg, sizeof(msg), fmt ? fmt : "", ap);
    if (g_log_sink) {
        g_log_sink(prio, tag ? tag : "Android", msg);
    } else {
        fprintf(stderr, "[A/%d/%s] %s\n", prio, tag ? tag : "Android", msg);
    }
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

static void shim_android_log_assert(const char *cond, const char *tag, const char *fmt, ...) {
    char msg[512];
    if (fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, sizeof(msg), fmt, ap);
        va_end(ap);
    } else {
        snprintf(msg, sizeof(msg), "assertion failed: %s", cond ? cond : "?");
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
    return pread(fd, buf, count, offset);
}

static ssize_t shim_pread64(int fd, void *buf, size_t count, int64_t offset) {
    return pread(fd, buf, count, (off_t)offset);
}

static ssize_t shim_pwrite(int fd, const void *buf, size_t count, off_t offset) {
    return pwrite(fd, buf, count, offset);
}

static ssize_t shim_pwrite64(int fd, const void *buf, size_t count, int64_t offset) {
    return pwrite(fd, buf, count, (off_t)offset);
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
    if (buf && buflen > 0) {
        const char *msg = strerror(errnum);
        snprintf(buf, buflen, "%s", msg ? msg : "unknown error");
        return buf;
    }
    return strerror(errnum);
}

static int shim_cxa_thread_atexit_impl(void (*func)(void *), void *arg, void *dso) {
    return shim_cxa_atexit(func, arg, dso);
}

/* Extended stdio / file / process / signal / rlimit / termios shims */
static int64_t shim_lseek64(int fd, int64_t offset, int whence) {
    return (int64_t)lseek(fd, (off_t)offset, whence);
}

static int shim_fseeko(FILE *f, off_t off, int whence) {
    return fseeko(unwrap_file(f), off, whence);
}

static off_t shim_ftello(FILE *f) {
    return ftello(unwrap_file(f));
}

static int shim_fileno(FILE *f) {
    return fileno(unwrap_file(f));
}

static int shim_ferror(FILE *f) {
    return ferror(unwrap_file(f));
}

static int shim_fputc(int c, FILE *f) {
    return fputc(c, unwrap_file(f));
}

static int shim_getc(FILE *f) {
    return fgetc(unwrap_file(f));
}

static int shim_ungetc(int c, FILE *f) {
    return ungetc(c, unwrap_file(f));
}

static int shim_putchar(int c) {
    return putchar(c);
}

static void shim_rewind(FILE *f) {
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
    int n = vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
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
    return shim_open_impl(path, bflags, mode);
}

static int shim_mkdirat(int dirfd, const char *path, mode_t mode) {
    (void)dirfd;
    return mkdir(path, mode);
}

static int shim_fallocate(int fd, int mode, off_t offset, off_t len) {
    (void)mode;
    struct stat st;
    if (fstat(fd, &st) == 0 && offset + len > st.st_size) {
        return ftruncate(fd, offset + len);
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
    return fsync(fd);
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

static int shim_socket(int domain, int type, int protocol) {
    typedef int (*fn_t)(int, int, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("socket");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(domain, type & 0xff, protocol);
}
static int shim_connect(int fd, const void *addr, uint32_t len) {
    typedef int (*fn_t)(int, const void *, uint32_t);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("connect");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, addr, len);
}
static int shim_bind(int fd, const void *addr, uint32_t len) {
    typedef int (*fn_t)(int, const void *, uint32_t);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("bind");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, addr, len);
}
static int shim_listen(int fd, int backlog) {
    typedef int (*fn_t)(int, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("listen");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, backlog);
}
static int shim_accept(int fd, void *addr, uint32_t *len) {
    typedef int (*fn_t)(int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("accept");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, addr, len);
}
static int shim_shutdown(int fd, int how) {
    typedef int (*fn_t)(int, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("shutdown");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, how);
}
static ssize_t shim_send(int fd, const void *buf, size_t len, int flags) {
    typedef ssize_t (*fn_t)(int, const void *, size_t, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("send");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, buf, len, flags);
}
static ssize_t shim_sendto(int fd, const void *buf, size_t len, int flags,
                           const void *addr, uint32_t addrlen) {
    typedef ssize_t (*fn_t)(int, const void *, size_t, int, const void *, uint32_t);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("sendto");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, buf, len, flags, addr, addrlen);
}
static ssize_t shim_sendmsg(int fd, const void *msg, int flags) {
    typedef ssize_t (*fn_t)(int, const void *, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("sendmsg");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, msg, flags);
}
static ssize_t shim_recv(int fd, void *buf, size_t len, int flags) {
    typedef ssize_t (*fn_t)(int, void *, size_t, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("recv");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, buf, len, flags);
}
static ssize_t shim_recvfrom_chk(int fd, void *buf, size_t len, size_t buf_sz, int flags,
                                 void *addr, uint32_t *addrlen) {
    if (len > buf_sz) shim_stack_chk_fail();
    typedef ssize_t (*fn_t)(int, void *, size_t, int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("recvfrom");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, buf, len, flags, addr, addrlen);
}
static ssize_t shim_recvmsg(int fd, void *msg, int flags) {
    typedef ssize_t (*fn_t)(int, void *, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("recvmsg");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, msg, flags);
}
static int shim_setsockopt(int fd, int level, int optname, const void *val, uint32_t len) {
    typedef int (*fn_t)(int, int, int, const void *, uint32_t);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("setsockopt");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, level, optname, val, len);
}
static int shim_getsockopt(int fd, int level, int optname, void *val, uint32_t *len) {
    typedef int (*fn_t)(int, int, int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("getsockopt");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, level, optname, val, len);
}
static int shim_getsockname(int fd, void *addr, uint32_t *len) {
    typedef int (*fn_t)(int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("getsockname");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, addr, len);
}
static int shim_getpeername(int fd, void *addr, uint32_t *len) {
    typedef int (*fn_t)(int, void *, uint32_t *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("getpeername");
    if (!fn) { errno = ENOSYS; return -1; }
    return fn(fd, addr, len);
}
static int shim_socketpair(int domain, int type, int protocol, int sv[2]) {
    typedef int (*fn_t)(int, int, int, int[2]);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("socketpair");
    if (!fn) return pipe(sv);
    return fn(domain, type & 0xff, protocol, sv);
}
static int shim_getaddrinfo(const char *node, const char *svc, const void *hints, void **res) {
    typedef int (*fn_t)(const char *, const char *, const void *, void **);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("getaddrinfo");
    if (!fn) return -1;
    return fn(node, svc, hints, res);
}
static int shim_android_getaddrinfofornet(const char *node, const char *svc, const void *hints,
                                          unsigned netid, unsigned mark, void **res) {
    (void)netid; (void)mark;
    return shim_getaddrinfo(node, svc, hints, res);
}
static void shim_freeaddrinfo(void *res) {
    typedef void (*fn_t)(void *);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("freeaddrinfo");
    if (fn && res) fn(res);
}
static const char *shim_gai_strerror(int err) {
    typedef const char *(*fn_t)(int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("gai_strerror");
    return fn ? fn(err) : "getaddrinfo error";
}
static int shim_getnameinfo(const void *sa, uint32_t salen, char *host, size_t hostlen,
                            char *serv, size_t servlen, int flags) {
    typedef int (*fn_t)(const void *, uint32_t, char *, size_t, char *, size_t, int);
    fn_t fn = (fn_t)(uintptr_t)resolve_host_sock_sym("getnameinfo");
    if (!fn) return -1;
    return fn(sa, salen, host, hostlen, serv, servlen, flags);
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
    return fn ? fn(af, src, dst) : -1;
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

#define SHIM_FN(fn) ((void *)(uintptr_t)(fn))
#define SHIM_DATA(sym) ((void *)(&(sym)))

#else /* Host x86_64 symbol-coverage registry only */

static int g_host_dummy = 0;
#define SHIM_FN(fn) ((void *)&g_host_dummy)
#define SHIM_DATA(sym) ((void *)&g_host_dummy)

#endif /* BIONIC_REAL_SHIMS */

static const bionic_shim_entry_t g_shims[] = {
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
    { "strerror", SHIM_FN(strerror) },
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
    { "snprintf", SHIM_FN(snprintf) },
    { "vsnprintf", SHIM_FN(vsnprintf) },
    { "sprintf", SHIM_FN(sprintf) },
    { "vsprintf", SHIM_FN(vsprintf) },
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
    { "poll", SHIM_FN(poll) },
    { "lseek", SHIM_FN(lseek) },
    { "ftruncate", SHIM_FN(ftruncate) },
    { "ftruncate64", SHIM_FN(shim_ftruncate64) },
    { "stat", SHIM_FN(bionic_stat_path) },
    { "stat64", SHIM_FN(bionic_stat_path) },
    { "lstat", SHIM_FN(bionic_lstat_path) },
    { "lstat64", SHIM_FN(bionic_lstat_path) },
    { "fstat", SHIM_FN(bionic_fstat_fd) },
    { "fstat64", SHIM_FN(bionic_fstat_fd) },
    { "unlink", SHIM_FN(unlink) },
    { "access", SHIM_FN(access) },
    { "mkdir", SHIM_FN(mkdir) },
    { "rmdir", SHIM_FN(rmdir) },
    { "rename", SHIM_FN(rename) },
    { "getcwd", SHIM_FN(getcwd) },
    { "chdir", SHIM_FN(chdir) },
    { "stdin", SHIM_DATA(shim_stdin_ptr) },
    { "stdout", SHIM_DATA(shim_stdout_ptr) },
    { "stderr", SHIM_DATA(shim_stderr_ptr) },
    { "fopen", SHIM_FN(fopen) },
    { "fclose", SHIM_FN(shim_fclose) },
    { "fread", SHIM_FN(shim_fread) },
    { "fwrite", SHIM_FN(shim_fwrite) },
    { "fseek", SHIM_FN(shim_fseek) },
    { "ftell", SHIM_FN(shim_ftell) },
    { "fflush", SHIM_FN(shim_fflush) },
    { "fgets", SHIM_FN(shim_fgets) },
    { "fputs", SHIM_FN(shim_fputs) },
    { "fprintf", SHIM_FN(shim_fprintf) },
    { "vfprintf", SHIM_FN(shim_vfprintf) },
    { "printf", SHIM_FN(printf) },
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

    /* Android logging (liblog) */
    { "__android_log_print", SHIM_FN(shim_android_log_print) },
    { "__android_log_vprint", SHIM_FN(shim_android_log_vprint) },
    { "__android_log_write", SHIM_FN(shim_android_log_write) },
    { "__android_log_assert", SHIM_FN(shim_android_log_assert) },
    { "__android_log_buf_print", SHIM_FN(shim_android_log_buf_print) },
    { "__android_log_buf_write", SHIM_FN(shim_android_log_buf_write) },
    { "__android_log_btwrite", SHIM_FN(shim_android_log_btwrite) },
    { "__android_log_error_write", SHIM_FN(shim_android_log_error_write) },
    { "__android_log_is_loggable", SHIM_FN(shim_android_log_is_loggable) },

    /* Dynamic linker (libdl) & Android linker extensions */
    { "dlopen", SHIM_FN(shim_dlopen) },
    { "dlsym", SHIM_FN(shim_dlsym) },
    { "dlclose", SHIM_FN(shim_dlclose) },
    { "dlerror", SHIM_FN(shim_dlerror) },
    { "dladdr", SHIM_FN(bionic_dladdr) },
    { "dl_iterate_phdr", SHIM_FN(bionic_dl_iterate_phdr) },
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
    { "sigprocmask", SHIM_FN(bionic_sigprocmask) },
    { "sigwait", SHIM_FN(bionic_sigwait) },
    { "__libc_current_sigrtmin", SHIM_FN(shim_libc_current_sigrtmin) },
    { "__libc_current_sigrtmax", SHIM_FN(shim_libc_current_sigrtmax) },
    { "kill", SHIM_FN(kill) },
    { "tgkill", SHIM_FN(shim_tgkill) },
    { "strsignal", SHIM_FN(shim_strsignal) },
    { "alarm", SHIM_FN(alarm) },

    /* Directories, File I/O, FS, Process, Termios */
    { "opendir", SHIM_FN(bionic_opendir) },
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
    { "fputc", SHIM_FN(shim_fputc) },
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
    { "fsync", SHIM_FN(fsync) },
    { "sync", SHIM_FN(sync) },
    { "flock", SHIM_FN(shim_flock) },
    { "fallocate", SHIM_FN(shim_fallocate) },
    { "posix_fallocate64", SHIM_FN(shim_posix_fallocate64) },
    { "fstatat", SHIM_FN(bionic_fstatat_path) },
    { "openat", SHIM_FN(shim_openat) },
    { "mkdirat", SHIM_FN(shim_mkdirat) },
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
    { "waitpid", SHIM_FN(waitpid) },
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

    /* Extended Math, Time, Stdlib & Syslog */
    { "acos", SHIM_FN(acos) },
    { "asin", SHIM_FN(asin) },
    { "atan", SHIM_FN(atan) },
    { "cbrt", SHIM_FN(cbrt) },
    { "cosh", SHIM_FN(cosh) },
    { "expm1", SHIM_FN(expm1) },
    { "fmod", SHIM_FN(fmod) },
    { "fmodf", SHIM_FN(fmodf) },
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
