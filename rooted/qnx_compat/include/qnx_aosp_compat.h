#ifndef QNX_AOSP_COMPAT_H_
#define QNX_AOSP_COMPAT_H_

#ifndef __STDC_LIMIT_MACROS
#define __STDC_LIMIT_MACROS 1
#endif
#ifndef __STDC_CONSTANT_MACROS
#define __STDC_CONSTANT_MACROS 1
#endif
#ifndef __STDC_FORMAT_MACROS
#define __STDC_FORMAT_MACROS 1
#endif
#ifndef _HAS_C9X
#define _HAS_C9X 1
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <process.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/cdefs.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#ifdef __cplusplus
#include <algorithm>
#include <limits>
#include <memory>
#include <string>

using std::strnlen;

namespace std {
inline string to_string(int v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", v);
    return string(buf);
}
inline string to_string(unsigned v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%u", v);
    return string(buf);
}
inline string to_string(long v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%ld", v);
    return string(buf);
}
inline string to_string(unsigned long v) {
    char buf[32];
    snprintf(buf, sizeof(buf), "%lu", v);
    return string(buf);
}
inline string to_string(long long v) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%lld", v);
    return string(buf);
}
inline string to_string(unsigned long long v) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%llu", v);
    return string(buf);
}
inline string to_string(double v) {
    char buf[64];
    snprintf(buf, sizeof(buf), "%f", v);
    return string(buf);
}
inline string to_string(float v) {
    return to_string(static_cast<double>(v));
}
inline unsigned long stoul(const string& str, size_t* idx = 0, int base = 10) {
    const char* s = str.c_str();
    char* end = nullptr;
    unsigned long val = ::strtoul(s, &end, base);
    if (idx) {
        *idx = static_cast<size_t>(end - s);
    }
    return val;
}
inline int stoi(const string& str, size_t* idx = 0, int base = 10) {
    const char* s = str.c_str();
    char* end = nullptr;
    long val = ::strtol(s, &end, base);
    if (idx) {
        *idx = static_cast<size_t>(end - s);
    }
    return static_cast<int>(val);
}
}  // namespace std
#endif

#ifndef __cplusplus
#ifndef char16_t
typedef uint16_t char16_t;
#endif
#ifndef char32_t
typedef uint32_t char32_t;
#endif
#endif

#ifndef TEMP_FAILURE_RETRY
#define TEMP_FAILURE_RETRY(exp) ({             \
    __typeof__(exp) _rc;                       \
    do {                                       \
        _rc = (exp);                           \
    } while (_rc == -1 && errno == EINTR);     \
    _rc;                                       \
})
#endif

#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif

#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif
#ifndef PAGE_SHIFT
#define PAGE_SHIFT 12
#endif
#ifndef SIZE_T_MAX
#define SIZE_T_MAX SIZE_MAX
#endif

#ifndef DEFFILEMODE
#define DEFFILEMODE (S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH)
#endif

#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME CLOCK_MONOTONIC
#endif
#ifndef CLOCK_MONOTONIC_RAW
#define CLOCK_MONOTONIC_RAW CLOCK_MONOTONIC
#endif
#ifndef CLOCK_REALTIME_ALARM
#define CLOCK_REALTIME_ALARM CLOCK_REALTIME
#endif
#ifndef CLOCK_BOOTTIME_ALARM
#define CLOCK_BOOTTIME_ALARM CLOCK_MONOTONIC
#endif

#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0
#endif

#ifndef MADV_NORMAL
#define MADV_NORMAL     POSIX_MADV_NORMAL
#define MADV_RANDOM     POSIX_MADV_RANDOM
#define MADV_SEQUENTIAL POSIX_MADV_SEQUENTIAL
#define MADV_WILLNEED   POSIX_MADV_WILLNEED
#define MADV_DONTNEED   POSIX_MADV_DONTNEED
#define madvise         qnx_madvise
#endif

#ifndef PRIO_PROCESS
#define PRIO_PROCESS 0
#endif
#ifndef PRIO_MIN
#define PRIO_MIN -20
#endif
#ifndef PRIO_MAX
#define PRIO_MAX 20
#endif
#ifndef MS_BIND
#define MS_BIND 4096
#endif
#ifndef SA_ONSTACK
#define SA_ONSTACK 0
#endif
#ifndef SA_RESTART
#define SA_RESTART 0
#endif
#ifndef MINSIGSTKSZ
#define MINSIGSTKSZ 4096
#endif

#ifndef SCHED_NORMAL
#define SCHED_NORMAL SCHED_OTHER
#endif
#ifndef SCHED_BATCH
#define SCHED_BATCH SCHED_OTHER
#endif

#include <signal.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/ioctl.h>

#ifndef __SIGRTMAX
#ifdef SIGRTMAX
#define __SIGRTMAX SIGRTMAX
#else
#define __SIGRTMAX 56
#endif
#endif

#ifndef __SIGRTMIN
#ifdef SIGRTMIN
#define __SIGRTMIN SIGRTMIN
#else
#define __SIGRTMIN 41
#endif
#endif

