#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

/* ---------- errno ---------- */
typedef struct {
    int host;
    int lin;
} emap_t;

static const emap_t k_emap[] = {
#define E(h, l) { h, l },
#ifdef EDEADLK
    E(EDEADLK, 35)
#endif
#ifdef ENAMETOOLONG
    E(ENAMETOOLONG, 36)
#endif
#ifdef ENOLCK
    E(ENOLCK, 37)
#endif
#ifdef ENOSYS
    E(ENOSYS, 38)
#endif
#ifdef ENOTEMPTY
    E(ENOTEMPTY, 39)
#endif
#ifdef ELOOP
    E(ELOOP, 40)
#endif
#ifdef ENOMSG
    E(ENOMSG, 42)
#endif
#ifdef EIDRM
    E(EIDRM, 43)
#endif
#ifdef ENOSTR
    E(ENOSTR, 60)
#endif
#ifdef ENODATA
    E(ENODATA, 61)
#endif
#ifdef ETIME
    E(ETIME, 62)
#endif
#ifdef ENOSR
    E(ENOSR, 63)
#endif
#ifdef ENOLINK
    E(ENOLINK, 67)
#endif
#ifdef EPROTO
    E(EPROTO, 71)
#endif
#ifdef EMULTIHOP
    E(EMULTIHOP, 72)
#endif
#ifdef EBADMSG
    E(EBADMSG, 74)
#endif
#ifdef EOVERFLOW
    E(EOVERFLOW, 75)
#endif
#ifdef EILSEQ
    E(EILSEQ, 84)
#endif
#ifdef EUSERS
    E(EUSERS, 87)
#endif
#ifdef ENOTSOCK
    E(ENOTSOCK, 88)
#endif
#ifdef EDESTADDRREQ
    E(EDESTADDRREQ, 89)
#endif
#ifdef EMSGSIZE
    E(EMSGSIZE, 90)
#endif
#ifdef EPROTOTYPE
    E(EPROTOTYPE, 91)
#endif
#ifdef ENOPROTOOPT
    E(ENOPROTOOPT, 92)
#endif
#ifdef EPROTONOSUPPORT
    E(EPROTONOSUPPORT, 93)
#endif
#ifdef ESOCKTNOSUPPORT
    E(ESOCKTNOSUPPORT, 94)
#endif
#ifdef EOPNOTSUPP
    E(EOPNOTSUPP, 95)
#endif
#ifdef ENOTSUP
    E(ENOTSUP, 95)
#endif
#ifdef EPFNOSUPPORT
    E(EPFNOSUPPORT, 96)
#endif
#ifdef EAFNOSUPPORT
    E(EAFNOSUPPORT, 97)
#endif
#ifdef EADDRINUSE
    E(EADDRINUSE, 98)
#endif
#ifdef EADDRNOTAVAIL
    E(EADDRNOTAVAIL, 99)
#endif
#ifdef ENETDOWN
    E(ENETDOWN, 100)
#endif
#ifdef ENETUNREACH
    E(ENETUNREACH, 101)
#endif
#ifdef ENETRESET
    E(ENETRESET, 102)
#endif
#ifdef ECONNABORTED
    E(ECONNABORTED, 103)
#endif
#ifdef ECONNRESET
    E(ECONNRESET, 104)
#endif
#ifdef ENOBUFS
    E(ENOBUFS, 105)
#endif
#ifdef EISCONN
    E(EISCONN, 106)
#endif
#ifdef ENOTCONN
    E(ENOTCONN, 107)
#endif
#ifdef ESHUTDOWN
    E(ESHUTDOWN, 108)
#endif
#ifdef ETOOMANYREFS
    E(ETOOMANYREFS, 109)
#endif
#ifdef ETIMEDOUT
    E(ETIMEDOUT, 110)
#endif
#ifdef ECONNREFUSED
    E(ECONNREFUSED, 111)
#endif
#ifdef EHOSTDOWN
    E(EHOSTDOWN, 112)
#endif
#ifdef EHOSTUNREACH
    E(EHOSTUNREACH, 113)
#endif
#ifdef EALREADY
    E(EALREADY, 114)
#endif
#ifdef EINPROGRESS
    E(EINPROGRESS, 115)
#endif
#ifdef ESTALE
    E(ESTALE, 116)
#endif
#ifdef EDQUOT
    E(EDQUOT, 122)
#endif
#ifdef ECANCELED
    E(ECANCELED, 125)
#endif
#ifdef EOWNERDEAD
    E(EOWNERDEAD, 130)
#endif
#ifdef ENOTRECOVERABLE
    E(ENOTRECOVERABLE, 131)
#endif
#undef E
};

