/* Additional Android 7 ARM imports used by the AOSP WebView native library.
 * Included by bionic_shims.c on QNX only. */
#include <sys/inotify.h>
#include <getopt.h>
#include <grp.h>
#include <getopt.h>
extern int getopt_long(int, char *const[], const char *, const struct option *, int *);
#include <net/if.h>
#include <signal.h>
extern int sigaltstack(const stack_t *, stack_t *);
#include <sys/statvfs.h>
#include <malloc.h>

static int web_fpclassify(double x) { return __builtin_fpclassify(2, 1, 4, 8, 16, x); }
static int web_finite(double x) { return __builtin_isfinite(x); }
static int web_finitef(float x) { return __builtin_isfinite(x); }
static int web_inf(double x) { return __builtin_isinf(x); }
static int web_inff(float x) { return __builtin_isinf(x); }
static int web_sign(double x) { return __builtin_signbit(x); }
static int web_signf(float x) { return __builtin_signbit(x); }
static int web_blank(int x) { return x == ' ' || x == '\t'; }
static int web_pagesize = 4096;
static short web_upper_data[257];
static const short *web_upper = web_upper_data;
static void __attribute__((constructor)) init_web_upper(void) {
    web_upper_data[0] = -1;
    for (int i=0; i<256; ++i)
        web_upper_data[i+1] = i >= 'a' && i <= 'z' ? i - 'a' + 'A' : i;
}
static void *web_memrchr(const void *data, int c, size_t size) {
    const unsigned char *bytes = data;
    while (size) if (bytes[--size] == (unsigned char)c) return (void *)(bytes + size);
    return NULL;
}
static void web_bcopy(const void *s, void *d, size_t n) { memmove(d, s, n); }
static FILE *web_freopen(const char *p, const char *m, FILE *stream) {
    if (as_funopen(stream)) { errno = EINVAL; return NULL; }
    return freopen(p, m, unwrap_file(stream));
}
static int web_cond_wait(bionic_cond_t *c, bionic_mutex_t *m, const struct timespec *until) {
    struct timespec now, delay;
    if (!until || until->tv_nsec < 0 || until->tv_nsec >= 1000000000) return EINVAL;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return bionic_errno_to_linux(errno);
    if (until->tv_sec < now.tv_sec || (until->tv_sec == now.tv_sec &&
            until->tv_nsec <= now.tv_nsec)) return ETIMEDOUT;
    delay.tv_sec = until->tv_sec - now.tv_sec;
    delay.tv_nsec = until->tv_nsec - now.tv_nsec;
    if (delay.tv_nsec < 0) { --delay.tv_sec; delay.tv_nsec += 1000000000; }
    return shim_pthread_cond_timedwait_relative_np(c, m, &delay);
}
static struct tm *web_time64(const int64_t *seconds, struct tm *out, int local) {
    time_t value = (time_t)*seconds;
    if ((int64_t)value != *seconds) { errno = 75; return NULL; }
    return local ? localtime_r(&value, out) : gmtime_r(&value, out);
}
static struct tm *web_gmtime(const int64_t *s, struct tm *t) { return web_time64(s, t, 0); }
static struct tm *web_localtime(const int64_t *s, struct tm *t) { return web_time64(s, t, 1); }
static int64_t web_mktime(struct tm *t) {
    time_t seconds = mktime(t);
    return seconds == (time_t)-1 ? -1 : (int64_t)seconds;
}
static int64_t web_timegm(struct tm *t) {
    time_t seconds = timegm(t);
    return seconds == (time_t)-1 ? -1 : (int64_t)seconds;
}
struct web_statfs32 {
    uint32_t type, bsize;
    uint64_t blocks, bfree, bavail, files, ffree;
    uint32_t fsid[2], namelen, frsize, flags, spare[4];
} __attribute__((packed,aligned(4)));
static int web_statfs(const char *name, struct web_statfs32 *out) {
    struct statvfs64 fs;
    if (statvfs64(name, &fs)) { shim_xlat_errno(); return -1; }
    memset(out, 0, sizeof(*out));
    out->bsize = fs.f_bsize; out->frsize = fs.f_frsize;
    out->blocks = fs.f_blocks; out->bfree = fs.f_bfree; out->bavail = fs.f_bavail;
    out->files = fs.f_files; out->ffree = fs.f_ffree; out->namelen = fs.f_namemax;
    return 0;
}
/* QNX passwd and siginfo_t layouts differ from the guest's. The Android
 * runtime has no Unix account directory or Linux child processes. */
