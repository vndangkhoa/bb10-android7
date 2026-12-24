#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE
#endif

#include "bionic_loader.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

/* ============================================================================
 * 1. Emulated Linux epoll (poll()-backed, thread-safe table)
 * ============================================================================ */

#define MAX_EPOLL_INSTANCES 32
#define MAX_EPOLL_WATCHES   128
#define EPOLL_VFD_BASE      0x40000

typedef struct {
    int in_use;
    int fd;
    uint32_t events;
    bionic_epoll_data_t data;
    int armed;
} epoll_watch_t;

typedef struct {
    int in_use;
    int epfd;
    int real_fd; /* 1 if backed by a real /dev/null fd, 0 if virtual fd */
    epoll_watch_t watches[MAX_EPOLL_WATCHES];
} epoll_instance_t;

static epoll_instance_t g_epoll_table[MAX_EPOLL_INSTANCES];
static pthread_mutex_t g_epoll_lock = PTHREAD_MUTEX_INITIALIZER;

static epoll_instance_t *find_epoll_locked(int epfd) {
    for (size_t i = 0; i < MAX_EPOLL_INSTANCES; i++) {
        if (g_epoll_table[i].in_use && g_epoll_table[i].epfd == epfd) {
            return &g_epoll_table[i];
        }
    }
    return NULL;
}

int bionic_compat_is_epoll_fd(int fd) {
    int found = 0;
    pthread_mutex_lock(&g_epoll_lock);
    found = (find_epoll_locked(fd) != NULL);
    pthread_mutex_unlock(&g_epoll_lock);
    return found;
}

int bionic_epoll_create1(int flags) {
    if (flags & ~BIONIC_EPOLL_CLOEXEC) {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&g_epoll_lock);
    int slot = -1;
    for (int i = 0; i < MAX_EPOLL_INSTANCES; i++) {
        if (!g_epoll_table[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_epoll_lock);
        errno = EMFILE;
        return -1;
    }

    int oflags = O_RDONLY;
#ifdef O_CLOEXEC
    if (flags & BIONIC_EPOLL_CLOEXEC) oflags |= O_CLOEXEC;
#endif
    int dummy_fd = open("/dev/null", oflags);
    int real_fd = 1;
    if (dummy_fd < 0) {
        dummy_fd = EPOLL_VFD_BASE + slot;
        real_fd = 0;
    } else if (flags & BIONIC_EPOLL_CLOEXEC) {
        (void)fcntl(dummy_fd, F_SETFD, FD_CLOEXEC);
    }

    memset(&g_epoll_table[slot], 0, sizeof(g_epoll_table[slot]));
    g_epoll_table[slot].in_use = 1;
    g_epoll_table[slot].epfd = dummy_fd;
    g_epoll_table[slot].real_fd = real_fd;
    pthread_mutex_unlock(&g_epoll_lock);
    return dummy_fd;
}

int bionic_epoll_create(int size) {
    if (size <= 0) {
        errno = EINVAL;
        return -1;
    }
    return bionic_epoll_create1(0);
}

int bionic_epoll_ctl(int epfd, int op, int fd, bionic_epoll_event_t *event) {
    if (fd < 0 || fd == epfd) {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&g_epoll_lock);
    epoll_instance_t *inst = find_epoll_locked(epfd);
    if (!inst) {
        pthread_mutex_unlock(&g_epoll_lock);
        errno = EBADF;
        return -1;
    }

    int existing = -1;
    int free_idx = -1;
    for (int i = 0; i < MAX_EPOLL_WATCHES; i++) {
        if (inst->watches[i].in_use) {
            if (inst->watches[i].fd == fd) {
                existing = i;
                break;
            }
        } else if (free_idx < 0) {
            free_idx = i;
        }
    }

    int rc = 0;
    switch (op) {
    case BIONIC_EPOLL_CTL_ADD:
        if (!event) {
            errno = EFAULT;
            rc = -1;
        } else if (existing >= 0) {
            errno = EEXIST;
            rc = -1;
        } else if (free_idx < 0) {
            errno = ENOMEM;
            rc = -1;
        } else {
            inst->watches[free_idx].in_use = 1;
            inst->watches[free_idx].fd = fd;
            inst->watches[free_idx].events = event->events;
            inst->watches[free_idx].data = event->data;
            inst->watches[free_idx].armed = 1;
        }
        break;

    case BIONIC_EPOLL_CTL_MOD:
        if (!event) {
            errno = EFAULT;
            rc = -1;
        } else if (existing < 0) {
            errno = ENOENT;
            rc = -1;
        } else {
            inst->watches[existing].events = event->events;
            inst->watches[existing].data = event->data;
            inst->watches[existing].armed = 1;
        }
        break;

    case BIONIC_EPOLL_CTL_DEL:
        if (existing < 0) {
            errno = ENOENT;
            rc = -1;
        } else {
            inst->watches[existing].in_use = 0;
            inst->watches[existing].fd = -1;
            inst->watches[existing].armed = 0;
        }
        break;

    default:
        errno = EINVAL;
        rc = -1;
        break;
    }

    pthread_mutex_unlock(&g_epoll_lock);
    return rc;
}

static short epoll_to_poll_events(uint32_t ev) {
    short p = 0;
    if (ev & BIONIC_EPOLLIN) p |= POLLIN;
    if (ev & BIONIC_EPOLLPRI) p |= POLLPRI;
    if (ev & BIONIC_EPOLLOUT) p |= POLLOUT;
#ifdef POLLRDHUP
    if (ev & BIONIC_EPOLLRDHUP) p |= POLLRDHUP;
#endif
    return p;
}

static uint32_t poll_to_epoll_events(short rev) {
    uint32_t ev = 0;
    if (rev & POLLIN) ev |= BIONIC_EPOLLIN;
    if (rev & POLLPRI) ev |= BIONIC_EPOLLPRI;
    if (rev & POLLOUT) ev |= BIONIC_EPOLLOUT;
    if (rev & POLLERR) ev |= BIONIC_EPOLLERR;
    if (rev & POLLHUP) ev |= BIONIC_EPOLLHUP;
    if (rev & POLLNVAL) ev |= BIONIC_EPOLLERR;
#ifdef POLLRDHUP
    if (rev & POLLRDHUP) ev |= BIONIC_EPOLLRDHUP;
#endif
    return ev;
}

int bionic_epoll_wait(int epfd, bionic_epoll_event_t *events, int maxevents, int timeout_ms) {
    if (!events || maxevents <= 0) {
        errno = EINVAL;
        return -1;
    }

    struct pollfd pfds[MAX_EPOLL_WATCHES];
    epoll_watch_t snap[MAX_EPOLL_WATCHES];
    size_t nfds = 0;

    pthread_mutex_lock(&g_epoll_lock);
    epoll_instance_t *inst = find_epoll_locked(epfd);
    if (!inst) {
        pthread_mutex_unlock(&g_epoll_lock);
        errno = EBADF;
        return -1;
    }
    for (size_t i = 0; i < MAX_EPOLL_WATCHES; i++) {
        if (inst->watches[i].in_use && inst->watches[i].armed) {
            pfds[nfds].fd = inst->watches[i].fd;
            pfds[nfds].events = epoll_to_poll_events(inst->watches[i].events);
            pfds[nfds].revents = 0;
            snap[nfds] = inst->watches[i];
            nfds++;
        }
    }
    pthread_mutex_unlock(&g_epoll_lock);

    if (nfds == 0) {
        if (timeout_ms > 0) {
            struct timespec ts;
            ts.tv_sec = timeout_ms / 1000;
            ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
            (void)nanosleep(&ts, NULL);
        }
        return 0;
    }

    int ready = poll(pfds, (nfds_t)nfds, timeout_ms);
    if (ready <= 0) {
        return ready;
    }

    int out_count = 0;
    int triggered_oneshot[MAX_EPOLL_WATCHES];
    size_t oneshot_count = 0;

    for (size_t i = 0; i < nfds && out_count < maxevents; i++) {
        if (pfds[i].revents == 0) continue;
        uint32_t rev = poll_to_epoll_events(pfds[i].revents);
        uint32_t mask = snap[i].events | BIONIC_EPOLLERR | BIONIC_EPOLLHUP;
        rev &= mask;
        if (rev == 0) continue;

        events[out_count].events = rev;
        events[out_count].data = snap[i].data;
        out_count++;

        if (snap[i].events & BIONIC_EPOLLONESHOT) {
            triggered_oneshot[oneshot_count++] = snap[i].fd;
        }
    }

    if (oneshot_count > 0) {
        pthread_mutex_lock(&g_epoll_lock);
        epoll_instance_t *inst2 = find_epoll_locked(epfd);
        if (inst2) {
            for (size_t k = 0; k < oneshot_count; k++) {
                for (size_t i = 0; i < MAX_EPOLL_WATCHES; i++) {
                    if (inst2->watches[i].in_use &&
                        inst2->watches[i].fd == triggered_oneshot[k]) {
                        inst2->watches[i].armed = 0;
                        break;
                    }
                }
            }
        }
        pthread_mutex_unlock(&g_epoll_lock);
    }

    return out_count;
}

int bionic_epoll_pwait(int epfd, bionic_epoll_event_t *events, int maxevents,
                       int timeout_ms, const void *sigmask) {
    (void)sigmask;
    return bionic_epoll_wait(epfd, events, maxevents, timeout_ms);
}

static int close_epoll_fd(int epfd) {
    pthread_mutex_lock(&g_epoll_lock);
    epoll_instance_t *inst = find_epoll_locked(epfd);
    if (!inst) {
        pthread_mutex_unlock(&g_epoll_lock);
        return -1;
    }
    int real_fd = inst->real_fd;
    inst->in_use = 0;
    inst->epfd = -1;
    pthread_mutex_unlock(&g_epoll_lock);

    if (real_fd) {
        return close(epfd);
    }
    return 0;
}

/* ============================================================================
 * 2. Emulated Linux eventfd (non-blocking pipe-backed, poll/epoll compatible)
 * ============================================================================ */

#define MAX_EVENTFDS 64

typedef struct {
    int in_use;
    int read_fd;
    int write_fd;
    uint64_t counter;
    int flags;
} eventfd_entry_t;

static eventfd_entry_t g_eventfds[MAX_EVENTFDS];
static pthread_mutex_t g_eventfd_lock = PTHREAD_MUTEX_INITIALIZER;

static eventfd_entry_t *find_eventfd_locked(int fd) {
    for (size_t i = 0; i < MAX_EVENTFDS; i++) {
        if (g_eventfds[i].in_use && g_eventfds[i].read_fd == fd) {
            return &g_eventfds[i];
        }
    }
    return NULL;
}

int bionic_compat_is_eventfd(int fd) {
    int found = 0;
    pthread_mutex_lock(&g_eventfd_lock);
    found = (find_eventfd_locked(fd) != NULL);
    pthread_mutex_unlock(&g_eventfd_lock);
    return found;
}

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
}

