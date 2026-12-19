#ifndef QNX_COMPAT_NETPACKET_PACKET_H
#define QNX_COMPAT_NETPACKET_PACKET_H

#include <stdint.h>

#ifndef AF_PACKET
#define AF_PACKET 17
#endif

struct sockaddr_ll {
    unsigned short sll_family;
    uint16_t sll_protocol;
    int sll_ifindex;
    unsigned short sll_hatype;
    unsigned char sll_pkttype;
    unsigned char sll_halen;
    unsigned char sll_addr[8];
};

#endif
