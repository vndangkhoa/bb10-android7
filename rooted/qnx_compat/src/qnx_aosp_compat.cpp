#include "qnx_aosp_compat.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/binder.h>
#include <linux/futex.h>
#include <process.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/netmgr.h>
#include <sys/neutrino.h>
#include <sys/syscall.h>
#include <sys/system_properties.h>
#include <unistd.h>

static_assert(sizeof(struct binder_write_read) == 24, "32-bit binder_write_read must be 24 bytes");
static_assert(sizeof(struct flat_binder_object) == 16, "32-bit flat_binder_object must be 16 bytes");
static_assert(sizeof(struct binder_transaction_data) == 40, "32-bit binder_transaction_data must be 40 bytes");
static_assert(sizeof(struct binder_version) == 4, "32-bit binder_version must be 4 bytes");
static_assert(BINDER_VERSION == 0xC0046209UL, "BINDER_VERSION ioctl must match BB10 0xC0046209");

extern "C" int tgkill(int tgid, int tid, int sig) {
    return SignalKill(ND_LOCAL_NODE, (pid_t)tgid, tid, sig, SI_USER, 0);
}

extern "C" int epoll_create1(int flags) {
    int fd = epoll_create(1);
    if (fd >= 0 && (flags & EPOLL_CLOEXEC)) {
        int cur = fcntl(fd, F_GETFD, 0);
        if (cur >= 0) {
            fcntl(fd, F_SETFD, cur | FD_CLOEXEC);
        }
    }
    return fd;
}

extern "C" long qnx_aosp_syscall(long number, ...) {
    va_list ap;
    va_start(ap, number);
    long ret = -1;
    switch (number) {
        case SYS_gettid: {
            ret = (long)gettid();
            break;
        }
        case SYS_futex: {
            volatile int *uaddr = va_arg(ap, volatile int *);
            int op = va_arg(ap, int);
            int val = va_arg(ap, int);
            const struct timespec *timeout = va_arg(ap, const struct timespec *);
            volatile int *uaddr2 = va_arg(ap, volatile int *);
            int val3 = va_arg(ap, int);
            ret = (long)futex(uaddr, op, val, timeout, uaddr2, val3);
            break;
        }
        case SYS_tgkill: {
            int tgid = va_arg(ap, int);
            int tid = va_arg(ap, int);
            int sig = va_arg(ap, int);
            ret = (long)tgkill(tgid, tid, sig);
            break;
        }
        default: {
            errno = ENOSYS;
            ret = -1;
            break;
        }
    }
    va_end(ap);
    return ret;
}

extern "C" int __system_property_foreach(
    void (*propfn)(const prop_info *pi, void *cookie),
    void *cookie) {
    if (!propfn) {
        return -1;
    }
    for (unsigned n = 0;; ++n) {
        const prop_info *pi = __system_property_find_nth(n);
        if (!pi) {
            break;
        }
        propfn(pi, cookie);
    }
    return 0;
}

extern "C" unsigned int __system_property_serial(const prop_info *pi) {
    if (!pi) {
        return 0;
    }
    return *reinterpret_cast<const volatile uint32_t *>(pi);
}

extern "C" unsigned int __system_property_area_serial(void) {
    return 1;
}

extern "C" void *memrchr(const void *s, int c, size_t n) {
    const unsigned char *p = (const unsigned char *)s + n;
    while (n > 0) {
        --p;
        --n;
        if (*p == (unsigned char)c) {
            return (void *)p;
        }
    }
    return NULL;
}

extern "C" ssize_t getdelim(char **lineptr, size_t *n, int delim, FILE *stream) {
    if (!lineptr || !n || !stream) {
        errno = EINVAL;
        return -1;
    }
    if (!*lineptr || *n == 0) {
        *n = 128;
        *lineptr = (char *)malloc(*n);
        if (!*lineptr) {
            errno = ENOMEM;
            return -1;
        }
    }
    size_t pos = 0;
    int ch;
    while ((ch = fgetc(stream)) != EOF) {
        if (pos + 2 > *n) {
            size_t new_sz = (*n) * 2;
            char *nb = (char *)realloc(*lineptr, new_sz);
            if (!nb) {
                errno = ENOMEM;
                return -1;
            }
            *lineptr = nb;
            *n = new_sz;
        }
        (*lineptr)[pos++] = (char)ch;
        if (ch == delim) {
            break;
        }
    }
    if (pos == 0) {
        return -1;
    }
    (*lineptr)[pos] = '\0';
    return (ssize_t)pos;
}

