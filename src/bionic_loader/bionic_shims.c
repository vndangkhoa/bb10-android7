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
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#if defined(__QNXNTO__) || (defined(__linux__) && (defined(__arm__) || defined(__i386__)))
#include <poll.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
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

static void shim_stack_chk_fail(void) {
    fprintf(stderr, "[bionic_shim] stack smashing detected!\n");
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
    case 39: return sysconf(_SC_PAGESIZE);
    case 96: return sysconf(_SC_NPROCESSORS_CONF);
    case 97: return sysconf(_SC_NPROCESSORS_ONLN);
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

static FILE *unwrap_file(FILE *f) {
    if (f == shim_stdin_ptr) return stdin;
    if (f == shim_stdout_ptr) return stdout;
    if (f == shim_stderr_ptr) return stderr;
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

static int shim_pthread_create(long *thread_out, const void *battr,
                               void *(*start_fn)(void *), void *arg) {
    (void)battr;
    pthread_t qt = 0;
    int rc = pthread_create(&qt, NULL, start_fn, arg);
    if (rc == 0 && thread_out) {
        *thread_out = (long)qt;
    }
    return rc;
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

static int shim_pthread_attr_init(void *attr) { (void)attr; return 0; }
static int shim_pthread_attr_destroy(void *attr) { (void)attr; return 0; }
static int shim_pthread_attr_setdetachstate(void *attr, int state) {
    (void)attr;
    (void)state;
    return 0;
}
static int shim_pthread_attr_setstacksize(void *attr, size_t sz) {
    (void)attr;
    (void)sz;
    return 0;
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

#endif /* !BIONIC_ZLIB_SYSTEM */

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
    { "abort", SHIM_FN(abort) },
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
#endif

    /* Android logging (liblog) */
    { "__android_log_print", SHIM_FN(shim_android_log_print) },
    { "__android_log_vprint", SHIM_FN(shim_android_log_vprint) },
    { "__android_log_write", SHIM_FN(shim_android_log_write) },
    { "__android_log_assert", SHIM_FN(shim_android_log_assert) },

    /* Dynamic linker (libdl) */
    { "dlopen", SHIM_FN(shim_dlopen) },
    { "dlsym", SHIM_FN(shim_dlsym) },
    { "dlclose", SHIM_FN(shim_dlclose) },
    { "dlerror", SHIM_FN(shim_dlerror) },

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