int bionic_eventfd(unsigned int initval, int flags) {
    if (flags & ~(BIONIC_EFD_SEMAPHORE | BIONIC_EFD_NONBLOCK | BIONIC_EFD_CLOEXEC)) {
        errno = EINVAL;
        return -1;
    }

    int p[2];
    if (pipe(p) != 0) {
        return -1;
    }
    set_nonblock(p[0]);
    set_nonblock(p[1]);
    if (flags & BIONIC_EFD_CLOEXEC) {
        (void)fcntl(p[0], F_SETFD, FD_CLOEXEC);
        (void)fcntl(p[1], F_SETFD, FD_CLOEXEC);
    }

    pthread_mutex_lock(&g_eventfd_lock);
    int slot = -1;
    for (int i = 0; i < MAX_EVENTFDS; i++) {
        if (!g_eventfds[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_eventfd_lock);
        close(p[0]);
        close(p[1]);
        errno = EMFILE;
        return -1;
    }

    g_eventfds[slot].in_use = 1;
    g_eventfds[slot].read_fd = p[0];
    g_eventfds[slot].write_fd = p[1];
    g_eventfds[slot].counter = (uint64_t)initval;
    g_eventfds[slot].flags = flags;

    if (initval > 0) {
        uint8_t sig = 1;
        ssize_t nw = write(p[1], &sig, 1);
        (void)nw;
    }
    pthread_mutex_unlock(&g_eventfd_lock);
    return p[0];
}

int bionic_eventfd_write(int fd, uint64_t value) {
    if (value == UINT64_MAX) {
        errno = EINVAL;
        return -1;
    }

    pthread_mutex_lock(&g_eventfd_lock);
    eventfd_entry_t *e = find_eventfd_locked(fd);
    if (!e) {
        pthread_mutex_unlock(&g_eventfd_lock);
        errno = EBADF;
        return -1;
    }

    if (value == 0) {
        pthread_mutex_unlock(&g_eventfd_lock);
        return 0;
    }

    if ((UINT64_MAX - 1ULL) - e->counter < value) {
        pthread_mutex_unlock(&g_eventfd_lock);
        errno = EAGAIN;
        return -1;
    }

    uint64_t prev = e->counter;
    e->counter += value;
    if (prev == 0 && e->counter > 0) {
        uint8_t sig = 1;
        ssize_t nw = write(e->write_fd, &sig, 1);
        (void)nw;
    }

    pthread_mutex_unlock(&g_eventfd_lock);
    return 0;
}

int bionic_eventfd_read(int fd, uint64_t *value) {
    if (!value) {
        errno = EFAULT;
        return -1;
    }

    for (;;) {
        pthread_mutex_lock(&g_eventfd_lock);
        eventfd_entry_t *e = find_eventfd_locked(fd);
        if (!e) {
            pthread_mutex_unlock(&g_eventfd_lock);
            errno = EBADF;
            return -1;
        }

        if (e->counter > 0) {
            if (e->flags & BIONIC_EFD_SEMAPHORE) {
                *value = 1;
                e->counter -= 1;
            } else {
                *value = e->counter;
                e->counter = 0;
            }
            if (e->counter == 0) {
                uint8_t drain[32];
                while (read(e->read_fd, drain, sizeof(drain)) > 0) {
                    /* drain pipe signal bytes */
                }
            }
            pthread_mutex_unlock(&g_eventfd_lock);
            return 0;
        }

        if (e->flags & BIONIC_EFD_NONBLOCK) {
            pthread_mutex_unlock(&g_eventfd_lock);
            errno = EAGAIN;
            return -1;
        }

        int rfd = e->read_fd;
        pthread_mutex_unlock(&g_eventfd_lock);

        struct pollfd pfd;
        pfd.fd = rfd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
    }
}

static int close_eventfd(int fd) {
    pthread_mutex_lock(&g_eventfd_lock);
    eventfd_entry_t *e = find_eventfd_locked(fd);
    if (!e) {
        pthread_mutex_unlock(&g_eventfd_lock);
        return -1;
    }
    int rfd = e->read_fd;
    int wfd = e->write_fd;
    e->in_use = 0;
    e->read_fd = -1;
    e->write_fd = -1;
    e->counter = 0;
    pthread_mutex_unlock(&g_eventfd_lock);

    close(wfd);
    return close(rfd);
}

/* ============================================================================
 * 3. Emulated Android ashmem (unlinked temp file or anonymous mmap backed)
 * ============================================================================ */

#define MAX_ASHMEM_REGIONS 64
#define ASHMEM_VFD_BASE    0x50000

typedef struct {
    int in_use;
    int fd;
    int file_backed;
    char name[BIONIC_ASHMEM_NAME_LEN];
    size_t size;
    int prot_mask; /* Linux/Bionic PROT_* bitmask: 1=R, 2=W, 4=X */
    int pinned;
    void *anon_buf;
    size_t anon_len;
} ashmem_region_t;

static ashmem_region_t g_ashmem[MAX_ASHMEM_REGIONS];
static pthread_mutex_t g_ashmem_lock = PTHREAD_MUTEX_INITIALIZER;

static ashmem_region_t *find_ashmem_locked(int fd) {
    for (size_t i = 0; i < MAX_ASHMEM_REGIONS; i++) {
        if (g_ashmem[i].in_use && g_ashmem[i].fd == fd) {
            return &g_ashmem[i];
        }
    }
    return NULL;
}

int bionic_compat_is_ashmem_fd(int fd) {
    int found = 0;
    pthread_mutex_lock(&g_ashmem_lock);
    found = (find_ashmem_locked(fd) != NULL);
    pthread_mutex_unlock(&g_ashmem_lock);
    return found;
}

static int create_unlinked_temp_fd(void) {
    const char *dirs[3];
    dirs[0] = getenv("TMPDIR");
    dirs[1] = "/tmp";
    dirs[2] = ".";

    for (size_t i = 0; i < 3; i++) {
        if (!dirs[i] || !dirs[i][0]) continue;
        char tmpl[256];
        int n = snprintf(tmpl, sizeof(tmpl), "%s/.bb10_ashmem_XXXXXX", dirs[i]);
        if (n <= 0 || (size_t)n >= sizeof(tmpl)) continue;
        int fd = mkstemp(tmpl);
        if (fd >= 0) {
            (void)unlink(tmpl);
            return fd;
        }
    }
    return -1;
}

static int bionic_prot_to_host(int bprot) {
    int hprot = PROT_NONE;
    if (bprot & 1) hprot |= PROT_READ;
    if (bprot & 2) hprot |= PROT_WRITE;
    if (bprot & 4) hprot |= PROT_EXEC;
    return hprot;
}

int bionic_ashmem_create_region(const char *name, size_t size) {
    pthread_mutex_lock(&g_ashmem_lock);
    int slot = -1;
    for (int i = 0; i < MAX_ASHMEM_REGIONS; i++) {
        if (!g_ashmem[i].in_use) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_ashmem_lock);
        errno = EMFILE;
        return -1;
    }

    int fd = create_unlinked_temp_fd();
    int file_backed = 1;
    if (fd >= 0) {
        if (size > 0 && ftruncate(fd, (off_t)size) != 0) {
            close(fd);
            fd = -1;
        }
    }
    if (fd < 0) {
        file_backed = 0;
        fd = ASHMEM_VFD_BASE + slot;
    }

    memset(&g_ashmem[slot], 0, sizeof(g_ashmem[slot]));
    g_ashmem[slot].in_use = 1;
    g_ashmem[slot].fd = fd;
    g_ashmem[slot].file_backed = file_backed;
    snprintf(g_ashmem[slot].name, sizeof(g_ashmem[slot].name), "%s",
             (name && name[0]) ? name : "dev/ashmem");
    g_ashmem[slot].size = size;
    g_ashmem[slot].prot_mask = 7; /* PROT_READ | PROT_WRITE | PROT_EXEC */
    g_ashmem[slot].pinned = 1;

    pthread_mutex_unlock(&g_ashmem_lock);
    return fd;
}

