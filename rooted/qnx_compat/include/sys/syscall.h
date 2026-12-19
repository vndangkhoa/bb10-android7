#ifndef QNX_COMPAT_SYS_SYSCALL_H_
#define QNX_COMPAT_SYS_SYSCALL_H_

#include <sys/cdefs.h>
#include <unistd.h>

__BEGIN_DECLS

#ifndef SYS_gettid
#define SYS_gettid  224
#endif
#ifndef SYS_futex
#define SYS_futex   240
#endif
#ifndef SYS_tgkill
#define SYS_tgkill  268
#endif

#ifndef __NR_gettid
#define __NR_gettid SYS_gettid
#endif
#ifndef __NR_futex
#define __NR_futex  SYS_futex
#endif
#ifndef __NR_tgkill
#define __NR_tgkill SYS_tgkill
#endif

extern long qnx_aosp_syscall(long number, ...);

#ifndef syscall
#define syscall qnx_aosp_syscall
#endif

__END_DECLS

#endif