int bionic_errno_to_linux(int e) {
    if (e <= 34) return e; /* 1..34 identical on both */
    for (size_t i = 0; i < sizeof(k_emap) / sizeof(k_emap[0]); i++) {
        if (k_emap[i].host == e) return k_emap[i].lin;
    }
    return e;
}

int bionic_errno_from_linux(int e) {
    if (e <= 34) return e;
    for (size_t i = 0; i < sizeof(k_emap) / sizeof(k_emap[0]); i++) {
        if (k_emap[i].lin == e) return k_emap[i].host;
    }
    return e;
}

int *bionic_linux_errno_cell(void) {
    int e = errno;
    if (e >= 224) {
        errno = bionic_errno_to_linux(e);
    }
    return &errno;
}

/* ---------- address family / sockaddr ---------- */
int bionic_af_to_host(int af) { return af == 10 ? AF_INET6 : af; }
int bionic_af_to_linux(int af) { return af == AF_INET6 ? 10 : af; }
int bionic_host_sol_socket(void) { return SOL_SOCKET; }

uint32_t bionic_sa_to_host(const void *lin, uint32_t len, void *out) {
    if (!lin || len < 2) return 0;
    const uint8_t *l = (const uint8_t *)lin;
    uint8_t *o = (uint8_t *)out;
    int fam = l[0] | (l[1] << 8);
    uint32_t hl = len;
    if (fam == 2 /* AF_INET */ && len >= 16) hl = 16;
    else if (fam == 10 /* AF_INET6 */ && len >= 28) hl = 28;
    else if (fam == 1 /* AF_UNIX */ && len > 106) hl = 106; /* QNX sockaddr_un = 2 + 104 */
    if (hl > 128) hl = 128;
    memcpy(o, l, hl);
    o[0] = (uint8_t)hl;
    o[1] = (uint8_t)bionic_af_to_host(fam);
    return hl;
}

void bionic_sa_to_linux(const void *host, uint32_t hostlen, void *lin, uint32_t *linlen) {
    if (!host || !lin || !linlen) return;
    uint8_t tmp[128];
    if (hostlen > 128) hostlen = 128;
    memcpy(tmp, host, hostlen);
    int fam = bionic_af_to_linux(((const uint8_t *)host)[1]);
    tmp[0] = (uint8_t)(fam & 0xff);
    tmp[1] = (uint8_t)(fam >> 8);
    uint32_t cap = *linlen;
    memcpy(lin, tmp, hostlen < cap ? hostlen : cap);
    *linlen = hostlen;
}

/* ---------- msg flags ---------- */
int bionic_msgflags_to_host(int f) {
    int h = 0;
#ifdef MSG_OOB
    if (f & 1) h |= MSG_OOB;
#endif
#ifdef MSG_PEEK
    if (f & 2) h |= MSG_PEEK;
#endif
#ifdef MSG_DONTROUTE
    if (f & 4) h |= MSG_DONTROUTE;
#endif
#ifdef MSG_CTRUNC
    if (f & 8) h |= MSG_CTRUNC;
#endif
#ifdef MSG_TRUNC
    if (f & 0x20) h |= MSG_TRUNC;
#endif
#ifdef MSG_DONTWAIT
    if (f & 0x40) h |= MSG_DONTWAIT;
#endif
#ifdef MSG_EOR
    if (f & 0x80) h |= MSG_EOR;
#endif
#ifdef MSG_WAITALL
    if (f & 0x100) h |= MSG_WAITALL;
#endif
#ifdef MSG_NOSIGNAL
    if (f & 0x4000) h |= MSG_NOSIGNAL;
#endif
    return h;
}