int bionic_ashmem_open_dev(void) {
    return bionic_ashmem_create_region("dev/ashmem", 0);
}

int bionic_ashmem_set_prot(int fd, int prot) {
    pthread_mutex_lock(&g_ashmem_lock);
    ashmem_region_t *r = find_ashmem_locked(fd);
    if (!r) {
        pthread_mutex_unlock(&g_ashmem_lock);
        errno = EBADF;
        return -1;
    }
    /* Android ashmem only allows restricting protections (or setting subset of current mask) */
    if ((prot & ~r->prot_mask) != 0) {
        pthread_mutex_unlock(&g_ashmem_lock);
        errno = EINVAL;
        return -1;
    }
    r->prot_mask = prot;
    pthread_mutex_unlock(&g_ashmem_lock);
    return 0;
}

int bionic_ashmem_get_size(int fd) {
    pthread_mutex_lock(&g_ashmem_lock);
    ashmem_region_t *r = find_ashmem_locked(fd);
    if (!r) {
        pthread_mutex_unlock(&g_ashmem_lock);
        errno = EBADF;
        return -1;
    }
    int sz = (int)r->size;
    pthread_mutex_unlock(&g_ashmem_lock);
    return sz;
}

int bionic_ashmem_ioctl(int fd, unsigned long req, unsigned long arg) {
    pthread_mutex_lock(&g_ashmem_lock);
    ashmem_region_t *r = find_ashmem_locked(fd);
    if (!r) {
        pthread_mutex_unlock(&g_ashmem_lock);
        errno = EBADF;
        return -1;
    }

    int rc = 0;
    /* Mask to low 32 bits for 32-bit/64-bit ioctl request code compatibility */
    uint32_t cmd = (uint32_t)(req & 0xffffffffUL);
    uint8_t nr = (uint8_t)(cmd & 0xffU);
    uint8_t type = (uint8_t)((cmd >> 8) & 0xffU);

    if (type != 0x77U) {
        pthread_mutex_unlock(&g_ashmem_lock);
        errno = ENOTTY;
        return -1;
    }

    switch (nr) {
    case 1: /* ASHMEM_SET_NAME */
        if (!arg) {
            errno = EFAULT;
            rc = -1;
        } else {
            snprintf(r->name, sizeof(r->name), "%s", (const char *)(uintptr_t)arg);
        }
        break;
    case 2: /* ASHMEM_GET_NAME */
        if (!arg) {
            errno = EFAULT;
            rc = -1;
        } else {
            snprintf((char *)(uintptr_t)arg, BIONIC_ASHMEM_NAME_LEN, "%s", r->name);
        }
        break;
    case 3: /* ASHMEM_SET_SIZE */
        r->size = (size_t)arg;
        if (r->file_backed && r->size > 0) {
            if (ftruncate(r->fd, (off_t)r->size) != 0) {
                rc = -1;
            }
        }
        break;
    case 4: /* ASHMEM_GET_SIZE */
        rc = (int)r->size;
        break;
    case 5: /* ASHMEM_SET_PROT_MASK */
        if (((int)arg & ~r->prot_mask) != 0) {
            errno = EINVAL;
            rc = -1;
        } else {
            r->prot_mask = (int)arg;
        }
        break;
    case 6: /* ASHMEM_GET_PROT_MASK */
        rc = r->prot_mask;
        break;
    case 7: /* ASHMEM_PIN */
        r->pinned = 1;
        rc = 0; /* ASHMEM_NOT_PURGED */
        break;
    case 8: /* ASHMEM_UNPIN */
        r->pinned = 0;
        rc = 0;
        break;
    case 9: /* ASHMEM_GET_PIN_STATUS */
        rc = r->pinned ? 1 : 0;
        break;
    case 10: /* ASHMEM_PURGE_ALL_CACHES */
        rc = 0;
        break;
    default:
        errno = ENOTTY;
        rc = -1;
        break;
    }

    pthread_mutex_unlock(&g_ashmem_lock);
    return rc;
}