extern "C" ssize_t getline(char **lineptr, size_t *n, FILE *stream) {
    return getdelim(lineptr, n, '\n', stream);
}

extern "C" int vasprintf(char **strp, const char *fmt, va_list ap) {
    if (!strp || !fmt) {
        return -1;
    }
    va_list ap2;
    va_copy(ap2, ap);
    int len = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (len < 0) {
        *strp = NULL;
        return -1;
    }
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) {
        *strp = NULL;
        return -1;
    }
    int rc = vsnprintf(buf, (size_t)len + 1, fmt, ap);
    if (rc < 0) {
        free(buf);
        *strp = NULL;
        return -1;
    }
    *strp = buf;
    return rc;
}

extern "C" int asprintf(char **strp, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = vasprintf(strp, fmt, ap);
    va_end(ap);
    return rc;
}

extern "C" int dprintf(int fd, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *buf = NULL;
    int len = vasprintf(&buf, fmt, ap);
    va_end(ap);
    if (len < 0 || !buf) {
        return -1;
    }
    int total = 0;
    while (total < len) {
        ssize_t w = write(fd, buf + total, (size_t)(len - total));
        if (w < 0) {
            if (errno == EINTR) continue;
            free(buf);
            return -1;
        }
        total += (int)w;
    }
    free(buf);
    return total;
}

extern "C" const char *getprogname(void) {
    extern char *__progname;
    return __progname ? __progname : "aosp7";
}

extern "C" int sigaltstack(const stack_t *ss, stack_t *oss) {
    static stack_t s_cur_stack = {nullptr, SS_DISABLE, 0};
    if (oss) {
        *oss = s_cur_stack;
    }
    if (ss) {
        s_cur_stack = *ss;
    }
    return 0;
}

extern "C" void android_memset16(uint16_t *dst, uint16_t value, size_t size) {
    size_t count = size >> 1;
    for (size_t i = 0; i < count; ++i) {
        dst[i] = value;
    }
}

extern "C" void android_memset32(uint32_t *dst, uint32_t value, size_t size) {
    size_t count = size >> 2;
    for (size_t i = 0; i < count; ++i) {
        dst[i] = value;
    }
}

extern "C" uint64_t __aeabi_llsl(uint64_t value, uint32_t shift) {
    uint32_t lo = (uint32_t)value;
    uint32_t hi = (uint32_t)(value >> 32);
    shift &= 63u;
    if (shift == 0) {
        return value;
    }
    if (shift >= 32) {
        hi = lo << (shift - 32);
        lo = 0;
    } else {
        hi = (hi << shift) | (lo >> (32 - shift));
        lo = lo << shift;
    }
    return ((uint64_t)hi << 32) | lo;
}

extern "C" void *qnx_binder_mmap(int fd, size_t size) {
    struct {
        char reserved[256];
        uint32_t offset;
        uint32_t vm_size;
    } req;
    memset(&req, 0, sizeof(req));
    req.vm_size = (uint32_t)size;
    intptr_t rc = (intptr_t)ioctl_binder(fd, (int)BINDER_QNX_MMAP, &req);
    if (rc == -1) {
        return MAP_FAILED;
    }
    return (void *)rc;
}