int bionic_msgflags_to_linux(int f) {
    int l = 0;
#ifdef MSG_OOB
    if (f & MSG_OOB) l |= 1;
#endif
#ifdef MSG_PEEK
    if (f & MSG_PEEK) l |= 2;
#endif
#ifdef MSG_DONTROUTE
    if (f & MSG_DONTROUTE) l |= 4;
#endif
#ifdef MSG_CTRUNC
    if (f & MSG_CTRUNC) l |= 8;
#endif
#ifdef MSG_TRUNC
    if (f & MSG_TRUNC) l |= 0x20;
#endif
#ifdef MSG_DONTWAIT
    if (f & MSG_DONTWAIT) l |= 0x40;
#endif
#ifdef MSG_EOR
    if (f & MSG_EOR) l |= 0x80;
#endif
#ifdef MSG_WAITALL
    if (f & MSG_WAITALL) l |= 0x100;
#endif
#ifdef MSG_NOSIGNAL
    if (f & MSG_NOSIGNAL) l |= 0x4000;
#endif
    return l;
}

/* ---------- socket options ---------- */
int bionic_sockopt_to_host(int lvl, int opt, int *hlvl, int *hopt, int *errconv) {
    *errconv = 0;
    if (lvl == 1) { /* Linux SOL_SOCKET */
        *hlvl = SOL_SOCKET;
        switch (opt) {
#ifdef SO_DEBUG
        case 1: *hopt = SO_DEBUG; return 0;
#endif
#ifdef SO_REUSEADDR
        case 2: *hopt = SO_REUSEADDR; return 0;
#endif
#ifdef SO_TYPE
        case 3: *hopt = SO_TYPE; return 0;
#endif
#ifdef SO_ERROR
        case 4: *hopt = SO_ERROR; *errconv = 1; return 0;
#endif
#ifdef SO_DONTROUTE
        case 5: *hopt = SO_DONTROUTE; return 0;
#endif
#ifdef SO_BROADCAST
        case 6: *hopt = SO_BROADCAST; return 0;
#endif
#ifdef SO_SNDBUF
        case 7: *hopt = SO_SNDBUF; return 0;
#endif
#ifdef SO_RCVBUF
        case 8: *hopt = SO_RCVBUF; return 0;
#endif
#ifdef SO_KEEPALIVE
        case 9: *hopt = SO_KEEPALIVE; return 0;
#endif
#ifdef SO_OOBINLINE
        case 10: *hopt = SO_OOBINLINE; return 0;
#endif
#ifdef SO_LINGER
        case 13: *hopt = SO_LINGER; return 0;
#endif
#ifdef SO_REUSEPORT
        case 15: *hopt = SO_REUSEPORT; return 0;
#endif
#ifdef SO_RCVLOWAT
        case 18: *hopt = SO_RCVLOWAT; return 0;
#endif
#ifdef SO_SNDLOWAT
        case 19: *hopt = SO_SNDLOWAT; return 0;
#endif
#ifdef SO_RCVTIMEO
        case 20: *hopt = SO_RCVTIMEO; return 0;
#endif
#ifdef SO_SNDTIMEO
        case 21: *hopt = SO_SNDTIMEO; return 0;
#endif
        default: return 1;
        }
    }
    if (lvl == 6) { /* IPPROTO_TCP */
        *hlvl = IPPROTO_TCP;
        switch (opt) {
#ifdef TCP_NODELAY
        case 1: *hopt = TCP_NODELAY; return 0;
#endif
        default: return 1;
        }
    }
    if (lvl == 0) { /* IPPROTO_IP */
        *hlvl = IPPROTO_IP;
        switch (opt) {
#ifdef IP_TOS
        case 1: *hopt = IP_TOS; return 0;
#endif
#ifdef IP_TTL
        case 2: *hopt = IP_TTL; return 0;
#endif
        default: return 1;
        }
    }
    if (lvl == 41) { /* IPPROTO_IPV6 */
        *hlvl = IPPROTO_IPV6;
        switch (opt) {
#ifdef IPV6_V6ONLY
        case 26: *hopt = IPV6_V6ONLY; return 0;
#endif
#ifdef IPV6_UNICAST_HOPS
        case 16: *hopt = IPV6_UNICAST_HOPS; return 0;
#endif
        default: return 1;
        }
    }
    return 1;
}