void *bionic_compat_mmap_ashmem(int fd, size_t len, int prot, int flags, long offset) {
    pthread_mutex_lock(&g_ashmem_lock);
    ashmem_region_t *r = find_ashmem_locked(fd);
    if (!r) {
        pthread_mutex_unlock(&g_ashmem_lock);
        errno = EBADF;
        return MAP_FAILED;
    }

    if ((prot & ~r->prot_mask) != 0) {
        pthread_mutex_unlock(&g_ashmem_lock);
        errno = EACCES;
        return MAP_FAILED;
    }

    if (len == 0) {
        pthread_mutex_unlock(&g_ashmem_lock);
        errno = EINVAL;
        return MAP_FAILED;
    }

    int file_backed = r->file_backed;
    int real_fd = r->fd;
    if (file_backed && r->size < (size_t)offset + len) {
        r->size = (size_t)offset + len;
        if (ftruncate(real_fd, (off_t)r->size) != 0) {
            pthread_mutex_unlock(&g_ashmem_lock);
            return MAP_FAILED;
        }
    }
    pthread_mutex_unlock(&g_ashmem_lock);

    int hprot = bionic_prot_to_host(prot);
    int hflags = 0;
    if (flags & 0x01) hflags |= MAP_SHARED;
    if (flags & 0x02) hflags |= MAP_PRIVATE;
    if (hflags == 0) hflags = MAP_SHARED;

    if (file_backed) {
        return mmap(NULL, len, hprot, hflags, real_fd, (off_t)offset);
    }

    /* Fallback anonymous mapping when no temp filesystem is writable */
#ifdef __QNXNTO__
    return mmap(NULL, len, hprot, MAP_PRIVATE | MAP_ANON, NOFD, 0);
#else
    return mmap(NULL, len, hprot, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
}

static int close_ashmem_fd(int fd) {
    pthread_mutex_lock(&g_ashmem_lock);
    ashmem_region_t *r = find_ashmem_locked(fd);
    if (!r) {
        pthread_mutex_unlock(&g_ashmem_lock);
        return -1;
    }
    int file_backed = r->file_backed;
    int real_fd = r->fd;
    void *abuf = r->anon_buf;
    size_t alen = r->anon_len;
    r->in_use = 0;
    r->fd = -1;
    r->anon_buf = NULL;
    r->anon_len = 0;
    pthread_mutex_unlock(&g_ashmem_lock);

    if (abuf && alen > 0) {
        munmap(abuf, alen);
    }
    if (file_backed) {
        return close(real_fd);
    }
    return 0;
}

/* ============================================================================
 * 4. Unified FD dispatch (close / read / write)
 * ============================================================================ */

int bionic_compat_close(int fd) {
    if (bionic_compat_is_epoll_fd(fd)) {
        return close_epoll_fd(fd);
    }
    if (bionic_compat_is_eventfd(fd)) {
        return close_eventfd(fd);
    }
    if (bionic_compat_is_ashmem_fd(fd)) {
        return close_ashmem_fd(fd);
    }
    return close(fd);
}

long bionic_compat_read(int fd, void *buf, size_t count) {
    if (bionic_compat_is_eventfd(fd)) {
        if (!buf || count < sizeof(uint64_t)) {
            errno = EINVAL;
            return -1;
        }
        uint64_t val = 0;
        if (bionic_eventfd_read(fd, &val) != 0) {
            return -1;
        }
        memcpy(buf, &val, sizeof(uint64_t));
        return (long)sizeof(uint64_t);
    }
    return (long)read(fd, buf, count);
}

long bionic_compat_write(int fd, const void *buf, size_t count) {
    if (bionic_compat_is_eventfd(fd)) {
        if (!buf || count < sizeof(uint64_t)) {
            errno = EINVAL;
            return -1;
        }
        uint64_t val = 0;
        memcpy(&val, buf, sizeof(uint64_t));
        if (bionic_eventfd_write(fd, val) != 0) {
            return -1;
        }
        return (long)sizeof(uint64_t);
    }
    return (long)write(fd, buf, count);
}

/* ============================================================================
 * 5. ABI-Safe pthread_rwlock_* Handle Table
 * ============================================================================ */

#define MAX_SHIM_RWLOCKS 512

typedef struct {
    void *key;
    pthread_rwlock_t rwlock;
    int in_use;
} rwlock_slot_t;

static rwlock_slot_t g_rwlock_slots[MAX_SHIM_RWLOCKS];
static pthread_mutex_t g_rwlock_table_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_rwlock_t *resolve_rwlock(void *key, int create_if_missing) {
    if (!key) return NULL;
    pthread_mutex_lock(&g_rwlock_table_lock);
    for (size_t i = 0; i < MAX_SHIM_RWLOCKS; i++) {
        if (g_rwlock_slots[i].in_use && g_rwlock_slots[i].key == key) {
            pthread_rwlock_t *rw = &g_rwlock_slots[i].rwlock;
            pthread_mutex_unlock(&g_rwlock_table_lock);
            return rw;
        }
    }
    if (!create_if_missing) {
        pthread_mutex_unlock(&g_rwlock_table_lock);
        return NULL;
    }
    for (size_t i = 0; i < MAX_SHIM_RWLOCKS; i++) {
        if (!g_rwlock_slots[i].in_use) {
            if (pthread_rwlock_init(&g_rwlock_slots[i].rwlock, NULL) != 0) {
                pthread_mutex_unlock(&g_rwlock_table_lock);
                return NULL;
            }
            g_rwlock_slots[i].key = key;
            g_rwlock_slots[i].in_use = 1;
            pthread_rwlock_t *rw = &g_rwlock_slots[i].rwlock;
            pthread_mutex_unlock(&g_rwlock_table_lock);
            return rw;
        }
    }
    pthread_mutex_unlock(&g_rwlock_table_lock);
    return NULL;
}

int bionic_pthread_rwlock_init(void *rwlock, const void *attr) {
    (void)attr;
    if (!rwlock) return EINVAL;
    pthread_rwlock_t *rw = resolve_rwlock(rwlock, 1);
    return rw ? 0 : ENOMEM;
}

int bionic_pthread_rwlock_destroy(void *rwlock) {
    if (!rwlock) return EINVAL;
    pthread_mutex_lock(&g_rwlock_table_lock);
    for (size_t i = 0; i < MAX_SHIM_RWLOCKS; i++) {
        if (g_rwlock_slots[i].in_use && g_rwlock_slots[i].key == rwlock) {
            int rc = pthread_rwlock_destroy(&g_rwlock_slots[i].rwlock);
            g_rwlock_slots[i].in_use = 0;
            g_rwlock_slots[i].key = NULL;
            pthread_mutex_unlock(&g_rwlock_table_lock);
            return rc;
        }
    }
    pthread_mutex_unlock(&g_rwlock_table_lock);
    return 0;
}

int bionic_pthread_rwlock_rdlock(void *rwlock) {
    pthread_rwlock_t *rw = resolve_rwlock(rwlock, 1);
    return rw ? pthread_rwlock_rdlock(rw) : EINVAL;
}

int bionic_pthread_rwlock_tryrdlock(void *rwlock) {
    pthread_rwlock_t *rw = resolve_rwlock(rwlock, 1);
    return rw ? pthread_rwlock_tryrdlock(rw) : EINVAL;
}

int bionic_pthread_rwlock_wrlock(void *rwlock) {
    pthread_rwlock_t *rw = resolve_rwlock(rwlock, 1);
    return rw ? pthread_rwlock_wrlock(rw) : EINVAL;
}

int bionic_pthread_rwlock_trywrlock(void *rwlock) {
    pthread_rwlock_t *rw = resolve_rwlock(rwlock, 1);
    if (!rw) return EINVAL;
    int rc = pthread_rwlock_trywrlock(rw);
    return (rc == EDEADLK) ? EBUSY : rc;
}

int bionic_pthread_rwlock_unlock(void *rwlock) {
    pthread_rwlock_t *rw = resolve_rwlock(rwlock, 0);
    return rw ? pthread_rwlock_unlock(rw) : EINVAL;
}

/* ============================================================================
 * 6. Basic Linux Futex (WAIT / WAKE) via Condition Variable Buckets
 * ============================================================================ */

#define FUTEX_BUCKETS 64

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    int waiters;
} futex_bucket_t;

