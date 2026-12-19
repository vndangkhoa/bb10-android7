#ifndef QNX_COMPAT_LINUX_RTNETLINK_H
#define QNX_COMPAT_LINUX_RTNETLINK_H

#include <stdint.h>

#ifndef AF_NETLINK
#define AF_NETLINK 16
#endif

#ifndef NETLINK_ROUTE
#define NETLINK_ROUTE 0
#endif

#ifndef RT_SCOPE_UNIVERSE
#define RT_SCOPE_UNIVERSE 0
#define RT_SCOPE_SITE     200
#define RT_SCOPE_LINK     253
#define RT_SCOPE_HOST     254
#define RT_SCOPE_NOWHERE  255
#endif

#ifndef RTMGRP_LINK
#define RTMGRP_LINK        0x1
#define RTMGRP_NOTIFY      0x2
#define RTMGRP_NEIGH       0x4
#define RTMGRP_TC          0x8
#define RTMGRP_IPV4_IFADDR 0x10
#define RTMGRP_IPV4_MROUTE 0x20
#define RTMGRP_IPV4_ROUTE  0x40
#define RTMGRP_IPV4_RULE   0x80
#define RTMGRP_IPV6_IFADDR 0x100
#define RTMGRP_IPV6_MROUTE 0x200
#define RTMGRP_IPV6_ROUTE  0x400
#define RTMGRP_IPV6_IFINFO 0x800
#define RTMGRP_IPV6_PREFIX 0x20000
#endif

struct sockaddr_nl {
    uint16_t nl_family;
    unsigned short nl_pad;
    uint32_t nl_pid;
    uint32_t nl_groups;
};

#endif