/* ---------- fcntl O_* flags ---------- */
int bionic_oflags_to_host(int lf, int cur_host) {
    int hf = cur_host & ~(O_NONBLOCK | O_APPEND);
    if (lf & 04000) hf |= O_NONBLOCK;
    if (lf & 02000) hf |= O_APPEND;
    return hf;
}

int bionic_oflags_to_linux(int hf) {
    int lf = hf & 3;
    if (hf & O_NONBLOCK) lf |= 04000;
    if (hf & O_APPEND) lf |= 02000;
    return lf;
}

/* ---------- poll events ---------- */
short bionic_poll_to_host(short l) {
    short h = 0;
#ifdef POLLIN
    if (l & 1) h |= POLLIN;
#endif
#ifdef POLLPRI
    if (l & 2) h |= POLLPRI;
#endif
#ifdef POLLOUT
    if (l & 4) h |= POLLOUT;
#endif
#ifdef POLLERR
    if (l & 8) h |= POLLERR;
#endif
#ifdef POLLHUP
    if (l & 0x10) h |= POLLHUP;
#endif
#ifdef POLLNVAL
    if (l & 0x20) h |= POLLNVAL;
#endif
#ifdef POLLRDNORM
    if (l & 0x40) h |= POLLRDNORM;
#endif
#ifdef POLLRDBAND
    if (l & 0x80) h |= POLLRDBAND;
#endif
#ifdef POLLWRNORM
    if (l & 0x100) h |= POLLWRNORM;
#endif
#ifdef POLLWRBAND
    if (l & 0x200) h |= POLLWRBAND;
#endif
    return h;
}

short bionic_poll_to_linux(short h) {
    short l = 0;
#ifdef POLLIN
    if (h & POLLIN) l |= 1;
#endif
#ifdef POLLPRI
    if (h & POLLPRI) l |= 2;
#endif
#ifdef POLLOUT
    if (h & POLLOUT) l |= 4;
#endif
#ifdef POLLERR
    if (h & POLLERR) l |= 8;
#endif
#ifdef POLLHUP
    if (h & POLLHUP) l |= 0x10;
#endif
#ifdef POLLNVAL
    if (h & POLLNVAL) l |= 0x20;
#endif
#ifdef POLLRDNORM
    if (h & POLLRDNORM) l |= 0x40;
#endif
#ifdef POLLRDBAND
    if (h & POLLRDBAND) l |= 0x80;
#endif
#ifdef POLLWRNORM
    if (h & POLLWRNORM) l |= 0x100;
#endif
#ifdef POLLWRBAND
    if (h & POLLWRBAND) l |= 0x200;
#endif
    return l;
}

/* ---------- getaddrinfo / getnameinfo (Bionic uses BSD EAI values) ---------- */
int bionic_eai_to_linux(int r) {
    if (r == 0) return 0;
#ifdef EAI_ADDRFAMILY
    if (r == EAI_ADDRFAMILY) return 1;
#endif
#ifdef EAI_AGAIN
    if (r == EAI_AGAIN) return 2;
#endif
#ifdef EAI_BADFLAGS
    if (r == EAI_BADFLAGS) return 3;
#endif
#ifdef EAI_FAIL
    if (r == EAI_FAIL) return 4;
#endif
#ifdef EAI_FAMILY
    if (r == EAI_FAMILY) return 5;
#endif
#ifdef EAI_MEMORY
    if (r == EAI_MEMORY) return 6;
#endif
#ifdef EAI_NODATA
    if (r == EAI_NODATA) return 7;
#endif
#ifdef EAI_NONAME
    if (r == EAI_NONAME) return 8;
#endif
#ifdef EAI_SERVICE
    if (r == EAI_SERVICE) return 9;
#endif
#ifdef EAI_SOCKTYPE
    if (r == EAI_SOCKTYPE) return 10;
#endif
#ifdef EAI_SYSTEM
    if (r == EAI_SYSTEM) return 11;
#endif
#ifdef EAI_BADHINTS
    if (r == EAI_BADHINTS) return 12;
#endif
#ifdef EAI_PROTOCOL
    if (r == EAI_PROTOCOL) return 13;
#endif
#ifdef EAI_OVERFLOW
    if (r == EAI_OVERFLOW) return 14;
#endif
    return 4;
}