static futex_bucket_t g_futex_buckets[FUTEX_BUCKETS];
static pthread_once_t g_futex_once = PTHREAD_ONCE_INIT;

static void init_futex_buckets(void) {
    for (size_t i = 0; i < FUTEX_BUCKETS; i++) {
        pthread_mutex_init(&g_futex_buckets[i].lock, NULL);
        pthread_cond_init(&g_futex_buckets[i].cond, NULL);
        g_futex_buckets[i].waiters = 0;
    }
}

int bionic_futex(volatile int32_t *uaddr, int op, int32_t val, const void *timeout_ts) {
    if (!uaddr) {
        errno = EFAULT;
        return -1;
    }
    pthread_once(&g_futex_once, init_futex_buckets);

    size_t idx = (((uintptr_t)uaddr) >> 2) % FUTEX_BUCKETS;
    futex_bucket_t *b = &g_futex_buckets[idx];
    int cmd = op & 0x7f; /* strip FUTEX_PRIVATE_FLAG (128) and FUTEX_CLOCK_REALTIME */

    if (cmd == BIONIC_FUTEX_WAIT) {
        pthread_mutex_lock(&b->lock);
        if (*uaddr != val) {
            pthread_mutex_unlock(&b->lock);
            errno = EAGAIN;
            return -1;
        }
        b->waiters++;
        int rc = 0;
        if (timeout_ts) {
            const struct timespec *rel = (const struct timespec *)timeout_ts;
            struct timespec abs_ts;
            clock_gettime(CLOCK_REALTIME, &abs_ts);
            abs_ts.tv_sec += rel->tv_sec;
            abs_ts.tv_nsec += rel->tv_nsec;
            if (abs_ts.tv_nsec >= 1000000000L) {
                abs_ts.tv_sec += 1;
                abs_ts.tv_nsec -= 1000000000L;
            }
            rc = pthread_cond_timedwait(&b->cond, &b->lock, &abs_ts);
        } else {
            rc = pthread_cond_wait(&b->cond, &b->lock);
        }
        b->waiters--;
        pthread_mutex_unlock(&b->lock);
        if (rc == ETIMEDOUT) {
            errno = ETIMEDOUT;
            return -1;
        }
        return 0;
    }

    if (cmd == BIONIC_FUTEX_WAKE) {
        pthread_mutex_lock(&b->lock);
        int woken = 0;
        if (val > 0 && b->waiters > 0) {
            if (val == 1) {
                pthread_cond_signal(&b->cond);
                woken = 1;
            } else {
                pthread_cond_broadcast(&b->cond);
                woken = (b->waiters < val) ? b->waiters : val;
            }
        }
        pthread_mutex_unlock(&b->lock);
        return woken;
    }

    errno = ENOSYS;
    return -1;
}

/* ============================================================================
 * 7. Bionic 32-bit struct stat / struct stat64 Translation Helpers
 * ============================================================================ */

static void translate_host_stat(const struct stat *st, bionic_stat32_t *out) {
    memset(out, 0, sizeof(*out));
    out->st_dev = (uint64_t)st->st_dev;
    out->__st_ino = (uint32_t)st->st_ino;
    out->st_mode = (uint32_t)st->st_mode;
    out->st_nlink = (uint32_t)st->st_nlink;
    out->st_uid = (uint32_t)st->st_uid;
    out->st_gid = (uint32_t)st->st_gid;
    out->st_rdev = (uint64_t)st->st_rdev;
    out->st_size = (int64_t)st->st_size;
    out->st_blksize = (uint32_t)st->st_blksize;
    out->st_blocks = (uint64_t)st->st_blocks;
    out->st_ino = (uint64_t)st->st_ino;

#if defined(__linux__)
    out->st_atim.tv_sec = (int32_t)st->st_atim.tv_sec;
    out->st_atim.tv_nsec = (int32_t)st->st_atim.tv_nsec;
    out->st_mtim.tv_sec = (int32_t)st->st_mtim.tv_sec;
    out->st_mtim.tv_nsec = (int32_t)st->st_mtim.tv_nsec;
    out->st_ctim.tv_sec = (int32_t)st->st_ctim.tv_sec;
    out->st_ctim.tv_nsec = (int32_t)st->st_ctim.tv_nsec;
#else
    out->st_atim.tv_sec = (int32_t)st->st_atime;
    out->st_atim.tv_nsec = 0;
    out->st_mtim.tv_sec = (int32_t)st->st_mtime;
    out->st_mtim.tv_nsec = 0;
    out->st_ctim.tv_sec = (int32_t)st->st_ctime;
    out->st_ctim.tv_nsec = 0;
#endif
}