static void *web_getpwuid(uid_t uid) { (void)uid; errno = 0; return NULL; }
static int web_waitid(int type, int id, void *info, int options) {
    (void)type; (void)id; (void)info; (void)options; errno = ECHILD; return -1;
}
static long web_pathconf(const char *p, int n) {
    switch (n) {
        case 1: return pathconf(p, _PC_LINK_MAX);
        case 4: return pathconf(p, _PC_NAME_MAX);
        case 5: return pathconf(p, _PC_PATH_MAX);
        case 6: return pathconf(p, _PC_PIPE_BUF);
        default: errno = EINVAL; return -1;
    }
}

/* The BB10 libm on the Passport lacks j0 even though the SDK declares it.
 * Use the periodic integral for small arguments and the large-x Bessel
 * expansion beyond that. Avoid subtracting pi/4 from large arguments. */
static double web_j0(double x) {
    const double pi = 3.14159265358979323846;
    x = fabs(x);
    if (!__builtin_isfinite(x)) return 1.0 / x;
    if (x < 18) {
        double sum = 1.0 + cos(x);
        for (int i = 1; i < 16; i++) sum += 2.0 * cos(x * sin(i * pi / 32));
        return sum / 32;
    }
    double p = 1.0, q = 0, term = 1.0;
    for (int i = 1; i <= 16; i++) {
        double odd = 2 * i - 1;
        term *= -odd * odd / (8.0 * i * x);
        double delta = (i & 2) ? -term : term;
        if (i & 1) q += delta;
        else p += delta;
    }
    return ((p+q)*cos(x) + (p-q)*sin(x)) / (sqrt(pi)*sqrt(x));
}

/* Return the 10-word bionic record, never the host malloc ABI. */
struct web_mallinfo32 {
    uint32_t arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost;
};
static struct web_mallinfo32 web_mallinfo(void) {
    struct mallinfo m = mallinfo();
    struct web_mallinfo32 result = {0};
    result.arena = m.arena;
    result.uordblks = m.uordblks;
    result.fordblks = m.fordblks;
    return result;
}

/* Chromium 100 also imports the POSIX getopt state. */
static char *web_optarg;
static int web_optind = 1;

static int web_daylight;
static float web_nanf(const char *s) { return nanf(s); }

