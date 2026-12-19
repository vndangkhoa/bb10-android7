#ifndef QNX_COMPAT_MEMCHECK_H_
#define QNX_COMPAT_MEMCHECK_H_

#include <valgrind.h>

#ifndef VALGRIND_MAKE_MEM_NOACCESS
#define VALGRIND_MAKE_MEM_NOACCESS(_qzz_addr, _qzz_len) (0)
#endif
#ifndef VALGRIND_MAKE_MEM_UNDEFINED
#define VALGRIND_MAKE_MEM_UNDEFINED(_qzz_addr, _qzz_len) (0)
#endif
#ifndef VALGRIND_MAKE_MEM_DEFINED
#define VALGRIND_MAKE_MEM_DEFINED(_qzz_addr, _qzz_len) (0)
#endif
#ifndef VALGRIND_CREATE_BLOCK
#define VALGRIND_CREATE_BLOCK(_qzz_addr, _qzz_len, _qzz_desc) (0)
#endif
#ifndef VALGRIND_DISCARD
#define VALGRIND_DISCARD(_qzz_blkindex) (0)
#endif

#endif