int bionic_stat_path(const char *path, bionic_stat32_t *out) {
    if (!path || !out) {
        errno = EFAULT;
        return -1;
    }
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    translate_host_stat(&st, out);
    return 0;
}

int bionic_lstat_path(const char *path, bionic_stat32_t *out) {
    if (!path || !out) {
        errno = EFAULT;
        return -1;
    }
    struct stat st;
    if (lstat(path, &st) != 0) return -1;
    translate_host_stat(&st, out);
    return 0;
}

int bionic_fstat_fd(int fd, bionic_stat32_t *out) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    if (bionic_compat_is_ashmem_fd(fd)) {
        memset(out, 0, sizeof(*out));
        out->st_dev = 1U;
        out->st_ino = (uint64_t)(unsigned)fd + 1000U;
        out->__st_ino = (uint32_t)out->st_ino;
        /* AOSP 7 libcutils __ashmem_open_locked() validates S_ISCHR && st_rdev != 0 */
        out->st_mode = 0020666U; /* S_IFCHR | 0666 */
        out->st_nlink = 1U;
        out->st_rdev = 0x0a3cU; /* misc char dev (10, 60) */
        int asz = bionic_ashmem_get_size(fd);
        out->st_size = (asz > 0) ? (int64_t)asz : 0;
        out->st_blksize = 4096U;
        return 0;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    translate_host_stat(&st, out);
    return 0;
}

int bionic_fstatat_path(int dirfd, const char *path, bionic_stat32_t *out, int flags) {
    if (!path || !out) {
        errno = EFAULT;
        return -1;
    }
    (void)dirfd;
    /* Linux AT_SYMLINK_NOFOLLOW == 0x100 */
    if (flags & 0x100) {
        return bionic_lstat_path(path, out);
    }
    return bionic_stat_path(path, out);
}

/* ============================================================================
 * 8. In-Memory Android System Property Service (__system_property_*)
 * ============================================================================ */

#define MAX_SYS_PROPS     128
#define BIONIC_PROP_NAME_MAX  32
#define BIONIC_PROP_VALUE_MAX 92

typedef struct {
    int in_use;
    uint32_t serial;
    char key[128];
    char value[BIONIC_PROP_VALUE_MAX];
} bionic_prop_entry_t;

static bionic_prop_entry_t g_sys_props[MAX_SYS_PROPS];
static uint32_t g_sys_prop_area_serial = 1U;
static int g_sys_props_seeded = 0;
static pthread_mutex_t g_sys_prop_lock = PTHREAD_MUTEX_INITIALIZER;

static void set_prop_locked(const char *key, const char *value) {
    if (!key || !key[0]) return;
    const char *v = value ? value : "";
    for (size_t i = 0; i < MAX_SYS_PROPS; i++) {
        if (g_sys_props[i].in_use && strcmp(g_sys_props[i].key, key) == 0) {
            snprintf(g_sys_props[i].value, sizeof(g_sys_props[i].value), "%s", v);
            g_sys_props[i].serial += 2U;
            g_sys_prop_area_serial++;
            return;
        }
    }
    for (size_t i = 0; i < MAX_SYS_PROPS; i++) {
        if (!g_sys_props[i].in_use) {
            g_sys_props[i].in_use = 1;
            g_sys_props[i].serial = 2U;
            snprintf(g_sys_props[i].key, sizeof(g_sys_props[i].key), "%s", key);
            snprintf(g_sys_props[i].value, sizeof(g_sys_props[i].value), "%s", v);
            g_sys_prop_area_serial++;
            return;
        }
    }
}

static void seed_default_props_locked(void) {
    if (g_sys_props_seeded) return;
    g_sys_props_seeded = 1;
    set_prop_locked("ro.build.version.sdk", "25");
    set_prop_locked("ro.build.version.release", "7.1.2");
    set_prop_locked("ro.build.version.codename", "REL");
    set_prop_locked("ro.build.type", "userdebug");
    set_prop_locked("ro.build.fingerprint", "Android/aosp_bb10/bb10:7.1.2/N2G48C/1:userdebug/test-keys");
#if defined(__i386__) || defined(__X86__)
    set_prop_locked("ro.product.cpu.abi", "x86");
    set_prop_locked("ro.product.cpu.abilist", "x86");
    set_prop_locked("ro.product.cpu.abilist32", "x86");
#else
    set_prop_locked("ro.product.cpu.abi", "armeabi-v7a");
    set_prop_locked("ro.product.cpu.abilist", "armeabi-v7a,armeabi");
    set_prop_locked("ro.product.cpu.abilist32", "armeabi-v7a,armeabi");
#endif
    set_prop_locked("ro.product.cpu.abilist64", "");
    set_prop_locked("ro.product.model", "BlackBerry Passport (QNX 10.3.1)");
    set_prop_locked("ro.product.manufacturer", "BlackBerry");
    set_prop_locked("ro.debuggable", "1");
    set_prop_locked("ro.secure", "0");
    set_prop_locked("dalvik.vm.heapstartsize", "8m");
    set_prop_locked("dalvik.vm.heapgrowthlimit", "128m");
    set_prop_locked("dalvik.vm.heapsize", "256m");
    set_prop_locked("dalvik.vm.heaptargetutilization", "0.75");
    set_prop_locked("dalvik.vm.heapminfree", "512k");
    set_prop_locked("dalvik.vm.heapmaxfree", "8m");
    set_prop_locked("dalvik.vm.usejit", "false");
    set_prop_locked("dalvik.vm.isa.x86.features", "default");
    set_prop_locked("dalvik.vm.isa.arm.features", "default");
    set_prop_locked("persist.sys.timezone", "UTC");
    set_prop_locked("persist.sys.locale", "en-US");
}

int bionic_set_system_property(const char *key, const char *value) {
    if (!key || !key[0]) return -1;
    pthread_mutex_lock(&g_sys_prop_lock);
    seed_default_props_locked();
    set_prop_locked(key, value);
    pthread_mutex_unlock(&g_sys_prop_lock);
    return 0;
}