/* Bionic (BSD) struct addrinfo: ai_canonname BEFORE ai_addr (NOT glibc order). */
typedef struct lin_ai {
    int flags, family, socktype, protocol;
    uint32_t addrlen;
    char *canonname;
    void *addr;
    struct lin_ai *next;
} lin_ai_t;
typedef char lin_ai_layout_check[(offsetof(lin_ai_t, canonname) == 20 &&
                                  offsetof(lin_ai_t, addr) == 24 &&
                                  sizeof(lin_ai_t) == 32) ? 1 : -1];

int bionic_getaddrinfo_linux(const char *node, const char *svc, const void *lhints, void **lres) {
    struct addrinfo h, *hp = NULL, *res = NULL;
    if (lhints) {
        const lin_ai_t *lh = (const lin_ai_t *)lhints;
        memset(&h, 0, sizeof(h));
        int lf = lh->flags, hf = 0;
        if (lf & 0x1) hf |= AI_PASSIVE;
        if (lf & 0x2) hf |= AI_CANONNAME;
        if (lf & 0x4) hf |= AI_NUMERICHOST;
#ifdef AI_NUMERICSERV
        if (lf & 0x8) hf |= AI_NUMERICSERV;
#endif
#ifdef AI_ADDRCONFIG
        if (lf & 0x400) hf |= AI_ADDRCONFIG;
#endif
#ifdef AI_V4MAPPED
        if (lf & 0x800) hf |= AI_V4MAPPED;
#endif
#ifdef AI_ALL
        if (lf & 0x100) hf |= AI_ALL;
#endif
#ifdef AI_MASK
        hf &= AI_MASK; /* QNX rejects anything outside AI_MASK with EAI_BADFLAGS */
#endif
        h.ai_flags = hf;
        h.ai_family = bionic_af_to_host(lh->family);
        h.ai_socktype = lh->socktype;
        h.ai_protocol = lh->protocol;
        hp = &h;
    }
    int rc = getaddrinfo(node, svc, hp, &res);
    if (rc != 0) {
        if (lres) *lres = NULL;
        return bionic_eai_to_linux(rc);
    }
    lin_ai_t *head = NULL, **tail = &head;
    int alloc_failed = 0;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        size_t cl = a->ai_canonname ? strlen(a->ai_canonname) + 1 : 0;
        lin_ai_t *n = (lin_ai_t *)calloc(1, sizeof(lin_ai_t) + 128 + cl);
        if (!n) {
            alloc_failed = 1;
            break;
        }
        n->flags = 0;
        n->family = bionic_af_to_linux(a->ai_family);
        n->socktype = a->ai_socktype;
        n->protocol = a->ai_protocol;
        n->addr = (uint8_t *)(n + 1);
        uint32_t ll = 128;
        bionic_sa_to_linux(a->ai_addr, a->ai_addrlen, n->addr, &ll);
        n->addrlen = ll;
        if (cl) {
            n->canonname = (char *)n->addr + 128;
            memcpy(n->canonname, a->ai_canonname, cl);
        }
        *tail = n;
        tail = &n->next;
    }
    freeaddrinfo(res);
    if (lres) *lres = head;
    if (!head) return alloc_failed ? 6 : 8; /* Bionic EAI_MEMORY / EAI_NONAME */
    return 0;
}

void bionic_freeaddrinfo_linux(void *p) {
    lin_ai_t *n = (lin_ai_t *)p;
    while (n) {
        lin_ai_t *x = n->next;
        free(n);
        n = x;
    }
}

int bionic_ni_flags_to_host(int lf) {
    int hf = 0;
#ifdef NI_NOFQDN
    if (lf & 0x1) hf |= NI_NOFQDN;
#endif
#ifdef NI_NUMERICHOST
    if (lf & 0x2) hf |= NI_NUMERICHOST;
#endif
#ifdef NI_NAMEREQD
    if (lf & 0x4) hf |= NI_NAMEREQD;
#endif
#ifdef NI_NUMERICSERV
    if (lf & 0x8) hf |= NI_NUMERICSERV;
#endif
#ifdef NI_DGRAM
    if (lf & 0x10) hf |= NI_DGRAM;
#endif
    return hf;
}
