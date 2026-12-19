#ifndef QNX_COMPAT_ANDROID_SET_ABORT_MESSAGE_H_
#define QNX_COMPAT_ANDROID_SET_ABORT_MESSAGE_H_

#include <sys/cdefs.h>

__BEGIN_DECLS
static inline void android_set_abort_message(const char* /*msg*/) {}
__END_DECLS

#endif
