#ifndef QNX_COMPAT_SYS_SENDFILE_H
#define QNX_COMPAT_SYS_SENDFILE_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif
ssize_t sendfile(int out_fd, int in_fd, off_t *offset, size_t count);
ssize_t sendfile64(int out_fd, int in_fd, off64_t *offset, size_t count);
#ifdef __cplusplus
}
#endif

#endif
