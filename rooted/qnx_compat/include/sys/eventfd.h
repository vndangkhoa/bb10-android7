#ifndef QNX_COMPAT_SYS_EVENTFD_H_
#define QNX_COMPAT_SYS_EVENTFD_H_

#include <fcntl.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

typedef uint64_t eventfd_t;

#ifndef EFD_SEMAPHORE
#define EFD_SEMAPHORE 1
#endif

/* BB10 libbionic.so eventfd() tests QNX O_NONBLOCK (0x80) and O_CLOEXEC (0x2000). */
#ifndef EFD_NONBLOCK
#define EFD_NONBLOCK O_NONBLOCK
#endif

#ifndef EFD_CLOEXEC
#define EFD_CLOEXEC O_CLOEXEC
#endif

extern int eventfd(unsigned int initval, int flags);
extern int eventfd_read(int fd, eventfd_t *value);
extern int eventfd_write(int fd, eventfd_t value);

__END_DECLS

#endif