int bionic_get_system_property(const char *key, char *value, size_t value_sz) {
    if (!key || !value || value_sz == 0) return 0;
    value[0] = '\0';
    pthread_mutex_lock(&g_sys_prop_lock);
    seed_default_props_locked();
    int len = 0;
    for (size_t i = 0; i < MAX_SYS_PROPS; i++) {
        if (g_sys_props[i].in_use && strcmp(g_sys_props[i].key, key) == 0) {
            len = snprintf(value, value_sz, "%s", g_sys_props[i].value);
            if (len < 0) len = 0;
            if ((size_t)len >= value_sz) len = (int)(value_sz - 1);
            break;
        }
    }
    pthread_mutex_unlock(&g_sys_prop_lock);
    return len;
}

const void *bionic_system_property_find(const char *key) {
    if (!key || !key[0]) return NULL;
    pthread_mutex_lock(&g_sys_prop_lock);
    seed_default_props_locked();
    const void *found = NULL;
    for (size_t i = 0; i < MAX_SYS_PROPS; i++) {
        if (g_sys_props[i].in_use && strcmp(g_sys_props[i].key, key) == 0) {
            found = &g_sys_props[i];
            break;
        }
    }
    pthread_mutex_unlock(&g_sys_prop_lock);
    return found;
}

int bionic_system_property_read(const void *pi, char *name, char *value) {
    if (!pi) return 0;
    const bionic_prop_entry_t *e = (const bionic_prop_entry_t *)pi;
    pthread_mutex_lock(&g_sys_prop_lock);
    if (name) {
        size_t klen = strlen(e->key);
        if (klen >= BIONIC_PROP_NAME_MAX) klen = BIONIC_PROP_NAME_MAX - 1U;
        memcpy(name, e->key, klen);
        name[klen] = '\0';
    }
    int len = 0;
    if (value) {
        len = snprintf(value, BIONIC_PROP_VALUE_MAX, "%s", e->value);
        if (len < 0) len = 0;
    } else {
        len = (int)strlen(e->value);
    }
    pthread_mutex_unlock(&g_sys_prop_lock);
    return len;
}

int bionic_system_property_foreach(void (*cb)(const void *, void *), void *cookie) {
    if (!cb) return -1;
    pthread_mutex_lock(&g_sys_prop_lock);
    seed_default_props_locked();
    size_t count = 0;
    const bionic_prop_entry_t *ptrs[MAX_SYS_PROPS];
    for (size_t i = 0; i < MAX_SYS_PROPS; i++) {
        if (g_sys_props[i].in_use) {
            ptrs[count++] = &g_sys_props[i];
        }
    }
    pthread_mutex_unlock(&g_sys_prop_lock);
    for (size_t i = 0; i < count; i++) {
        cb(ptrs[i], cookie);
    }
    return 0;
}

uint32_t bionic_system_property_serial(const void *pi) {
    if (!pi) return 0U;
    const bionic_prop_entry_t *e = (const bionic_prop_entry_t *)pi;
    return e->serial;
}

uint32_t bionic_system_property_area_serial(void) {
    return g_sys_prop_area_serial;
}

/* ============================================================================
 * 9. Android 32-bit struct dirent / DIR* ABI Translation
 * ============================================================================ */

typedef struct {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[256];
} bionic_dirent32_t;

typedef struct {
    DIR *host_dir;
    bionic_dirent32_t cur;
    int64_t index;
    int fd; /* second open of the same dir: QNX DIR is opaque, dirfd() reads this */
} bionic_dir_wrap_t;

static void fill_bionic_dirent(const struct dirent *src, int64_t idx, bionic_dirent32_t *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->d_ino = (uint64_t)src->d_ino;
    dst->d_off = idx;
    dst->d_reclen = (uint16_t)sizeof(*dst);
#if defined(DT_UNKNOWN) && !defined(__QNXNTO__)
    dst->d_type = (uint8_t)src->d_type;
#else
    dst->d_type = 0; /* DT_UNKNOWN */
#endif
    snprintf(dst->d_name, sizeof(dst->d_name), "%s", src->d_name);
}

void *bionic_opendir(const char *path) {
    if (!path) {
        errno = EFAULT;
        return NULL;
    }
    DIR *d = opendir(path);
    if (!d) return NULL;
    bionic_dir_wrap_t *w = (bionic_dir_wrap_t *)calloc(1, sizeof(bionic_dir_wrap_t));
    if (!w) {
        closedir(d);
        errno = ENOMEM;
        return NULL;
    }
    w->host_dir = d;
    w->fd = open(path, O_RDONLY);
    return w;
}

int bionic_dirfd(void *dirp) {
    if (!dirp) {
        errno = EBADF;
        return -1;
    }
    return ((bionic_dir_wrap_t *)dirp)->fd;
}

void *bionic_readdir(void *dirp) {
    if (!dirp) {
        errno = EBADF;
        return NULL;
    }
    bionic_dir_wrap_t *w = (bionic_dir_wrap_t *)dirp;
    struct dirent *de = readdir(w->host_dir);
    if (!de) return NULL;
    w->index++;
    fill_bionic_dirent(de, w->index, &w->cur);
    return &w->cur;
}

int bionic_readdir_r(void *dirp, void *entry, void **result) {
    if (!dirp || !entry || !result) return EINVAL;
    void *cur = bionic_readdir(dirp);
    if (!cur) {
        *result = NULL;
        return 0;
    }
    memcpy(entry, cur, sizeof(bionic_dirent32_t));
    *result = entry;
    return 0;
}

int bionic_closedir(void *dirp) {
    if (!dirp) {
        errno = EBADF;
        return -1;
    }
    bionic_dir_wrap_t *w = (bionic_dir_wrap_t *)dirp;
    int rc = closedir(w->host_dir);
    if (w->fd >= 0) close(w->fd);
    free(w);
    return rc;
}

/* ============================================================================
 * 10. Android 32-bit Signal / statvfs / uname Translation
 * ============================================================================ */

typedef struct {
    void *sa_handler_or_sigaction;
    uint32_t sa_flags;
    void *sa_restorer;
    uint32_t sa_mask;
} bionic_sigaction32_t;

static int linux_sig_to_host(int lsig) {
    switch (lsig) {
    case 1:  return SIGHUP;
    case 2:  return SIGINT;
    case 3:  return SIGQUIT;
    case 4:  return SIGILL;
    case 5:  return SIGTRAP;
    case 6:  return SIGABRT;
    case 7:  return SIGBUS;
    case 8:  return SIGFPE;
    case 9:  return SIGKILL;
    case 10: return SIGUSR1;
    case 11: return SIGSEGV;
    case 12: return SIGUSR2;
    case 13: return SIGPIPE;
    case 14: return SIGALRM;
    case 15: return SIGTERM;
    case 17: return SIGCHLD;
    case 18: return SIGCONT;
    case 19: return SIGSTOP;
    case 20: return SIGTSTP;
    default: return lsig;
    }
}

int bionic_sigemptyset(void *set) {
    if (!set) {
        errno = EINVAL;
        return -1;
    }
    *(uint32_t *)set = 0U;
    return 0;
}

int bionic_sigfillset(void *set) {
    if (!set) {
        errno = EINVAL;
        return -1;
    }
    *(uint32_t *)set = 0xffffffffU;
    return 0;
}

