#ifndef QNX_COMPAT_VALGRIND_H_
#define QNX_COMPAT_VALGRIND_H_

#ifndef RUNNING_ON_VALGRIND
#define RUNNING_ON_VALGRIND 0
#endif

#ifndef VALGRIND_DO_LEAK_CHECK
#define VALGRIND_DO_LEAK_CHECK do {} while (0)
#endif

#ifndef VALGRIND_DISCARD_TRANSLATIONS
#define VALGRIND_DISCARD_TRANSLATIONS(_qzz_addr, _qzz_len) do { (void)(_qzz_addr); (void)(_qzz_len); } while (0)
#endif

#endif