extern "C" int qnx_madvise(void *addr, size_t len, int advice) {
    if (advice == MADV_DONTNEED && addr != nullptr && len > 0) {
        uintptr_t start = reinterpret_cast<uintptr_t>(addr);
        uintptr_t end = start + len;
        if (end < start) {
            errno = EINVAL;
            return -1;
        }
        const uintptr_t page_mask = 4096u - 1u;
        uintptr_t pstart = (start + page_mask) & ~page_mask;
        uintptr_t pend = end & ~page_mask;
        if (pstart > start) {
            uintptr_t head_end = (pstart < end) ? pstart : end;
            memset(reinterpret_cast<void *>(start), 0, head_end - start);
        }
        if (pend > pstart) {
            void *p = mmap(reinterpret_cast<void *>(pstart), pend - pstart,
                           PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
            if (p == MAP_FAILED) {
                memset(reinterpret_cast<void *>(pstart), 0, pend - pstart);
            }
        }
        if (pend < end && pend >= pstart) {
            memset(reinterpret_cast<void *>(pend), 0, end - pend);
        }
        return 0;
    }
    int rc = posix_madvise(addr, len, advice);
    if (rc == ENOSYS || rc == EINVAL) {
        return 0;
    }
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    return 0;
}

extern "C" ssize_t sendfile(int out_fd, int in_fd, off_t *offset, size_t count) {
    char buf[8192];
    ssize_t total = 0;
    off_t cur = offset ? *offset : 0;
    while ((size_t)total < count) {
        size_t want = count - (size_t)total;
        if (want > sizeof(buf)) want = sizeof(buf);
        ssize_t n = offset ? pread(in_fd, buf, want, cur) : read(in_fd, buf, want);
        if (n < 0) {
            return total > 0 ? total : -1;
        }
        if (n == 0) {
            break;
        }
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
            if (w < 0) {
                return (total + off) > 0 ? (total + off) : -1;
            }
            off += w;
        }
        cur += n;
        total += n;
    }
    if (offset) {
        *offset = cur;
    }
    return total;
}

extern "C" ssize_t sendfile64(int out_fd, int in_fd, off64_t *offset, size_t count) {
    char buf[8192];
    ssize_t total = 0;
    off64_t cur = offset ? *offset : 0;
    while ((size_t)total < count) {
        size_t want = count - (size_t)total;
        if (want > sizeof(buf)) want = sizeof(buf);
        ssize_t n = offset ? pread64(in_fd, buf, want, cur) : read(in_fd, buf, want);
        if (n < 0) {
            return total > 0 ? total : -1;
        }
        if (n == 0) {
            break;
        }
        ssize_t off = 0;
        while (off < n) {
            ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
            if (w < 0) {
                return (total + off) > 0 ? (total + off) : -1;
            }
            off += w;
        }
        cur += n;
        total += n;
    }
    if (offset) {
        *offset = cur;
    }
    return total;
}

extern "C" ssize_t getxattr(const char *, const char *, void *, size_t) {
    errno = ENOTSUP;
    return -1;
}

extern "C" int setxattr(const char *, const char *, const void *, size_t, int) {
    errno = ENOTSUP;
    return -1;
}

extern "C" ssize_t listxattr(const char *, char *, size_t) {
    errno = ENOTSUP;
    return -1;
}

extern "C" int removexattr(const char *, const char *) {
    errno = ENOTSUP;
    return -1;
}

extern "C" char *nl_langinfo(int item) {
    if (item == 14 /* CODESET */) {
        return const_cast<char *>("UTF-8");
    }
    return const_cast<char *>("");
}

extern "C" int mincore(void *, size_t, unsigned char *) {
    errno = ENOSYS;
    return -1;
}

extern "C" int pipe2(int pipefd[2], int flags) {
    if (pipe(pipefd) != 0) {
        return -1;
    }
    if (flags & O_CLOEXEC) {
        for (int i = 0; i < 2; ++i) {
            int cur = fcntl(pipefd[i], F_GETFD, 0);
            if (cur >= 0) {
                fcntl(pipefd[i], F_SETFD, cur | FD_CLOEXEC);
            }
        }
    }
    if (flags & O_NONBLOCK) {
        for (int i = 0; i < 2; ++i) {
            int cur = fcntl(pipefd[i], F_GETFL, 0);
            if (cur >= 0) {
                fcntl(pipefd[i], F_SETFL, cur | O_NONBLOCK);
            }
        }
    }
    return 0;
}
