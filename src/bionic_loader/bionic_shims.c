#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "bionic_loader.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__QNXNTO__) || (defined(__linux__) && (defined(__arm__) || defined(__i386__)))
#include <pthread.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#define BIONIC_REAL_SHIMS 1
#else
#define BIONIC_REAL_SHIMS 0
#endif

static bionic_log_sink_fn g_log_sink = NULL;

void bionic_set_log_sink(bionic_log_sink_fn sink) {
    g_log_sink = sink;
}

typedef struct {
    const char *name;
    void *addr;
} bionic_shim_entry_t;

#if BIONIC_REAL_SHIMS

/* --- Runtime / Errno / Stack Protector --- */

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

static cxa_atexit_entry_t g_atexit_list[128];
static size_t g_atexit_count = 0;
static pthread_mutex_t g_atexit_lock = PTHREAD_MUTEX_INITIALIZER;

static int shim_cxa_atexit(void (*func)(void *), void *arg, void *dso) {
    if (!func) return 0;
    pthread_mutex_lock(&g_atexit_lock);
    int rc = -1;
    if (g_atexit_count < 128) {
        g_atexit_list[g_atexit_count].func = func;
        g_atexit_list[g_atexit_count].arg = arg;
        g_atexit_list[g_atexit_count].dso = dso;
        g_atexit_count++;
        rc = 0;
    }
    pthread_mutex_unlock(&g_atexit_lock);
    return rc;
}

