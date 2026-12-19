#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "bionic_loader.h"

static uint32_t rd_u32(const uint8_t *p, size_t off) {
    uint32_t v;
    memcpy(&v, p + off, 4);
    return v;
}

static void *rd_ptr(const uint8_t *p, size_t off) {
    void *v;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static void wr_u32(uint8_t *p, size_t off, uint32_t v) {
    memcpy(p + off, &v, 4);
}

int main(void) {
    uint8_t hints[32];
    memset(hints, 0, sizeof(hints));
    wr_u32(hints, 0, 0x400); /* AI_ADDRCONFIG (must not cause EAI_BADFLAGS) */
    wr_u32(hints, 4, 0);     /* AF_UNSPEC */
    wr_u32(hints, 8, 1);     /* SOCK_STREAM */

    void *res = NULL;
    int rc = bionic_getaddrinfo_linux("graph.facebook.com", "443", hints, &res);
    printf("getaddrinfo rc=%d res=%p\n", rc, res);
    if (rc != 0 || !res) {
        printf("PROBE_FAIL getaddrinfo rc=%d\n", rc);
        return 1;
    }

    void *v4_addr = NULL;
    uint32_t v4_len = 0;
    for (uint8_t *cur = (uint8_t *)res; cur != NULL; cur = (uint8_t *)rd_ptr(cur, 28)) {
        uint32_t fam = rd_u32(cur, 4);
        uint32_t alen = rd_u32(cur, 16);
        void *canon = rd_ptr(cur, 20);
        void *addr = rd_ptr(cur, 24);
        (void)canon;
        if (!addr) {
            printf("PROBE_FAIL addr==NULL at offset 24\n");
            bionic_freeaddrinfo_linux(res);
            return 1;
        }
        const uint8_t *ab = (const uint8_t *)addr;
        uint16_t sa_fam = (uint16_t)(ab[0] | (ab[1] << 8));
        uint16_t port = (uint16_t)((ab[2] << 8) | ab[3]);
        printf("  node fam=%u alen=%u addr=%p sa_fam=%u port=%u\n",
               fam, alen, addr, sa_fam, port);
        if ((fam != 2 && fam != 10) || sa_fam != fam || port != 443) {
            printf("PROBE_FAIL layout/family/port mismatch\n");
            bionic_freeaddrinfo_linux(res);
            return 1;
        }
        if (fam == 2 && !v4_addr) {
            v4_addr = addr;
            v4_len = alen;
        }
    }

    if (!v4_addr) {
        printf("PROBE_FAIL no AF_INET node\n");
        bionic_freeaddrinfo_linux(res);
        return 1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        printf("PROBE_FAIL socket errno=%d\n", errno);
        bionic_freeaddrinfo_linux(res);
        return 1;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, bionic_oflags_to_host(04000, fl));

    uint8_t hb[128];
    uint32_t hl = bionic_sa_to_host(v4_addr, v4_len, hb);
    if (hl != 16 || hb[0] != 16 || hb[1] != AF_INET) {
        printf("PROBE_FAIL sa_to_host hl=%u hb0=%u hb1=%u\n", hl, hb[0], hb[1]);
        close(fd);
        bionic_freeaddrinfo_linux(res);
        return 1;
    }

    errno = 0;
    int crc = connect(fd, (const struct sockaddr *)hb, hl);
    int lin_err = bionic_errno_to_linux(errno);
    printf("connect rc=%d host_errno=%d lin_errno=%d\n", crc, errno, lin_err);
    if (crc == -1 && lin_err != 115 /* EINPROGRESS */) {
        printf("PROBE_FAIL connect lin_errno=%d\n", lin_err);
        close(fd);
        bionic_freeaddrinfo_linux(res);
        return 1;
    }

    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = bionic_poll_to_host(4 /* POLLOUT */);
    pfd.revents = 0;
    int prc = poll(&pfd, 1, 8000);
    int so_err = -1;
    socklen_t slen = sizeof(so_err);
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen);
    printf("poll rc=%d revents=0x%x so_err=%d\n", prc, (unsigned)pfd.revents, so_err);
    if (prc <= 0 || so_err != 0) {
        printf("PROBE_FAIL poll/connect failed prc=%d so_err=%d\n", prc, so_err);
        close(fd);
        bionic_freeaddrinfo_linux(res);
        return 1;
    }

    uint8_t pbuf[128];
    socklen_t plen = sizeof(pbuf);
    if (getpeername(fd, (struct sockaddr *)pbuf, &plen) == 0) {
        uint8_t lbuf[128];
        uint32_t llen = sizeof(lbuf);
        bionic_sa_to_linux(pbuf, plen, lbuf, &llen);
        uint16_t pfam = (uint16_t)(lbuf[0] | (lbuf[1] << 8));
        uint16_t pport = (uint16_t)((lbuf[2] << 8) | lbuf[3]);
        printf("getpeername lin_fam=%u lin_port=%u\n", pfam, pport);
    }

    close(fd);
    bionic_freeaddrinfo_linux(res);
    printf("PROBE_OK\n");
    return 0;
}