/* Linux timerfd backed by a QNX POSIX timer and a readable pipe. */
typedef struct {
    int used, readfd, writefd;
    uintptr_t generation;
    timer_t timer;
} web_timer_slot;
static web_timer_slot web_timers[32];
static pthread_mutex_t web_timer_lock = PTHREAD_MUTEX_INITIALIZER;
static void web_timer_fired(union sigval value) {
    uintptr_t token = (uintptr_t)value.sival_ptr;
    unsigned index = (unsigned)(token & 31);
    pthread_mutex_lock(&web_timer_lock);
    web_timer_slot *slot = &web_timers[index];
    if (slot->used && slot->generation == (token >> 5)) {
        const uint64_t one = 1;
        (void)write(slot->writefd, &one, sizeof(one));
    }
    pthread_mutex_unlock(&web_timer_lock);
}
static int web_timerfd_create(int clock_id, int flags) {
    if (clock_id != 0 && clock_id != 1) { errno = EINVAL; return -1; }
    if (flags & ~(02000000 | 04000)) { errno = EINVAL; return -1; }
    int pipefd[2];
    if (pipe(pipefd)) return -1;
    if (flags & 02000000) {
        fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
        fcntl(pipefd[1], F_SETFD, FD_CLOEXEC);
    }
    fcntl(pipefd[1], F_SETFL, O_NONBLOCK);
    if (flags & 04000) fcntl(pipefd[0], F_SETFL, O_NONBLOCK);
    pthread_mutex_lock(&web_timer_lock);
    web_timer_slot *slot = NULL;
    for (int i = 0; i < 32; i++) if (!web_timers[i].used) {
        slot = &web_timers[i]; break;
    }
    if (!slot) {
        pthread_mutex_unlock(&web_timer_lock);
        close(pipefd[0]); close(pipefd[1]); errno = EMFILE; return -1;
    }
    slot->generation = (slot->generation + 1) & (UINTPTR_MAX >> 5);
    slot->used = 1; slot->readfd = pipefd[0]; slot->writefd = pipefd[1];
    struct sigevent ev;
    memset(&ev, 0, sizeof(ev));
    ev.sigev_notify = SIGEV_THREAD;
    ev.sigev_notify_function = web_timer_fired;
    ev.sigev_value.sival_ptr = (void *)((slot->generation << 5) | (uintptr_t)(slot - web_timers));
    int result = timer_create(clock_id == 1 ? CLOCK_MONOTONIC : CLOCK_REALTIME,
                              &ev, &slot->timer);
    if (result) {
        slot->used = 0;
        pthread_mutex_unlock(&web_timer_lock);
        close(pipefd[0]); close(pipefd[1]); return -1;
    }
    pthread_mutex_unlock(&web_timer_lock);
    return pipefd[0];
}
static int web_timerfd_settime(int fd, int flags, const struct itimerspec *value,
                               struct itimerspec *old) {
    if (!value || (flags & ~1)) { errno = EINVAL; return -1; }
    pthread_mutex_lock(&web_timer_lock);
    web_timer_slot *slot = NULL;
    for (int i = 0; i < 32; i++) if (web_timers[i].used && web_timers[i].readfd == fd) {
        slot = &web_timers[i]; break;
    }
    int result = slot ? timer_settime(slot->timer, flags, value, old) : -1;
    pthread_mutex_unlock(&web_timer_lock);
    if (!slot) errno = EBADF;
    return result;
}
static int web_timerfd_close(int fd) {
    pthread_mutex_lock(&web_timer_lock);
    for (int i = 0; i < 32; i++) if (web_timers[i].used && web_timers[i].readfd == fd) {
        web_timer_slot *slot = &web_timers[i];
        timer_delete(slot->timer);
        slot->used = 0;
        close(slot->writefd);
        break;
    }
    pthread_mutex_unlock(&web_timer_lock);
    return bionic_compat_close(fd);
}

/* Remaining Chromium 100 imports (see build/webview-new/needs). */
static void *web_mmap2(void *addr, size_t len, int prot, int flags, int fd, off_t offset) {
    return shim_mmap64(addr, len, prot, flags, fd, (int64_t)offset);
}
static int web_sched_cpucount(size_t size, const void *mask) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n <= 0) n = 4; /* Passport Snapdragon 801 */
    if (size < ((size_t)n + 7) / 8) n = (long)size * 8;
    unsigned char *m = (unsigned char *)mask;
    memset(m, 0, size);
    for (long i = 0; i < n; i++) m[i / 8] |= (unsigned char)(1u << (i % 8));
    return (int)n;
}
static int web_sched_getaffinity(int pid, size_t size, void *mask) {
    (void)pid;
    return (size > 0 && web_sched_cpucount(size, mask) > 0) ? 0 : -1;
}
static int web_sched_setaffinity(int pid, size_t size, const void *mask) {
    (void)pid; (void)size; (void)mask;
    return 0; /* shortcut: QNX affinity unenforced, Chromium only sizes its thread pool */
}
static int web_posix_fadvise(int fd, off64_t off, off64_t len, int advice) {
    (void)fd; (void)off; (void)len; (void)advice;
    return 0; /* shortcut: advisory only, upgrade if cache pressure shows */
}
static int web_dirfd(void *dirp) { return bionic_dirfd(dirp); }