#ifndef AF_PACKET
#define AF_PACKET 17
#endif
#ifndef ARPHRD_LOOPBACK
#define ARPHRD_LOOPBACK 772
#endif
#ifndef AI_ADDRCONFIG
#define AI_ADDRCONFIG 0x0020
#endif
#ifndef AI_ALL
#define AI_ALL 0x0010
#endif
#ifndef AI_V4MAPPED
#define AI_V4MAPPED 0x0040
#endif
#ifndef F_DUPFD_CLOEXEC
#define F_DUPFD_CLOEXEC 1030
#endif
#ifndef IP_RECVTOS
#define IP_RECVTOS 13
#endif
#ifndef MAP_POPULATE
#define MAP_POPULATE 0
#endif
#ifndef ST_MANDLOCK
#define ST_MANDLOCK 64
#endif
#ifndef ST_NODEV
#define ST_NODEV 4
#endif
#ifndef ST_NODIRATIME
#define ST_NODIRATIME 2048
#endif
#ifndef ST_RELATIME
#define ST_RELATIME 4096
#endif
#ifndef ST_SYNCHRONOUS
#define ST_SYNCHRONOUS 16
#endif

#ifndef IPV6_JOIN_GROUP
#define IPV6_JOIN_GROUP 12
#endif
#ifndef IPV6_LEAVE_GROUP
#define IPV6_LEAVE_GROUP 13
#endif
#ifndef IPV6_ADD_MEMBERSHIP
#define IPV6_ADD_MEMBERSHIP IPV6_JOIN_GROUP
#endif
#ifndef IPV6_DROP_MEMBERSHIP
#define IPV6_DROP_MEMBERSHIP IPV6_LEAVE_GROUP
#endif

#ifndef IP_ADD_SOURCE_MEMBERSHIP
#define IP_ADD_SOURCE_MEMBERSHIP 39
#endif
#ifndef IP_DROP_SOURCE_MEMBERSHIP
#define IP_DROP_SOURCE_MEMBERSHIP 40
#endif
#ifndef IP_BLOCK_SOURCE
#define IP_BLOCK_SOURCE 38
#endif
#ifndef IP_UNBLOCK_SOURCE
#define IP_UNBLOCK_SOURCE 37
#endif

#ifndef MCAST_JOIN_SOURCE_GROUP
#define MCAST_JOIN_SOURCE_GROUP 46
#endif
#ifndef MCAST_LEAVE_SOURCE_GROUP
#define MCAST_LEAVE_SOURCE_GROUP 47
#endif
#ifndef MCAST_BLOCK_SOURCE
#define MCAST_BLOCK_SOURCE 43
#endif
#ifndef MCAST_UNBLOCK_SOURCE
#define MCAST_UNBLOCK_SOURCE 44
#endif

#ifndef QNX_COMPAT_MCAST_STRUCTS_DEFINED
#define QNX_COMPAT_MCAST_STRUCTS_DEFINED
struct ip_mreqn {
    struct in_addr imr_multiaddr;
    struct in_addr imr_address;
    int imr_ifindex;
};

struct ip_mreq_source {
    struct in_addr imr_multiaddr;
    struct in_addr imr_interface;
    struct in_addr imr_sourceaddr;
};

struct group_req {
    uint32_t gr_interface;
    struct sockaddr_storage gr_group;
};

struct group_source_req {
    uint32_t gsr_interface;
    struct sockaddr_storage gsr_group;
    struct sockaddr_storage gsr_source;
};
#endif

#ifndef AT_FDCWD
#define AT_FDCWD -100
#endif
#ifndef AT_SYMLINK_NOFOLLOW
#define AT_SYMLINK_NOFOLLOW 0x100
#endif
#ifndef AT_REMOVEDIR
#define AT_REMOVEDIR 0x200
#endif

#ifndef SO_PEERCRED
#define SO_PEERCRED 17
struct ucred {
    pid_t pid;
    uid_t uid;
    gid_t gid;
};
#endif

__BEGIN_DECLS

extern int tgkill(int tgid, int tid, int sig);
extern void *memrchr(const void *s, int c, size_t n);
extern ssize_t getline(char **lineptr, size_t *n, FILE *stream);
extern ssize_t getdelim(char **lineptr, size_t *n, int delim, FILE *stream);
extern int vasprintf(char **strp, const char *fmt, va_list ap);
extern int asprintf(char **strp, const char *fmt, ...);
extern int dprintf(int fd, const char *fmt, ...);
extern const char *getprogname(void);
extern clockid_t android_log_clockid(void);
extern int sigaltstack(const stack_t *ss, stack_t *oss);
extern int qnx_madvise(void *addr, size_t len, int advice);
extern int mincore(void *addr, size_t length, unsigned char *vec);
extern int pipe2(int pipefd[2], int flags);

/* Implemented in BB10 /system/lib/libbionic.so */
extern int openat(int dirfd, const char *pathname, int flags, ...);
extern int fstatat(int dirfd, const char *pathname, struct stat *buf, int flags);
extern int mkdirat(int dirfd, const char *pathname, mode_t mode);
extern char *strndup(const char *s, size_t n);

static inline pid_t pthread_gettid_np(pthread_t thr) {
    return (pid_t)(uintptr_t)thr;
}

__END_DECLS

#endif
