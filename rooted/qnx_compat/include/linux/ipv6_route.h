#ifndef QNX_COMPAT_LINUX_IPV6_ROUTE_H
#define QNX_COMPAT_LINUX_IPV6_ROUTE_H

#include <net/route.h>

#ifndef RTF_NONEXTHOP
#define RTF_NONEXTHOP 0x00200000
#endif
#ifndef RTF_ADDRCONF
#define RTF_ADDRCONF 0x00040000
#endif
#ifndef RTF_PREFIX_RT
#define RTF_PREFIX_RT 0x00080000
#endif
#ifndef RTF_ANYCAST
#define RTF_ANYCAST 0x00100000
#endif
#ifndef RTF_POLICY
#define RTF_POLICY 0x04000000
#endif
#ifndef RTF_FLOW
#define RTF_FLOW 0x02000000
#endif
#ifndef RTF_EXPIRES
#define RTF_EXPIRES 0x00800000
#endif
#ifndef RTF_CACHE
#define RTF_CACHE 0x01000000
#endif

#endif
