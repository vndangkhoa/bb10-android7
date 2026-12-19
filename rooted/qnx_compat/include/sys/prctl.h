#ifndef QNX_COMPAT_SYS_PRCTL_H_
#define QNX_COMPAT_SYS_PRCTL_H_

#include <sys/cdefs.h>

__BEGIN_DECLS

#define PR_SET_PDEATHSIG 1
#define PR_GET_PDEATHSIG 2
#define PR_GET_DUMPABLE  3
#define PR_SET_DUMPABLE  4
#define PR_SET_NAME      15
#define PR_GET_NAME      16
#define PR_SET_PTRACER   0x59616d61

#ifndef PR_SET_VMA
#define PR_SET_VMA 0x53564d41
#define PR_SET_VMA_ANON_NAME 0
#endif

/* Implemented in BB10 /system/lib/libbionic.so */
extern int prctl(int option, ...);

__END_DECLS

#endif