int bionic_sigaddset(void *set, int signum) {
    if (!set || signum < 1 || signum > 32) {
        errno = EINVAL;
        return -1;
    }
    *(uint32_t *)set |= (1U << (unsigned)(signum - 1));
    return 0;
}

static bionic_sigaction32_t g_saved_bionic_sigact[64];
static pthread_mutex_t g_sigact_lock = PTHREAD_MUTEX_INITIALIZER;

int bionic_sigaction(int signum, const void *act, void *oldact) {
    if (signum < 1 || signum >= 64) {
        errno = EINVAL;
        return -1;
    }
    pthread_mutex_lock(&g_sigact_lock);
    if (oldact) {
        memcpy(oldact, &g_saved_bionic_sigact[signum], sizeof(bionic_sigaction32_t));
    }
    if (act) {
        memcpy(&g_saved_bionic_sigact[signum], act, sizeof(bionic_sigaction32_t));
    }
    pthread_mutex_unlock(&g_sigact_lock);

    /* Never override host SIGSEGV/SIGBUS/SIGILL with a Linux-ucontext handler
     * because Linux vs QNX ucontext_t layouts are incompatible. */
    if (signum == 11 /* SIGSEGV */ || signum == 7 /* SIGBUS */ || signum == 4 /* SIGILL */) {
        return 0;
    }

    int hsig = linux_sig_to_host(signum);
    if (act) {
        const bionic_sigaction32_t *ba = (const bionic_sigaction32_t *)act;
        if (ba->sa_handler_or_sigaction == (void *)SIG_IGN ||
            ba->sa_handler_or_sigaction == (void *)SIG_DFL) {
            struct sigaction sa;
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = (void (*)(int))(uintptr_t)ba->sa_handler_or_sigaction;
            sigemptyset(&sa.sa_mask);
            (void)sigaction(hsig, &sa, NULL);
        }
    }
    return 0;
}

int bionic_sigprocmask(int how, const void *set, void *oldset) {
    sigset_t hset, hold;
    sigemptyset(&hset);
    sigemptyset(&hold);
    if (set) {
        uint32_t mask = *(const uint32_t *)set;
        for (int s = 1; s <= 31; s++) {
            if (mask & (1U << (unsigned)(s - 1))) {
                sigaddset(&hset, linux_sig_to_host(s));
            }
        }
    }
    int hhow = SIG_SETMASK;
    if (how == 0) hhow = SIG_BLOCK;
    else if (how == 1) hhow = SIG_UNBLOCK;
    else if (how == 2) hhow = SIG_SETMASK;

    int rc = pthread_sigmask(hhow, set ? &hset : NULL, oldset ? &hold : NULL);
    if (rc != 0) {
        errno = rc;
        return -1;
    }
    if (oldset) {
        uint32_t out = 0;
        for (int s = 1; s <= 31; s++) {
            if (sigismember(&hold, linux_sig_to_host(s)) == 1) {
                out |= (1U << (unsigned)(s - 1));
            }
        }
        *(uint32_t *)oldset = out;
    }
    return 0;
}

int bionic_sigwait(const void *set, int *sig) {
    sigset_t hset;
    sigemptyset(&hset);
    if (set) {
        uint32_t mask = *(const uint32_t *)set;
        for (int s = 1; s <= 31; s++) {
            if (mask & (1U << (unsigned)(s - 1))) {
                sigaddset(&hset, linux_sig_to_host(s));
            }
        }
    }
    int hsig = 0;
    int rc = sigwait(&hset, &hsig);
    if (rc == 0 && sig) *sig = hsig;
    return rc;
}

typedef struct {
    uint32_t f_bsize;
    uint32_t f_frsize;
    uint32_t f_blocks;
    uint32_t f_bfree;
    uint32_t f_bavail;
    uint32_t f_files;
    uint32_t f_ffree;
    uint32_t f_favail;
    uint32_t f_fsid;
    uint32_t f_flag;
    uint32_t f_namemax;
    uint32_t __f_spare[6];
} bionic_statvfs32_t;

static void translate_statvfs(const struct statvfs *src, bionic_statvfs32_t *dst) {
    memset(dst, 0, sizeof(*dst));
    dst->f_bsize = (uint32_t)src->f_bsize;
    dst->f_frsize = (uint32_t)src->f_frsize;
    dst->f_blocks = (uint32_t)src->f_blocks;
    dst->f_bfree = (uint32_t)src->f_bfree;
    dst->f_bavail = (uint32_t)src->f_bavail;
    dst->f_files = (uint32_t)src->f_files;
    dst->f_ffree = (uint32_t)src->f_ffree;
    dst->f_favail = (uint32_t)src->f_favail;
    dst->f_fsid = (uint32_t)src->f_fsid;
    dst->f_flag = (uint32_t)src->f_flag;
    dst->f_namemax = (uint32_t)src->f_namemax;
}

int bionic_statvfs_path(const char *path, void *out) {
    if (!path || !out) {
        errno = EFAULT;
        return -1;
    }
    struct statvfs sv;
    if (statvfs(path, &sv) != 0) return -1;
    translate_statvfs(&sv, (bionic_statvfs32_t *)out);
    return 0;
}

int bionic_fstatvfs_fd(int fd, void *out) {
    if (!out) {
        errno = EFAULT;
        return -1;
    }
    struct statvfs sv;
    if (fstatvfs(fd, &sv) != 0) return -1;
    translate_statvfs(&sv, (bionic_statvfs32_t *)out);
    return 0;
}

typedef struct {
    char sysname[65];
    char nodename[65];
    char release[65];
    char version[65];
    char machine[65];
    char domainname[65];
} bionic_utsname_t;

int bionic_uname(void *uts) {
    if (!uts) {
        errno = EFAULT;
        return -1;
    }
    bionic_utsname_t *out = (bionic_utsname_t *)uts;
    memset(out, 0, sizeof(*out));
    struct utsname host;
    if (uname(&host) == 0) {
        snprintf(out->sysname, sizeof(out->sysname), "Linux");
        snprintf(out->nodename, sizeof(out->nodename), "%.64s", host.nodename);
        snprintf(out->release, sizeof(out->release), "3.10.0-bb10-qnx");
        snprintf(out->version, sizeof(out->version), "#1 SMP %.24s %.24s", host.sysname, host.release);
#if defined(__i386__) || defined(__X86__)
        snprintf(out->machine, sizeof(out->machine), "i686");
#else
        snprintf(out->machine, sizeof(out->machine), "armv7l");
#endif
        snprintf(out->domainname, sizeof(out->domainname), "(none)");
        return 0;
    }
    snprintf(out->sysname, sizeof(out->sysname), "Linux");
    snprintf(out->nodename, sizeof(out->nodename), "bb10");
    snprintf(out->release, sizeof(out->release), "3.10.0");
    snprintf(out->version, sizeof(out->version), "#1");
    snprintf(out->machine, sizeof(out->machine), "i686");
    return 0;
}
