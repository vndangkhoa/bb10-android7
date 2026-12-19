#ifndef QNX_COMPAT_SYS_XATTR_H
#define QNX_COMPAT_SYS_XATTR_H

#include <sys/types.h>

#ifndef XATTR_CREATE
#define XATTR_CREATE 0x1
#endif
#ifndef XATTR_REPLACE
#define XATTR_REPLACE 0x2
#endif

#ifdef __cplusplus
extern "C" {
#endif
ssize_t getxattr(const char *path, const char *name, void *value, size_t size);
int setxattr(const char *path, const char *name, const void *value, size_t size, int flags);
ssize_t listxattr(const char *path, char *list, size_t size);
int removexattr(const char *path, const char *name);
#ifdef __cplusplus
}
#endif

#endif