static int shim_register_atfork(void (*prepare)(void), void (*parent)(void),
                                void (*child)(void), void *dso) {
    (void)prepare;
    (void)parent;
    (void)child;
    (void)dso;
    /* Guest DSOs run in-process without forking QNX; accept registration cleanly. */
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

static long shim_sysconf(int name) {
    /* Android Bionic _SC_PAGESIZE=39, _SC_NPROCESSORS_CONF=96, _SC_NPROCESSORS_ONLN=97 */
    switch (name) {
    case 39: return sysconf(_SC_PAGESIZE);
    case 96: return sysconf(_SC_NPROCESSORS_CONF);
    case 97: return sysconf(_SC_NPROCESSORS_ONLN);
    default: return sysconf(name);
    }
}

static pid_t shim_gettid(void) {
    return (pid_t)(uintptr_t)pthread_self();
}

/* --- Memory & Mmap --- */

static void *shim_memalign(size_t alignment, size_t size) {
    void *ptr = NULL;
    if (alignment < sizeof(void *)) alignment = sizeof(void *);
    if (posix_memalign(&ptr, alignment, size) != 0) return NULL;
    return ptr;
}

static void *shim_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t offset) {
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

static int shim_mprotect(void *addr, size_t len, int prot) {
    int qprot = PROT_NONE;
    if (prot & 1) qprot |= PROT_READ;
    if (prot & 2) qprot |= PROT_WRITE;
    if (prot & 4) qprot |= PROT_EXEC;
    return mprotect(addr, len, qprot);
}

/* --- Fortify / String Check Helpers --- */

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

/* --- Stdio / File Descriptors --- */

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

static int shim_open(const char *path, int bflags, ...) {
    int qflags = bflags & O_ACCMODE;
    if (bflags & 0100) qflags |= O_CREAT;
    if (bflags & 0200) qflags |= O_EXCL;
    if (bflags & 01000) qflags |= O_TRUNC;
    if (bflags & 02000) qflags |= O_APPEND;
    if (bflags & 04000) qflags |= O_NONBLOCK;
    if (bflags & 02000000) qflags |= O_CLOEXEC;
    mode_t mode = 0;
    if (qflags & O_CREAT) {
        va_list ap;
        va_start(ap, bflags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
        return open(path, qflags, mode);
    }
    return open(path, qflags);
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
    (void)battr;
    if (!bm) return EINVAL;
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

static int shim_pthread_cond_signal(bionic_cond_t *bc) {
    pthread_cond_t *c = resolve_qnx_cond(bc, 1);
    return c ? pthread_cond_signal(c) : EINVAL;
}

static int shim_pthread_cond_broadcast(bionic_cond_t *bc) {
    pthread_cond_t *c = resolve_qnx_cond(bc, 1);
    return c ? pthread_cond_broadcast(c) : EINVAL;
}

static int shim_pthread_once(bionic_once_t *once_ctrl, void (*init_routine)(void)) {
    if (!once_ctrl || !init_routine) return EINVAL;
    pthread_mutex_lock(&g_sync_table_lock);
    if (*once_ctrl == 0) {
        *once_ctrl = 1;
        pthread_mutex_unlock(&g_sync_table_lock);
        init_routine();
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
    case 7: qclk = CLOCK_MONOTONIC; break;
    case 2:
    case 3: qclk = CLOCK_MONOTONIC; break;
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

static char g_dlerror_buf[256] = "";

static void *shim_dlopen(const char *filename, int flag) {
    (void)flag;
    return bionic_dlopen(filename, g_dlerror_buf, sizeof(g_dlerror_buf));
}

static void *shim_dlsym(void *handle, const char *symbol) {
    return bionic_dlsym((bionic_handle_t *)handle, symbol);
}

static int shim_dlclose(void *handle) {
    return bionic_dlclose((bionic_handle_t *)handle);
}

static const char *shim_dlerror(void) {
    return g_dlerror_buf[0] ? g_dlerror_buf : NULL;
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
    /* Bionic runtime */
    { "__errno", SHIM_FN(shim_errno) },
    { "__cxa_atexit", SHIM_FN(shim_cxa_atexit) },
    { "__cxa_finalize", SHIM_FN(shim_cxa_finalize) },
    { "__register_atfork", SHIM_FN(shim_register_atfork) },
    { "pthread_atfork", SHIM_FN(shim_pthread_atfork) },
    { "__stack_chk_fail", SHIM_FN(shim_stack_chk_fail) },
    { "__stack_chk_guard", SHIM_DATA(shim_stack_chk_guard) },
    { "abort", SHIM_FN(abort) },
    { "exit", SHIM_FN(exit) },
    { "_exit", SHIM_FN(_exit) },
    { "getenv", SHIM_FN(getenv) },
    { "sysconf", SHIM_FN(shim_sysconf) },
    { "getpid", SHIM_FN(getpid) },
    { "gettid", SHIM_FN(shim_gettid) },

    /* Memory */
    { "malloc", SHIM_FN(malloc) },
    { "calloc", SHIM_FN(calloc) },
    { "realloc", SHIM_FN(realloc) },
    { "free", SHIM_FN(free) },
    { "memalign", SHIM_FN(shim_memalign) },
    { "posix_memalign", SHIM_FN(posix_memalign) },
    { "mmap", SHIM_FN(shim_mmap) },
    { "munmap", SHIM_FN(munmap) },
    { "mprotect", SHIM_FN(shim_mprotect) },

    /* Strings & formatting */
    { "memcpy", SHIM_FN(memcpy) },
    { "memmove", SHIM_FN(memmove) },
    { "memset", SHIM_FN(memset) },
    { "memcmp", SHIM_FN(memcmp) },
    { "memchr", SHIM_FN(memchr) },
    { "strlen", SHIM_FN(strlen) },
    { "strnlen", SHIM_FN(strnlen) },
    { "strcmp", SHIM_FN(strcmp) },
    { "strncmp", SHIM_FN(strncmp) },
    { "strcpy", SHIM_FN(strcpy) },
    { "strncpy", SHIM_FN(strncpy) },
    { "strcat", SHIM_FN(strcat) },
    { "strchr", SHIM_FN(strchr) },
    { "strrchr", SHIM_FN(strrchr) },
    { "strstr", SHIM_FN(strstr) },
    { "strdup", SHIM_FN(strdup) },
    { "strtol", SHIM_FN(strtol) },
    { "strtoul", SHIM_FN(strtoul) },
    { "strtoll", SHIM_FN(strtoll) },
    { "strtod", SHIM_FN(strtod) },
    { "atoi", SHIM_FN(atoi) },
    { "snprintf", SHIM_FN(snprintf) },
    { "vsnprintf", SHIM_FN(vsnprintf) },
    { "sprintf", SHIM_FN(sprintf) },
    { "vsprintf", SHIM_FN(vsprintf) },
    { "sscanf", SHIM_FN(sscanf) },
    { "__memcpy_chk", SHIM_FN(shim_memcpy_chk) },
    { "__memmove_chk", SHIM_FN(shim_memmove_chk) },
    { "__memset_chk", SHIM_FN(shim_memset_chk) },
    { "__strcpy_chk", SHIM_FN(shim_strcpy_chk) },
    { "__strlen_chk", SHIM_FN(shim_strlen_chk) },
    { "__vsnprintf_chk", SHIM_FN(shim_vsnprintf_chk) },
    { "__snprintf_chk", SHIM_FN(shim_snprintf_chk) },

    /* File descriptors & stdio */
    { "open", SHIM_FN(shim_open) },
    { "close", SHIM_FN(close) },
    { "read", SHIM_FN(read) },
    { "write", SHIM_FN(write) },
    { "lseek", SHIM_FN(lseek) },
    { "unlink", SHIM_FN(unlink) },
    { "access", SHIM_FN(access) },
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
    { "pthread_mutex_init", SHIM_FN(shim_pthread_mutex_init) },
    { "pthread_mutex_destroy", SHIM_FN(shim_pthread_mutex_destroy) },
    { "pthread_mutex_lock", SHIM_FN(shim_pthread_mutex_lock) },
    { "pthread_mutex_trylock", SHIM_FN(shim_pthread_mutex_trylock) },
    { "pthread_mutex_unlock", SHIM_FN(shim_pthread_mutex_unlock) },
    { "pthread_cond_init", SHIM_FN(shim_pthread_cond_init) },
    { "pthread_cond_destroy", SHIM_FN(shim_pthread_cond_destroy) },
    { "pthread_cond_wait", SHIM_FN(shim_pthread_cond_wait) },
    { "pthread_cond_signal", SHIM_FN(shim_pthread_cond_signal) },
    { "pthread_cond_broadcast", SHIM_FN(shim_pthread_cond_broadcast) },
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
    size_t n = sizeof(g_shims) / sizeof(g_shims[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(g_shims[i].name, symbol) == 0) {
            return g_shims[i].addr;
        }
    }
    return NULL;
}

size_t bionic_shim_count(void) {
    return sizeof(g_shims) / sizeof(g_shims[0]);
}
