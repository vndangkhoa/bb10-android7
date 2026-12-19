#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "art_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#ifdef HAVE_ZLIB
#include <zlib.h>
#endif

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/opensslv.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

static EVP_MD_CTX *art_evp_md_ctx_new(void) {
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    return EVP_MD_CTX_create();
#else
    return EVP_MD_CTX_new();
#endif
}

static void art_evp_md_ctx_free(EVP_MD_CTX *ctx) {
    if (!ctx) return;
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    EVP_MD_CTX_destroy(ctx);
#else
    EVP_MD_CTX_free(ctx);
#endif
}

#define ART_IO_MAGIC 0x41494F31U /* 'AIO1' */

typedef enum {
    ART_IO_MEM_IN = 1,
    ART_IO_MEM_OUT,
    ART_IO_FILE_IN,
    ART_IO_FILE_OUT,
    ART_IO_SOCKET,
    ART_IO_SOCK_IN,
    ART_IO_SOCK_OUT,
    ART_IO_INFLATER,
    ART_IO_DEFLATER,
    ART_IO_HTTP_CONN,
    ART_IO_ZIPFILE,
    ART_IO_JSON_READER,
    ART_IO_DIGEST
} art_io_kind_t;

typedef struct art_sock_shared {
    int refcount;
    int fd;
    SSL *ssl;
    pthread_mutex_t ssl_mu;
    int is_ssl;
    int connected;
    int closed;
    int timeout_ms;
    int trace_reads;
    int trace_writes;
    char host[256];
    int port;
    art_vm_t *vm;
} art_sock_shared_t;

typedef struct {
    uint32_t magic;
    art_io_kind_t kind;
    /* Memory stream buffer */
    uint8_t *buf;
    size_t len;
    size_t cap;
    size_t pos;
    size_t mark;
    /* File handle */
    FILE *fp;
    /* Socket handle */
    art_sock_shared_t *sock;
#ifdef HAVE_ZLIB
    z_stream zst;
    int z_init;
    int z_finished;
    int z_flushed;
    uint8_t *z_in_copy;
    size_t z_in_len;
#endif
    /* HTTP connection state */
    char http_url[1024];
    char http_method[16];
    char http_headers[2048];
    uint8_t *http_req_body;
    size_t http_req_len;
    uint8_t *http_resp_body;
    size_t http_resp_len;
    char *http_resp_headers;
    char http_resp_msg[64];
    int http_status;
    int http_executed;
    int http_timeout_ms;
    apk_archive_t *zip;
    /* JsonReader state (reuses buf/len/cap/pos) */
    uint8_t json_stack[1024];
    int json_sp;
    int json_done;
    int json_lenient;
    int json_closed;
    /* MessageDigest state (OpenSSL EVP) */
    EVP_MD_CTX *md_ctx;
    const EVP_MD *md_alg;
    char md_name[32];
} art_io_peer_t;

/* --- OpenSSL Context --- */

static SSL_CTX *art_get_ssl_ctx(void) {
    static SSL_CTX *g_ctx = NULL;
    static pthread_mutex_t g_ssl_mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&g_ssl_mu);
    if (!g_ctx) {
        (void)signal(SIGPIPE, SIG_IGN);
#if OPENSSL_VERSION_NUMBER < 0x10100000L
        SSL_library_init();
        SSL_load_error_strings();
        OpenSSL_add_all_algorithms();
        g_ctx = SSL_CTX_new(SSLv23_client_method());
#else
        g_ctx = SSL_CTX_new(TLS_client_method());
#endif
        if (g_ctx) {
            SSL_CTX_set_default_verify_paths(g_ctx);
            SSL_CTX_set_verify(g_ctx, SSL_VERIFY_NONE, NULL);
            SSL_CTX_set_mode(g_ctx, SSL_MODE_AUTO_RETRY);
        }
    }
    pthread_mutex_unlock(&g_ssl_mu);
    return g_ctx;
}

/* --- Peer Lifecycle --- */

static art_io_peer_t *io_peer_alloc(art_io_kind_t kind) {
    art_io_peer_t *p = (art_io_peer_t *)calloc(1, sizeof(art_io_peer_t));
    if (!p) return NULL;
    p->magic = ART_IO_MAGIC;
    p->kind = kind;
    return p;
}

static art_io_peer_t *io_peer_get(art_object_t *obj) {
    if (!obj || !obj->native_peer) return NULL;
    art_io_peer_t *p = (art_io_peer_t *)obj->native_peer;
    if (p->magic != ART_IO_MAGIC) return NULL;
    return p;
}

static int io_resolve_fd(art_object_t *fdo) {
    if (!fdo) return -1;
    art_value_t fdv = art_val_int(-1);
    if (art_obj_get_field(fdo, "__fd", &fdv) == 0 && fdv.v.i >= 0) return fdv.v.i;
    fdv = art_val_int(-1);
    if (art_obj_get_field(fdo, "descriptor", &fdv) == 0 && fdv.v.i >= 0) return fdv.v.i;
    art_value_t ov = art_val_obj(NULL);
    if (art_obj_get_field(fdo, "__owner", &ov) == 0 && ov.v.l) {
        art_io_peer_t *op = io_peer_get(ov.v.l);
        if (op && op->fp) return fileno(op->fp);
    }
    return -1;
}

static art_sock_shared_t *sock_shared_alloc(art_vm_t *vm) {
    art_sock_shared_t *s = (art_sock_shared_t *)calloc(1, sizeof(art_sock_shared_t));
    if (!s) return NULL;
    s->refcount = 1;
    s->fd = -1;
    s->timeout_ms = 12000;
    s->vm = vm;
    pthread_mutex_init(&s->ssl_mu, NULL);
    return s;
}

static void sock_shared_close(art_sock_shared_t *s) {
    if (!s || s->closed) return;
    s->closed = 1;
    s->connected = 0;
    int fd_snap = s->fd;
    if (fd_snap >= 0) {
        (void)shutdown(fd_snap, SHUT_RDWR);
    }
    pthread_mutex_lock(&s->ssl_mu);
    if (s->ssl) {
        SSL_shutdown(s->ssl);
        SSL_free(s->ssl);
        s->ssl = NULL;
    }
    if (s->fd >= 0) {
        if (s->vm) art_vm_unregister_fd(s->vm, s->fd);
        close(s->fd);
        s->fd = -1;
    }
    pthread_mutex_unlock(&s->ssl_mu);
}

static void sock_shared_release(art_sock_shared_t *s) {
    if (!s) return;
    s->refcount--;
    if (s->refcount <= 0) {
        sock_shared_close(s);
        pthread_mutex_destroy(&s->ssl_mu);
        free(s);
    }
}

void art_net_io_cleanup_object(art_object_t *obj) {
    art_io_peer_t *p = io_peer_get(obj);
    if (!p) return;
    obj->native_peer = NULL;
    if (p->fp) {
        fclose(p->fp);
        p->fp = NULL;
    }
    if (p->sock) {
        sock_shared_release(p->sock);
        p->sock = NULL;
    }
#ifdef HAVE_ZLIB
    if (p->z_init) {
        if (p->kind == ART_IO_INFLATER) inflateEnd(&p->zst);
        else if (p->kind == ART_IO_DEFLATER) deflateEnd(&p->zst);
        p->z_init = 0;
    }
    free(p->z_in_copy);
#endif
    free(p->buf);
    free(p->http_req_body);
    free(p->http_resp_body);
    free(p->http_resp_headers);
    if (p->zip) {
        apk_close(p->zip);
        p->zip = NULL;
    }
    if (p->md_ctx) {
        art_evp_md_ctx_free(p->md_ctx);
        p->md_ctx = NULL;
    }
    p->magic = 0;
    free(p);
}

/* --- Helpers --- */

static void ensure_parent_dirs(const char *path) {
    if (!path || !*path) return;
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(tmp, 0755);
            *p = '/';
        }
    }
}

static void mem_out_append(art_io_peer_t *p, const uint8_t *data, size_t n) {
    if (!p || !data || n == 0) return;
    if (p->len + n > p->cap) {
        size_t ncap = p->cap ? p->cap * 2 : 256;
        while (ncap < p->len + n) ncap *= 2;
        uint8_t *nb = (uint8_t *)realloc(p->buf, ncap);
        if (!nb) return;
        p->buf = nb;
        p->cap = ncap;
    }
    memcpy(p->buf + p->len, data, n);
    p->len += n;
}

static void apply_socket_timeouts(int fd, int timeout_ms) {
    if (fd < 0) return;
    struct timeval tv;
    int ms = (timeout_ms > 0) ? timeout_ms : 12000;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

static int tcp_connect_blocking(art_vm_t *vm, const char *host, int port, int timeout_ms) {
    if (!host || !*host || port <= 0) return -1;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    int saved = art_vm_unlock_all(vm);
    struct addrinfo *res = NULL;
    int gai = getaddrinfo(host, port_str, &hints, &res);
    int fd = -1;
    if (gai == 0 && res) {
        for (struct addrinfo *rp = res; rp && !vm->shutting_down; rp = rp->ai_next) {
            int s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
            if (s < 0) continue;
            int flags = fcntl(s, F_GETFL, 0);
            if (flags >= 0) (void)fcntl(s, F_SETFL, flags | O_NONBLOCK);
            int c = connect(s, rp->ai_addr, rp->ai_addrlen);
            if (c < 0 && errno == EINPROGRESS) {
                int tms = (timeout_ms > 0 && timeout_ms < 8000) ? timeout_ms : 4000;
                int elapsed = 0;
                while (elapsed < tms && !vm->shutting_down) {
                    fd_set wfds;
                    FD_ZERO(&wfds);
                    FD_SET(s, &wfds);
                    struct timeval tv;
                    tv.tv_sec = 0;
                    tv.tv_usec = 200000; /* 200ms slice for fast clean shutdown */
                    int sel = select(s + 1, NULL, &wfds, NULL, &tv);
                    if (sel > 0) {
                        int so_err = 0;
                        socklen_t len = sizeof(so_err);
                        if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0) {
                            c = 0;
                        }
                        break;
                    }
                    if (sel < 0 && errno != EINTR) break;
                    elapsed += 200;
                }
            }
            if (c == 0) {
                if (flags >= 0) (void)fcntl(s, F_SETFL, flags);
                apply_socket_timeouts(s, timeout_ms);
                fd = s;
                break;
            }
            close(s);
        }
        freeaddrinfo(res);
    }
    art_vm_relock_all(vm, saved);
    if (fd >= 0) art_vm_register_fd(vm, fd);
    return fd;
}

static int is_ipv4_literal(const char *s) {
    if (!s || !*s) return 0;
    struct in_addr addr;
    return inet_pton(AF_INET, s, &addr) == 1;
}

static int ssl_upgrade_socket(art_vm_t *vm, art_sock_shared_t *s, const char *sni_host) {
    if (!s || s->fd < 0) return -1;
    SSL_CTX *ctx = art_get_ssl_ctx();
    if (!ctx) return -1;
    SSL *ssl = SSL_new(ctx);
    if (!ssl) return -1;
    SSL_set_fd(ssl, s->fd);
    if (sni_host && *sni_host && !is_ipv4_literal(sni_host)) {
        (void)SSL_set_tlsext_host_name(ssl, sni_host);
    }
    int saved = art_vm_unlock_all(vm);
    int rc = SSL_connect(ssl);
    unsigned long ssl_err = (rc != 1) ? ERR_get_error() : 0;
    art_vm_relock_all(vm, saved);
    if (rc != 1) {
        if (getenv("ART_TRACE_EXC")) {
            char ebuf[128] = {0};
            ERR_error_string_n(ssl_err, ebuf, sizeof(ebuf));
            fprintf(stderr, "[ART_TLS] SSL_connect(%s:%d) failed rc=%d err=%s\n",
                    sni_host ? sni_host : s->host, s->port, rc, ebuf);
        }
        SSL_free(ssl);
        return -1;
    }
    if (getenv("ART_TRACE_EXC")) {
        fprintf(stderr, "[ART_TLS] SSL_connect(%s:%d) OK cipher=%s\n",
                sni_host ? sni_host : s->host, s->port, SSL_get_cipher(ssl));
    }
    pthread_mutex_lock(&s->ssl_mu);
    s->ssl = ssl;
    s->is_ssl = 1;
    pthread_mutex_unlock(&s->ssl_mu);
    return 0;
}

/* --- Unified Stream Read / Write Helpers (works for native & wrapped Java streams) --- */

static art_object_t *stream_wrapped_in(art_object_t *stream_obj) {
    if (!stream_obj) return NULL;
    art_value_t v = art_val_obj(NULL);
    if (art_obj_get_field(stream_obj, "__in", &v) == 0 && v.v.l) return v.v.l;
    if (art_obj_get_field(stream_obj, "in", &v) == 0 && v.v.l) return v.v.l;
    return NULL;
}

static art_object_t *stream_wrapped_out(art_object_t *stream_obj) {
    if (!stream_obj) return NULL;
    art_value_t v = art_val_obj(NULL);
    if (art_obj_get_field(stream_obj, "__out", &v) == 0 && v.v.l) return v.v.l;
    if (art_obj_get_field(stream_obj, "out", &v) == 0 && v.v.l) return v.v.l;
    return NULL;
}

static void art_trace_hex(const char *tag, int n, const uint8_t *buf) {
    char hex[64];
    int show = (n < 16) ? n : 16;
    int pos = 0;
    for (int i = 0; i < show && pos + 3 < (int)sizeof(hex); i++) {
        pos += snprintf(hex + pos, sizeof(hex) - (size_t)pos, "%02x", buf[i]);
    }
    hex[pos] = '\0';
    fprintf(stderr, "[ART_NET] %s %d bytes hex=%s%s\n", tag, n, hex, (n > show) ? "..." : "");
}

int art_stream_read_bytes(art_vm_t *vm, art_object_t *stream_obj, uint8_t *dst, int max_len) {
    if (!vm || !stream_obj || !dst || max_len <= 0) return -1;
    art_io_peer_t *p = io_peer_get(stream_obj);
#ifdef HAVE_ZLIB
    if (!p) {
        art_value_t iv = art_val_obj(NULL);
        if (art_obj_get_field(stream_obj, "inf", &iv) == 0 && iv.v.l) {
            art_io_peer_t *ip = io_peer_get(iv.v.l);
            if (ip && ip->kind == ART_IO_INFLATER) p = ip;
        }
    }
#endif
    if (p) {
        if (p->kind == ART_IO_MEM_IN) {
            if (p->pos >= p->len) return -1;
            size_t avail = p->len - p->pos;
            size_t n = ((size_t)max_len < avail) ? (size_t)max_len : avail;
            memcpy(dst, p->buf + p->pos, n);
            p->pos += n;
            return (int)n;
        }
        if (p->kind == ART_IO_FILE_IN) {
            if (!p->fp) return -1;
            size_t n = fread(dst, 1, (size_t)max_len, p->fp);
            return (n > 0) ? (int)n : -1;
        }
#ifdef HAVE_ZLIB
        if (p->kind == ART_IO_INFLATER && p->z_init) {
            if (p->z_finished) return -1;
            art_object_t *inner_in = stream_wrapped_in(stream_obj);
            p->zst.next_out = dst;
            p->zst.avail_out = (uInt)max_len;
            while (p->zst.avail_out == (uInt)max_len && !p->z_finished) {
                if (p->zst.avail_in == 0) {
                    if (!inner_in) return -1;
                    if (!p->z_in_copy || p->z_in_len < 4096U) {
                        uint8_t *nb = (uint8_t *)realloc(p->z_in_copy, 4096U);
                        if (!nb) return -1;
                        p->z_in_copy = nb;
                        p->z_in_len = 4096U;
                    }
                    int nr = art_stream_read_bytes(vm, inner_in, p->z_in_copy, 4096);
                    if (nr <= 0) {
                        p->z_finished = 1;
                        return -1;
                    }
                    p->zst.next_in = p->z_in_copy;
                    p->zst.avail_in = (uInt)nr;
                }
                int zrc = inflate(&p->zst, Z_NO_FLUSH);
                if (zrc == Z_STREAM_END) p->z_finished = 1;
                else if (zrc != Z_OK && zrc != Z_BUF_ERROR) return -1;
            }
            int produced = max_len - (int)p->zst.avail_out;
            return (produced > 0) ? produced : -1;
        }
#endif
        if (p->kind == ART_IO_SOCK_IN && p->sock) {
            art_sock_shared_t *s = p->sock;
            if (s->closed || s->fd < 0) return -1;
            int timeout_ms = (s->timeout_ms > 0) ? s->timeout_ms : 12000;
            int elapsed_ms = 0;
            int saved = art_vm_unlock_all(vm);
            int n = 0;
            int err_code = 0;
            int serr = 0;
            unsigned long ssl_err = 0;
            while (!vm->shutting_down && !s->closed) {
                if (s->is_ssl) {
                    pthread_mutex_lock(&s->ssl_mu);
                    if (s->closed || !s->ssl || s->fd < 0) {
                        pthread_mutex_unlock(&s->ssl_mu);
                        n = 0;
                        break;
                    }
                    int has_pending = SSL_pending(s->ssl);
                    int cur_fd = s->fd;
                    if (!has_pending) {
                        pthread_mutex_unlock(&s->ssl_mu);
                        fd_set rfds;
                        FD_ZERO(&rfds);
                        FD_SET(cur_fd, &rfds);
                        struct timeval tv;
                        tv.tv_sec = 0;
                        tv.tv_usec = 150000;
                        int sel = select(cur_fd + 1, &rfds, NULL, NULL, &tv);
                        if (sel == 0) {
                            elapsed_ms += 150;
                            if (elapsed_ms >= timeout_ms) {
                                n = -1;
                                err_code = EAGAIN;
                                break;
                            }
                            continue;
                        }
                        if (sel < 0) {
                            if (errno == EINTR) continue;
                            n = -1;
                            err_code = errno;
                            break;
                        }
                        pthread_mutex_lock(&s->ssl_mu);
                        if (s->closed || !s->ssl || s->fd < 0) {
                            pthread_mutex_unlock(&s->ssl_mu);
                            n = 0;
                            break;
                        }
                    }
                    ERR_clear_error();
                    n = SSL_read(s->ssl, dst, max_len);
                    if (n <= 0) {
                        int syserr = errno;
                        serr = SSL_get_error(s->ssl, n);
                        ssl_err = ERR_get_error();
                        pthread_mutex_unlock(&s->ssl_mu);
                        if (serr == SSL_ERROR_WANT_READ || serr == SSL_ERROR_WANT_WRITE) {
                            continue;
                        }
                        if (serr == SSL_ERROR_SYSCALL && syserr == EINTR) {
                            continue;
                        }
                        if (serr == SSL_ERROR_ZERO_RETURN ||
                            (serr == SSL_ERROR_SYSCALL && syserr == 0 && ssl_err == 0)) {
                            n = 0;
                            break;
                        }
                        err_code = syserr;
                        break;
                    }
                    pthread_mutex_unlock(&s->ssl_mu);
                    break;
                } else {
                    int cur_fd = s->fd;
                    if (cur_fd < 0) { n = 0; break; }
                    fd_set rfds;
                    FD_ZERO(&rfds);
                    FD_SET(cur_fd, &rfds);
                    struct timeval tv;
                    tv.tv_sec = 0;
                    tv.tv_usec = 150000;
                    int sel = select(cur_fd + 1, &rfds, NULL, NULL, &tv);
                    if (sel == 0) {
                        elapsed_ms += 150;
                        if (elapsed_ms >= timeout_ms) { n = -1; err_code = EAGAIN; break; }
                        continue;
                    }
                    if (sel < 0) {
                        if (errno == EINTR) continue;
                        n = -1; err_code = errno; break;
                    }
                    ssize_t r = recv(cur_fd, dst, (size_t)max_len, 0);
                    if (r < 0 && errno == EINTR) continue;
                    if (r < 0) err_code = errno;
                    n = (int)r;
                    break;
                }
            }
            art_vm_relock_all(vm, saved);
            if (getenv("ART_TRACE_EXC")) {
                if (n > 0) {
                    if (s->trace_reads < 12) {
                        s->trace_reads++;
                        art_trace_hex("sock_read", n, dst);
                    }
                } else {
                    char ebuf[128] = {0};
                    if (ssl_err) ERR_error_string_n(ssl_err, ebuf, sizeof(ebuf));
                    fprintf(stderr, "[ART_NET] sock_read -> %d (serr=%d err=%d ssl=%s)\n",
                            n, serr, err_code, ebuf[0] ? ebuf : "none");
                }
            }
            if (n > 0) return n;
            if (n == 0 || s->closed || vm->shutting_down) return -1; /* EOF */
            if (err_code == EAGAIN || err_code == EWOULDBLOCK) {
                art_vm_throw(vm, "Ljava/net/SocketTimeoutException;", "socket read timed out");
            } else {
                art_vm_throw(vm, "Ljava/io/IOException;", "socket read error");
            }
            return -1;
        }
    }

    /* Check if this is a wrapper stream (BufferedInputStream / DataInputStream / FilterInputStream) */
    art_object_t *inner = stream_wrapped_in(stream_obj);
    if (inner) {
        return art_stream_read_bytes(vm, inner, dst, max_len);
    }

    /* Fallback: invoke custom DEX InputStream.read([BII)I ONLY if overridden in DEX */
    if (!art_vm_find_dex_method(vm, stream_obj->class_desc, "read", "([BII)I", 1)) {
        return -1;
    }
    art_object_t *ba = art_vm_new_array(vm, "B", max_len);
    if (!ba) return -1;
    art_value_t args[3] = { art_val_obj(ba), art_val_int(0), art_val_int(max_len) };
    art_value_t ret = art_val_int(-1);
    if (art_vm_invoke_resolved(vm, stream_obj->class_desc, "read", "([BII)I",
                               stream_obj, args, 3, 0, &ret) != 0) {
        return -1;
    }
    int n = ret.v.i;
    if (n > 0) {
        if (n > max_len) n = max_len;
        for (int i = 0; i < n; i++) {
            dst[i] = (uint8_t)(ba->array_data[i].v.i & 0xFF);
        }
    }
    return n;
}

static int art_stream_read_fully(art_vm_t *vm, art_object_t *stream_obj, uint8_t *dst, int len) {
    int got = 0;
    while (got < len) {
        int n = art_stream_read_bytes(vm, stream_obj, dst + got, len - got);
        if (n <= 0) {
            if (!vm->pending_exception) {
                art_vm_throw(vm, "Ljava/io/EOFException;", "unexpected EOF");
            }
            return -1;
        }
        got += n;
    }
    return 0;
}

static void baos_sync_fields(art_vm_t *vm, art_object_t *obj, art_io_peer_t *p, size_t prev_len) {
    if (!vm || !obj || !p) return;
    art_value_t bv = art_val_obj(NULL);
    if (art_obj_get_field(obj, "buf", &bv) != 0) return;
    art_object_t *jbuf = (bv.kind == ART_VAL_OBJECT && bv.v.l && bv.v.l->kind == ART_OBJ_ARRAY) ? bv.v.l : NULL;
    if (!jbuf || (size_t)jbuf->array_len < p->len) {
        size_t ncap = (jbuf && jbuf->array_len > 0) ? (size_t)jbuf->array_len : 32U;
        while (ncap < p->len) ncap *= 2U;
        jbuf = art_vm_new_array(vm, "B", (int32_t)ncap);
        if (jbuf && p->buf) {
            for (size_t i = 0; i < p->len; i++) {
                jbuf->array_data[i] = art_val_int((int8_t)p->buf[i]);
            }
        }
        art_obj_set_field(obj, "buf", art_val_obj(jbuf));
    } else if (p->buf) {
        for (size_t i = prev_len; i < p->len; i++) {
            jbuf->array_data[i] = art_val_int((int8_t)p->buf[i]);
        }
    }
    art_obj_set_field(obj, "count", art_val_int((int32_t)p->len));
}

static int art_stream_write_bytes(art_vm_t *vm, art_object_t *stream_obj, const uint8_t *src, int len) {
    if (!vm || !stream_obj || !src || len <= 0) return 0;
    art_io_peer_t *p = io_peer_get(stream_obj);
#ifdef HAVE_ZLIB
    if (!p) {
        art_value_t dv = art_val_obj(NULL);
        if (art_obj_get_field(stream_obj, "def", &dv) == 0 && dv.v.l) {
            art_io_peer_t *dp = io_peer_get(dv.v.l);
            if (dp && dp->kind == ART_IO_DEFLATER) p = dp;
        }
    }
#endif
    if (p) {
        if (p->kind == ART_IO_MEM_OUT) {
            size_t prev_len = p->len;
            mem_out_append(p, src, (size_t)len);
            baos_sync_fields(vm, stream_obj, p, prev_len);
            return 0;
        }
        if (p->kind == ART_IO_FILE_OUT) {
            if (p->fp) (void)fwrite(src, 1, (size_t)len, p->fp);
            return 0;
        }
        if (p->kind == ART_IO_SOCK_OUT && p->sock) {
            art_sock_shared_t *s = p->sock;
            if (s->closed || s->fd < 0) {
                art_vm_throw(vm, "Ljava/io/IOException;", "socket closed");
                return -1;
            }
            int saved = art_vm_unlock_all(vm);
            int sent = 0;
            int fail = 0;
            int serr = 0;
            int err_code = 0;
            while (sent < len && !vm->shutting_down && !s->closed) {
                if (s->is_ssl) {
                    pthread_mutex_lock(&s->ssl_mu);
                    if (s->closed || !s->ssl || s->fd < 0) {
                        pthread_mutex_unlock(&s->ssl_mu);
                        fail = 1;
                        break;
                    }
                    ERR_clear_error();
                    int w = SSL_write(s->ssl, src + sent, len - sent);
                    if (w <= 0) {
                        int syserr = errno;
                        serr = SSL_get_error(s->ssl, w);
                        pthread_mutex_unlock(&s->ssl_mu);
                        if (serr == SSL_ERROR_WANT_WRITE || serr == SSL_ERROR_WANT_READ ||
                            (serr == SSL_ERROR_SYSCALL && syserr == EINTR)) {
                            continue;
                        }
                        err_code = syserr;
                        fail = 1;
                        break;
                    }
                    pthread_mutex_unlock(&s->ssl_mu);
                    sent += w;
                } else {
                    int cur_fd = s->fd;
                    if (cur_fd < 0) { fail = 1; break; }
                    ssize_t w = send(cur_fd, src + sent, (size_t)(len - sent), 0);
                    if (w < 0 && errno == EINTR) continue;
                    if (w <= 0) { err_code = errno; fail = 1; break; }
                    sent += (int)w;
                }
            }
            art_vm_relock_all(vm, saved);
            if (getenv("ART_TRACE_EXC")) {
                if (!fail && s->trace_writes < 12) {
                    s->trace_writes++;
                    art_trace_hex("sock_write", sent, src);
                } else if (fail) {
                    fprintf(stderr, "[ART_NET] sock_write %d/%d bytes FAILED (serr=%d err=%d)\n",
                            sent, len, serr, err_code);
                }
            }
            if (fail) {
                art_vm_throw(vm, "Ljava/io/IOException;", "socket write error");
                return -1;
            }
            return 0;
        }
#ifdef HAVE_ZLIB
        if (p->kind == ART_IO_DEFLATER && p->z_init) {
            art_object_t *inner_out = stream_wrapped_out(stream_obj);
            uint8_t *out_chunk = (uint8_t *)malloc(4096);
            if (!out_chunk) return -1;
            p->z_flushed = 0;
            p->zst.next_in = (Bytef *)(uintptr_t)src;
            p->zst.avail_in = (uInt)len;
            while (p->zst.avail_in > 0) {
                p->zst.next_out = out_chunk;
                p->zst.avail_out = 4096U;
                int zrc = deflate(&p->zst, Z_NO_FLUSH);
                size_t produced = 4096U - p->zst.avail_out;
                if (produced > 0 && inner_out) {
                    if (art_stream_write_bytes(vm, inner_out, out_chunk, (int)produced) != 0) {
                        p->zst.next_in = NULL;
                        p->zst.avail_in = 0;
                        free(out_chunk);
                        return -1;
                    }
                }
                if (zrc != Z_OK) break;
            }
            p->zst.next_in = NULL;
            p->zst.avail_in = 0;
            free(out_chunk);
            return 0;
        }
#endif
    }

    art_object_t *inner = stream_wrapped_out(stream_obj);
    if (inner) {
        return art_stream_write_bytes(vm, inner, src, len);
    }

    /* Fallback: custom DEX OutputStream.write([BII)V ONLY if overridden in DEX */
    if (!art_vm_find_dex_method(vm, stream_obj->class_desc, "write", "([BII)V", 1)) {
        return 0;
    }
    art_object_t *ba = art_vm_new_array(vm, "B", len);
    if (!ba) return -1;
    for (int i = 0; i < len; i++) {
        ba->array_data[i] = art_val_int((int8_t)src[i]);
    }
    art_value_t args[3] = { art_val_obj(ba), art_val_int(0), art_val_int(len) };
    art_value_t ret = art_val_void();
    return art_vm_invoke_resolved(vm, stream_obj->class_desc, "write", "([BII)V",
                                  stream_obj, args, 3, 0, &ret);
}

art_object_t *art_vm_new_byte_array_input_stream(art_vm_t *vm, const uint8_t *data, size_t len) {
    art_object_t *is = art_vm_new_object(vm, "Ljava/io/ByteArrayInputStream;");
    if (!is) return NULL;
    art_io_peer_t *p = io_peer_alloc(ART_IO_MEM_IN);
    if (!p) return is;
    if (data && len > 0) {
        p->buf = (uint8_t *)malloc(len);
        if (p->buf) {
            memcpy(p->buf, data, len);
            p->len = len;
            p->cap = len;
        }
    }
    is->native_peer = p;
    return is;
}

uint8_t *art_stream_read_all(art_vm_t *vm, art_object_t *stream_obj, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!vm || !stream_obj) return NULL;
    size_t cap = 4096, len = 0;
    uint8_t *buf = (uint8_t *)malloc(cap);
    if (!buf) return NULL;
    for (;;) {
        if (cap - len < 4096U) {
            size_t ncap = cap * 2;
            while (ncap - len < 4096U) ncap *= 2;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
            cap = ncap;
        }
        int n = art_stream_read_bytes(vm, stream_obj, buf + len, 4096);
        if (n <= 0) break;
        len += (size_t)n;
        if (len > 16U * 1024U * 1024U) break;
    }
    if (out_len) *out_len = len;
    return buf;
}

/* --- Simple HTTP/HTTPS Executor for HttpURLConnection --- */

static int http_hdr_name_eq_ci(const char *a, size_t alen, const char *b) {
    size_t blen = strlen(b);
    if (alen != blen) return 0;
    for (size_t i = 0; i < alen; i++) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    }
    return 1;
}

static int http_has_header_ci(const char *headers, const char *name) {
    if (!headers || !name) return 0;
    const char *p = headers;
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        const char *line_end = eol ? eol : (p + strlen(p));
        const char *col = (const char *)memchr(p, ':', (size_t)(line_end - p));
        if (col && http_hdr_name_eq_ci(p, (size_t)(col - p), name)) return 1;
        if (!eol) break;
        p = eol + 2;
    }
    return 0;
}

static int http_find_resp_header(const char *headers, const char *name,
                                 const char **out_val, size_t *out_len) {
    if (!headers || !name) return 0;
    const char *p = headers;
    /* Skip status line */
    const char *first_eol = strstr(p, "\r\n");
    if (!first_eol) return 0;
    p = first_eol + 2;
    int found = 0;
    while (*p) {
        const char *eol = strstr(p, "\r\n");
        const char *line_end = eol ? eol : (p + strlen(p));
        if (line_end == p) break;
        const char *col = (const char *)memchr(p, ':', (size_t)(line_end - p));
        if (col && http_hdr_name_eq_ci(p, (size_t)(col - p), name)) {
            const char *vs = col + 1;
            while (vs < line_end && (*vs == ' ' || *vs == '\t')) vs++;
            const char *ve = line_end;
            while (ve > vs && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
            if (out_val) *out_val = vs;
            if (out_len) *out_len = (size_t)(ve - vs);
            found = 1;
        }
        if (!eol) break;
        p = eol + 2;
    }
    return found;
}

static uint8_t *http_decode_chunked(const uint8_t *src, size_t src_len, size_t *out_len) {
    uint8_t *dst = (uint8_t *)malloc(src_len + 1);
    if (!dst) return NULL;
    size_t pos = 0, dlen = 0;
    while (pos < src_len) {
        /* Parse hex chunk size */
        size_t chunk_sz = 0;
        int got_hex = 0;
        while (pos < src_len) {
            uint8_t c = src[pos];
            if (c >= '0' && c <= '9') { chunk_sz = (chunk_sz << 4) | (size_t)(c - '0'); got_hex = 1; pos++; }
            else if (c >= 'a' && c <= 'f') { chunk_sz = (chunk_sz << 4) | (size_t)(c - 'a' + 10); got_hex = 1; pos++; }
            else if (c >= 'A' && c <= 'F') { chunk_sz = (chunk_sz << 4) | (size_t)(c - 'A' + 10); got_hex = 1; pos++; }
            else break;
        }
        if (!got_hex) break;
        /* Skip optional chunk extensions up to \r\n */
        while (pos < src_len && src[pos] != '\n') pos++;
        if (pos < src_len && src[pos] == '\n') pos++;
        if (chunk_sz == 0) break;
        if (pos + chunk_sz > src_len) chunk_sz = src_len - pos;
        memcpy(dst + dlen, src + pos, chunk_sz);
        dlen += chunk_sz;
        pos += chunk_sz;
        if (pos < src_len && src[pos] == '\r') pos++;
        if (pos < src_len && src[pos] == '\n') pos++;
    }
    dst[dlen] = '\0';
    if (out_len) *out_len = dlen;
    return dst;
}

static void http_sync_req_body(art_object_t *conn_obj, art_io_peer_t *p) {
    if (!conn_obj || !p || p->http_executed || p->http_req_body) return;
    art_value_t rv = art_val_obj(NULL);
    if (art_obj_get_field(conn_obj, "__reqOut", &rv) == 0 && rv.v.l) {
        art_io_peer_t *op = io_peer_get(rv.v.l);
        if (op && op->buf && op->len > 0) {
            p->http_req_body = (uint8_t *)malloc(op->len);
            if (p->http_req_body) {
                memcpy(p->http_req_body, op->buf, op->len);
                p->http_req_len = op->len;
            }
        }
    }
}

static void execute_http_connection(art_vm_t *vm, art_io_peer_t *p) {
    if (!p || p->http_executed) return;
    p->http_executed = 1;
    p->http_status = 0;
    p->http_resp_msg[0] = '\0';

    const char *url = p->http_url;
    int is_https = 0;
    const char *hp = url;
    if (strncmp(url, "https://", 8) == 0) { is_https = 1; hp = url + 8; }
    else if (strncmp(url, "http://", 7) == 0) { hp = url + 7; }
    else return;

    char host[256] = {0};
    int port = is_https ? 443 : 80;
    const char *slash = strchr(hp, '/');
    const char *path = slash ? slash : "/";
    size_t hlen = slash ? (size_t)(slash - hp) : strlen(hp);
    if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
    memcpy(host, hp, hlen);
    host[hlen] = '\0';
    char *colon = strchr(host, ':');
    if (colon) {
        *colon = '\0';
        int pt = atoi(colon + 1);
        if (pt > 0) port = pt;
    }

    int fd = tcp_connect_blocking(vm, host, port, p->http_timeout_ms ? p->http_timeout_ms : 8000);
    if (fd < 0) return;
    art_sock_shared_t *s = sock_shared_alloc(vm);
    if (!s) { close(fd); return; }
    s->fd = fd;
    s->connected = 1;
    snprintf(s->host, sizeof(s->host), "%s", host);
    s->port = port;
    if (is_https && ssl_upgrade_socket(vm, s, host) != 0) {
        sock_shared_release(s);
        return;
    }

    const size_t req_hdr_cap = 4096U;
    char *req_hdr = (char *)malloc(req_hdr_cap);
    if (!req_hdr) {
        sock_shared_release(s);
        return;
    }
    const char *meth = p->http_method[0] ? p->http_method : (p->http_req_len > 0 ? "POST" : "GET");
    int has_ua = http_has_header_ci(p->http_headers, "User-Agent");
    int has_conn = http_has_header_ci(p->http_headers, "Connection");
    int has_host = http_has_header_ci(p->http_headers, "Host");
    int h_n = snprintf(req_hdr, req_hdr_cap, "%s %s HTTP/1.1\r\n", meth, path);
    if (!has_host && h_n > 0 && (size_t)h_n < req_hdr_cap) {
        h_n += snprintf(req_hdr + h_n, req_hdr_cap - (size_t)h_n, "Host: %s\r\n", host);
    }
    if (!has_ua && h_n > 0 && (size_t)h_n < req_hdr_cap) {
        h_n += snprintf(req_hdr + h_n, req_hdr_cap - (size_t)h_n,
                        "User-Agent: FacebookLite/1.12 (Android; BB10)\r\n");
    }
    if (!has_conn && h_n > 0 && (size_t)h_n < req_hdr_cap) {
        h_n += snprintf(req_hdr + h_n, req_hdr_cap - (size_t)h_n, "Connection: close\r\n");
    }
    if (p->http_headers[0] && h_n > 0 && (size_t)h_n < req_hdr_cap) {
        h_n += snprintf(req_hdr + h_n, req_hdr_cap - (size_t)h_n, "%s", p->http_headers);
    }
    if (p->http_req_len > 0 && !http_has_header_ci(p->http_headers, "Content-Length") &&
        h_n > 0 && (size_t)h_n < req_hdr_cap) {
        h_n += snprintf(req_hdr + h_n, req_hdr_cap - (size_t)h_n,
                        "Content-Length: %zu\r\n", p->http_req_len);
    }
    if (h_n > 0 && (size_t)h_n < req_hdr_cap) {
        h_n += snprintf(req_hdr + h_n, req_hdr_cap - (size_t)h_n, "\r\n");
    }

    int saved = art_vm_unlock_all(vm);
    if (s->ssl) {
        (void)SSL_write(s->ssl, req_hdr, h_n);
        if (p->http_req_len > 0 && p->http_req_body) {
            (void)SSL_write(s->ssl, p->http_req_body, (int)p->http_req_len);
        }
    } else {
        (void)send(s->fd, req_hdr, (size_t)h_n, 0);
        if (p->http_req_len > 0 && p->http_req_body) {
            (void)send(s->fd, p->http_req_body, p->http_req_len, 0);
        }
    }
    free(req_hdr);

    size_t rcap = 8192, rlen = 0;
    uint8_t *rbuf = (uint8_t *)malloc(rcap);
    uint8_t *chunk = (uint8_t *)malloc(4096);
    if (rbuf && chunk) {
        while (!vm->shutting_down) {
            int n = s->ssl ? SSL_read(s->ssl, chunk, 4096)
                           : (int)recv(s->fd, chunk, 4096, 0);
            if (n <= 0) break;
            if (rlen + (size_t)n + 1 > rcap) {
                size_t ncap = rcap * 2;
                while (ncap < rlen + (size_t)n + 1) ncap *= 2;
                uint8_t *nb = (uint8_t *)realloc(rbuf, ncap);
                if (!nb) break;
                rbuf = nb;
                rcap = ncap;
            }
            memcpy(rbuf + rlen, chunk, (size_t)n);
            rlen += (size_t)n;
            if (rlen > 4U * 1024U * 1024U) break;
        }
        rbuf[rlen] = '\0';
    }
    free(chunk);
    art_vm_relock_all(vm, saved);
    sock_shared_release(s);

    if (rbuf && rlen > 12) {
        const char *sp = strchr((const char *)rbuf, ' ');
        if (sp) {
            p->http_status = atoi(sp + 1);
            const char *sp2 = strchr(sp + 1, ' ');
            const char *eol = strstr((const char *)rbuf, "\r\n");
            if (sp2 && (!eol || sp2 < eol)) {
                size_t mlen = eol ? (size_t)(eol - (sp2 + 1)) : strlen(sp2 + 1);
                if (mlen >= sizeof(p->http_resp_msg)) mlen = sizeof(p->http_resp_msg) - 1;
                memcpy(p->http_resp_msg, sp2 + 1, mlen);
                p->http_resp_msg[mlen] = '\0';
            }
        }
        const char *hdr_end = strstr((const char *)rbuf, "\r\n\r\n");
        if (hdr_end) {
            size_t hlen_resp = (size_t)(hdr_end - (const char *)rbuf);
            free(p->http_resp_headers);
            p->http_resp_headers = (char *)malloc(hlen_resp + 1);
            if (p->http_resp_headers) {
                memcpy(p->http_resp_headers, rbuf, hlen_resp);
                p->http_resp_headers[hlen_resp] = '\0';
            }
            size_t body_off = hlen_resp + 4;
            size_t blen = (rlen > body_off) ? (rlen - body_off) : 0;
            const char *te_val = NULL;
            size_t te_len = 0;
            int is_chunked = (p->http_resp_headers &&
                              http_find_resp_header(p->http_resp_headers, "Transfer-Encoding", &te_val, &te_len) &&
                              te_len >= 7 && tolower((unsigned char)te_val[0]) == 'c');
            if (is_chunked && blen > 0) {
                size_t dlen = 0;
                p->http_resp_body = http_decode_chunked(rbuf + body_off, blen, &dlen);
                p->http_resp_len = p->http_resp_body ? dlen : 0;
            } else {
                p->http_resp_body = (uint8_t *)malloc(blen + 1);
                if (p->http_resp_body) {
                    if (blen > 0) memcpy(p->http_resp_body, rbuf + body_off, blen);
                    p->http_resp_body[blen] = '\0';
                    p->http_resp_len = blen;
                }
            }
        }
    }
    if (getenv("ART_TRACE_EXC")) {
        fprintf(stderr, "[ART_HTTP] %s %s -> %d (%zu bytes)\n", meth, p->http_url, p->http_status, p->http_resp_len);
    }
    free(rbuf);
}

static art_object_t *ensure_proxy_no_proxy(art_vm_t *vm, art_object_t **out_direct) {
    art_value_t seeded = art_val_int(0);
    if (art_vm_get_static_field(vm, "Ljava/net/Proxy;", "__seeded", &seeded) != 0 || !seeded.v.i) {
        static const char *const k_proxy_types[3] = { "DIRECT", "HTTP", "SOCKS" };
        art_value_t dv = art_val_obj(NULL);
        for (int i = 0; i < 3; i++) {
            art_object_t *t = art_vm_new_object(vm, "Ljava/net/Proxy$Type;");
            if (t) {
                art_obj_set_field(t, "__enumName", art_val_obj(art_vm_new_string(vm, k_proxy_types[i])));
                art_obj_set_field(t, "__enumOrdinal", art_val_int(i));
                art_vm_set_static_field(vm, "Ljava/net/Proxy$Type;", k_proxy_types[i], art_val_obj(t));
                if (i == 0) dv = art_val_obj(t);
            }
        }
        art_object_t *p = art_vm_new_object(vm, "Ljava/net/Proxy;");
        if (p) {
            art_obj_set_field(p, "__type", dv);
            art_obj_set_field(p, "__addr", art_val_obj(NULL));
            art_vm_set_static_field(vm, "Ljava/net/Proxy;", "NO_PROXY", art_val_obj(p));
        }
        art_vm_set_static_field(vm, "Ljava/net/Proxy;", "__seeded", art_val_int(1));
    }
    art_value_t dv = art_val_obj(NULL);
    (void)art_vm_get_static_field(vm, "Ljava/net/Proxy$Type;", "DIRECT", &dv);
    if (out_direct) *out_direct = dv.v.l;
    art_value_t np = art_val_obj(NULL);
    (void)art_vm_get_static_field(vm, "Ljava/net/Proxy;", "NO_PROXY", &np);
    return np.v.l;
}

/* --- URI & JsonReader Helpers --- */

static art_object_t *art_new_string_slice(art_vm_t *vm, const char *s, size_t len) {
    if (!s || len == 0) return art_vm_new_string(vm, "");
    char stack_buf[512];
    if (len < sizeof(stack_buf)) {
        memcpy(stack_buf, s, len);
        stack_buf[len] = '\0';
        return art_vm_new_string(vm, stack_buf);
    }
    char *heap_buf = (char *)malloc(len + 1);
    if (!heap_buf) return art_vm_new_string(vm, "");
    memcpy(heap_buf, s, len);
    heap_buf[len] = '\0';
    art_object_t *obj = art_vm_new_string(vm, heap_buf);
    free(heap_buf);
    return obj;
}

static void ssl_san_add_dns(art_vm_t *vm, art_object_t *sans_list, const char *dns, int len) {
    if (!vm || !sans_list || !dns || len <= 0) return;
    art_object_t *pair = art_vm_new_object(vm, "Ljava/util/ArrayList;");
    art_object_t *kind = art_vm_new_object(vm, "Ljava/lang/Integer;");
    art_object_t *name = art_new_string_slice(vm, dns, (size_t)len);
    if (!pair || !kind || !name) return;
    art_obj_set_field(kind, "value", art_val_int(2));
    art_value_t dummy = art_val_int(0);
    art_value_t ka = art_val_obj(kind);
    art_value_t na = art_val_obj(name);
    (void)art_vm_call_method(vm, pair, "add", "(Ljava/lang/Object;)Z", &ka, 1, &dummy);
    (void)art_vm_call_method(vm, pair, "add", "(Ljava/lang/Object;)Z", &na, 1, &dummy);
    art_value_t pa = art_val_obj(pair);
    (void)art_vm_call_method(vm, sans_list, "add", "(Ljava/lang/Object;)Z", &pa, 1, &dummy);
}

static const char *uri_arg_str(const art_value_t *args, int arg_count, int idx) {
    if (idx < 0 || idx >= arg_count) return NULL;
    if (args[idx].kind != ART_VAL_OBJECT || !args[idx].v.l) return NULL;
    return art_obj_get_string(args[idx].v.l);
}

static int uri_buf_append(char **buf, size_t *len, size_t *cap, const char *s) {
    if (!s) return 0;
    size_t n = strlen(s);
    if (*len + n + 1 > *cap) {
        size_t ncap = (*cap > 0) ? (*cap * 2) : 128;
        while (ncap < *len + n + 1) ncap *= 2;
        char *nb = (char *)realloc(*buf, ncap);
        if (!nb) return -1;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, s, n);
    *len += n;
    (*buf)[*len] = '\0';
    return 0;
}

static const char *uri_find_scheme_colon(const char *ustr) {
    if (!ustr || !*ustr) return NULL;
    const char *col = strchr(ustr, ':');
    if (!col || col == ustr) return NULL;
    const char *first_delim = ustr + strcspn(ustr, "/?#");
    if (col > first_delim) return NULL;
    return col;
}

static int uri_is_opaque_str(const char *ustr) {
    const char *col = uri_find_scheme_colon(ustr);
    return (col && col[1] != '/') ? 1 : 0;
}

static int uri_find_authority(const char *ustr, const char **out_start, const char **out_end) {
    if (!ustr) return 0;
    const char *col = uri_find_scheme_colon(ustr);
    const char *as = NULL;
    if (col) {
        if (col[1] == '/' && col[2] == '/') as = col + 3;
    } else if (ustr[0] == '/' && ustr[1] == '/') {
        as = ustr + 2;
    }
    if (!as) return 0;
    if (out_start) *out_start = as;
    if (out_end) *out_end = as + strcspn(as, "/?#");
    return 1;
}

/* --- Streaming android.util.JsonReader Engine --- */

enum {
    JSON_SCOPE_EMPTY_DOCUMENT = 0,
    JSON_SCOPE_NONEMPTY_DOCUMENT = 1,
    JSON_SCOPE_EMPTY_ARRAY = 2,
    JSON_SCOPE_NONEMPTY_ARRAY = 3,
    JSON_SCOPE_EMPTY_OBJECT = 4,
    JSON_SCOPE_DANGLING_NAME = 5,
    JSON_SCOPE_NONEMPTY_OBJECT = 6
};

typedef enum {
    JTOK_ERROR = -1,
    JTOK_BEGIN_ARRAY = 0,
    JTOK_END_ARRAY,
    JTOK_BEGIN_OBJECT,
    JTOK_END_OBJECT,
    JTOK_NAME,
    JTOK_STRING,
    JTOK_NUMBER,
    JTOK_BOOLEAN,
    JTOK_NULL,
    JTOK_END_DOCUMENT
} json_tok_t;

static const char *const k_net_json_token_names[] = {
    "BEGIN_ARRAY", "END_ARRAY", "BEGIN_OBJECT", "END_OBJECT", "NAME",
    "STRING", "NUMBER", "BOOLEAN", "NULL", "END_DOCUMENT"
};

static int json_is_delim(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == ',' || c == ']' || c == '}' || c == ':' ||
           c == ';' || c == '=' || c == '/' || c == '#' ||
           c == '{' || c == '[';
}

static size_t json_skip_ws(const art_io_peer_t *p, size_t pos) {
    if (!p || !p->buf) return pos;
    while (pos < p->len) {
        uint8_t c = p->buf[pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            pos++;
            continue;
        }
        if (p->json_lenient) {
            if (c == '#') {
                pos++;
                while (pos < p->len && p->buf[pos] != '\n' && p->buf[pos] != '\r') pos++;
                continue;
            }
            if (c == '/' && pos + 1 < p->len) {
                if (p->buf[pos + 1] == '/') {
                    pos += 2;
                    while (pos < p->len && p->buf[pos] != '\n' && p->buf[pos] != '\r') pos++;
                    continue;
                }
                if (p->buf[pos + 1] == '*') {
                    pos += 2;
                    while (pos + 1 < p->len && !(p->buf[pos] == '*' && p->buf[pos + 1] == '/')) pos++;
                    if (pos + 1 < p->len) pos += 2;
                    else pos = p->len;
                    continue;
                }
            }
        }
        break;
    }
    return pos;
}

static int json_match_kw(const art_io_peer_t *p, size_t pos, const char *kw, size_t kw_len) {
    if (!p || !p->buf || pos + kw_len > p->len) return 0;
    for (size_t i = 0; i < kw_len; i++) {
        uint8_t a = p->buf[pos + i];
        uint8_t b = (uint8_t)kw[i];
        if (p->json_lenient) {
            if (tolower(a) != tolower(b)) return 0;
        } else {
            if (a != b) return 0;
        }
    }
    if (pos + kw_len < p->len && !json_is_delim(p->buf[pos + kw_len])) return 0;
    return 1;
}

static int json_scan_number(const art_io_peer_t *p, size_t pos, size_t *out_end) {
    if (!p || !p->buf || pos >= p->len) return 0;
    if (p->json_lenient) {
        if (json_match_kw(p, pos, "NaN", 3)) {
            if (out_end) *out_end = pos + 3;
            return 1;
        }
        if (json_match_kw(p, pos, "Infinity", 8)) {
            if (out_end) *out_end = pos + 8;
            return 1;
        }
        if (json_match_kw(p, pos, "-Infinity", 9)) {
            if (out_end) *out_end = pos + 9;
            return 1;
        }
    }
    size_t i = pos;
    if (i < p->len && p->buf[i] == '-') i++;
    if (i >= p->len || !isdigit((unsigned char)p->buf[i])) return 0;
    if (p->buf[i] == '0') {
        i++;
        if (!p->json_lenient && i < p->len && isdigit((unsigned char)p->buf[i])) return 0;
        while (i < p->len && isdigit((unsigned char)p->buf[i])) i++;
    } else {
        while (i < p->len && isdigit((unsigned char)p->buf[i])) i++;
    }
    if (i < p->len && p->buf[i] == '.') {
        i++;
        if (i >= p->len || !isdigit((unsigned char)p->buf[i])) return 0;
        while (i < p->len && isdigit((unsigned char)p->buf[i])) i++;
    }
    if (i < p->len && (p->buf[i] == 'e' || p->buf[i] == 'E')) {
        i++;
        if (i < p->len && (p->buf[i] == '+' || p->buf[i] == '-')) i++;
        if (i >= p->len || !isdigit((unsigned char)p->buf[i])) return 0;
        while (i < p->len && isdigit((unsigned char)p->buf[i])) i++;
    }
    if (i < p->len && !json_is_delim(p->buf[i])) return 0;
    if (out_end) *out_end = i;
    return 1;
}

static json_tok_t json_classify_value(const art_io_peer_t *p, size_t pos) {
    if (!p || !p->buf || pos >= p->len) return JTOK_ERROR;
    uint8_t c = p->buf[pos];
    if (c == '{') return JTOK_BEGIN_OBJECT;
    if (c == '[') return JTOK_BEGIN_ARRAY;
    if (c == '"') return JTOK_STRING;
    if (p->json_lenient && c == '\'') return JTOK_STRING;
    if (json_match_kw(p, pos, "true", 4) || json_match_kw(p, pos, "false", 5)) return JTOK_BOOLEAN;
    if (json_match_kw(p, pos, "null", 4)) return JTOK_NULL;
    if (json_scan_number(p, pos, NULL)) return JTOK_NUMBER;
    if (p->json_lenient && !json_is_delim(c)) return JTOK_STRING;
    return JTOK_ERROR;
}

/* Pure, idempotent peek: never mutates p->pos or p->json_stack. */
static json_tok_t json_peek_internal(const art_io_peer_t *p, size_t *out_tok_pos,
                                     char *err_buf, size_t err_sz) {
    if (err_buf && err_sz > 0) err_buf[0] = '\0';
    if (!p) {
        if (err_buf) snprintf(err_buf, err_sz, "null reader");
        return JTOK_ERROR;
    }
    size_t pos = json_skip_ws(p, p->pos);
    uint8_t scope = (p->json_sp > 0) ? p->json_stack[p->json_sp - 1] : JSON_SCOPE_EMPTY_DOCUMENT;

    if (scope == JSON_SCOPE_EMPTY_DOCUMENT) {
        if (p->json_lenient && p->buf && pos + 5 <= p->len &&
            memcmp(p->buf + pos, ")]}'\n", 5) == 0) {
            pos = json_skip_ws(p, pos + 5);
        }
        if (pos >= p->len) {
            if (out_tok_pos) *out_tok_pos = pos;
            return JTOK_END_DOCUMENT;
        }
        if (out_tok_pos) *out_tok_pos = pos;
        json_tok_t t = json_classify_value(p, pos);
        if (t == JTOK_ERROR && err_buf) snprintf(err_buf, err_sz, "Expected value at pos %zu", pos);
        return t;
    }

    if (scope == JSON_SCOPE_NONEMPTY_DOCUMENT) {
        if (pos >= p->len) {
            if (out_tok_pos) *out_tok_pos = pos;
            return JTOK_END_DOCUMENT;
        }
        if (p->json_lenient) {
            if (out_tok_pos) *out_tok_pos = pos;
            json_tok_t t = json_classify_value(p, pos);
            if (t == JTOK_ERROR && err_buf) snprintf(err_buf, err_sz, "Expected value at pos %zu", pos);
            return t;
        }
        if (err_buf) snprintf(err_buf, err_sz, "Expected EOF at pos %zu", pos);
        return JTOK_ERROR;
    }

    if (scope == JSON_SCOPE_EMPTY_ARRAY) {
        if (pos >= p->len) {
            if (err_buf) snprintf(err_buf, err_sz, "Unterminated array");
            return JTOK_ERROR;
        }
        if (p->buf[pos] == ']') {
            if (out_tok_pos) *out_tok_pos = pos;
            return JTOK_END_ARRAY;
        }
        if (out_tok_pos) *out_tok_pos = pos;
        json_tok_t t = json_classify_value(p, pos);
        if (t == JTOK_ERROR && err_buf) snprintf(err_buf, err_sz, "Expected array element at pos %zu", pos);
        return t;
    }

    if (scope == JSON_SCOPE_NONEMPTY_ARRAY) {
        if (pos >= p->len) {
            if (err_buf) snprintf(err_buf, err_sz, "Unterminated array");
            return JTOK_ERROR;
        }
        if (p->buf[pos] == ']') {
            if (out_tok_pos) *out_tok_pos = pos;
            return JTOK_END_ARRAY;
        }
        if (p->buf[pos] == ',' || (p->json_lenient && p->buf[pos] == ';')) {
            pos = json_skip_ws(p, pos + 1);
            if (pos >= p->len) {
                if (err_buf) snprintf(err_buf, err_sz, "Unterminated array after ','");
                return JTOK_ERROR;
            }
            if (p->json_lenient && p->buf[pos] == ']') {
                if (out_tok_pos) *out_tok_pos = pos;
                return JTOK_END_ARRAY;
            }
            if (out_tok_pos) *out_tok_pos = pos;
            json_tok_t t = json_classify_value(p, pos);
            if (t == JTOK_ERROR && err_buf) snprintf(err_buf, err_sz, "Expected array element at pos %zu", pos);
            return t;
        }
        if (err_buf) snprintf(err_buf, err_sz, "Expected ',' or ']' at pos %zu", pos);
        return JTOK_ERROR;
    }

    if (scope == JSON_SCOPE_EMPTY_OBJECT) {
        if (pos >= p->len) {
            if (err_buf) snprintf(err_buf, err_sz, "Unterminated object");
            return JTOK_ERROR;
        }
        if (p->buf[pos] == '}') {
            if (out_tok_pos) *out_tok_pos = pos;
            return JTOK_END_OBJECT;
        }
        if (p->buf[pos] == '"' ||
            (p->json_lenient && (p->buf[pos] == '\'' || !json_is_delim(p->buf[pos])))) {
            if (out_tok_pos) *out_tok_pos = pos;
            return JTOK_NAME;
        }
        if (err_buf) snprintf(err_buf, err_sz, "Expected name or '}' at pos %zu", pos);
        return JTOK_ERROR;
    }

    if (scope == JSON_SCOPE_NONEMPTY_OBJECT) {
        if (pos >= p->len) {
            if (err_buf) snprintf(err_buf, err_sz, "Unterminated object");
            return JTOK_ERROR;
        }
        if (p->buf[pos] == '}') {
            if (out_tok_pos) *out_tok_pos = pos;
            return JTOK_END_OBJECT;
        }
        if (p->buf[pos] == ',' || (p->json_lenient && p->buf[pos] == ';')) {
            pos = json_skip_ws(p, pos + 1);
            if (pos >= p->len) {
                if (err_buf) snprintf(err_buf, err_sz, "Unterminated object after ','");
                return JTOK_ERROR;
            }
            if (p->json_lenient && p->buf[pos] == '}') {
                if (out_tok_pos) *out_tok_pos = pos;
                return JTOK_END_OBJECT;
            }
            if (p->buf[pos] == '"' ||
                (p->json_lenient && (p->buf[pos] == '\'' || !json_is_delim(p->buf[pos])))) {
                if (out_tok_pos) *out_tok_pos = pos;
                return JTOK_NAME;
            }
            if (err_buf) snprintf(err_buf, err_sz, "Expected member name at pos %zu", pos);
            return JTOK_ERROR;
        }
        if (err_buf) snprintf(err_buf, err_sz, "Expected ',' or '}' at pos %zu", pos);
        return JTOK_ERROR;
    }

    if (scope == JSON_SCOPE_DANGLING_NAME) {
        if (pos >= p->len) {
            if (err_buf) snprintf(err_buf, err_sz, "Expected ':'");
            return JTOK_ERROR;
        }
        if (p->buf[pos] == ':') {
            pos = json_skip_ws(p, pos + 1);
        } else if (p->json_lenient && p->buf[pos] == '=') {
            pos++;
            if (pos < p->len && p->buf[pos] == '>') pos++;
            pos = json_skip_ws(p, pos);
        } else {
            if (err_buf) snprintf(err_buf, err_sz, "Expected ':' at pos %zu", pos);
            return JTOK_ERROR;
        }
        if (pos >= p->len) {
            if (err_buf) snprintf(err_buf, err_sz, "Expected value after ':'");
            return JTOK_ERROR;
        }
        if (out_tok_pos) *out_tok_pos = pos;
        json_tok_t t = json_classify_value(p, pos);
        if (t == JTOK_ERROR && err_buf) snprintf(err_buf, err_sz, "Expected value at pos %zu", pos);
        return t;
    }

    if (err_buf) snprintf(err_buf, err_sz, "Invalid JsonReader scope");
    return JTOK_ERROR;
}

static void json_finish_value(art_io_peer_t *p) {
    if (!p || p->json_sp <= 0) return;
    uint8_t top = p->json_stack[p->json_sp - 1];
    if (top == JSON_SCOPE_EMPTY_DOCUMENT) {
        p->json_stack[p->json_sp - 1] = JSON_SCOPE_NONEMPTY_DOCUMENT;
        p->json_done = 1;
    } else if (top == JSON_SCOPE_EMPTY_ARRAY) {
        p->json_stack[p->json_sp - 1] = JSON_SCOPE_NONEMPTY_ARRAY;
    } else if (top == JSON_SCOPE_DANGLING_NAME) {
        p->json_stack[p->json_sp - 1] = JSON_SCOPE_NONEMPTY_OBJECT;
    }
}

static int json_hex_val(uint8_t c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    return -1;
}

static int json_str_push(char **buf, size_t *len, size_t *cap, uint8_t b) {
    if (!buf) return 0;
    if (*len + 2 > *cap) {
        size_t ncap = (*cap > 0) ? (*cap * 2) : 64;
        char *nb = (char *)realloc(*buf, ncap);
        if (!nb) return -1;
        *buf = nb;
        *cap = ncap;
    }
    (*buf)[(*len)++] = (char)b;
    return 0;
}

static int json_str_push_utf8(char **buf, size_t *len, size_t *cap, uint32_t cp) {
    if (!buf) return 0;
    if (cp < 0x80U) {
        return json_str_push(buf, len, cap, (uint8_t)cp);
    }
    if (cp < 0x800U) {
        if (json_str_push(buf, len, cap, (uint8_t)(0xC0U | (cp >> 6))) != 0) return -1;
        return json_str_push(buf, len, cap, (uint8_t)(0x80U | (cp & 0x3FU)));
    }
    if (cp < 0x10000U) {
        if (json_str_push(buf, len, cap, (uint8_t)(0xE0U | (cp >> 12))) != 0) return -1;
        if (json_str_push(buf, len, cap, (uint8_t)(0x80U | ((cp >> 6) & 0x3FU))) != 0) return -1;
        return json_str_push(buf, len, cap, (uint8_t)(0x80U | (cp & 0x3FU)));
    }
    if (json_str_push(buf, len, cap, (uint8_t)(0xF0U | (cp >> 18))) != 0) return -1;
    if (json_str_push(buf, len, cap, (uint8_t)(0x80U | ((cp >> 12) & 0x3FU))) != 0) return -1;
    if (json_str_push(buf, len, cap, (uint8_t)(0x80U | ((cp >> 6) & 0x3FU))) != 0) return -1;
    return json_str_push(buf, len, cap, (uint8_t)(0x80U | (cp & 0x3FU)));
}

static int json_parse_string(const art_io_peer_t *p, size_t start,
                             char **out_str, size_t *out_end) {
    if (out_str) *out_str = NULL;
    if (!p || !p->buf || start >= p->len) return -1;
    uint8_t first = p->buf[start];
    if (first == '"' || (p->json_lenient && first == '\'')) {
        uint8_t quote = first;
        size_t i = start + 1;
        char *buf = NULL;
        size_t len = 0, cap = 0;
        if (out_str) {
            cap = 64;
            buf = (char *)malloc(cap);
            if (!buf) return -1;
        }
        while (i < p->len) {
            uint8_t c = p->buf[i++];
            if (c == quote) {
                if (out_str) {
                    buf[len] = '\0';
                    *out_str = buf;
                }
                if (out_end) *out_end = i;
                return 0;
            }
            if (c == '\\') {
                if (i >= p->len) { free(buf); return -1; }
                uint8_t esc = p->buf[i++];
                switch (esc) {
                    case '"':  if (json_str_push(out_str ? &buf : NULL, &len, &cap, '"') != 0) { free(buf); return -1; } break;
                    case '\\': if (json_str_push(out_str ? &buf : NULL, &len, &cap, '\\') != 0) { free(buf); return -1; } break;
                    case '/':  if (json_str_push(out_str ? &buf : NULL, &len, &cap, '/') != 0) { free(buf); return -1; } break;
                    case '\'': if (json_str_push(out_str ? &buf : NULL, &len, &cap, '\'') != 0) { free(buf); return -1; } break;
                    case 'b':  if (json_str_push(out_str ? &buf : NULL, &len, &cap, '\b') != 0) { free(buf); return -1; } break;
                    case 'f':  if (json_str_push(out_str ? &buf : NULL, &len, &cap, '\f') != 0) { free(buf); return -1; } break;
                    case 'n':  if (json_str_push(out_str ? &buf : NULL, &len, &cap, '\n') != 0) { free(buf); return -1; } break;
                    case 'r':  if (json_str_push(out_str ? &buf : NULL, &len, &cap, '\r') != 0) { free(buf); return -1; } break;
                    case 't':  if (json_str_push(out_str ? &buf : NULL, &len, &cap, '\t') != 0) { free(buf); return -1; } break;
                    case 'u': {
                        if (i + 4 > p->len) { free(buf); return -1; }
                        int h0 = json_hex_val(p->buf[i]);
                        int h1 = json_hex_val(p->buf[i + 1]);
                        int h2 = json_hex_val(p->buf[i + 2]);
                        int h3 = json_hex_val(p->buf[i + 3]);
                        if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) { free(buf); return -1; }
                        uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                        i += 4;
                        if (cp >= 0xD800U && cp <= 0xDBFFU &&
                            i + 6 <= p->len && p->buf[i] == '\\' && p->buf[i + 1] == 'u') {
                            int l0 = json_hex_val(p->buf[i + 2]);
                            int l1 = json_hex_val(p->buf[i + 3]);
                            int l2 = json_hex_val(p->buf[i + 4]);
                            int l3 = json_hex_val(p->buf[i + 5]);
                            if (l0 >= 0 && l1 >= 0 && l2 >= 0 && l3 >= 0) {
                                uint32_t low = (uint32_t)((l0 << 12) | (l1 << 8) | (l2 << 4) | l3);
                                if (low >= 0xDC00U && low <= 0xDFFFU) {
                                    cp = 0x10000U + ((cp - 0xD800U) << 10) + (low - 0xDC00U);
                                    i += 6;
                                }
                            }
                        }
                        if (json_str_push_utf8(out_str ? &buf : NULL, &len, &cap, cp) != 0) { free(buf); return -1; }
                        break;
                    }
                    default:
                        if (!p->json_lenient) { free(buf); return -1; }
                        if (json_str_push(out_str ? &buf : NULL, &len, &cap, esc) != 0) { free(buf); return -1; }
                        break;
                }
            } else {
                if (json_str_push(out_str ? &buf : NULL, &len, &cap, c) != 0) { free(buf); return -1; }
            }
        }
        free(buf);
        return -1;
    }
    if (p->json_lenient && !json_is_delim(first)) {
        size_t i = start;
        while (i < p->len && !json_is_delim(p->buf[i])) i++;
        if (out_str) {
            size_t n = i - start;
            char *buf = (char *)malloc(n + 1);
            if (!buf) return -1;
            memcpy(buf, p->buf + start, n);
            buf[n] = '\0';
            *out_str = buf;
        }
        if (out_end) *out_end = i;
        return 0;
    }
    return -1;
}

static art_value_t json_token_singleton(art_vm_t *vm, json_tok_t tok) {
    art_value_t tv = art_val_obj(NULL);
    if (tok >= JTOK_BEGIN_ARRAY && tok <= JTOK_END_DOCUMENT) {
        (void)art_vm_get_static_field(vm, "Landroid/util/JsonToken;",
                                      k_net_json_token_names[(int)tok], &tv);
    }
    return tv;
}

static int json_read_number_or_string(art_vm_t *vm, art_io_peer_t *p,
                                      char **out_str, size_t *out_end) {
    char err[128];
    size_t tok_pos = 0;
    json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
    if (tok == JTOK_ERROR) {
        art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
        return -1;
    }
    if (tok == JTOK_NUMBER) {
        size_t end_pos = tok_pos;
        if (!json_scan_number(p, tok_pos, &end_pos) || end_pos <= tok_pos) {
            art_vm_throw(vm, "Ljava/io/IOException;", "Malformed JSON number");
            return -1;
        }
        size_t n = end_pos - tok_pos;
        char *s = (char *)malloc(n + 1);
        if (!s) {
            art_vm_throw(vm, "Ljava/lang/OutOfMemoryError;", "JsonReader");
            return -1;
        }
        memcpy(s, p->buf + tok_pos, n);
        s[n] = '\0';
        *out_str = s;
        *out_end = end_pos;
        return 0;
    }
    if (tok == JTOK_STRING) {
        size_t end_pos = tok_pos;
        if (json_parse_string(p, tok_pos, out_str, &end_pos) != 0) {
            art_vm_throw(vm, "Ljava/io/IOException;", "Malformed JSON string");
            return -1;
        }
        *out_end = end_pos;
        return 0;
    }
    art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected a number or string");
    return -1;
}

/* --- java.security.MessageDigest (OpenSSL EVP) --- */

static int md_ieq(const char *a, const char *b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static const EVP_MD *md_lookup_alg(const char *name, const char **canon_out) {
    if (!name || !*name) return NULL;
    if (md_ieq(name, "MD5")) {
        if (canon_out) *canon_out = "MD5";
        return EVP_md5();
    }
    if (md_ieq(name, "SHA-1") || md_ieq(name, "SHA1") || md_ieq(name, "SHA")) {
        if (canon_out) *canon_out = "SHA-1";
        return EVP_sha1();
    }
    if (md_ieq(name, "SHA-224") || md_ieq(name, "SHA224")) {
        if (canon_out) *canon_out = "SHA-224";
        return EVP_sha224();
    }
    if (md_ieq(name, "SHA-256") || md_ieq(name, "SHA256")) {
        if (canon_out) *canon_out = "SHA-256";
        return EVP_sha256();
    }
    if (md_ieq(name, "SHA-384") || md_ieq(name, "SHA384")) {
        if (canon_out) *canon_out = "SHA-384";
        return EVP_sha384();
    }
    if (md_ieq(name, "SHA-512") || md_ieq(name, "SHA512")) {
        if (canon_out) *canon_out = "SHA-512";
        return EVP_sha512();
    }
    return NULL;
}

static void md_update_jbytes(EVP_MD_CTX *ctx, const art_object_t *ba, int32_t off, int32_t len) {
    if (!ctx || !ba || ba->kind != ART_OBJ_ARRAY || len <= 0) return;
    if (off < 0) off = 0;
    if (off >= ba->array_len) return;
    if (off + len > ba->array_len) len = ba->array_len - off;
    uint8_t chunk[256];
    int32_t pos = 0;
    while (pos < len) {
        int32_t n = len - pos;
        if (n > (int32_t)sizeof(chunk)) n = (int32_t)sizeof(chunk);
        for (int32_t i = 0; i < n; i++) {
            chunk[i] = (uint8_t)(ba->array_data[off + pos + i].v.i & 0xFF);
        }
        (void)EVP_DigestUpdate(ctx, chunk, (size_t)n);
        pos += n;
    }
}

static int art_invoke_message_digest(art_vm_t *vm,
                                     const char *method_name,
                                     art_object_t *this_obj,
                                     const art_value_t *args,
                                     int arg_count,
                                     art_value_t *out_ret) {
    if (strcmp(method_name, "getInstance") == 0 && arg_count >= 1) {
        const char *alg_str = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                              ? art_obj_get_string(args[0].v.l) : NULL;
        const char *canon = NULL;
        const EVP_MD *md = md_lookup_alg(alg_str, &canon);
        if (!md) {
            art_vm_throw(vm, "Ljava/security/NoSuchAlgorithmException;",
                         alg_str ? alg_str : "null");
            return 1;
        }
        art_object_t *obj = art_vm_new_object(vm, "Ljava/security/MessageDigest;");
        art_io_peer_t *p = io_peer_alloc(ART_IO_DIGEST);
        if (!obj || !p) {
            free(p);
            art_vm_throw(vm, "Ljava/lang/OutOfMemoryError;", "MessageDigest");
            return 1;
        }
        p->md_ctx = art_evp_md_ctx_new();
        p->md_alg = md;
        snprintf(p->md_name, sizeof(p->md_name), "%s", canon ? canon : alg_str);
        if (!p->md_ctx || EVP_DigestInit_ex(p->md_ctx, md, NULL) != 1) {
            art_evp_md_ctx_free(p->md_ctx);
            free(p);
            art_vm_throw(vm, "Ljava/security/NoSuchAlgorithmException;",
                         alg_str ? alg_str : "init failed");
            return 1;
        }
        obj->native_peer = p;
        if (out_ret) *out_ret = art_val_obj(obj);
        return 1;
    }
    if (strcmp(method_name, "isEqual") == 0 && arg_count >= 2) {
        art_object_t *a = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        art_object_t *b = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
        int eq = 0;
        if (a == b) {
            eq = 1;
        } else if (a && b && a->kind == ART_OBJ_ARRAY && b->kind == ART_OBJ_ARRAY &&
                   a->array_len == b->array_len) {
            uint8_t diff = 0;
            for (int32_t i = 0; i < a->array_len; i++) {
                diff |= (uint8_t)((a->array_data[i].v.i ^ b->array_data[i].v.i) & 0xFF);
            }
            eq = (diff == 0) ? 1 : 0;
        }
        if (out_ret) *out_ret = art_val_int(eq);
        return 1;
    }

    art_io_peer_t *p = io_peer_get(this_obj);
    if (!p || p->kind != ART_IO_DIGEST || !p->md_ctx || !p->md_alg) {
        if (strcmp(method_name, "getDigestLength") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        return 0;
    }

    if (strcmp(method_name, "getDigestLength") == 0) {
        if (out_ret) *out_ret = art_val_int((int32_t)EVP_MD_size(p->md_alg));
        return 1;
    }
    if (strcmp(method_name, "getAlgorithm") == 0) {
        if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, p->md_name));
        return 1;
    }
    if (strcmp(method_name, "update") == 0 && arg_count >= 1) {
        if (args[0].kind == ART_VAL_INT) {
            uint8_t b = (uint8_t)(args[0].v.i & 0xFF);
            (void)EVP_DigestUpdate(p->md_ctx, &b, 1);
            return 1;
        }
        if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            art_object_t *arg0 = args[0].v.l;
            if (arg0->kind == ART_OBJ_ARRAY) {
                int32_t off = (arg_count >= 2) ? args[1].v.i : 0;
                int32_t len = (arg_count >= 3) ? args[2].v.i : (arg0->array_len - off);
                md_update_jbytes(p->md_ctx, arg0, off, len);
                return 1;
            }
            /* java.nio.ByteBuffer */
            art_value_t bv = art_val_obj(NULL), ov = art_val_int(0);
            art_value_t pv = art_val_int(0), lv = art_val_int(0);
            art_obj_get_field(arg0, "__buf", &bv);
            art_obj_get_field(arg0, "__byteOffset", &ov);
            art_obj_get_field(arg0, "__pos", &pv);
            art_obj_get_field(arg0, "__limit", &lv);
            if (bv.v.l && bv.v.l->kind == ART_OBJ_ARRAY && lv.v.i > pv.v.i) {
                md_update_jbytes(p->md_ctx, bv.v.l, ov.v.i + pv.v.i, lv.v.i - pv.v.i);
                art_obj_set_field(arg0, "__pos", art_val_int(lv.v.i));
            }
            return 1;
        }
        return 1;
    }
    if (strcmp(method_name, "digest") == 0) {
        if (arg_count >= 3 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
            args[0].v.l->kind == ART_OBJ_ARRAY) {
            art_object_t *ba = args[0].v.l;
            int32_t off = args[1].v.i;
            int32_t len = args[2].v.i;
            int32_t md_sz = (int32_t)EVP_MD_size(p->md_alg);
            if (off < 0 || len < md_sz || off + md_sz > ba->array_len) {
                art_vm_throw(vm, "Ljava/security/DigestException;", "buffer too small for digest");
                return 1;
            }
            uint8_t out[EVP_MAX_MD_SIZE];
            unsigned int out_len = 0;
            (void)EVP_DigestFinal_ex(p->md_ctx, out, &out_len);
            (void)EVP_DigestInit_ex(p->md_ctx, p->md_alg, NULL);
            for (unsigned int i = 0; i < out_len && (int32_t)i < len; i++) {
                ba->array_data[off + (int32_t)i] = art_val_int((int8_t)out[i]);
            }
            if (out_ret) *out_ret = art_val_int((int32_t)out_len);
            return 1;
        }
        if (arg_count == 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
            args[0].v.l->kind == ART_OBJ_ARRAY) {
            md_update_jbytes(p->md_ctx, args[0].v.l, 0, args[0].v.l->array_len);
        }
        uint8_t out[EVP_MAX_MD_SIZE];
        unsigned int out_len = 0;
        (void)EVP_DigestFinal_ex(p->md_ctx, out, &out_len);
        (void)EVP_DigestInit_ex(p->md_ctx, p->md_alg, NULL);
        art_object_t *res = art_vm_new_array(vm, "B", (int32_t)out_len);
        if (res) {
            for (unsigned int i = 0; i < out_len; i++) {
                res->array_data[i] = art_val_int((int8_t)out[i]);
            }
        }
        if (out_ret) *out_ret = art_val_obj(res);
        return 1;
    }
    if (strcmp(method_name, "reset") == 0) {
        (void)EVP_DigestInit_ex(p->md_ctx, p->md_alg, NULL);
        return 1;
    }
    if (strcmp(method_name, "clone") == 0) {
        art_object_t *copy = art_vm_new_object(vm, "Ljava/security/MessageDigest;");
        art_io_peer_t *np = io_peer_alloc(ART_IO_DIGEST);
        if (!copy || !np) {
            free(np);
            art_vm_throw(vm, "Ljava/lang/OutOfMemoryError;", "MessageDigest.clone");
            return 1;
        }
        np->md_ctx = art_evp_md_ctx_new();
        np->md_alg = p->md_alg;
        snprintf(np->md_name, sizeof(np->md_name), "%s", p->md_name);
        if (!np->md_ctx || EVP_MD_CTX_copy_ex(np->md_ctx, p->md_ctx) != 1) {
            art_evp_md_ctx_free(np->md_ctx);
            free(np);
            art_vm_throw(vm, "Ljava/lang/CloneNotSupportedException;", "EVP_MD_CTX_copy_ex failed");
            return 1;
        }
        copy->native_peer = np;
        if (out_ret) *out_ret = art_val_obj(copy);
        return 1;
    }
    if (strcmp(method_name, "toString") == 0) {
        char buf[64];
        snprintf(buf, sizeof(buf), "%s Message Digest", p->md_name);
        if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, buf));
        return 1;
    }
    return 0;
}

/* --- Main Dispatcher for Net, IO, Zip, Threads, Handlers, Concurrency --- */

int art_net_io_invoke(art_vm_t *vm,
                      const char *class_desc,
                      const char *method_name,
                      const char *method_sig,
                      art_object_t *this_obj,
                      const art_value_t *args,
                      int arg_count,
                      art_value_t *out_ret) {
    (void)method_sig;

    /* === 1. java.lang.Thread & android.os.HandlerThread === */
    if (strcmp(class_desc, "Ljava/lang/Thread;") == 0 ||
        strcmp(class_desc, "Landroid/os/HandlerThread;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            for (int i = 0; i < arg_count; i++) {
                if (args[i].kind == ART_VAL_OBJECT && args[i].v.l) {
                    if (args[i].v.l->kind == ART_OBJ_STRING) {
                        art_obj_set_field(this_obj, "name", args[i]);
                    } else {
                        art_obj_set_field(this_obj, "__runnable", args[i]);
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "start") == 0 && this_obj) {
            if (strcmp(this_obj->class_desc, "Landroid/os/HandlerThread;") == 0 ||
                art_obj_is_instance_of(vm, this_obj, "Landroid/os/HandlerThread;")) {
                art_value_t lv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__looper", &lv) != 0 || !lv.v.l) {
                    art_object_t *looper = art_vm_new_object(vm, "Landroid/os/Looper;");
                    if (looper) {
                        art_obj_set_field(looper, "__thread", art_val_obj(this_obj));
                    }
                    art_obj_set_field(this_obj, "__looper", art_val_obj(looper));
                } else {
                    art_obj_set_field(lv.v.l, "__thread", art_val_obj(this_obj));
                }
                return 1;
            }
            art_value_t started = art_val_int(0);
            if (art_obj_get_field(this_obj, "__started", &started) == 0 && started.v.i) {
                return 1;
            }
            art_obj_set_field(this_obj, "__started", art_val_int(1));
            art_value_t rv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__runnable", &rv);
            (void)art_vm_spawn_thread(vm, this_obj, rv.v.l);
            return 1;
        }
        if (strcmp(method_name, "getLooper") == 0 && this_obj) {
            art_value_t lv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__looper", &lv) != 0 || !lv.v.l) {
                art_object_t *looper = art_vm_new_object(vm, "Landroid/os/Looper;");
                if (looper) {
                    art_obj_set_field(looper, "__thread", art_val_obj(this_obj));
                }
                lv = art_val_obj(looper);
                art_obj_set_field(this_obj, "__looper", lv);
            } else {
                art_obj_set_field(lv.v.l, "__thread", art_val_obj(this_obj));
            }
            if (out_ret) *out_ret = lv;
            return 1;
        }
        if (strcmp(method_name, "sleep") == 0 && arg_count >= 1) {
            int64_t ms = (args[0].kind == ART_VAL_LONG) ? args[0].v.j : (int64_t)args[0].v.i;
            if (ms > 0) {
                int saved = art_vm_unlock_all(vm);
                int64_t end_ms = art_vm_now_ms() + ms;
                while (!vm->shutting_down) {
                    int64_t rem = end_ms - art_vm_now_ms();
                    if (rem <= 0) break;
                    int64_t chunk = (rem > 20) ? 20 : rem;
                    struct timespec ts;
                    ts.tv_sec = (time_t)(chunk / 1000);
                    ts.tv_nsec = (long)((chunk % 1000) * 1000000L);
                    nanosleep(&ts, NULL);
                }
                art_vm_relock_all(vm, saved);
            }
            return 1;
        }
        if (strcmp(method_name, "currentThread") == 0) {
            art_thread_slot_t *tls = art_vm_tls(vm);
            if (tls && tls->thread_obj) {
                if (out_ret) *out_ret = art_val_obj(tls->thread_obj);
                return 1;
            }
            if (!vm->main_thread_obj) {
                vm->main_thread_obj = art_vm_new_object(vm, "Ljava/lang/Thread;");
                art_obj_set_field(vm->main_thread_obj, "name", art_val_obj(art_vm_new_string(vm, "main")));
            }
            if (out_ret) *out_ret = art_val_obj(vm->main_thread_obj);
            return 1;
        }
        if (strcmp(method_name, "run") == 0 && this_obj) {
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__runnable", &rv) == 0 && rv.v.l) {
                art_value_t dummy = art_val_void();
                (void)art_vm_invoke_resolved(vm, rv.v.l->class_desc, "run", "()V",
                                             rv.v.l, NULL, 0, 0, &dummy);
            }
            return 1;
        }
        if (strcmp(method_name, "getDefaultUncaughtExceptionHandler") == 0) {
            art_value_t v = art_val_obj(NULL);
            (void)art_vm_get_static_field(vm, "Ljava/lang/Thread;", "__defaultUEH", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setDefaultUncaughtExceptionHandler") == 0 && arg_count >= 1) {
            (void)art_vm_set_static_field(vm, "Ljava/lang/Thread;", "__defaultUEH", args[0]);
            return 1;
        }
        if (strcmp(method_name, "isAlive") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "join") == 0 || strcmp(method_name, "yield") == 0) {
            art_vm_yield_lock(vm);
            return 1;
        }
    }

    /* === 2. android.os.Handler, Looper, Message === */
    if (strcmp(class_desc, "Landroid/os/Handler;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int has_looper = 0;
            if (arg_count >= 2) {
                if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                    if (strcmp(args[0].v.l->class_desc, "Landroid/os/Looper;") == 0) {
                        art_obj_set_field(this_obj, "__looper", args[0]);
                        has_looper = 1;
                    } else {
                        art_obj_set_field(this_obj, "__callback", args[0]);
                    }
                }
                if (args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                    art_obj_set_field(this_obj, "__callback", args[1]);
                }
            } else if (arg_count == 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (strcmp(args[0].v.l->class_desc, "Landroid/os/Looper;") == 0) {
                    art_obj_set_field(this_obj, "__looper", args[0]);
                    has_looper = 1;
                } else {
                    art_obj_set_field(this_obj, "__callback", args[0]);
                }
            }
            if (!has_looper) {
                art_thread_slot_t *tls = art_vm_tls(vm);
                if (tls && tls->thread_obj) {
                    art_value_t tlv = art_val_obj(NULL);
                    if (art_obj_get_field(tls->thread_obj, "__looper", &tlv) == 0 && tlv.v.l) {
                        art_obj_set_field(this_obj, "__looper", tlv);
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "getLooper") == 0) {
            art_value_t lv = art_val_obj(NULL);
            if (!this_obj || art_obj_get_field(this_obj, "__looper", &lv) != 0 || !lv.v.l) {
                if (!vm->main_looper_obj) vm->main_looper_obj = art_vm_new_object(vm, "Landroid/os/Looper;");
                lv = art_val_obj(vm->main_looper_obj);
            }
            if (out_ret) *out_ret = lv;
            return 1;
        }
        if (strcmp(method_name, "post") == 0 && arg_count >= 1) {
            art_vm_post_message(vm, this_obj, args[0].v.l, NULL, 0, 0);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "postDelayed") == 0 && arg_count >= 2) {
            int64_t delay = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
            art_vm_post_message(vm, this_obj, args[0].v.l, NULL, 0, delay);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "postAtFrontOfQueue") == 0 && arg_count >= 1) {
            art_vm_post_message(vm, this_obj, args[0].v.l, NULL, 0, 0);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "sendEmptyMessage") == 0 && arg_count >= 1) {
            art_vm_post_message(vm, this_obj, NULL, NULL, args[0].v.i, 0);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "sendEmptyMessageDelayed") == 0 && arg_count >= 2) {
            int64_t delay = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
            art_vm_post_message(vm, this_obj, NULL, NULL, args[0].v.i, delay);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "sendMessage") == 0 && arg_count >= 1 && args[0].v.l) {
            art_value_t wv = art_val_int(0);
            art_obj_get_field(args[0].v.l, "what", &wv);
            art_vm_post_message(vm, this_obj, NULL, args[0].v.l, wv.v.i, 0);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "sendMessageDelayed") == 0 && arg_count >= 2 && args[0].v.l) {
            art_value_t wv = art_val_int(0);
            art_obj_get_field(args[0].v.l, "what", &wv);
            int64_t delay = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
            art_vm_post_message(vm, this_obj, NULL, args[0].v.l, wv.v.i, delay);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "obtainMessage") == 0) {
            art_object_t *m = art_vm_new_object(vm, "Landroid/os/Message;");
            if (m) {
                art_obj_set_field(m, "__target", art_val_obj(this_obj));
                if (arg_count >= 1) art_obj_set_field(m, "what", args[0]);
                if (arg_count == 2) art_obj_set_field(m, "obj", args[1]);
                else if (arg_count >= 3) {
                    art_obj_set_field(m, "arg1", args[1]);
                    art_obj_set_field(m, "arg2", args[2]);
                    if (arg_count >= 4) art_obj_set_field(m, "obj", args[3]);
                }
            }
            if (out_ret) *out_ret = art_val_obj(m);
            return 1;
        }
        if (strcmp(method_name, "removeCallbacks") == 0 && arg_count >= 1) {
            art_vm_remove_messages(vm, this_obj, args[0].v.l, 0, 0, 0);
            return 1;
        }
        if (strcmp(method_name, "removeMessages") == 0 && arg_count >= 1) {
            art_vm_remove_messages(vm, this_obj, NULL, args[0].v.i, 1, 0);
            return 1;
        }
        if (strcmp(method_name, "removeCallbacksAndMessages") == 0) {
            art_vm_remove_messages(vm, this_obj, NULL, 0, 0, 1);
            return 1;
        }
        if (strcmp(method_name, "hasMessages") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(art_vm_has_messages(vm, this_obj, args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "handleMessage") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/Message;") == 0) {
        if (strcmp(method_name, "obtain") == 0) {
            art_object_t *m = art_vm_new_object(vm, "Landroid/os/Message;");
            if (m && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT) {
                art_obj_set_field(m, "__target", args[0]);
                if (arg_count >= 2) art_obj_set_field(m, "what", args[1]);
                if (arg_count == 3) art_obj_set_field(m, "obj", args[2]);
            }
            if (out_ret) *out_ret = art_val_obj(m);
            return 1;
        }
        if (strcmp(method_name, "sendToTarget") == 0 && this_obj) {
            art_value_t tv = art_val_obj(NULL), wv = art_val_int(0);
            art_obj_get_field(this_obj, "__target", &tv);
            art_obj_get_field(this_obj, "what", &wv);
            if (tv.v.l) {
                art_vm_post_message(vm, tv.v.l, NULL, this_obj, wv.v.i, 0);
            }
            return 1;
        }
    }

    /* === 3. java.util.concurrent (CountDownLatch, BlockingQueues, ExecutorService) === */
    if (strcmp(class_desc, "Ljava/util/concurrent/CountDownLatch;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__count", art_val_int(args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "countDown") == 0 && this_obj) {
            art_value_t cv = art_val_int(0);
            art_obj_get_field(this_obj, "__count", &cv);
            if (cv.v.i > 0) art_obj_set_field(this_obj, "__count", art_val_int(cv.v.i - 1));
            art_vm_notify_cond(vm);
            return 1;
        }
        if (strcmp(method_name, "getCount") == 0 && this_obj) {
            art_value_t cv = art_val_int(0);
            art_obj_get_field(this_obj, "__count", &cv);
            if (out_ret) *out_ret = art_val_long((int64_t)cv.v.i);
            return 1;
        }
        if (strcmp(method_name, "await") == 0 && this_obj) {
            int64_t deadline = (arg_count >= 1) ? (art_vm_now_ms() + (args[0].v.j > 0 ? args[0].v.j : 1000)) : 0;
            while (!vm->shutting_down) {
                art_value_t cv = art_val_int(0);
                art_obj_get_field(this_obj, "__count", &cv);
                if (cv.v.i <= 0) {
                    if (out_ret) *out_ret = art_val_int(1);
                    return 1;
                }
                if (deadline > 0 && art_vm_now_ms() >= deadline) {
                    if (out_ret) *out_ret = art_val_int(0);
                    return 1;
                }
                art_vm_wait_cond(vm, 50);
            }
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/LinkedBlockingQueue;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/PriorityBlockingQueue;") == 0 ||
        strcmp(class_desc, "Ljava/util/PriorityQueue;") == 0 ||
        strcmp(class_desc, "Ljava/util/Queue;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if ((strcmp(method_name, "put") == 0 || strcmp(method_name, "offer") == 0 ||
             strcmp(method_name, "add") == 0) && this_obj && arg_count >= 1) {
            if (this_obj->map_count >= this_obj->map_cap) {
                size_t ncap = this_obj->map_cap ? this_obj->map_cap * 2 : 16;
                art_value_t *nv = (art_value_t *)realloc(this_obj->map_vals, ncap * sizeof(art_value_t));
                if (nv) { this_obj->map_vals = nv; this_obj->map_cap = ncap; }
            }
            if (this_obj->map_count < this_obj->map_cap) {
                this_obj->map_vals[this_obj->map_count++] = args[0];
            }
            art_vm_notify_cond(vm);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "take") == 0 && this_obj) {
            while (!vm->shutting_down && this_obj->map_count == 0) {
                art_vm_wait_cond(vm, 50);
            }
            art_value_t res = art_val_obj(NULL);
            if (this_obj->map_count > 0) {
                res = this_obj->map_vals[0];
                memmove(&this_obj->map_vals[0], &this_obj->map_vals[1],
                        (this_obj->map_count - 1) * sizeof(art_value_t));
                this_obj->map_count--;
            }
            if (out_ret) *out_ret = res;
            return 1;
        }
        if ((strcmp(method_name, "poll") == 0 || strcmp(method_name, "remove") == 0) && this_obj) {
            if (this_obj->map_count == 0 && arg_count >= 1 && args[0].v.j > 0) {
                int64_t end_ms = art_vm_now_ms() + (args[0].v.j > 5000 ? 5000 : args[0].v.j);
                while (!vm->shutting_down && this_obj->map_count == 0 && art_vm_now_ms() < end_ms) {
                    art_vm_wait_cond(vm, 30);
                }
            }
            art_value_t res = art_val_obj(NULL);
            if (this_obj->map_count > 0) {
                res = this_obj->map_vals[0];
                memmove(&this_obj->map_vals[0], &this_obj->map_vals[1],
                        (this_obj->map_count - 1) * sizeof(art_value_t));
                this_obj->map_count--;
            }
            if (out_ret) *out_ret = res;
            return 1;
        }
        if (strcmp(method_name, "peek") == 0 && this_obj) {
            if (out_ret) *out_ret = (this_obj->map_count > 0) ? this_obj->map_vals[0] : art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "size") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int((int32_t)this_obj->map_count);
            return 1;
        }
        if (strcmp(method_name, "isEmpty") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int(this_obj->map_count == 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "clear") == 0 && this_obj) {
            this_obj->map_count = 0;
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/Executors;") == 0) {
        if (strcmp(method_name, "newSingleThreadScheduledExecutor") == 0 ||
            strcmp(method_name, "newScheduledThreadPool") == 0 ||
            strcmp(method_name, "newSingleThreadExecutor") == 0 ||
            strcmp(method_name, "newFixedThreadPool") == 0 ||
            strcmp(method_name, "newCachedThreadPool") == 0) {
            if (out_ret) {
                *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/ScheduledThreadPoolExecutor;"));
            }
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/ExecutorService;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/Executor;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/AbstractExecutorService;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ThreadPoolExecutor;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ScheduledExecutorService;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ScheduledThreadPoolExecutor;") == 0) {
        if (strcmp(method_name, "<init>") == 0) {
            if (this_obj) {
                if (arg_count >= 1 && args[0].kind == ART_VAL_INT) {
                    art_obj_set_field(this_obj, "__corePoolSize", args[0]);
                }
                if (arg_count >= 2 && args[1].kind == ART_VAL_INT) {
                    art_obj_set_field(this_obj, "__maxPoolSize", args[1]);
                }
                if (arg_count >= 5 && args[4].kind == ART_VAL_OBJECT && args[4].v.l) {
                    art_obj_set_field(this_obj, "__queue", args[4]);
                }
                if (arg_count >= 6 && args[5].kind == ART_VAL_OBJECT && args[5].v.l) {
                    art_obj_set_field(this_obj, "__threadFactory", args[5]);
                }
                if (arg_count >= 7 && args[6].kind == ART_VAL_OBJECT && args[6].v.l) {
                    art_obj_set_field(this_obj, "__rejectedHandler", args[6]);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "execute") == 0 && arg_count >= 1 && args[0].v.l) {
            art_object_t *t = art_vm_new_object(vm, "Ljava/lang/Thread;");
            if (art_vm_spawn_thread(vm, t, args[0].v.l) != 0) {
                art_vm_post_message(vm, NULL, args[0].v.l, NULL, 0, 0);
            }
            return 1;
        }
        if (strcmp(method_name, "submit") == 0 && arg_count >= 1 && args[0].v.l) {
            art_object_t *task = args[0].v.l;
            art_object_t *ft = art_vm_new_object(vm, "Ljava/util/concurrent/FutureTask;");
            if (ft) {
                int is_call = (art_vm_find_dex_method(vm, task->class_desc,
                                                      "call", "()Ljava/lang/Object;", 1) != NULL);
                art_obj_set_field(ft, "__task", args[0]);
                art_obj_set_field(ft, "__done", art_val_int(0));
                art_obj_set_field(ft, "__running", art_val_int(0));
                art_obj_set_field(ft, "__result", art_val_obj(NULL));
                if (!is_call) {
                    art_obj_set_field(ft, "__is_runnable", art_val_int(1));
                    art_obj_set_field(ft, "__fixed_result",
                                      (arg_count >= 2) ? args[1] : art_val_obj(NULL));
                }
                art_object_t *t = art_vm_new_object(vm, "Ljava/lang/Thread;");
                if (art_vm_spawn_thread(vm, t, ft) != 0) {
                    art_vm_post_message(vm, NULL, ft, NULL, 0, 0);
                }
            }
            if (out_ret) *out_ret = art_val_obj(ft);
            return 1;
        }
        if ((strcmp(method_name, "schedule") == 0 ||
             strcmp(method_name, "scheduleAtFixedRate") == 0 ||
             strcmp(method_name, "scheduleWithFixedDelay") == 0) &&
            arg_count >= 2 && args[0].v.l) {
            int64_t delay = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
            art_vm_post_message(vm, NULL, args[0].v.l, NULL, 0, delay > 0 ? delay : 0);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/ScheduledFuture;"));
            return 1;
        }
        if (strcmp(method_name, "isShutdown") == 0 || strcmp(method_name, "isTerminated") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "shutdown") == 0) {
            return 1;
        }
        if (strcmp(method_name, "shutdownNow") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
        if (strcmp(method_name, "awaitTermination") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "setRejectedExecutionHandler") == 0) {
            if (this_obj && arg_count >= 1) art_obj_set_field(this_obj, "__rejectedHandler", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getRejectedExecutionHandler") == 0) {
            art_value_t rv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__rejectedHandler", &rv);
            if (out_ret) *out_ret = rv;
            return 1;
        }
        if (strcmp(method_name, "allowCoreThreadTimeOut") == 0) {
            if (this_obj && arg_count >= 1) art_obj_set_field(this_obj, "__allowCoreTimeout", args[0]);
            return 1;
        }
        if (strcmp(method_name, "allowsCoreThreadTimeOut") == 0) {
            art_value_t av = art_val_int(0);
            if (this_obj) art_obj_get_field(this_obj, "__allowCoreTimeout", &av);
            if (out_ret) *out_ret = art_val_int(av.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "prestartCoreThread") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "prestartAllCoreThreads") == 0) {
            art_value_t cv = art_val_int(1);
            if (this_obj) art_obj_get_field(this_obj, "__corePoolSize", &cv);
            if (out_ret) *out_ret = art_val_int(cv.v.i);
            return 1;
        }
        if (strcmp(method_name, "setKeepAliveTime") == 0 || strcmp(method_name, "purge") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getKeepAliveTime") == 0) {
            if (out_ret) *out_ret = art_val_long(60LL);
            return 1;
        }
        if (strcmp(method_name, "setCorePoolSize") == 0) {
            if (this_obj && arg_count >= 1) art_obj_set_field(this_obj, "__corePoolSize", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getCorePoolSize") == 0) {
            art_value_t cv = art_val_int(1);
            if (this_obj) art_obj_get_field(this_obj, "__corePoolSize", &cv);
            if (out_ret) *out_ret = art_val_int(cv.v.i);
            return 1;
        }
        if (strcmp(method_name, "setMaximumPoolSize") == 0) {
            if (this_obj && arg_count >= 1) art_obj_set_field(this_obj, "__maxPoolSize", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getMaximumPoolSize") == 0) {
            art_value_t mv = art_val_int(4);
            if (this_obj) art_obj_get_field(this_obj, "__maxPoolSize", &mv);
            if (out_ret) *out_ret = art_val_int(mv.v.i);
            return 1;
        }
        if (strcmp(method_name, "setThreadFactory") == 0) {
            if (this_obj && arg_count >= 1) art_obj_set_field(this_obj, "__threadFactory", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getThreadFactory") == 0) {
            art_value_t fv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__threadFactory", &fv);
            if (out_ret) *out_ret = fv;
            return 1;
        }
        if (strcmp(method_name, "getPoolSize") == 0 || strcmp(method_name, "getActiveCount") == 0 ||
            strcmp(method_name, "remove") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getCompletedTaskCount") == 0 || strcmp(method_name, "getTaskCount") == 0) {
            if (out_ret) *out_ret = art_val_long(0LL);
            return 1;
        }
        if (strcmp(method_name, "getQueue") == 0) {
            art_value_t qv = art_val_obj(NULL);
            if (this_obj && (art_obj_get_field(this_obj, "__queue", &qv) != 0 || !qv.v.l)) {
                qv = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/LinkedBlockingQueue;"));
                art_obj_set_field(this_obj, "__queue", qv);
            }
            if (out_ret) *out_ret = qv;
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/Future;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/FutureTask;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ScheduledFuture;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__task", args[0]);
            art_obj_set_field(this_obj, "__done", art_val_int(0));
            art_obj_set_field(this_obj, "__running", art_val_int(0));
            art_obj_set_field(this_obj, "__result", art_val_obj(NULL));
            if (arg_count >= 2) {
                art_obj_set_field(this_obj, "__is_runnable", art_val_int(1));
                art_obj_set_field(this_obj, "__fixed_result", args[1]);
            }
            return 1;
        }
        if (strcmp(method_name, "run") == 0 && this_obj) {
            art_value_t dv = art_val_int(0), rv = art_val_int(0);
            art_obj_get_field(this_obj, "__done", &dv);
            art_obj_get_field(this_obj, "__running", &rv);
            if (!dv.v.i && !rv.v.i) {
                art_obj_set_field(this_obj, "__running", art_val_int(1));
                art_value_t tv = art_val_obj(NULL), ir = art_val_int(0), fr = art_val_obj(NULL);
                art_obj_get_field(this_obj, "__task", &tv);
                art_obj_get_field(this_obj, "__is_runnable", &ir);
                art_obj_get_field(this_obj, "__fixed_result", &fr);
                art_value_t res = art_val_obj(NULL);
                if (tv.v.l) {
                    if (ir.v.i) {
                        art_value_t dummy = art_val_void();
                        if (art_vm_call_method(vm, tv.v.l, "run", "()V", NULL, 0, &dummy) != 0) {
                            art_vm_clear_exception(vm);
                        }
                        res = fr;
                    } else {
                        if (art_vm_call_method(vm, tv.v.l, "call", "()Ljava/lang/Object;", NULL, 0, &res) != 0) {
                            art_vm_clear_exception(vm);
                            res = art_val_obj(NULL);
                        }
                    }
                }
                art_obj_set_field(this_obj, "__result", res);
                art_obj_set_field(this_obj, "__done", art_val_int(1));
                art_obj_set_field(this_obj, "__running", art_val_int(0));
                art_vm_notify_cond(vm);
            }
            return 1;
        }
        if (strcmp(method_name, "cancel") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "isDone") == 0) {
            int32_t done = 1;
            if (this_obj) {
                art_value_t tv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__task", &tv) == 0 && tv.v.l) {
                    art_value_t dv = art_val_int(0);
                    art_obj_get_field(this_obj, "__done", &dv);
                    done = dv.v.i ? 1 : 0;
                }
            }
            if (out_ret) *out_ret = art_val_int(done);
            return 1;
        }
        if (strcmp(method_name, "isCancelled") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "get") == 0) {
            art_value_t res = art_val_obj(NULL);
            if (this_obj) {
                art_value_t dv = art_val_int(0), rv = art_val_int(0), tv = art_val_obj(NULL);
                art_obj_get_field(this_obj, "__done", &dv);
                art_obj_get_field(this_obj, "__running", &rv);
                art_obj_get_field(this_obj, "__task", &tv);
                if (!dv.v.i && !rv.v.i && tv.v.l) {
                    art_obj_set_field(this_obj, "__running", art_val_int(1));
                    art_value_t ir = art_val_int(0), fr = art_val_obj(NULL);
                    art_obj_get_field(this_obj, "__is_runnable", &ir);
                    art_obj_get_field(this_obj, "__fixed_result", &fr);
                    if (ir.v.i) {
                        art_value_t dummy = art_val_void();
                        if (art_vm_call_method(vm, tv.v.l, "run", "()V", NULL, 0, &dummy) != 0) {
                            art_vm_clear_exception(vm);
                        }
                        res = fr;
                    } else {
                        if (art_vm_call_method(vm, tv.v.l, "call", "()Ljava/lang/Object;", NULL, 0, &res) != 0) {
                            art_vm_clear_exception(vm);
                            res = art_val_obj(NULL);
                        }
                    }
                    art_obj_set_field(this_obj, "__result", res);
                    art_obj_set_field(this_obj, "__done", art_val_int(1));
                    art_obj_set_field(this_obj, "__running", art_val_int(0));
                    art_vm_notify_cond(vm);
                } else if (!dv.v.i && rv.v.i) {
                    int64_t deadline = art_vm_now_ms() + 5000;
                    while (!dv.v.i && !vm->shutting_down && art_vm_now_ms() < deadline) {
                        art_vm_wait_cond(vm, 50);
                        dv = art_val_int(0);
                        art_obj_get_field(this_obj, "__done", &dv);
                    }
                    art_obj_get_field(this_obj, "__result", &res);
                } else {
                    art_obj_get_field(this_obj, "__result", &res);
                }
            }
            if (out_ret) *out_ret = res;
            return 1;
        }
    }

    /* File.toPath retains the original Java string. Never substitute a
     * default directory for a null or unsupported Path implementation. */
    if (strcmp(class_desc, "Ljava/nio/file/Files;") == 0 &&
        strcmp(method_name, "deleteIfExists") == 0 && arg_count == 1) {
        art_value_t pv = art_val_obj(NULL);
        if (out_ret) *out_ret = art_val_int(0);
        if (args[0].kind != ART_VAL_OBJECT || !args[0].v.l) {
            art_vm_throw(vm, "Ljava/lang/NullPointerException;", "path");
            return 1;
        }
        art_obj_get_field(args[0].v.l, "__nio_path", &pv);
        const char *name = pv.kind == ART_VAL_OBJECT ? art_obj_get_string(pv.v.l) : NULL;
        if (!name) {
            art_vm_throw(vm, "Ljava/nio/file/ProviderMismatchException;", "path");
        } else if (remove(name) == 0) {
            if (out_ret) *out_ret = art_val_int(1);
        } else if (errno != ENOENT) {
            int e = errno;
            const char *type = (e == ENOTEMPTY || e == EEXIST) ? "Ljava/nio/file/DirectoryNotEmptyException;"
                             : (e == EACCES || e == EPERM) ? "Ljava/nio/file/AccessDeniedException;"
                             : "Ljava/nio/file/FileSystemException;";
            art_vm_throw(vm, type, name);
        }
        return 1;
    }

    /* === 4. java.io.File (real POSIX filesystem) === */
    if (strcmp(class_desc, "Ljava/io/File;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            char *pbuf = (char *)malloc(512);
            if (!pbuf) {
                art_obj_set_field(this_obj, "path", art_val_obj(art_vm_new_string(vm, "data/files")));
                return 1;
            }
            snprintf(pbuf, 512U, "data/files");
            if (arg_count == 1 && args[0].v.l) {
                const char *s = art_obj_get_string(args[0].v.l);
                snprintf(pbuf, 512U, "%s", s ? s : "data/files");
            } else if (arg_count >= 2) {
                const char *p1 = NULL;
                if (args[0].v.l) {
                    p1 = art_obj_get_string(args[0].v.l);
                    if (!p1) {
                        art_value_t fv = art_val_obj(NULL);
                        if (art_obj_get_field(args[0].v.l, "path", &fv) == 0) p1 = art_obj_get_string(fv.v.l);
                    }
                }
                const char *p2 = (args[1].v.l) ? art_obj_get_string(args[1].v.l) : "";
                snprintf(pbuf, 512U, "%s/%s", p1 ? p1 : "data/files", p2 ? p2 : "");
            }
            art_obj_set_field(this_obj, "path", art_val_obj(art_vm_new_string(vm, pbuf)));
            free(pbuf);
            return 1;
        }
        art_value_t pv = art_val_obj(NULL);
        if (this_obj) art_obj_get_field(this_obj, "path", &pv);
        const char *path = pv.v.l ? art_obj_get_string(pv.v.l) : "data/files";
        if (strcmp(method_name, "toPath") == 0 && this_obj) {
            art_value_t cached = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__nio_cached", &cached);
            if (cached.kind != ART_VAL_OBJECT || !cached.v.l) {
                cached = art_val_obj(art_vm_new_object(vm, "Ljava/nio/file/Path;"));
                if (!cached.v.l) {
                    art_vm_throw(vm, "Ljava/lang/OutOfMemoryError;", "File.toPath");
                    return 1;
                }
                art_obj_set_field(cached.v.l, "__nio_path", pv);
                art_obj_set_field(this_obj, "__nio_cached", cached);
            }
            if (out_ret) *out_ret = cached;
            return 1;
        }
        if (strcmp(method_name, "getPath") == 0 || strcmp(method_name, "getAbsolutePath") == 0 ||
            strcmp(method_name, "getCanonicalPath") == 0 || strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, path));
            return 1;
        }
        if (strcmp(method_name, "getCanonicalFile") == 0 ||
            strcmp(method_name, "getAbsoluteFile") == 0) {
            art_object_t *cf = art_vm_new_object(vm, "Ljava/io/File;");
            if (cf) art_obj_set_field(cf, "path", art_val_obj(art_vm_new_string(vm, path)));
            if (out_ret) *out_ret = art_val_obj(cf);
            return 1;
        }
        if (strcmp(method_name, "getName") == 0) {
            const char *sl = strrchr(path, '/');
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sl ? sl + 1 : path));
            return 1;
        }
        if (strcmp(method_name, "getParent") == 0) {
            size_t plen = strlen(path);
            while (plen > 1 && path[plen - 1] == '/') plen--;
            if (plen == 1 && path[0] == '/') {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            const char *sl = NULL;
            for (size_t i = plen; i > 0; i--) {
                if (path[i - 1] == '/') { sl = path + (i - 1); break; }
            }
            if (!sl) {
                if (out_ret) *out_ret = art_val_obj(NULL);
            } else if (sl == path) {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "/"));
            } else {
                if (out_ret) *out_ret = art_val_obj(art_new_string_slice(vm, path, (size_t)(sl - path)));
            }
            return 1;
        }
        if (strcmp(method_name, "getParentFile") == 0) {
            size_t plen = strlen(path);
            while (plen > 1 && path[plen - 1] == '/') plen--;
            if (plen == 0 || (plen == 1 && path[0] == '/')) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            const char *sl = NULL;
            for (size_t i = plen; i > 0; i--) {
                if (path[i - 1] == '/') { sl = path + (i - 1); break; }
            }
            if (!sl) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            art_object_t *pf = art_vm_new_object(vm, "Ljava/io/File;");
            if (pf) {
                art_object_t *pstr = (sl == path)
                    ? art_vm_new_string(vm, "/")
                    : art_new_string_slice(vm, path, (size_t)(sl - path));
                art_obj_set_field(pf, "path", art_val_obj(pstr));
            }
            if (out_ret) *out_ret = art_val_obj(pf);
            return 1;
        }
        if (strcmp(method_name, "exists") == 0) {
            struct stat st;
            if (out_ret) *out_ret = art_val_int(stat(path, &st) == 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isFile") == 0) {
            struct stat st;
            if (out_ret) *out_ret = art_val_int((stat(path, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isDirectory") == 0) {
            struct stat st;
            if (out_ret) *out_ret = art_val_int((stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "canWrite") == 0) {
            if (out_ret) *out_ret = art_val_int(access(path, W_OK) == 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "canRead") == 0) {
            if (out_ret) *out_ret = art_val_int(access(path, R_OK) == 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "canExecute") == 0) {
            if (out_ret) *out_ret = art_val_int(access(path, X_OK) == 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setReadOnly") == 0) {
            struct stat st;
            int ok = 0;
            if (stat(path, &st) == 0) {
                ok = (chmod(path, st.st_mode & ~(mode_t)0222) == 0) ? 1 : 0;
            }
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "setWritable") == 0 ||
            strcmp(method_name, "setReadable") == 0 ||
            strcmp(method_name, "setExecutable") == 0) {
            struct stat st;
            int ok = 0;
            if (stat(path, &st) == 0) {
                int enable = (arg_count >= 1 && args[0].v.i != 0);
                int owner_only = (arg_count < 2 || args[1].v.i != 0);
                mode_t bits = 0;
                if (strcmp(method_name, "setWritable") == 0) {
                    bits = owner_only ? (mode_t)S_IWUSR : (mode_t)(S_IWUSR | S_IWGRP | S_IWOTH);
                } else if (strcmp(method_name, "setReadable") == 0) {
                    bits = owner_only ? (mode_t)S_IRUSR : (mode_t)(S_IRUSR | S_IRGRP | S_IROTH);
                } else {
                    bits = owner_only ? (mode_t)S_IXUSR : (mode_t)(S_IXUSR | S_IXGRP | S_IXOTH);
                }
                mode_t nmode = enable ? (st.st_mode | bits) : (st.st_mode & ~bits);
                ok = (chmod(path, nmode) == 0) ? 1 : 0;
            }
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "length") == 0) {
            struct stat st;
            int64_t sz = (stat(path, &st) == 0) ? (int64_t)st.st_size : 0;
            if (out_ret) *out_ret = art_val_long(sz);
            return 1;
        }
        if (strcmp(method_name, "mkdir") == 0 || strcmp(method_name, "mkdirs") == 0) {
            ensure_parent_dirs(path);
            int ok = (mkdir(path, 0755) == 0 || errno == EEXIST) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "createNewFile") == 0) {
            ensure_parent_dirs(path);
            FILE *f = fopen(path, "ab");
            if (f) fclose(f);
            if (out_ret) *out_ret = art_val_int(f ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "delete") == 0) {
            int ok = (unlink(path) == 0 || rmdir(path) == 0) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "renameTo") == 0 && arg_count >= 1 && args[0].v.l) {
            art_value_t dv = art_val_obj(NULL);
            art_obj_get_field(args[0].v.l, "path", &dv);
            const char *dst = dv.v.l ? art_obj_get_string(dv.v.l) : NULL;
            int ok = (dst && rename(path, dst) == 0) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "listFiles") == 0 || strcmp(method_name, "list") == 0) {
            DIR *d = opendir(path);
            art_object_t *arr = art_vm_new_array(vm,
                strcmp(method_name, "list") == 0 ? "Ljava/lang/String;" : "Ljava/io/File;", 0);
            if (d) {
                char (*names)[256] = (char (*)[256])malloc(64U * 256U);
                int cnt = 0;
                struct dirent *de;
                if (names) {
                    while ((de = readdir(d)) != NULL && cnt < 64) {
                        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                        snprintf(names[cnt++], 256U, "%s", de->d_name);
                    }
                }
                closedir(d);
                if (names) {
                    arr = art_vm_new_array(vm,
                        strcmp(method_name, "list") == 0 ? "Ljava/lang/String;" : "Ljava/io/File;", cnt);
                    int strings = strcmp(method_name, "list") == 0;
                    art_object_t *filter = arg_count && args[0].kind == ART_VAL_OBJECT
                                           ? args[0].v.l : NULL;
                    int by_name = strings || (method_sig && strstr(method_sig, "Ljava/io/FilenameFilter;"));
                    int kept = 0;
                    for (int i = 0; arr && i < cnt; i++) {
                        art_object_t *name = (strings || (filter && by_name))
                                             ? art_vm_new_string(vm, names[i]) : NULL;
                        art_object_t *file = NULL;
                        if (!strings) {
                            file = art_vm_new_object(vm, "Ljava/io/File;");
                            size_t len = strlen(path) + strlen(names[i]) + 2;
                            char *full = (char *)malloc(len);
                            if (!full) {
                                art_vm_throw(vm, "Ljava/lang/OutOfMemoryError;", "listFiles");
                                break;
                            }
                            snprintf(full, len, "%s/%s", path, names[i]);
                            art_obj_set_field(file, "path", art_val_obj(art_vm_new_string(vm, full)));
                            free(full);
                        }
                        if (filter) {
                            art_value_t av[] = {art_val_obj(by_name ? this_obj : file), art_val_obj(name)};
                            art_value_t accepted = art_val_int(0);
                            const char *sig = by_name ? "(Ljava/io/File;Ljava/lang/String;)Z" : "(Ljava/io/File;)Z";
                            if (art_vm_call_method(vm, filter, "accept", sig, av, by_name ? 2 : 1, &accepted) != 0 ||
                                vm->pending_exception) break;
                            if (!accepted.v.i) continue;
                        }
                        arr->array_data[kept++] = art_val_obj(strings ? name : file);
                    }
                    if (arr) arr->array_len = kept;
                    free(names);
                }
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "lastModified") == 0) {
            struct stat st;
            int64_t mt = (stat(path, &st) == 0) ? (int64_t)st.st_mtime * 1000LL : 0;
            if (out_ret) *out_ret = art_val_long(mt);
            return 1;
        }
        if (strcmp(method_name, "setLastModified") == 0 && arg_count >= 1) {
            int64_t ms = args[0].v.j;
            int ok = 0;
            if (ms >= 0) {
                struct stat st;
                struct utimbuf ut;
                time_t sec = (time_t)(ms / 1000LL);
                ut.actime = (stat(path, &st) == 0) ? st.st_atime : sec;
                ut.modtime = sec;
                ok = (utime(path, &ut) == 0) ? 1 : 0;
            }
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "createTempFile") == 0 && arg_count >= 2) {
            const char *prefix = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                 ? art_obj_get_string(args[0].v.l) : NULL;
            if (!prefix || !*prefix) prefix = "tmp";
            const char *suffix = ".tmp";
            if (args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                const char *s = art_obj_get_string(args[1].v.l);
                if (s) suffix = s;
            }
            const char *dir = "data/tmp";
            if (arg_count >= 3 && args[2].kind == ART_VAL_OBJECT && args[2].v.l) {
                const char *ds = art_obj_get_string(args[2].v.l);
                if (!ds) {
                    art_value_t dv = art_val_obj(NULL);
                    if (art_obj_get_field(args[2].v.l, "path", &dv) == 0 && dv.v.l) {
                        ds = art_obj_get_string(dv.v.l);
                    }
                }
                if (ds && *ds) dir = ds;
            }
            size_t dlen = strlen(dir);
            while (dlen > 1 && dir[dlen - 1] == '/') dlen--;
            static pthread_mutex_t s_tmp_mu = PTHREAD_MUTEX_INITIALIZER;
            static unsigned long s_tmp_seq = 0;
            pthread_mutex_lock(&s_tmp_mu);
            unsigned long seq = ++s_tmp_seq;
            pthread_mutex_unlock(&s_tmp_mu);
            char *tpath = (char *)malloc(512);
            art_object_t *tf = NULL;
            if (tpath) {
                snprintf(tpath, 512U, "%.*s%s%s%lu_%lu%s",
                         (int)dlen, dir,
                         (dlen == 1 && dir[0] == '/') ? "" : "/",
                         prefix, seq, (unsigned long)getpid(), suffix);
                ensure_parent_dirs(tpath);
                FILE *f = fopen(tpath, "wb");
                if (f) {
                    fclose(f);
                    tf = art_vm_new_object(vm, "Ljava/io/File;");
                    if (tf) {
                        art_obj_set_field(tf, "path", art_val_obj(art_vm_new_string(vm, tpath)));
                    }
                } else {
                    art_vm_throw(vm, "Ljava/io/IOException;", tpath);
                }
                free(tpath);
            }
            if (out_ret) *out_ret = art_val_obj(tf);
            return 1;
        }
        if (strcmp(method_name, "getFreeSpace") == 0 || strcmp(method_name, "getUsableSpace") == 0) {
            if (out_ret) *out_ret = art_val_long(512LL * 1024LL * 1024LL);
            return 1;
        }
    }

    /* === 5. java.io InputStreams === */
    if (strcmp(class_desc, "Ljava/io/InputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/FilterInputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/ByteArrayInputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/FileInputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/BufferedInputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/DataInputStream;") == 0) {

        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (strcmp(class_desc, "Ljava/io/ByteArrayInputStream;") == 0 && arg_count >= 1 && args[0].v.l) {
                art_object_t *ba = args[0].v.l;
                int off = (arg_count >= 2) ? args[1].v.i : 0;
                int len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
                if (off < 0) off = 0;
                if (len < 0) len = 0;
                if (off + len > ba->array_len) len = ba->array_len - off;
                art_io_peer_t *p = io_peer_alloc(ART_IO_MEM_IN);
                if (p && len > 0) {
                    p->buf = (uint8_t *)malloc((size_t)len);
                    if (p->buf) {
                        for (int i = 0; i < len; i++) {
                            p->buf[i] = (uint8_t)(ba->array_data[off + i].v.i & 0xFF);
                        }
                        p->len = (size_t)len;
                        p->cap = (size_t)len;
                    }
                }
                this_obj->native_peer = p;
                return 1;
            }
            if (strcmp(class_desc, "Ljava/io/FileInputStream;") == 0 && arg_count >= 1 && args[0].v.l) {
                const char *path = art_obj_get_string(args[0].v.l);
                if (!path) {
                    art_value_t pv = art_val_obj(NULL);
                    if (art_obj_get_field(args[0].v.l, "path", &pv) == 0 && pv.v.l) {
                        path = art_obj_get_string(pv.v.l);
                    }
                }
                FILE *f = path ? fopen(path, "rb") : NULL;
                if (!f) {
                    art_vm_throw(vm, "Ljava/io/FileNotFoundException;", path ? path : "null");
                    return 1;
                }
                art_io_peer_t *p = io_peer_alloc(ART_IO_FILE_IN);
                if (p) p->fp = f;
                else fclose(f);
                this_obj->native_peer = p;
                art_obj_set_field(this_obj, "__path", art_val_obj(art_vm_new_string(vm, path)));
                return 1;
            }
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__in", args[0]);
                art_obj_set_field(this_obj, "in", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "available") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            int av = 0;
            if (p && p->kind == ART_IO_MEM_IN) {
                av = (p->pos < p->len) ? (int)(p->len - p->pos) : 0;
            } else if (p && p->kind == ART_IO_FILE_IN && p->fp) {
                long cur = ftell(p->fp);
                fseek(p->fp, 0, SEEK_END);
                long end = ftell(p->fp);
                fseek(p->fp, cur, SEEK_SET);
                if (end > cur) av = (int)(end - cur);
            } else {
                art_object_t *inner = stream_wrapped_in(this_obj);
                if (inner) {
                    art_value_t r = art_val_int(0);
                    (void)art_vm_invoke_resolved(vm, inner->class_desc, "available", "()I",
                                                 inner, NULL, 0, 0, &r);
                    av = r.v.i;
                }
            }
            if (out_ret) *out_ret = art_val_int(av);
            return 1;
        }
        if (strcmp(method_name, "read") == 0 && this_obj) {
            if (arg_count == 0) {
                uint8_t b = 0;
                int n = art_stream_read_bytes(vm, this_obj, &b, 1);
                if (out_ret) *out_ret = art_val_int(n == 1 ? (int32_t)b : -1);
                return 1;
            }
            if (arg_count >= 1 && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *ba = args[0].v.l;
                int off = (arg_count >= 2) ? args[1].v.i : 0;
                int len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
                if (len <= 0) { if (out_ret) *out_ret = art_val_int(0); return 1; }
                if (off < 0 || off + len > ba->array_len) len = ba->array_len - off;
                uint8_t *tmp = (uint8_t *)malloc((size_t)len);
                if (!tmp) { if (out_ret) *out_ret = art_val_int(-1); return 1; }
                int n = art_stream_read_bytes(vm, this_obj, tmp, len);
                for (int i = 0; i < n; i++) {
                    ba->array_data[off + i] = art_val_int((int8_t)tmp[i]);
                }
                free(tmp);
                if (out_ret) *out_ret = art_val_int(n);
                return 1;
            }
        }
        if (strcmp(method_name, "skip") == 0 && this_obj && arg_count >= 1) {
            int64_t n = (args[0].kind == ART_VAL_LONG) ? args[0].v.j : (int64_t)args[0].v.i;
            int64_t skipped = 0;
            uint8_t *tmp = (uint8_t *)malloc(512);
            if (tmp) {
                while (skipped < n) {
                    int want = (n - skipped > 512LL) ? 512 : (int)(n - skipped);
                    int r = art_stream_read_bytes(vm, this_obj, tmp, want);
                    if (r <= 0) break;
                    skipped += r;
                }
                free(tmp);
            }
            if (out_ret) *out_ret = art_val_long(skipped);
            return 1;
        }
        if (strcmp(method_name, "skipBytes") == 0 && this_obj && arg_count >= 1) {
            int n = args[0].v.i;
            int skipped = 0;
            uint8_t *tmp = (uint8_t *)malloc(512);
            if (tmp) {
                while (skipped < n) {
                    int want = (n - skipped > 512) ? 512 : (n - skipped);
                    int r = art_stream_read_bytes(vm, this_obj, tmp, want);
                    if (r <= 0) break;
                    skipped += r;
                }
                free(tmp);
            }
            if (out_ret) *out_ret = art_val_int(skipped);
            return 1;
        }
        if (strcmp(method_name, "readFully") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_object_t *ba = args[0].v.l;
            int off = (arg_count >= 2) ? args[1].v.i : 0;
            int len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
            if (len > 0 && off >= 0 && off + len <= ba->array_len) {
                uint8_t *tmp = (uint8_t *)malloc((size_t)len);
                if (tmp) {
                    if (art_stream_read_fully(vm, this_obj, tmp, len) == 0) {
                        for (int i = 0; i < len; i++) {
                            ba->array_data[off + i] = art_val_int((int8_t)tmp[i]);
                        }
                    }
                    free(tmp);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "readBoolean") == 0 && this_obj) {
            uint8_t b = 0;
            if (art_stream_read_fully(vm, this_obj, &b, 1) == 0 && out_ret) *out_ret = art_val_int(b != 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "readByte") == 0 && this_obj) {
            uint8_t b = 0;
            if (art_stream_read_fully(vm, this_obj, &b, 1) == 0 && out_ret) *out_ret = art_val_int((int8_t)b);
            return 1;
        }
        if (strcmp(method_name, "readUnsignedByte") == 0 && this_obj) {
            uint8_t b = 0;
            if (art_stream_read_fully(vm, this_obj, &b, 1) == 0 && out_ret) *out_ret = art_val_int((int32_t)b);
            return 1;
        }
        if (strcmp(method_name, "readShort") == 0 && this_obj) {
            uint8_t b[2] = {0};
            if (art_stream_read_fully(vm, this_obj, b, 2) == 0 && out_ret) {
                int16_t v = (int16_t)(((uint16_t)b[0] << 8) | b[1]);
                *out_ret = art_val_int((int32_t)v);
            }
            return 1;
        }
        if ((strcmp(method_name, "readUnsignedShort") == 0 || strcmp(method_name, "readChar") == 0) && this_obj) {
            uint8_t b[2] = {0};
            if (art_stream_read_fully(vm, this_obj, b, 2) == 0 && out_ret) {
                uint16_t v = (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
                *out_ret = art_val_int((int32_t)v);
            }
            return 1;
        }
        if (strcmp(method_name, "readInt") == 0 && this_obj) {
            uint8_t b[4] = {0};
            if (art_stream_read_fully(vm, this_obj, b, 4) == 0 && out_ret) {
                uint32_t u = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                             ((uint32_t)b[2] << 8)  |  (uint32_t)b[3];
                *out_ret = art_val_int((int32_t)u);
            }
            return 1;
        }
        if (strcmp(method_name, "readFloat") == 0 && this_obj) {
            uint8_t b[4] = {0};
            if (art_stream_read_fully(vm, this_obj, b, 4) == 0 && out_ret) {
                uint32_t u = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                             ((uint32_t)b[2] << 8)  |  (uint32_t)b[3];
                float f = 0.0f;
                memcpy(&f, &u, 4);
                *out_ret = art_val_float(f);
            }
            return 1;
        }
        if (strcmp(method_name, "readLong") == 0 && this_obj) {
            uint8_t b[8] = {0};
            if (art_stream_read_fully(vm, this_obj, b, 8) == 0 && out_ret) {
                uint64_t u = ((uint64_t)b[0] << 56) | ((uint64_t)b[1] << 48) |
                             ((uint64_t)b[2] << 40) | ((uint64_t)b[3] << 32) |
                             ((uint64_t)b[4] << 24) | ((uint64_t)b[5] << 16) |
                             ((uint64_t)b[6] << 8)  |  (uint64_t)b[7];
                *out_ret = art_val_long((int64_t)u);
            }
            return 1;
        }
        if (strcmp(method_name, "readDouble") == 0 && this_obj) {
            uint8_t b[8] = {0};
            if (art_stream_read_fully(vm, this_obj, b, 8) == 0 && out_ret) {
                uint64_t u = ((uint64_t)b[0] << 56) | ((uint64_t)b[1] << 48) |
                             ((uint64_t)b[2] << 40) | ((uint64_t)b[3] << 32) |
                             ((uint64_t)b[4] << 24) | ((uint64_t)b[5] << 16) |
                             ((uint64_t)b[6] << 8)  |  (uint64_t)b[7];
                double d = 0.0;
                memcpy(&d, &u, 8);
                *out_ret = art_val_double(d);
            }
            return 1;
        }
        if (strcmp(method_name, "readUTF") == 0 && this_obj) {
            uint8_t hdr[2] = {0};
            if (art_stream_read_fully(vm, this_obj, hdr, 2) == 0) {
                uint16_t ulen = (uint16_t)(((uint16_t)hdr[0] << 8) | hdr[1]);
                char *sbuf = (char *)malloc((size_t)ulen + 1);
                if (sbuf) {
                    if (ulen == 0 || art_stream_read_fully(vm, this_obj, (uint8_t *)sbuf, (int)ulen) == 0) {
                        sbuf[ulen] = '\0';
                        if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sbuf));
                    }
                    free(sbuf);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "mark") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->kind == ART_IO_MEM_IN) p->mark = p->pos;
            return 1;
        }
        if (strcmp(method_name, "reset") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->kind == ART_IO_MEM_IN) p->pos = p->mark;
            return 1;
        }
        if (strcmp(method_name, "markSupported") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (out_ret) *out_ret = art_val_int((p && p->kind == ART_IO_MEM_IN) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "getChannel") == 0 && this_obj) {
            art_object_t *fc = art_vm_new_object(vm, "Ljava/nio/channels/FileChannel;");
            if (fc) {
                art_obj_set_field(fc, "__raf", art_val_obj(this_obj));
                art_value_t pv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__path", &pv) == 0) {
                    art_obj_set_field(fc, "__path", pv);
                }
            }
            if (out_ret) *out_ret = art_val_obj(fc);
            return 1;
        }
        if (strcmp(method_name, "getFD") == 0 && this_obj) {
            art_object_t *fdo = art_vm_new_object(vm, "Ljava/io/FileDescriptor;");
            art_io_peer_t *p = io_peer_get(this_obj);
            int fd_num = (p && p->fp) ? fileno(p->fp) : -1;
            if (fdo) {
                art_obj_set_field(fdo, "__owner", art_val_obj(this_obj));
                art_obj_set_field(fdo, "__fd", art_val_int(fd_num));
                art_obj_set_field(fdo, "descriptor", art_val_int(fd_num));
            }
            if (out_ret) *out_ret = art_val_obj(fdo);
            return 1;
        }
        if (strcmp(method_name, "close") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->fp) { fclose(p->fp); p->fp = NULL; }
            return 1;
        }
    }

    /* === 6. java.io OutputStreams === */
    if (strcmp(class_desc, "Ljava/io/OutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/FilterOutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/ByteArrayOutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/FileOutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/BufferedOutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/DataOutputStream;") == 0) {

        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (strcmp(class_desc, "Ljava/io/ByteArrayOutputStream;") == 0) {
                int32_t init_sz = (arg_count >= 1 && args[0].kind == ART_VAL_INT && args[0].v.i > 0)
                                  ? args[0].v.i : 32;
                this_obj->native_peer = io_peer_alloc(ART_IO_MEM_OUT);
                art_obj_set_field(this_obj, "buf", art_val_obj(art_vm_new_array(vm, "B", init_sz)));
                art_obj_set_field(this_obj, "count", art_val_int(0));
                return 1;
            }
            if (strcmp(class_desc, "Ljava/io/FileOutputStream;") == 0 && arg_count >= 1 && args[0].v.l) {
                const char *path = art_obj_get_string(args[0].v.l);
                if (!path) {
                    art_value_t pv = art_val_obj(NULL);
                    if (art_obj_get_field(args[0].v.l, "path", &pv) == 0 && pv.v.l) {
                        path = art_obj_get_string(pv.v.l);
                    }
                }
                int append = (arg_count >= 2 && args[1].v.i != 0);
                if (path) ensure_parent_dirs(path);
                FILE *f = path ? fopen(path, append ? "ab" : "wb") : NULL;
                if (!f) {
                    art_vm_throw(vm, "Ljava/io/FileNotFoundException;", path ? path : "null");
                    return 1;
                }
                art_io_peer_t *p = io_peer_alloc(ART_IO_FILE_OUT);
                if (p) p->fp = f;
                else fclose(f);
                this_obj->native_peer = p;
                art_obj_set_field(this_obj, "__path", art_val_obj(art_vm_new_string(vm, path)));
                return 1;
            }
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__out", args[0]);
                art_obj_set_field(this_obj, "out", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "write") == 0 && this_obj && arg_count >= 1) {
            if (args[0].kind == ART_VAL_INT) {
                uint8_t b = (uint8_t)(args[0].v.i & 0xFF);
                (void)art_stream_write_bytes(vm, this_obj, &b, 1);
                return 1;
            }
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *ba = args[0].v.l;
                int off = (arg_count >= 2) ? args[1].v.i : 0;
                int len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
                if (len > 0 && off >= 0 && off + len <= ba->array_len) {
                    uint8_t *tmp = (uint8_t *)malloc((size_t)len);
                    if (tmp) {
                        for (int i = 0; i < len; i++) {
                            tmp[i] = (uint8_t)(ba->array_data[off + i].v.i & 0xFF);
                        }
                        (void)art_stream_write_bytes(vm, this_obj, tmp, len);
                        free(tmp);
                    }
                }
                return 1;
            }
        }
        if ((strcmp(method_name, "writeByte") == 0 || strcmp(method_name, "writeBoolean") == 0) &&
            this_obj && arg_count >= 1) {
            uint8_t b = (uint8_t)(args[0].v.i & 0xFF);
            (void)art_stream_write_bytes(vm, this_obj, &b, 1);
            return 1;
        }
        if ((strcmp(method_name, "writeShort") == 0 || strcmp(method_name, "writeChar") == 0) &&
            this_obj && arg_count >= 1) {
            uint16_t v = (uint16_t)(args[0].v.i & 0xFFFF);
            uint8_t b[2] = { (uint8_t)(v >> 8), (uint8_t)(v & 0xFF) };
            (void)art_stream_write_bytes(vm, this_obj, b, 2);
            return 1;
        }
        if (strcmp(method_name, "writeInt") == 0 && this_obj && arg_count >= 1) {
            uint32_t u = (uint32_t)args[0].v.i;
            uint8_t b[4] = { (uint8_t)(u >> 24), (uint8_t)(u >> 16), (uint8_t)(u >> 8), (uint8_t)u };
            (void)art_stream_write_bytes(vm, this_obj, b, 4);
            return 1;
        }
        if (strcmp(method_name, "writeFloat") == 0 && this_obj && arg_count >= 1) {
            uint32_t u = 0;
            float f = args[0].v.f;
            memcpy(&u, &f, 4);
            uint8_t b[4] = { (uint8_t)(u >> 24), (uint8_t)(u >> 16), (uint8_t)(u >> 8), (uint8_t)u };
            (void)art_stream_write_bytes(vm, this_obj, b, 4);
            return 1;
        }
        if (strcmp(method_name, "writeLong") == 0 && this_obj && arg_count >= 1) {
            uint64_t u = (uint64_t)args[0].v.j;
            uint8_t b[8] = {
                (uint8_t)(u >> 56), (uint8_t)(u >> 48), (uint8_t)(u >> 40), (uint8_t)(u >> 32),
                (uint8_t)(u >> 24), (uint8_t)(u >> 16), (uint8_t)(u >> 8),  (uint8_t)u
            };
            (void)art_stream_write_bytes(vm, this_obj, b, 8);
            return 1;
        }
        if (strcmp(method_name, "writeDouble") == 0 && this_obj && arg_count >= 1) {
            uint64_t u = 0;
            double d = args[0].v.d;
            memcpy(&u, &d, 8);
            uint8_t b[8] = {
                (uint8_t)(u >> 56), (uint8_t)(u >> 48), (uint8_t)(u >> 40), (uint8_t)(u >> 32),
                (uint8_t)(u >> 24), (uint8_t)(u >> 16), (uint8_t)(u >> 8),  (uint8_t)u
            };
            (void)art_stream_write_bytes(vm, this_obj, b, 8);
            return 1;
        }
        if (strcmp(method_name, "writeUTF") == 0 && this_obj && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            if (!s) s = "";
            size_t slen = strlen(s);
            if (slen > 65535) slen = 65535;
            uint8_t hdr[2] = { (uint8_t)(slen >> 8), (uint8_t)(slen & 0xFF) };
            (void)art_stream_write_bytes(vm, this_obj, hdr, 2);
            if (slen > 0) (void)art_stream_write_bytes(vm, this_obj, (const uint8_t *)s, (int)slen);
            return 1;
        }
        if (strcmp(method_name, "writeBytes") == 0 && this_obj && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            if (s && *s) (void)art_stream_write_bytes(vm, this_obj, (const uint8_t *)s, (int)strlen(s));
            return 1;
        }
        if (strcmp(method_name, "toByteArray") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            int32_t len = (p && p->kind == ART_IO_MEM_OUT) ? (int32_t)p->len : 0;
            art_object_t *ba = art_vm_new_array(vm, "B", len);
            if (ba && p && p->buf) {
                for (int32_t i = 0; i < len; i++) {
                    ba->array_data[i] = art_val_int((int8_t)p->buf[i]);
                }
            }
            if (out_ret) *out_ret = art_val_obj(ba);
            return 1;
        }
        if (strcmp(method_name, "size") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            int32_t sz = (p && p->kind == ART_IO_MEM_OUT) ? (int32_t)p->len : 0;
            if (out_ret) *out_ret = art_val_int(sz);
            return 1;
        }
        if (strcmp(method_name, "reset") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->kind == ART_IO_MEM_OUT) {
                p->len = 0;
                art_obj_set_field(this_obj, "count", art_val_int(0));
            }
            return 1;
        }
        if (strcmp(method_name, "writeTo") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->kind == ART_IO_MEM_OUT && p->buf && p->len > 0) {
                (void)art_stream_write_bytes(vm, args[0].v.l, p->buf, (int)p->len);
            }
            return 1;
        }
        if (strcmp(method_name, "toString") == 0 && this_obj &&
            strcmp(class_desc, "Ljava/io/ByteArrayOutputStream;") == 0) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (out_ret) {
                *out_ret = art_val_obj((p && p->kind == ART_IO_MEM_OUT && p->buf && p->len > 0)
                                       ? art_new_string_slice(vm, (const char *)p->buf, p->len)
                                       : art_vm_new_string(vm, ""));
            }
            return 1;
        }
        if (strcmp(method_name, "flush") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->fp) {
                fflush(p->fp);
            } else {
                art_object_t *inner = stream_wrapped_out(this_obj);
                if (inner) {
                    art_value_t dummy = art_val_void();
                    (void)art_vm_invoke_resolved(vm, inner->class_desc, "flush", "()V",
                                                 inner, NULL, 0, 0, &dummy);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "getChannel") == 0 && this_obj) {
            art_object_t *fc = art_vm_new_object(vm, "Ljava/nio/channels/FileChannel;");
            if (fc) {
                art_obj_set_field(fc, "__raf", art_val_obj(this_obj));
                art_value_t pv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__path", &pv) == 0) {
                    art_obj_set_field(fc, "__path", pv);
                }
            }
            if (out_ret) *out_ret = art_val_obj(fc);
            return 1;
        }
        if (strcmp(method_name, "getFD") == 0 && this_obj) {
            art_object_t *fdo = art_vm_new_object(vm, "Ljava/io/FileDescriptor;");
            art_io_peer_t *p = io_peer_get(this_obj);
            int fd_num = (p && p->fp) ? fileno(p->fp) : -1;
            if (fdo) {
                art_obj_set_field(fdo, "__owner", art_val_obj(this_obj));
                art_obj_set_field(fdo, "__fd", art_val_int(fd_num));
                art_obj_set_field(fdo, "descriptor", art_val_int(fd_num));
            }
            if (out_ret) *out_ret = art_val_obj(fdo);
            return 1;
        }
        if (strcmp(method_name, "close") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->fp) {
                fclose(p->fp);
                p->fp = NULL;
            } else if (p && p->kind == ART_IO_SOCK_OUT && p->sock) {
                sock_shared_close(p->sock);
            } else {
                art_object_t *inner = stream_wrapped_out(this_obj);
                if (inner) {
                    art_value_t dummy = art_val_void();
                    (void)art_vm_invoke_resolved(vm, inner->class_desc, "close", "()V",
                                                 inner, NULL, 0, 0, &dummy);
                }
            }
            return 1;
        }
    }

    /* === 6a. RandomAccessFile, FileChannel & NIO ByteBuffer === */
    if (strcmp(class_desc, "Ljava/io/RandomAccessFile;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            const char *path = NULL;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                path = art_obj_get_string(args[0].v.l);
                if (!path) {
                    art_value_t pv = art_val_obj(NULL);
                    if (art_obj_get_field(args[0].v.l, "path", &pv) == 0 && pv.v.l) {
                        path = art_obj_get_string(pv.v.l);
                    }
                }
            }
            const char *mode = (args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                               ? art_obj_get_string(args[1].v.l) : "r";
            int rw = (mode && strchr(mode, 'w') != NULL);
            if (rw && path) ensure_parent_dirs(path);
            FILE *f = NULL;
            if (path) {
                f = fopen(path, rw ? "r+b" : "rb");
                if (!f && rw) f = fopen(path, "w+b");
            }
            if (!f) {
                art_vm_throw(vm, "Ljava/io/FileNotFoundException;", path ? path : "null");
                return 1;
            }
            art_io_peer_t *p = io_peer_alloc(rw ? ART_IO_FILE_OUT : ART_IO_FILE_IN);
            if (p) p->fp = f;
            else fclose(f);
            this_obj->native_peer = p;
            art_obj_set_field(this_obj, "__path", art_val_obj(art_vm_new_string(vm, path)));
            return 1;
        }
        art_io_peer_t *p = io_peer_get(this_obj);
        if (strcmp(method_name, "getFilePointer") == 0) {
            int64_t pos = 0;
            if (p && p->fp) {
                long cur = ftell(p->fp);
                if (cur >= 0) pos = (int64_t)cur;
            }
            if (out_ret) *out_ret = art_val_long(pos);
            return 1;
        }
        if (strcmp(method_name, "length") == 0) {
            int64_t len = 0;
            if (p && p->fp) {
                fflush(p->fp);
                long cur = ftell(p->fp);
                if (fseek(p->fp, 0, SEEK_END) == 0) {
                    long end = ftell(p->fp);
                    if (end >= 0) len = (int64_t)end;
                    if (cur >= 0) fseek(p->fp, cur, SEEK_SET);
                }
            }
            if (out_ret) *out_ret = art_val_long(len);
            return 1;
        }
        if (strcmp(method_name, "seek") == 0 && arg_count >= 1) {
            if (p && p->fp) (void)fseek(p->fp, (long)args[0].v.j, SEEK_SET);
            return 1;
        }
        if (strcmp(method_name, "skipBytes") == 0 && arg_count >= 1) {
            int32_t n = args[0].v.i;
            int32_t skipped = 0;
            if (p && p->fp && n > 0) {
                long cur = ftell(p->fp);
                if (cur >= 0 && fseek(p->fp, 0, SEEK_END) == 0) {
                    long end = ftell(p->fp);
                    long target = cur + (long)n;
                    if (end >= 0 && target > end) target = end;
                    if (fseek(p->fp, target, SEEK_SET) == 0 && target >= cur) {
                        skipped = (int32_t)(target - cur);
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(skipped);
            return 1;
        }
        if (strcmp(method_name, "read") == 0) {
            if (!p || !p->fp) { if (out_ret) *out_ret = art_val_int(-1); return 1; }
            if (arg_count == 0) {
                int c = fgetc(p->fp);
                if (out_ret) *out_ret = art_val_int(c == EOF ? -1 : (c & 0xFF));
                return 1;
            }
            if (arg_count >= 1 && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *ba = args[0].v.l;
                int32_t off = (arg_count >= 2) ? args[1].v.i : 0;
                int32_t len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
                if (off < 0) off = 0;
                if (len <= 0 || off >= ba->array_len) { if (out_ret) *out_ret = art_val_int(0); return 1; }
                if (off + len > ba->array_len) len = ba->array_len - off;
                uint8_t *tmp = (uint8_t *)malloc((size_t)len);
                int32_t nr = tmp ? (int32_t)fread(tmp, 1, (size_t)len, p->fp) : 0;
                for (int32_t i = 0; i < nr; i++) ba->array_data[off + i] = art_val_int((int8_t)tmp[i]);
                free(tmp);
                if (out_ret) *out_ret = art_val_int(nr > 0 ? nr : -1);
                return 1;
            }
        }
        if (strcmp(method_name, "readFully") == 0 && arg_count >= 1 && args[0].v.l &&
            args[0].v.l->kind == ART_OBJ_ARRAY) {
            art_object_t *ba = args[0].v.l;
            int32_t off = (arg_count >= 2) ? args[1].v.i : 0;
            int32_t len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
            if (len > 0 && off >= 0 && off + len <= ba->array_len) {
                if (!p || !p->fp) {
                    art_vm_throw(vm, "Ljava/io/EOFException;", "unexpected EOF");
                    return 1;
                }
                uint8_t *tmp = (uint8_t *)malloc((size_t)len);
                if (tmp) {
                    size_t nr = fread(tmp, 1, (size_t)len, p->fp);
                    for (size_t i = 0; i < nr; i++) ba->array_data[off + (int32_t)i] = art_val_int((int8_t)tmp[i]);
                    free(tmp);
                    if ((int32_t)nr < len) {
                        art_vm_throw(vm, "Ljava/io/EOFException;", "unexpected EOF");
                        return 1;
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "readBoolean") == 0 || strcmp(method_name, "readByte") == 0 ||
            strcmp(method_name, "readUnsignedByte") == 0) {
            uint8_t b = 0;
            if (!p || !p->fp || fread(&b, 1, 1, p->fp) < 1) {
                art_vm_throw(vm, "Ljava/io/EOFException;", "unexpected EOF");
                return 1;
            }
            if (out_ret) {
                if (strcmp(method_name, "readBoolean") == 0) *out_ret = art_val_int(b != 0 ? 1 : 0);
                else if (strcmp(method_name, "readByte") == 0) *out_ret = art_val_int((int8_t)b);
                else *out_ret = art_val_int((int32_t)b);
            }
            return 1;
        }
        if (strcmp(method_name, "readShort") == 0 || strcmp(method_name, "readUnsignedShort") == 0 ||
            strcmp(method_name, "readChar") == 0) {
            uint8_t b[2] = {0};
            if (!p || !p->fp || fread(b, 1, 2, p->fp) < 2) {
                art_vm_throw(vm, "Ljava/io/EOFException;", "unexpected EOF");
                return 1;
            }
            uint16_t u = (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
            if (out_ret) {
                if (strcmp(method_name, "readShort") == 0) *out_ret = art_val_int((int16_t)u);
                else *out_ret = art_val_int((int32_t)u);
            }
            return 1;
        }
        if (strcmp(method_name, "readInt") == 0 || strcmp(method_name, "readFloat") == 0) {
            uint8_t b[4] = {0};
            if (!p || !p->fp || fread(b, 1, 4, p->fp) < 4) {
                art_vm_throw(vm, "Ljava/io/EOFException;", "unexpected EOF");
                return 1;
            }
            uint32_t u = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                         ((uint32_t)b[2] << 8)  |  (uint32_t)b[3];
            if (out_ret) {
                if (strcmp(method_name, "readFloat") == 0) {
                    float f = 0.0f;
                    memcpy(&f, &u, 4);
                    *out_ret = art_val_float(f);
                } else {
                    *out_ret = art_val_int((int32_t)u);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "readLong") == 0 || strcmp(method_name, "readDouble") == 0) {
            uint8_t b[8] = {0};
            if (!p || !p->fp || fread(b, 1, 8, p->fp) < 8) {
                art_vm_throw(vm, "Ljava/io/EOFException;", "unexpected EOF");
                return 1;
            }
            uint64_t u = ((uint64_t)b[0] << 56) | ((uint64_t)b[1] << 48) |
                         ((uint64_t)b[2] << 40) | ((uint64_t)b[3] << 32) |
                         ((uint64_t)b[4] << 24) | ((uint64_t)b[5] << 16) |
                         ((uint64_t)b[6] << 8)  |  (uint64_t)b[7];
            if (out_ret) {
                if (strcmp(method_name, "readDouble") == 0) {
                    double d = 0.0;
                    memcpy(&d, &u, 8);
                    *out_ret = art_val_double(d);
                } else {
                    *out_ret = art_val_long((int64_t)u);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "write") == 0 || strcmp(method_name, "writeByte") == 0 ||
            strcmp(method_name, "writeBoolean") == 0) {
            if (p && p->fp) {
                if (arg_count >= 1 && args[0].kind != ART_VAL_OBJECT) {
                    int b = (strcmp(method_name, "writeBoolean") == 0)
                            ? (args[0].v.i ? 1 : 0) : (args[0].v.i & 0xFF);
                    (void)fputc(b, p->fp);
                } else if (arg_count >= 1 && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                    art_object_t *ba = args[0].v.l;
                    int32_t off = (arg_count >= 2) ? args[1].v.i : 0;
                    int32_t len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
                    if (off >= 0 && len > 0 && off + len <= ba->array_len) {
                        uint8_t *tmp = (uint8_t *)malloc((size_t)len);
                        if (tmp) {
                            for (int32_t i = 0; i < len; i++) tmp[i] = (uint8_t)(ba->array_data[off + i].v.i & 0xFF);
                            (void)fwrite(tmp, 1, (size_t)len, p->fp);
                            free(tmp);
                        }
                    }
                }
            }
            return 1;
        }
        if ((strcmp(method_name, "writeShort") == 0 || strcmp(method_name, "writeChar") == 0) && arg_count >= 1) {
            if (p && p->fp) {
                uint16_t u = (uint16_t)(args[0].v.i & 0xFFFF);
                uint8_t b[2] = { (uint8_t)(u >> 8), (uint8_t)(u & 0xFF) };
                (void)fwrite(b, 1, 2, p->fp);
            }
            return 1;
        }
        if ((strcmp(method_name, "writeInt") == 0 || strcmp(method_name, "writeFloat") == 0) && arg_count >= 1) {
            if (p && p->fp) {
                uint32_t u = 0;
                if (strcmp(method_name, "writeFloat") == 0) {
                    float f = args[0].v.f;
                    memcpy(&u, &f, 4);
                } else {
                    u = (uint32_t)args[0].v.i;
                }
                uint8_t b[4] = { (uint8_t)(u >> 24), (uint8_t)(u >> 16), (uint8_t)(u >> 8), (uint8_t)u };
                (void)fwrite(b, 1, 4, p->fp);
            }
            return 1;
        }
        if ((strcmp(method_name, "writeLong") == 0 || strcmp(method_name, "writeDouble") == 0) && arg_count >= 1) {
            if (p && p->fp) {
                uint64_t u = 0;
                if (strcmp(method_name, "writeDouble") == 0) {
                    double d = args[0].v.d;
                    memcpy(&u, &d, 8);
                } else {
                    u = (uint64_t)args[0].v.j;
                }
                uint8_t b[8] = {
                    (uint8_t)(u >> 56), (uint8_t)(u >> 48), (uint8_t)(u >> 40), (uint8_t)(u >> 32),
                    (uint8_t)(u >> 24), (uint8_t)(u >> 16), (uint8_t)(u >> 8),  (uint8_t)u
                };
                (void)fwrite(b, 1, 8, p->fp);
            }
            return 1;
        }
        if (strcmp(method_name, "setLength") == 0 && arg_count >= 1) {
            int64_t new_len = args[0].v.j;
            if (p && p->fp && new_len >= 0) {
                fflush(p->fp);
                if (ftruncate(fileno(p->fp), (off_t)new_len) == 0) {
                    long cur = ftell(p->fp);
                    if (cur > (long)new_len) (void)fseek(p->fp, (long)new_len, SEEK_SET);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "getChannel") == 0) {
            art_object_t *fc = art_vm_new_object(vm, "Ljava/nio/channels/FileChannel;");
            if (fc && this_obj) {
                art_obj_set_field(fc, "__raf", art_val_obj(this_obj));
                art_value_t pv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__path", &pv) == 0) {
                    art_obj_set_field(fc, "__path", pv);
                }
            }
            if (out_ret) *out_ret = art_val_obj(fc);
            return 1;
        }
        if (strcmp(method_name, "getFD") == 0) {
            art_object_t *fdo = art_vm_new_object(vm, "Ljava/io/FileDescriptor;");
            if (fdo && this_obj) art_obj_set_field(fdo, "__owner", art_val_obj(this_obj));
            if (out_ret) *out_ret = art_val_obj(fdo);
            return 1;
        }
        if (strcmp(method_name, "close") == 0) {
            if (p && p->fp) { fclose(p->fp); p->fp = NULL; }
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/io/FileDescriptor;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "sync") == 0 && this_obj) {
            art_value_t ov = art_val_obj(NULL), fdv = art_val_int(-1);
            if (art_obj_get_field(this_obj, "__owner", &ov) == 0 && ov.v.l) {
                art_io_peer_t *op = io_peer_get(ov.v.l);
                if (op && op->fp) {
                    fflush(op->fp);
                    (void)fsync(fileno(op->fp));
                }
            } else if (art_obj_get_field(this_obj, "__fd", &fdv) == 0 && fdv.v.i >= 0) {
                (void)fsync(fdv.v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "valid") == 0 && this_obj) {
            int ok = 0;
            art_value_t ov = art_val_obj(NULL), fdv = art_val_int(-1);
            if (art_obj_get_field(this_obj, "__owner", &ov) == 0 && ov.v.l) {
                art_io_peer_t *op = io_peer_get(ov.v.l);
                if (op && op->fp) ok = 1;
            } else if (art_obj_get_field(this_obj, "__fd", &fdv) == 0 && fdv.v.i >= 0) {
                ok = 1;
            }
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/system/Os;") == 0 ||
        strcmp(class_desc, "Llibcore/io/Linux;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "read") == 0 || strcmp(method_name, "pread") == 0 ||
            strcmp(method_name, "write") == 0 || strcmp(method_name, "pwrite") == 0 ||
            strcmp(method_name, "fstat") == 0 || strcmp(method_name, "ftruncate") == 0 ||
            strcmp(method_name, "lseek") == 0) {
            /* Fall through to shared fd resolution inside each branch below. */
        }
        if (strcmp(method_name, "open") == 0 && arg_count >= 3) {
            const char *path = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                               ? art_obj_get_string(args[0].v.l) : NULL;
            int aflags = args[1].v.i;
            int mode = args[2].v.i;
            int pflags = (aflags & 3);
            if (aflags & 0100) pflags |= O_CREAT;
            if (aflags & 0200) pflags |= O_EXCL;
            if (aflags & 01000) pflags |= O_TRUNC;
            if (aflags & 02000) pflags |= O_APPEND;
            if (aflags & 04000) pflags |= O_NONBLOCK;
            int fd = path ? open(path, pflags, (mode_t)(mode & 0777)) : -1;
            if (!path) errno = EFAULT;
            if (fd < 0) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(errno));
                return 1;
            }
            art_object_t *fdo = art_vm_new_object(vm, "Ljava/io/FileDescriptor;");
            if (fdo) {
                art_obj_set_field(fdo, "__fd", art_val_int(fd));
                art_obj_set_field(fdo, "descriptor", art_val_int(fd));
            }
            if (out_ret) *out_ret = art_val_obj(fdo);
            return 1;
        }
        if (strcmp(method_name, "close") == 0 && arg_count >= 1) {
            art_object_t *fdo = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            if (fdo) {
                art_value_t fdv = art_val_int(-1), ov = art_val_obj(NULL);
                (void)art_obj_get_field(fdo, "__fd", &fdv);
                (void)art_obj_get_field(fdo, "__owner", &ov);
                if (!ov.v.l && fdv.v.i > 2) {
                    (void)close(fdv.v.i);
                }
                art_obj_set_field(fdo, "__fd", art_val_int(-1));
                art_obj_set_field(fdo, "descriptor", art_val_int(-1));
            }
            return 1;
        }
        if (strcmp(method_name, "access") == 0 && arg_count >= 2) {
            const char *path = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                               ? art_obj_get_string(args[0].v.l) : NULL;
            int ok = (path && access(path, args[1].v.i) == 0) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "getenv") == 0 && arg_count >= 1) {
            const char *name = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                               ? art_obj_get_string(args[0].v.l) : NULL;
            const char *val = name ? getenv(name) : NULL;
            if (out_ret) *out_ret = val ? art_val_obj(art_vm_new_string(vm, val)) : art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "sysconf") == 0 && arg_count >= 1) {
            int n = args[0].v.i;
            int64_t res = 0;
            if (n == 30 || n == 39) res = 4096;          /* _SC_PAGESIZE */
            else if (n == 2 || n == 6) res = 100;        /* _SC_CLK_TCK */
            else if (n == 83 || n == 84 || n == 96 || n == 97) res = 4; /* _SC_NPROCESSORS_* */
            else res = (int64_t)sysconf(n);
            if (out_ret) *out_ret = art_val_long(res);
            return 1;
        }
        if ((strcmp(method_name, "read") == 0 || strcmp(method_name, "pread") == 0) && arg_count >= 2) {
            int fd = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? io_resolve_fd(args[0].v.l) : -1;
            int is_p = (strcmp(method_name, "pread") == 0);
            art_object_t *arg1 = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            if (fd < 0) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(EBADF));
                return 1;
            }
            if (arg1 && arg1->kind == ART_OBJ_ARRAY && arg_count >= (is_p ? 5 : 4)) {
                int32_t off = args[2].v.i;
                int32_t cnt = args[3].v.i;
                if (off < 0 || cnt < 0 || off + cnt > arg1->array_len) {
                    art_vm_throw(vm, "Ljava/lang/ArrayIndexOutOfBoundsException;", "Os.read");
                    return 1;
                }
                if (cnt == 0) {
                    if (out_ret) *out_ret = art_val_int(0);
                    return 1;
                }
                uint8_t *tmp = (uint8_t *)malloc((size_t)cnt);
                if (!tmp) {
                    art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(ENOMEM));
                    return 1;
                }
                ssize_t n = is_p ? pread(fd, tmp, (size_t)cnt, (off_t)args[4].v.j)
                                 : read(fd, tmp, (size_t)cnt);
                if (n < 0) {
                    int e = errno;
                    free(tmp);
                    art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(e));
                    return 1;
                }
                for (ssize_t i = 0; i < n; i++) {
                    arg1->array_data[off + i] = art_val_int((int8_t)tmp[i]);
                }
                free(tmp);
                if (out_ret) *out_ret = art_val_int((int32_t)n);
                return 1;
            }
            if (arg1 && arg1->kind == ART_OBJ_INSTANCE) {
                art_value_t bv = art_val_obj(NULL), pv = art_val_int(0), lv = art_val_int(0), ov = art_val_int(0);
                art_obj_get_field(arg1, "__buf", &bv);
                art_obj_get_field(arg1, "__pos", &pv);
                art_obj_get_field(arg1, "__limit", &lv);
                art_obj_get_field(arg1, "__byteOffset", &ov);
                art_object_t *ba = (bv.kind == ART_VAL_OBJECT && bv.v.l && bv.v.l->kind == ART_OBJ_ARRAY) ? bv.v.l : NULL;
                int32_t rem = lv.v.i - pv.v.i;
                if (ba && rem > 0 && ov.v.i + lv.v.i <= ba->array_len) {
                    uint8_t *tmp = (uint8_t *)malloc((size_t)rem);
                    if (!tmp) {
                        art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(ENOMEM));
                        return 1;
                    }
                    ssize_t n = (is_p && arg_count >= 3) ? pread(fd, tmp, (size_t)rem, (off_t)args[2].v.j)
                                                         : read(fd, tmp, (size_t)rem);
                    if (n < 0) {
                        int e = errno;
                        free(tmp);
                        art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(e));
                        return 1;
                    }
                    for (ssize_t i = 0; i < n; i++) {
                        ba->array_data[ov.v.i + pv.v.i + i] = art_val_int((int8_t)tmp[i]);
                    }
                    free(tmp);
                    art_obj_set_field(arg1, "__pos", art_val_int(pv.v.i + (int32_t)n));
                    if (out_ret) *out_ret = art_val_int((int32_t)n);
                    return 1;
                }
                if (out_ret) *out_ret = art_val_int(0);
                return 1;
            }
        }
        if ((strcmp(method_name, "write") == 0 || strcmp(method_name, "pwrite") == 0) && arg_count >= 2) {
            int fd = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? io_resolve_fd(args[0].v.l) : -1;
            int is_p = (strcmp(method_name, "pwrite") == 0);
            art_object_t *arg1 = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            if (fd < 0) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(EBADF));
                return 1;
            }
            if (arg1 && arg1->kind == ART_OBJ_ARRAY && arg_count >= (is_p ? 5 : 4)) {
                int32_t off = args[2].v.i;
                int32_t cnt = args[3].v.i;
                if (off < 0 || cnt < 0 || off + cnt > arg1->array_len) {
                    art_vm_throw(vm, "Ljava/lang/ArrayIndexOutOfBoundsException;", "Os.write");
                    return 1;
                }
                if (cnt == 0) {
                    if (out_ret) *out_ret = art_val_int(0);
                    return 1;
                }
                uint8_t *tmp = (uint8_t *)malloc((size_t)cnt);
                if (!tmp) {
                    art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(ENOMEM));
                    return 1;
                }
                for (int32_t i = 0; i < cnt; i++) {
                    tmp[i] = (uint8_t)(arg1->array_data[off + i].v.i & 0xFF);
                }
                ssize_t n = is_p ? pwrite(fd, tmp, (size_t)cnt, (off_t)args[4].v.j)
                                 : write(fd, tmp, (size_t)cnt);
                int e = errno;
                free(tmp);
                if (n < 0) {
                    art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(e));
                    return 1;
                }
                if (out_ret) *out_ret = art_val_int((int32_t)n);
                return 1;
            }
            if (arg1 && arg1->kind == ART_OBJ_INSTANCE) {
                art_value_t bv = art_val_obj(NULL), pv = art_val_int(0), lv = art_val_int(0), ov = art_val_int(0);
                art_obj_get_field(arg1, "__buf", &bv);
                art_obj_get_field(arg1, "__pos", &pv);
                art_obj_get_field(arg1, "__limit", &lv);
                art_obj_get_field(arg1, "__byteOffset", &ov);
                art_object_t *ba = (bv.kind == ART_VAL_OBJECT && bv.v.l && bv.v.l->kind == ART_OBJ_ARRAY) ? bv.v.l : NULL;
                int32_t rem = lv.v.i - pv.v.i;
                if (ba && rem > 0 && ov.v.i + lv.v.i <= ba->array_len) {
                    uint8_t *tmp = (uint8_t *)malloc((size_t)rem);
                    if (!tmp) {
                        art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(ENOMEM));
                        return 1;
                    }
                    for (int32_t i = 0; i < rem; i++) {
                        tmp[i] = (uint8_t)(ba->array_data[ov.v.i + pv.v.i + i].v.i & 0xFF);
                    }
                    ssize_t n = (is_p && arg_count >= 3) ? pwrite(fd, tmp, (size_t)rem, (off_t)args[2].v.j)
                                                         : write(fd, tmp, (size_t)rem);
                    int e = errno;
                    free(tmp);
                    if (n < 0) {
                        art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(e));
                        return 1;
                    }
                    art_obj_set_field(arg1, "__pos", art_val_int(pv.v.i + (int32_t)n));
                    if (out_ret) *out_ret = art_val_int((int32_t)n);
                    return 1;
                }
                if (out_ret) *out_ret = art_val_int(0);
                return 1;
            }
        }
        if (strcmp(method_name, "getpid") == 0) { if (out_ret) *out_ret = art_val_int((int32_t)getpid()); return 1; }
        if (strcmp(method_name, "getppid") == 0) { if (out_ret) *out_ret = art_val_int((int32_t)getppid()); return 1; }
        if (strcmp(method_name, "getuid") == 0) { if (out_ret) *out_ret = art_val_int((int32_t)getuid()); return 1; }
        if (strcmp(method_name, "geteuid") == 0) { if (out_ret) *out_ret = art_val_int((int32_t)geteuid()); return 1; }
        if (strcmp(method_name, "getgid") == 0) { if (out_ret) *out_ret = art_val_int((int32_t)getgid()); return 1; }
        if (strcmp(method_name, "getegid") == 0) { if (out_ret) *out_ret = art_val_int((int32_t)getegid()); return 1; }
        if (strcmp(method_name, "uname") == 0) {
            art_object_t *u = art_vm_new_object(vm, "Landroid/system/StructUtsname;");
            if (u) {
                struct utsname un;
                memset(&un, 0, sizeof(un));
                (void)uname(&un);
                const char *mach = (strcmp(apk_host_abi(), "x86") == 0) ? "i686" : "armv7l";
                art_obj_set_field(u, "sysname", art_val_obj(art_vm_new_string(vm, "Linux")));
                art_obj_set_field(u, "nodename", art_val_obj(art_vm_new_string(vm, un.nodename[0] ? un.nodename : "localhost")));
                art_obj_set_field(u, "release", art_val_obj(art_vm_new_string(vm, "4.14.180")));
                art_obj_set_field(u, "version", art_val_obj(art_vm_new_string(vm, "#1 SMP PREEMPT")));
                art_obj_set_field(u, "machine", art_val_obj(art_vm_new_string(vm, mach)));
            }
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
        if ((strcmp(method_name, "stat") == 0 || strcmp(method_name, "lstat") == 0 ||
             strcmp(method_name, "fstat") == 0) && arg_count >= 1) {
            struct stat st;
            int rc = -1;
            if (strcmp(method_name, "fstat") == 0) {
                int fd = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? io_resolve_fd(args[0].v.l) : -1;
                if (fd >= 0) rc = fstat(fd, &st);
                else errno = EBADF;
            } else {
                const char *path = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                   ? art_obj_get_string(args[0].v.l) : NULL;
                if (!path) errno = EFAULT;
                else rc = (strcmp(method_name, "lstat") == 0) ? lstat(path, &st) : stat(path, &st);
            }
            if (rc != 0) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(errno));
                return 1;
            }
            art_object_t *so = art_vm_new_object(vm, "Landroid/system/StructStat;");
            if (so) {
                art_obj_set_field(so, "st_dev", art_val_long((int64_t)st.st_dev));
                art_obj_set_field(so, "st_ino", art_val_long((int64_t)st.st_ino));
                art_obj_set_field(so, "st_mode", art_val_int((int32_t)st.st_mode));
                art_obj_set_field(so, "st_nlink", art_val_long((int64_t)st.st_nlink));
                art_obj_set_field(so, "st_uid", art_val_int((int32_t)st.st_uid));
                art_obj_set_field(so, "st_gid", art_val_int((int32_t)st.st_gid));
                art_obj_set_field(so, "st_rdev", art_val_long((int64_t)st.st_rdev));
                art_obj_set_field(so, "st_size", art_val_long((int64_t)st.st_size));
                art_obj_set_field(so, "st_atime", art_val_long((int64_t)st.st_atime));
                art_obj_set_field(so, "st_mtime", art_val_long((int64_t)st.st_mtime));
                art_obj_set_field(so, "st_ctime", art_val_long((int64_t)st.st_ctime));
                art_obj_set_field(so, "st_blksize", art_val_long((int64_t)st.st_blksize));
                art_obj_set_field(so, "st_blocks", art_val_long((int64_t)st.st_blocks));
            }
            if (out_ret) *out_ret = art_val_obj(so);
            return 1;
        }
        if (strcmp(method_name, "mkdir") == 0 && arg_count >= 2) {
            const char *path = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? art_obj_get_string(args[0].v.l) : NULL;
            if (!path || mkdir(path, (mode_t)(args[1].v.i & 0777)) != 0) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(path ? errno : EFAULT));
            }
            return 1;
        }
        if (strcmp(method_name, "remove") == 0 && arg_count >= 1) {
            const char *path = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? art_obj_get_string(args[0].v.l) : NULL;
            if (!path || remove(path) != 0) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(path ? errno : EFAULT));
            }
            return 1;
        }
        if (strcmp(method_name, "rename") == 0 && arg_count >= 2) {
            const char *op = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? art_obj_get_string(args[0].v.l) : NULL;
            const char *np = (args[1].kind == ART_VAL_OBJECT && args[1].v.l) ? art_obj_get_string(args[1].v.l) : NULL;
            if (!op || !np || rename(op, np) != 0) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror((op && np) ? errno : EFAULT));
            }
            return 1;
        }
        if (strcmp(method_name, "chmod") == 0 && arg_count >= 2) {
            const char *path = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? art_obj_get_string(args[0].v.l) : NULL;
            if (!path || chmod(path, (mode_t)(args[1].v.i & 07777)) != 0) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(path ? errno : EFAULT));
            }
            return 1;
        }
        if (strcmp(method_name, "ftruncate") == 0 && arg_count >= 2) {
            int fd = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? io_resolve_fd(args[0].v.l) : -1;
            if (fd < 0 || ftruncate(fd, (off_t)args[1].v.j) != 0) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(fd >= 0 ? errno : EBADF));
            }
            return 1;
        }
        if (strcmp(method_name, "lseek") == 0 && arg_count >= 3) {
            int fd = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? io_resolve_fd(args[0].v.l) : -1;
            off_t off = (fd >= 0) ? lseek(fd, (off_t)args[1].v.j, args[2].v.i) : (off_t)-1;
            if (fd < 0 || off == (off_t)-1) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(fd >= 0 ? errno : EBADF));
                return 1;
            }
            if (out_ret) *out_ret = art_val_long((int64_t)off);
            return 1;
        }
        if ((strcmp(method_name, "readlink") == 0 || strcmp(method_name, "realpath") == 0) && arg_count >= 1) {
            const char *path = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? art_obj_get_string(args[0].v.l) : NULL;
            char outp[512];
            int ok = 0;
            if (path && strcmp(method_name, "readlink") == 0) {
                ssize_t n = readlink(path, outp, sizeof(outp) - 1);
                if (n >= 0) { outp[n] = '\0'; ok = 1; }
            } else if (path) {
                if (realpath(path, outp) != NULL) ok = 1;
            }
            if (!ok) {
                art_vm_throw(vm, "Landroid/system/ErrnoException;", strerror(path ? errno : EFAULT));
                return 1;
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, outp));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/nio/channels/FileChannel;") == 0 ||
        strcmp(class_desc, "Ljava/nio/channels/spi/AbstractInterruptibleChannel;") == 0) {
        if (strcmp(method_name, "close") == 0) return 1;
        if (strcmp(method_name, "size") == 0 && this_obj) {
            int64_t sz = 0;
            int got = 0;
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__raf", &rv) == 0 && rv.v.l) {
                art_io_peer_t *rp = io_peer_get(rv.v.l);
                if (rp && rp->fp) {
                    fflush(rp->fp);
                    struct stat st;
                    if (fstat(fileno(rp->fp), &st) == 0) {
                        sz = (int64_t)st.st_size;
                        got = 1;
                    } else {
                        long cur = ftell(rp->fp);
                        if (fseek(rp->fp, 0, SEEK_END) == 0) {
                            long end = ftell(rp->fp);
                            if (end >= 0) { sz = (int64_t)end; got = 1; }
                            if (cur >= 0) fseek(rp->fp, cur, SEEK_SET);
                        }
                    }
                }
            }
            if (!got) {
                art_value_t pv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__path", &pv) == 0 && pv.v.l) {
                    const char *path = art_obj_get_string(pv.v.l);
                    struct stat st;
                    if (path && stat(path, &st) == 0) sz = (int64_t)st.st_size;
                }
            }
            if (out_ret) *out_ret = art_val_long(sz);
            return 1;
        }
        if (strcmp(method_name, "position") == 0 && this_obj) {
            art_value_t rv = art_val_obj(NULL);
            FILE *fp = NULL;
            if (art_obj_get_field(this_obj, "__raf", &rv) == 0 && rv.v.l) {
                art_io_peer_t *rp = io_peer_get(rv.v.l);
                if (rp) fp = rp->fp;
            }
            if (arg_count >= 1) {
                if (fp) (void)fseek(fp, (long)args[0].v.j, SEEK_SET);
                if (out_ret) *out_ret = art_val_obj(this_obj);
            } else {
                long cur = fp ? ftell(fp) : 0;
                if (out_ret) *out_ret = art_val_long(cur >= 0 ? (int64_t)cur : 0);
            }
            return 1;
        }
        if (strcmp(method_name, "truncate") == 0 && this_obj && arg_count >= 1) {
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__raf", &rv) == 0 && rv.v.l) {
                art_io_peer_t *rp = io_peer_get(rv.v.l);
                if (rp && rp->fp && args[0].v.j >= 0) {
                    fflush(rp->fp);
                    if (ftruncate(fileno(rp->fp), (off_t)args[0].v.j) != 0) {
                        /* ignore non-fatal truncate failure */
                    }
                }
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "force") == 0 && this_obj) {
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__raf", &rv) == 0 && rv.v.l) {
                art_io_peer_t *rp = io_peer_get(rv.v.l);
                if (rp && rp->fp) fflush(rp->fp);
            }
            return 1;
        }
        if (strcmp(method_name, "isOpen") == 0 && this_obj) {
            int open_flag = 1;
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__raf", &rv) == 0 && rv.v.l) {
                art_io_peer_t *rp = io_peer_get(rv.v.l);
                open_flag = (rp && rp->fp) ? 1 : 0;
            }
            if (out_ret) *out_ret = art_val_int(open_flag);
            return 1;
        }
        if (strcmp(method_name, "map") == 0 && this_obj && arg_count >= 3) {
            int64_t mpos = args[1].v.j;
            int64_t msz = args[2].v.j;
            if (mpos < 0) mpos = 0;
            if (msz < 0) msz = 0;
            if (msz > 4 * 1024 * 1024) msz = 4 * 1024 * 1024;
            int32_t len = (int32_t)msz;
            art_object_t *barr = art_vm_new_array(vm, "[B", len);
            if (barr && len > 0) {
                FILE *fp = NULL;
                int own_fp = 0;
                art_value_t rv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__raf", &rv) == 0 && rv.v.l) {
                    art_io_peer_t *rp = io_peer_get(rv.v.l);
                    if (rp && rp->fp) fp = rp->fp;
                }
                if (!fp) {
                    art_value_t pv = art_val_obj(NULL);
                    if (art_obj_get_field(this_obj, "__path", &pv) == 0 && pv.v.l) {
                        const char *path = art_obj_get_string(pv.v.l);
                        if (path) { fp = fopen(path, "rb"); own_fp = (fp != NULL); }
                    }
                }
                if (fp) {
                    fflush(fp);
                    long cur = ftell(fp);
                    uint8_t *tmp = (uint8_t *)malloc((size_t)len);
                    if (tmp && fseek(fp, (long)mpos, SEEK_SET) == 0) {
                        size_t nr = fread(tmp, 1, (size_t)len, fp);
                        for (size_t i = 0; i < nr; i++) barr->array_data[i] = art_val_int((int8_t)tmp[i]);
                    }
                    free(tmp);
                    if (own_fp) fclose(fp);
                    else if (cur >= 0) fseek(fp, cur, SEEK_SET);
                }
            }
            art_object_t *mbb = art_vm_new_object(vm, "Ljava/nio/MappedByteBuffer;");
            if (mbb) {
                art_obj_set_field(mbb, "__buf", art_val_obj(barr));
                art_obj_set_field(mbb, "__pos", art_val_int(0));
                art_obj_set_field(mbb, "__limit", art_val_int(len));
                art_obj_set_field(mbb, "__cap", art_val_int(len));
            }
            if (out_ret) *out_ret = art_val_obj(mbb);
            return 1;
        }
        if (strcmp(method_name, "tryLock") == 0 || strcmp(method_name, "lock") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/nio/channels/FileLock;"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/nio/channels/FileLock;") == 0) {
        if (strcmp(method_name, "release") == 0 || strcmp(method_name, "close") == 0) return 1;
        if (strcmp(method_name, "isValid") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/zip/ZipFile;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            const char *path = NULL;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                path = art_obj_get_string(args[0].v.l);
                if (!path) {
                    art_value_t pv = art_val_obj(NULL);
                    if (art_obj_get_field(args[0].v.l, "path", &pv) == 0 && pv.v.l) {
                        path = art_obj_get_string(pv.v.l);
                    }
                }
            }
            apk_archive_t *za = (path && *path) ? apk_open(path, NULL, 0) : NULL;
            if (!za) {
                art_vm_throw(vm, "Ljava/io/IOException;", path ? path : "null");
                return 1;
            }
            art_io_peer_t *p = io_peer_alloc(ART_IO_ZIPFILE);
            if (p) p->zip = za;
            else apk_close(za);
            this_obj->native_peer = p;
            return 1;
        }
        art_io_peer_t *p = io_peer_get(this_obj);
        if (strcmp(method_name, "entries") == 0) {
            art_object_t *list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            if (p && p->zip && list) {
                size_t cnt = apk_entry_count(p->zip);
                for (size_t i = 0; i < cnt; i++) {
                    const apk_entry_t *e = apk_entry_at(p->zip, i);
                    if (!e) continue;
                    art_object_t *ze = art_vm_new_object(vm, "Ljava/util/zip/ZipEntry;");
                    if (ze) {
                        art_obj_set_field(ze, "__name", art_val_obj(art_vm_new_string(vm, e->name)));
                        art_obj_set_field(ze, "__size", art_val_long((int64_t)e->uncompressed_size));
                        art_obj_set_field(ze, "__method", art_val_int((int32_t)e->method));
                        art_obj_set_field(ze, "__zip", art_val_obj(this_obj));
                        art_value_t zv = art_val_obj(ze), dv = art_val_int(0);
                        (void)art_vm_call_method(vm, list, "add", "(Ljava/lang/Object;)Z", &zv, 1, &dv);
                    }
                }
            }
            art_object_t *en = art_vm_new_object(vm, "Ljava/util/Enumeration;");
            if (en) {
                art_obj_set_field(en, "__list", art_val_obj(list));
                art_obj_set_field(en, "__pos", art_val_int(0));
            }
            if (out_ret) *out_ret = art_val_obj(en);
            return 1;
        }
        if (strcmp(method_name, "getEntry") == 0 && arg_count >= 1) {
            const char *ename = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                ? art_obj_get_string(args[0].v.l) : NULL;
            const apk_entry_t *e = (p && p->zip && ename) ? apk_find_entry(p->zip, ename) : NULL;
            art_object_t *ze = NULL;
            if (e) {
                ze = art_vm_new_object(vm, "Ljava/util/zip/ZipEntry;");
                if (ze) {
                    art_obj_set_field(ze, "__name", art_val_obj(art_vm_new_string(vm, e->name)));
                    art_obj_set_field(ze, "__size", art_val_long((int64_t)e->uncompressed_size));
                    art_obj_set_field(ze, "__method", art_val_int((int32_t)e->method));
                    art_obj_set_field(ze, "__zip", art_val_obj(this_obj));
                }
            }
            if (out_ret) *out_ret = art_val_obj(ze);
            return 1;
        }
        if (strcmp(method_name, "getInputStream") == 0 && arg_count >= 1 && args[0].v.l) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(args[0].v.l, "__name", &nv);
            const char *ename = art_obj_get_string(nv.v.l);
            uint8_t *buf = NULL;
            size_t sz = 0;
            if (p && p->zip && ename && apk_read_entry(p->zip, ename, &buf, &sz) == 0) {
                art_object_t *bis = art_vm_new_object(vm, "Ljava/io/ByteArrayInputStream;");
                art_io_peer_t *mp = io_peer_alloc(ART_IO_MEM_IN);
                if (mp) {
                    mp->buf = buf;
                    mp->len = sz;
                    mp->cap = sz;
                } else {
                    free(buf);
                }
                if (bis) bis->native_peer = mp;
                if (out_ret) *out_ret = art_val_obj(bis);
                return 1;
            }
            art_vm_throw(vm, "Ljava/io/IOException;", ename ? ename : "ZipEntry");
            return 1;
        }
        if (strcmp(method_name, "close") == 0) {
            if (p && p->zip) { apk_close(p->zip); p->zip = NULL; }
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/zip/ZipEntry;") == 0) {
        if (strcmp(method_name, "getName") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__name", &nv);
            if (out_ret) *out_ret = nv;
            return 1;
        }
        if (strcmp(method_name, "getSize") == 0 && this_obj) {
            art_value_t sv = art_val_long(-1);
            art_obj_get_field(this_obj, "__size", &sv);
            if (out_ret) *out_ret = sv;
            return 1;
        }
        if (strcmp(method_name, "getMethod") == 0 && this_obj) {
            art_value_t mv = art_val_int(8);
            art_obj_get_field(this_obj, "__method", &mv);
            if (out_ret) *out_ret = mv;
            return 1;
        }
        if (strcmp(method_name, "isDirectory") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__name", &nv);
            const char *s = art_obj_get_string(nv.v.l);
            size_t sl = s ? strlen(s) : 0;
            if (out_ret) *out_ret = art_val_int((sl > 0 && s[sl - 1] == '/') ? 1 : 0);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/Enumeration;") == 0) {
        if (this_obj) {
            art_value_t lv = art_val_obj(NULL), pv = art_val_int(0);
            art_obj_get_field(this_obj, "__list", &lv);
            art_obj_get_field(this_obj, "__pos", &pv);
            size_t cnt = (lv.v.l) ? lv.v.l->map_count : 0;
            if (strcmp(method_name, "hasMoreElements") == 0) {
                if (out_ret) *out_ret = art_val_int((pv.v.i >= 0 && (size_t)pv.v.i < cnt) ? 1 : 0);
                return 1;
            }
            if (strcmp(method_name, "nextElement") == 0) {
                art_value_t elem = art_val_obj(NULL);
                if (lv.v.l && pv.v.i >= 0 && (size_t)pv.v.i < cnt) {
                    elem = lv.v.l->map_vals[pv.v.i];
                    art_obj_set_field(this_obj, "__pos", art_val_int(pv.v.i + 1));
                }
                if (out_ret) *out_ret = elem;
                return 1;
            }
        }
    }

    if (strcmp(class_desc, "Ljava/net/URI;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            if (arg_count == 1) {
                art_obj_set_field(this_obj, "__text", args[0]);
                return 1;
            }
            char *ubuf = NULL;
            size_t ulen = 0, ucap = 0;
            const char *scheme = uri_arg_str(args, arg_count, 0);
            if (scheme && *scheme) {
                (void)uri_buf_append(&ubuf, &ulen, &ucap, scheme);
                (void)uri_buf_append(&ubuf, &ulen, &ucap, ":");
            }
            if (arg_count == 3) {
                /* URI(String scheme, String ssp, String fragment) */
                const char *ssp = uri_arg_str(args, arg_count, 1);
                const char *frag = uri_arg_str(args, arg_count, 2);
                if (ssp) (void)uri_buf_append(&ubuf, &ulen, &ucap, ssp);
                if (frag != NULL) {
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, "#");
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, frag);
                }
            } else if (arg_count == 4) {
                /* URI(String scheme, String host, String path, String fragment) */
                const char *host = uri_arg_str(args, arg_count, 1);
                const char *path = uri_arg_str(args, arg_count, 2);
                const char *frag = uri_arg_str(args, arg_count, 3);
                if (host && *host) {
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, "//");
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, host);
                }
                if (path && *path) (void)uri_buf_append(&ubuf, &ulen, &ucap, path);
                if (frag != NULL) {
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, "#");
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, frag);
                }
            } else if (arg_count == 5) {
                /* URI(String scheme, String authority, String path, String query, String fragment) */
                const char *auth = uri_arg_str(args, arg_count, 1);
                const char *path = uri_arg_str(args, arg_count, 2);
                const char *query = uri_arg_str(args, arg_count, 3);
                const char *frag = uri_arg_str(args, arg_count, 4);
                if (auth && *auth) {
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, "//");
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, auth);
                }
                if (path && *path) (void)uri_buf_append(&ubuf, &ulen, &ucap, path);
                if (query != NULL) {
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, "?");
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, query);
                }
                if (frag != NULL) {
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, "#");
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, frag);
                }
            } else if (arg_count >= 7) {
                /* URI(String scheme, String userInfo, String host, int port, String path, String query, String fragment) */
                const char *user_info = uri_arg_str(args, arg_count, 1);
                const char *host = uri_arg_str(args, arg_count, 2);
                int32_t port = (args[3].kind == ART_VAL_INT) ? args[3].v.i : -1;
                const char *path = uri_arg_str(args, arg_count, 4);
                const char *query = uri_arg_str(args, arg_count, 5);
                const char *frag = uri_arg_str(args, arg_count, 6);
                if (host && *host) {
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, "//");
                    if (user_info && *user_info) {
                        (void)uri_buf_append(&ubuf, &ulen, &ucap, user_info);
                        (void)uri_buf_append(&ubuf, &ulen, &ucap, "@");
                    }
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, host);
                    if (port >= 0) {
                        char pstr[24];
                        snprintf(pstr, sizeof(pstr), ":%d", port);
                        (void)uri_buf_append(&ubuf, &ulen, &ucap, pstr);
                    }
                }
                if (path && *path) (void)uri_buf_append(&ubuf, &ulen, &ucap, path);
                if (query != NULL) {
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, "?");
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, query);
                }
                if (frag != NULL) {
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, "#");
                    (void)uri_buf_append(&ubuf, &ulen, &ucap, frag);
                }
            }
            art_obj_set_field(this_obj, "__text",
                              art_val_obj(art_vm_new_string(vm, ubuf ? ubuf : "")));
            free(ubuf);
            return 1;
        }
        if (strcmp(method_name, "create") == 0 && arg_count >= 1) {
            art_object_t *u = art_vm_new_object(vm, "Ljava/net/URI;");
            if (u) art_obj_set_field(u, "__text", args[0]);
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
        art_value_t uv = art_val_obj(NULL);
        const char *ustr = "";
        if (this_obj && art_obj_get_field(this_obj, "__text", &uv) == 0 && uv.v.l) {
            const char *s = art_obj_get_string(uv.v.l);
            if (s) ustr = s;
        }
        if (strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ustr));
            return 1;
        }
        if (strcmp(method_name, "equals") == 0) {
            int eq = 0;
            if (this_obj && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (args[0].v.l == this_obj) {
                    eq = 1;
                } else if (strcmp(args[0].v.l->class_desc, "Ljava/net/URI;") == 0) {
                    art_value_t ov = art_val_obj(NULL);
                    const char *ostr = "";
                    if (art_obj_get_field(args[0].v.l, "__text", &ov) == 0 && ov.v.l) {
                        const char *os = art_obj_get_string(ov.v.l);
                        if (os) ostr = os;
                    }
                    eq = (strcmp(ustr, ostr) == 0) ? 1 : 0;
                }
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
        if (strcmp(method_name, "hashCode") == 0) {
            uint32_t h = 0;
            for (const unsigned char *p = (const unsigned char *)ustr; *p; p++) {
                h = h * 31U + (uint32_t)(*p);
            }
            if (out_ret) *out_ret = art_val_int((int32_t)h);
            return 1;
        }
        if (strcmp(method_name, "isOpaque") == 0) {
            if (out_ret) *out_ret = art_val_int(uri_is_opaque_str(ustr));
            return 1;
        }
        if (strcmp(method_name, "getScheme") == 0) {
            const char *col = uri_find_scheme_colon(ustr);
            if (!col) {
                if (out_ret) *out_ret = art_val_obj(NULL);
            } else {
                if (out_ret) *out_ret = art_val_obj(art_new_string_slice(vm, ustr, (size_t)(col - ustr)));
            }
            return 1;
        }
        if (strcmp(method_name, "getRawSchemeSpecificPart") == 0 ||
            strcmp(method_name, "getSchemeSpecificPart") == 0) {
            const char *col = uri_find_scheme_colon(ustr);
            const char *start = col ? (col + 1) : ustr;
            size_t slen = strcspn(start, "#");
            if (out_ret) *out_ret = art_val_obj(art_new_string_slice(vm, start, slen));
            return 1;
        }
        if (strcmp(method_name, "getRawAuthority") == 0 || strcmp(method_name, "getAuthority") == 0 ||
            strcmp(method_name, "getRawUserInfo") == 0 || strcmp(method_name, "getUserInfo") == 0 ||
            strcmp(method_name, "getHost") == 0 || strcmp(method_name, "getPort") == 0) {
            const char *as = NULL, *ae = NULL;
            if (!uri_find_authority(ustr, &as, &ae)) {
                if (out_ret) *out_ret = (strcmp(method_name, "getPort") == 0) ? art_val_int(-1) : art_val_obj(NULL);
                return 1;
            }
            size_t alen = (size_t)(ae - as);
            if (strcmp(method_name, "getRawAuthority") == 0 || strcmp(method_name, "getAuthority") == 0) {
                if (out_ret) *out_ret = art_val_obj(alen ? art_new_string_slice(vm, as, alen) : NULL);
                return 1;
            }
            const char *at = (const char *)memchr(as, '@', alen);
            if (strcmp(method_name, "getRawUserInfo") == 0 || strcmp(method_name, "getUserInfo") == 0) {
                if (!at) {
                    if (out_ret) *out_ret = art_val_obj(NULL);
                } else {
                    if (out_ret) *out_ret = art_val_obj(art_new_string_slice(vm, as, (size_t)(at - as)));
                }
                return 1;
            }
            const char *hp = at ? (at + 1) : as;
            size_t hplen = (size_t)(ae - hp);
            const char *col = (const char *)memchr(hp, ':', hplen);
            if (strcmp(method_name, "getPort") == 0) {
                int port = -1;
                if (col && (col + 1) < ae && col[1] >= '0' && col[1] <= '9') {
                    port = atoi(col + 1);
                }
                if (out_ret) *out_ret = art_val_int(port);
            } else {
                size_t hlen = col ? (size_t)(col - hp) : hplen;
                if (out_ret) *out_ret = art_val_obj(hlen ? art_new_string_slice(vm, hp, hlen) : NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "getRawPath") == 0 || strcmp(method_name, "getPath") == 0) {
            if (uri_is_opaque_str(ustr)) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            const char *as = NULL, *ae = NULL;
            const char *ps = NULL;
            if (uri_find_authority(ustr, &as, &ae)) {
                if (*ae == '/') ps = ae;
            } else {
                const char *col = uri_find_scheme_colon(ustr);
                ps = col ? (col + 1) : ustr;
            }
            if (!ps) {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ""));
                return 1;
            }
            size_t plen = strcspn(ps, "?#");
            if (out_ret) *out_ret = art_val_obj(art_new_string_slice(vm, ps, plen));
            return 1;
        }
        if (strcmp(method_name, "getRawQuery") == 0 || strcmp(method_name, "getQuery") == 0) {
            if (uri_is_opaque_str(ustr)) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            const char *q = strchr(ustr, '?');
            const char *f = strchr(ustr, '#');
            if (!q || (f && q > f)) {
                if (out_ret) *out_ret = art_val_obj(NULL);
            } else {
                size_t qlen = strcspn(q + 1, "#");
                if (out_ret) *out_ret = art_val_obj(art_new_string_slice(vm, q + 1, qlen));
            }
            return 1;
        }
        if (strcmp(method_name, "getRawFragment") == 0 || strcmp(method_name, "getFragment") == 0) {
            const char *f = strchr(ustr, '#');
            if (out_ret) *out_ret = art_val_obj(f ? art_vm_new_string(vm, f + 1) : NULL);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/nio/ByteOrder;") == 0) {
        if (strcmp(method_name, "nativeOrder") == 0) {
            art_object_t *bo = art_vm_new_object(vm, "Ljava/nio/ByteOrder;");
            if (bo) art_obj_set_field(bo, "__le", art_val_int(1));
            if (out_ret) *out_ret = art_val_obj(bo);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/nio/IntBuffer;") == 0 ||
        (this_obj && strcmp(this_obj->class_desc, "Ljava/nio/IntBuffer;") == 0)) {
        if (strcmp(method_name, "allocate") == 0 && arg_count >= 1) {
            int32_t cap = args[0].v.i > 0 ? args[0].v.i : 0;
            art_object_t *ib = art_vm_new_object(vm, "Ljava/nio/IntBuffer;");
            if (ib) {
                art_obj_set_field(ib, "__intBuf", art_val_obj(art_vm_new_array(vm, "[I", cap)));
                art_obj_set_field(ib, "__pos", art_val_int(0));
                art_obj_set_field(ib, "__limit", art_val_int(cap));
                art_obj_set_field(ib, "__cap", art_val_int(cap));
            }
            if (out_ret) *out_ret = art_val_obj(ib);
            return 1;
        }
        if (strcmp(method_name, "wrap") == 0 && arg_count >= 1 && args[0].v.l &&
            args[0].v.l->kind == ART_OBJ_ARRAY) {
            art_object_t *ia = args[0].v.l;
            int32_t off = (arg_count >= 3) ? args[1].v.i : 0;
            int32_t len = (arg_count >= 3) ? args[2].v.i : ia->array_len;
            if (off < 0) off = 0;
            if (off > ia->array_len) off = ia->array_len;
            if (len < 0) len = 0;
            if (off + len > ia->array_len) len = ia->array_len - off;
            art_object_t *ib = art_vm_new_object(vm, "Ljava/nio/IntBuffer;");
            if (ib) {
                art_obj_set_field(ib, "__intBuf", art_val_obj(ia));
                art_obj_set_field(ib, "__pos", art_val_int(off));
                art_obj_set_field(ib, "__limit", art_val_int(off + len));
                art_obj_set_field(ib, "__cap", art_val_int(ia->array_len));
            }
            if (out_ret) *out_ret = art_val_obj(ib);
            return 1;
        }
        if (this_obj) {
            art_value_t bv = art_val_obj(NULL), iv = art_val_obj(NULL), ov = art_val_int(0);
            art_value_t pv = art_val_int(0), lv = art_val_int(0), cv = art_val_int(0), ev = art_val_int(0);
            art_obj_get_field(this_obj, "__buf", &bv);
            art_obj_get_field(this_obj, "__intBuf", &iv);
            art_obj_get_field(this_obj, "__byteOffset", &ov);
            art_obj_get_field(this_obj, "__pos", &pv);
            art_obj_get_field(this_obj, "__limit", &lv);
            art_obj_get_field(this_obj, "__cap", &cv);
            art_obj_get_field(this_obj, "__littleEndian", &ev);
            art_object_t *ba = (bv.kind == ART_VAL_OBJECT && bv.v.l && bv.v.l->kind == ART_OBJ_ARRAY) ? bv.v.l : NULL;
            art_object_t *ia = (iv.kind == ART_VAL_OBJECT && iv.v.l && iv.v.l->kind == ART_OBJ_ARRAY) ? iv.v.l : NULL;
            int32_t boff = ov.v.i, pos = pv.v.i, lim = lv.v.i, cap = cv.v.i, le = ev.v.i;

            if (strcmp(method_name, "position") == 0) {
                if (arg_count >= 1) {
                    art_obj_set_field(this_obj, "__pos", args[0]);
                    if (out_ret) *out_ret = art_val_obj(this_obj);
                } else {
                    if (out_ret) *out_ret = art_val_int(pos);
                }
                return 1;
            }
            if (strcmp(method_name, "limit") == 0) {
                if (arg_count >= 1) {
                    art_obj_set_field(this_obj, "__limit", args[0]);
                    if (out_ret) *out_ret = art_val_obj(this_obj);
                } else {
                    if (out_ret) *out_ret = art_val_int(lim);
                }
                return 1;
            }
            if (strcmp(method_name, "capacity") == 0) {
                if (out_ret) *out_ret = art_val_int(cap);
                return 1;
            }
            if (strcmp(method_name, "remaining") == 0) {
                if (out_ret) *out_ret = art_val_int(lim > pos ? lim - pos : 0);
                return 1;
            }
            if (strcmp(method_name, "hasRemaining") == 0) {
                if (out_ret) *out_ret = art_val_int(pos < lim ? 1 : 0);
                return 1;
            }
            if (strcmp(method_name, "rewind") == 0) {
                art_obj_set_field(this_obj, "__pos", art_val_int(0));
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
            if (strcmp(method_name, "flip") == 0) {
                art_obj_set_field(this_obj, "__limit", art_val_int(pos));
                art_obj_set_field(this_obj, "__pos", art_val_int(0));
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
            if (strcmp(method_name, "clear") == 0) {
                art_obj_set_field(this_obj, "__pos", art_val_int(0));
                art_obj_set_field(this_obj, "__limit", art_val_int(cap));
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
            if (strcmp(method_name, "array") == 0) {
                if (out_ret) *out_ret = art_val_obj(ia);
                return 1;
            }
            if (strcmp(method_name, "order") == 0) {
                art_value_t bov = art_val_obj(NULL);
                (void)art_vm_get_static_field(vm, "Ljava/nio/ByteOrder;",
                                              le ? "LITTLE_ENDIAN" : "BIG_ENDIAN", &bov);
                if (out_ret) *out_ret = bov;
                return 1;
            }
            if (strcmp(method_name, "get") == 0) {
                if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                    args[0].v.l->kind == ART_OBJ_ARRAY) {
                    art_object_t *dst = args[0].v.l;
                    int32_t off = (arg_count >= 3) ? args[1].v.i : 0;
                    int32_t len = (arg_count >= 3) ? args[2].v.i : dst->array_len;
                    for (int32_t i = 0; i < len && off + i < dst->array_len; i++) {
                        int32_t idx = pos + i;
                        int32_t val = 0;
                        if (ia) {
                            if (idx >= 0 && idx < ia->array_len) val = ia->array_data[idx].v.i;
                        } else if (ba) {
                            int32_t bi = boff + idx * 4;
                            uint32_t u = 0;
                            for (int b = 0; b < 4; b++) {
                                uint8_t by = (bi + b >= 0 && bi + b < ba->array_len)
                                             ? (uint8_t)(ba->array_data[bi + b].v.i & 0xFF) : 0;
                                if (le) u |= ((uint32_t)by << (b * 8));
                                else u = (u << 8) | by;
                            }
                            val = (int32_t)u;
                        }
                        dst->array_data[off + i] = art_val_int(val);
                    }
                    art_obj_set_field(this_obj, "__pos", art_val_int(pos + len));
                    if (out_ret) *out_ret = art_val_obj(this_obj);
                    return 1;
                }
                int32_t idx = (arg_count >= 1 && args[0].kind == ART_VAL_INT) ? args[0].v.i : pos;
                if (arg_count == 0) art_obj_set_field(this_obj, "__pos", art_val_int(pos + 1));
                int32_t val = 0;
                if (ia) {
                    if (idx >= 0 && idx < ia->array_len) val = ia->array_data[idx].v.i;
                } else if (ba) {
                    int32_t bi = boff + idx * 4;
                    uint32_t u = 0;
                    for (int b = 0; b < 4; b++) {
                        uint8_t by = (bi + b >= 0 && bi + b < ba->array_len)
                                     ? (uint8_t)(ba->array_data[bi + b].v.i & 0xFF) : 0;
                        if (le) u |= ((uint32_t)by << (b * 8));
                        else u = (u << 8) | by;
                    }
                    val = (int32_t)u;
                }
                if (out_ret) *out_ret = art_val_int(val);
                return 1;
            }
            if (strcmp(method_name, "put") == 0 && arg_count >= 1) {
                if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                    art_object_t *src = args[0].v.l;
                    int32_t off = (arg_count >= 3) ? args[1].v.i : 0;
                    int32_t len = (arg_count >= 3) ? args[2].v.i : src->array_len;
                    for (int32_t i = 0; i < len && off + i < src->array_len; i++) {
                        int32_t idx = pos + i;
                        int32_t val = src->array_data[off + i].v.i;
                        if (ia) {
                            if (idx >= 0 && idx < ia->array_len) ia->array_data[idx] = art_val_int(val);
                        } else if (ba) {
                            int32_t bi = boff + idx * 4;
                            uint32_t u = (uint32_t)val;
                            for (int b = 0; b < 4; b++) {
                                if (bi + b >= 0 && bi + b < ba->array_len) {
                                    int shift = le ? (b * 8) : ((3 - b) * 8);
                                    ba->array_data[bi + b] = art_val_int((int8_t)((u >> shift) & 0xFF));
                                }
                            }
                        }
                    }
                    art_obj_set_field(this_obj, "__pos", art_val_int(pos + len));
                } else {
                    int32_t idx = (arg_count >= 2) ? args[0].v.i : pos;
                    int32_t val = (arg_count >= 2) ? args[1].v.i : args[0].v.i;
                    if (ia) {
                        if (idx >= 0 && idx < ia->array_len) ia->array_data[idx] = art_val_int(val);
                    } else if (ba) {
                        int32_t bi = boff + idx * 4;
                        uint32_t u = (uint32_t)val;
                        for (int b = 0; b < 4; b++) {
                            if (bi + b >= 0 && bi + b < ba->array_len) {
                                int shift = le ? (b * 8) : ((3 - b) * 8);
                                ba->array_data[bi + b] = art_val_int((int8_t)((u >> shift) & 0xFF));
                            }
                        }
                    }
                    if (arg_count < 2) art_obj_set_field(this_obj, "__pos", art_val_int(pos + 1));
                }
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
        }
    }

    if (strcmp(class_desc, "Ljava/nio/ByteBuffer;") == 0 ||
        strcmp(class_desc, "Ljava/nio/MappedByteBuffer;") == 0 ||
        strcmp(class_desc, "Ljava/nio/Buffer;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Ljava/nio/ByteBuffer;"))) {
        if ((strcmp(method_name, "allocate") == 0 || strcmp(method_name, "allocateDirect") == 0) && arg_count >= 1) {
            int32_t cap = args[0].v.i > 0 ? args[0].v.i : 0;
            art_object_t *bb = art_vm_new_object(vm, "Ljava/nio/ByteBuffer;");
            if (bb) {
                art_obj_set_field(bb, "__buf", art_val_obj(art_vm_new_array(vm, "[B", cap)));
                art_obj_set_field(bb, "__pos", art_val_int(0));
                art_obj_set_field(bb, "__limit", art_val_int(cap));
                art_obj_set_field(bb, "__cap", art_val_int(cap));
            }
            if (out_ret) *out_ret = art_val_obj(bb);
            return 1;
        }
        if (strcmp(method_name, "wrap") == 0 && arg_count >= 1 && args[0].v.l &&
            args[0].v.l->kind == ART_OBJ_ARRAY) {
            art_object_t *ba = args[0].v.l;
            int32_t off = (arg_count >= 3) ? args[1].v.i : 0;
            int32_t len = (arg_count >= 3) ? args[2].v.i : ba->array_len;
            if (off < 0) off = 0;
            if (off > ba->array_len) off = ba->array_len;
            if (len < 0) len = 0;
            if (off + len > ba->array_len) len = ba->array_len - off;
            art_object_t *bb = art_vm_new_object(vm, "Ljava/nio/ByteBuffer;");
            if (bb) {
                art_obj_set_field(bb, "__buf", art_val_obj(ba));
                art_obj_set_field(bb, "__pos", art_val_int(off));
                art_obj_set_field(bb, "__limit", art_val_int(off + len));
                art_obj_set_field(bb, "__cap", art_val_int(ba->array_len));
            }
            if (out_ret) *out_ret = art_val_obj(bb);
            return 1;
        }
        if (this_obj) {
            art_value_t bv = art_val_obj(NULL), ov = art_val_int(0);
            art_value_t pv = art_val_int(0), lv = art_val_int(0), cv = art_val_int(0), ev = art_val_int(0);
            art_obj_get_field(this_obj, "__buf", &bv);
            art_obj_get_field(this_obj, "__byteOffset", &ov);
            art_obj_get_field(this_obj, "__pos", &pv);
            art_obj_get_field(this_obj, "__limit", &lv);
            art_obj_get_field(this_obj, "__cap", &cv);
            art_obj_get_field(this_obj, "__littleEndian", &ev);
            art_object_t *ba = (bv.kind == ART_VAL_OBJECT && bv.v.l && bv.v.l->kind == ART_OBJ_ARRAY) ? bv.v.l : NULL;
            int32_t boff = ov.v.i, pos = pv.v.i, lim = lv.v.i, cap = cv.v.i, le = ev.v.i;

            if (strcmp(method_name, "order") == 0) {
                if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                    art_value_t lev = art_val_int(0);
                    art_obj_get_field(args[0].v.l, "__le", &lev);
                    art_obj_set_field(this_obj, "__littleEndian", art_val_int(lev.v.i ? 1 : 0));
                    if (out_ret) *out_ret = art_val_obj(this_obj);
                } else {
                    art_value_t bov = art_val_obj(NULL);
                    (void)art_vm_get_static_field(vm, "Ljava/nio/ByteOrder;",
                                                  le ? "LITTLE_ENDIAN" : "BIG_ENDIAN", &bov);
                    if (out_ret) *out_ret = bov;
                }
                return 1;
            }
            if (strcmp(method_name, "slice") == 0) {
                int32_t rem = (lim > pos) ? (lim - pos) : 0;
                art_object_t *nb = art_vm_new_object(vm, "Ljava/nio/ByteBuffer;");
                if (nb) {
                    art_obj_set_field(nb, "__buf", art_val_obj(ba));
                    art_obj_set_field(nb, "__byteOffset", art_val_int(boff + pos));
                    art_obj_set_field(nb, "__pos", art_val_int(0));
                    art_obj_set_field(nb, "__limit", art_val_int(rem));
                    art_obj_set_field(nb, "__cap", art_val_int(rem));
                    art_obj_set_field(nb, "__littleEndian", art_val_int(0));
                }
                if (out_ret) *out_ret = art_val_obj(nb);
                return 1;
            }
            if (strcmp(method_name, "duplicate") == 0 ||
                strcmp(method_name, "asReadOnlyBuffer") == 0) {
                art_object_t *nb = art_vm_new_object(vm, "Ljava/nio/ByteBuffer;");
                if (nb) {
                    art_obj_set_field(nb, "__buf", art_val_obj(ba));
                    art_obj_set_field(nb, "__byteOffset", art_val_int(boff));
                    art_obj_set_field(nb, "__pos", art_val_int(pos));
                    art_obj_set_field(nb, "__limit", art_val_int(lim));
                    art_obj_set_field(nb, "__cap", art_val_int(cap));
                    art_obj_set_field(nb, "__littleEndian", art_val_int(le ? 1 : 0));
                }
                if (out_ret) *out_ret = art_val_obj(nb);
                return 1;
            }
            if (strcmp(method_name, "asIntBuffer") == 0) {
                int32_t icap = (lim > pos) ? ((lim - pos) / 4) : 0;
                art_object_t *ib = art_vm_new_object(vm, "Ljava/nio/IntBuffer;");
                if (ib) {
                    art_obj_set_field(ib, "__buf", art_val_obj(ba));
                    art_obj_set_field(ib, "__byteOffset", art_val_int(boff + pos));
                    art_obj_set_field(ib, "__pos", art_val_int(0));
                    art_obj_set_field(ib, "__limit", art_val_int(icap));
                    art_obj_set_field(ib, "__cap", art_val_int(icap));
                    art_obj_set_field(ib, "__littleEndian", art_val_int(le ? 1 : 0));
                }
                if (out_ret) *out_ret = art_val_obj(ib);
                return 1;
            }
            if (strcmp(method_name, "position") == 0) {
                if (arg_count >= 1) {
                    art_obj_set_field(this_obj, "__pos", args[0]);
                    if (out_ret) *out_ret = art_val_obj(this_obj);
                } else {
                    if (out_ret) *out_ret = art_val_int(pos);
                }
                return 1;
            }
            if (strcmp(method_name, "limit") == 0) {
                if (arg_count >= 1) {
                    art_obj_set_field(this_obj, "__limit", args[0]);
                    if (out_ret) *out_ret = art_val_obj(this_obj);
                } else {
                    if (out_ret) *out_ret = art_val_int(lim);
                }
                return 1;
            }
            if (strcmp(method_name, "capacity") == 0) {
                if (out_ret) *out_ret = art_val_int(cap);
                return 1;
            }
            if (strcmp(method_name, "remaining") == 0) {
                if (out_ret) *out_ret = art_val_int(lim > pos ? lim - pos : 0);
                return 1;
            }
            if (strcmp(method_name, "hasRemaining") == 0) {
                if (out_ret) *out_ret = art_val_int(pos < lim ? 1 : 0);
                return 1;
            }
            if (strcmp(method_name, "rewind") == 0) {
                art_obj_set_field(this_obj, "__pos", art_val_int(0));
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
            if (strcmp(method_name, "flip") == 0) {
                art_obj_set_field(this_obj, "__limit", art_val_int(pos));
                art_obj_set_field(this_obj, "__pos", art_val_int(0));
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
            if (strcmp(method_name, "clear") == 0) {
                art_obj_set_field(this_obj, "__pos", art_val_int(0));
                art_obj_set_field(this_obj, "__limit", art_val_int(cap));
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
            if (strcmp(method_name, "compact") == 0) {
                int32_t rem = (lim > pos) ? (lim - pos) : 0;
                if (ba && rem > 0 && pos > 0) {
                    for (int32_t i = 0; i < rem; i++) {
                        int32_t src_i = boff + pos + i;
                        int32_t dst_i = boff + i;
                        if (src_i >= 0 && src_i < ba->array_len && dst_i >= 0 && dst_i < ba->array_len) {
                            ba->array_data[dst_i] = ba->array_data[src_i];
                        }
                    }
                }
                art_obj_set_field(this_obj, "__pos", art_val_int(rem));
                art_obj_set_field(this_obj, "__limit", art_val_int(cap));
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
            if (strcmp(method_name, "hasArray") == 0) {
                if (out_ret) *out_ret = art_val_int(ba ? 1 : 0);
                return 1;
            }
            if (strcmp(method_name, "array") == 0) {
                if (out_ret) *out_ret = art_val_obj(ba);
                return 1;
            }
            if (strcmp(method_name, "arrayOffset") == 0) {
                if (out_ret) *out_ret = art_val_int(boff);
                return 1;
            }
            if (strcmp(method_name, "get") == 0 && ba) {
                if (arg_count == 0) {
                    int32_t bi = boff + pos;
                    int8_t b = (bi >= 0 && bi < ba->array_len) ? (int8_t)ba->array_data[bi].v.i : 0;
                    art_obj_set_field(this_obj, "__pos", art_val_int(pos + 1));
                    if (out_ret) *out_ret = art_val_int(b);
                    return 1;
                }
                if (arg_count == 1 && args[0].kind == ART_VAL_INT) {
                    int32_t bi = boff + args[0].v.i;
                    int8_t b = (bi >= 0 && bi < ba->array_len) ? (int8_t)ba->array_data[bi].v.i : 0;
                    if (out_ret) *out_ret = art_val_int(b);
                    return 1;
                }
                if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                    args[0].v.l->kind == ART_OBJ_ARRAY) {
                    art_object_t *dst = args[0].v.l;
                    int32_t off = (arg_count >= 3) ? args[1].v.i : 0;
                    int32_t len = (arg_count >= 3) ? args[2].v.i : dst->array_len;
                    for (int32_t i = 0; i < len && off + i < dst->array_len; i++) {
                        int32_t bi = boff + pos + i;
                        if (bi >= 0 && bi < ba->array_len) {
                            dst->array_data[off + i] = ba->array_data[bi];
                        }
                    }
                    art_obj_set_field(this_obj, "__pos", art_val_int(pos + len));
                    if (out_ret) *out_ret = art_val_obj(this_obj);
                    return 1;
                }
            }
            if ((strcmp(method_name, "getShort") == 0 || strcmp(method_name, "getChar") == 0 ||
                 strcmp(method_name, "getInt") == 0 || strcmp(method_name, "getFloat") == 0 ||
                 strcmp(method_name, "getLong") == 0 || strcmp(method_name, "getDouble") == 0) && ba) {
                int nbytes = (strcmp(method_name, "getShort") == 0 || strcmp(method_name, "getChar") == 0) ? 2 :
                             ((strcmp(method_name, "getInt") == 0 || strcmp(method_name, "getFloat") == 0) ? 4 : 8);
                int32_t idx = (arg_count >= 1 && args[0].kind == ART_VAL_INT) ? args[0].v.i : pos;
                if (arg_count == 0) art_obj_set_field(this_obj, "__pos", art_val_int(pos + nbytes));
                int32_t bi = boff + idx;
                uint64_t val = 0;
                for (int i = 0; i < nbytes; i++) {
                    uint8_t b = (bi + i >= 0 && bi + i < ba->array_len)
                                ? (uint8_t)(ba->array_data[bi + i].v.i & 0xFF) : 0;
                    if (le) val |= ((uint64_t)b << (i * 8));
                    else val = (val << 8) | b;
                }
                if (out_ret) {
                    if (strcmp(method_name, "getShort") == 0) *out_ret = art_val_int((int16_t)val);
                    else if (strcmp(method_name, "getChar") == 0) *out_ret = art_val_int((uint16_t)val);
                    else if (strcmp(method_name, "getInt") == 0) *out_ret = art_val_int((int32_t)val);
                    else if (strcmp(method_name, "getFloat") == 0) {
                        uint32_t u32 = (uint32_t)val;
                        float fv = 0.0f;
                        memcpy(&fv, &u32, 4);
                        *out_ret = art_val_float(fv);
                    } else if (strcmp(method_name, "getDouble") == 0) {
                        double dv = 0.0;
                        memcpy(&dv, &val, 8);
                        *out_ret = art_val_double(dv);
                    } else {
                        *out_ret = art_val_long((int64_t)val);
                    }
                }
                return 1;
            }
            if (strcmp(method_name, "put") == 0 && ba && arg_count >= 1) {
                if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                    art_object_t *src = args[0].v.l;
                    int32_t off = (arg_count >= 3) ? args[1].v.i : 0;
                    int32_t len = (arg_count >= 3) ? args[2].v.i : src->array_len;
                    for (int32_t i = 0; i < len && off + i < src->array_len; i++) {
                        int32_t bi = boff + pos + i;
                        if (bi >= 0 && bi < ba->array_len) ba->array_data[bi] = src->array_data[off + i];
                    }
                    art_obj_set_field(this_obj, "__pos", art_val_int(pos + len));
                } else if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                    art_object_t *src_bb = args[0].v.l;
                    art_value_t sbv = art_val_obj(NULL), sov = art_val_int(0), spv = art_val_int(0), slv = art_val_int(0);
                    art_obj_get_field(src_bb, "__buf", &sbv);
                    art_obj_get_field(src_bb, "__byteOffset", &sov);
                    art_obj_get_field(src_bb, "__pos", &spv);
                    art_obj_get_field(src_bb, "__limit", &slv);
                    art_object_t *sba = (sbv.kind == ART_VAL_OBJECT && sbv.v.l && sbv.v.l->kind == ART_OBJ_ARRAY) ? sbv.v.l : NULL;
                    int32_t srem = (slv.v.i > spv.v.i) ? (slv.v.i - spv.v.i) : 0;
                    if (sba && srem > 0) {
                        for (int32_t i = 0; i < srem; i++) {
                            int32_t si = sov.v.i + spv.v.i + i;
                            int32_t di = boff + pos + i;
                            if (si >= 0 && si < sba->array_len && di >= 0 && di < ba->array_len) {
                                ba->array_data[di] = sba->array_data[si];
                            }
                        }
                        art_obj_set_field(src_bb, "__pos", art_val_int(spv.v.i + srem));
                        art_obj_set_field(this_obj, "__pos", art_val_int(pos + srem));
                    }
                } else if (arg_count >= 2) {
                    int32_t bi = boff + args[0].v.i;
                    if (bi >= 0 && bi < ba->array_len) ba->array_data[bi] = art_val_int((int8_t)args[1].v.i);
                } else {
                    int32_t bi = boff + pos;
                    if (bi >= 0 && bi < ba->array_len) ba->array_data[bi] = art_val_int((int8_t)args[0].v.i);
                    art_obj_set_field(this_obj, "__pos", art_val_int(pos + 1));
                }
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
            if ((strcmp(method_name, "putShort") == 0 || strcmp(method_name, "putChar") == 0 ||
                 strcmp(method_name, "putInt") == 0 || strcmp(method_name, "putFloat") == 0 ||
                 strcmp(method_name, "putLong") == 0 || strcmp(method_name, "putDouble") == 0) && ba && arg_count >= 1) {
                int nbytes = (strcmp(method_name, "putShort") == 0 || strcmp(method_name, "putChar") == 0) ? 2 :
                             ((strcmp(method_name, "putInt") == 0 || strcmp(method_name, "putFloat") == 0) ? 4 : 8);
                int32_t idx = (arg_count >= 2) ? args[0].v.i : pos;
                int vi = (arg_count >= 2) ? 1 : 0;
                uint64_t val = 0;
                if (strcmp(method_name, "putFloat") == 0) {
                    uint32_t u32 = 0;
                    float fv = args[vi].v.f;
                    memcpy(&u32, &fv, 4);
                    val = (uint64_t)u32;
                } else if (strcmp(method_name, "putDouble") == 0) {
                    double dv = args[vi].v.d;
                    memcpy(&val, &dv, 8);
                } else if (nbytes == 8) {
                    val = (uint64_t)args[vi].v.j;
                } else {
                    val = (uint64_t)(uint32_t)args[vi].v.i;
                }
                int32_t bi = boff + idx;
                for (int i = 0; i < nbytes; i++) {
                    if (bi + i >= 0 && bi + i < ba->array_len) {
                        int shift = le ? (i * 8) : ((nbytes - 1 - i) * 8);
                        ba->array_data[bi + i] = art_val_int((int8_t)((val >> shift) & 0xFF));
                    }
                }
                if (arg_count < 2) art_obj_set_field(this_obj, "__pos", art_val_int(pos + nbytes));
                if (out_ret) *out_ret = art_val_obj(this_obj);
                return 1;
            }
        }
    }

    /* === 6b. java.io Readers & Writers (BufferedReader/InputStreamReader/BufferedWriter/OutputStreamWriter/FileWriter/StringWriter) === */
    if (strcmp(class_desc, "Ljava/io/Writer;") == 0 ||
        strcmp(class_desc, "Ljava/io/BufferedWriter;") == 0 ||
        strcmp(class_desc, "Ljava/io/OutputStreamWriter;") == 0 ||
        strcmp(class_desc, "Ljava/io/FileWriter;") == 0 ||
        strcmp(class_desc, "Ljava/io/PrintWriter;") == 0 ||
        strcmp(class_desc, "Ljava/io/StringWriter;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (strcmp(class_desc, "Ljava/io/FileWriter;") == 0 && arg_count >= 1 && args[0].v.l) {
                const char *path = art_obj_get_string(args[0].v.l);
                if (!path) {
                    art_value_t pv = art_val_obj(NULL);
                    if (art_obj_get_field(args[0].v.l, "path", &pv) == 0 && pv.v.l) path = art_obj_get_string(pv.v.l);
                }
                int app = (arg_count >= 2 && args[1].v.i != 0);
                if (path) ensure_parent_dirs(path);
                FILE *f = path ? fopen(path, app ? "ab" : "wb") : NULL;
                art_io_peer_t *p = io_peer_alloc(ART_IO_FILE_OUT);
                if (p) p->fp = f; else if (f) fclose(f);
                this_obj->native_peer = p;
            } else if (strcmp(class_desc, "Ljava/io/StringWriter;") == 0) {
                this_obj->native_peer = io_peer_alloc(ART_IO_MEM_OUT);
            } else if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__out", args[0]);
            }
            return 1;
        }
        if ((strcmp(method_name, "write") == 0 || strcmp(method_name, "append") == 0 ||
             strcmp(method_name, "print") == 0 || strcmp(method_name, "println") == 0) && this_obj) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                const char *s = art_obj_get_string(args[0].v.l);
                if (s && *s) {
                    (void)art_stream_write_bytes(vm, this_obj, (const uint8_t *)s, (int)strlen(s));
                }
            } else if (arg_count >= 1 && args[0].kind == ART_VAL_INT) {
                uint8_t ch = (uint8_t)(args[0].v.i & 0xFF);
                (void)art_stream_write_bytes(vm, this_obj, &ch, 1);
            }
            if (strcmp(method_name, "println") == 0) {
                uint8_t nl = '\n';
                (void)art_stream_write_bytes(vm, this_obj, &nl, 1);
            }
            if (strcmp(method_name, "append") == 0 && out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "newLine") == 0 && this_obj) {
            uint8_t nl = '\n';
            (void)art_stream_write_bytes(vm, this_obj, &nl, 1);
            return 1;
        }
        if (strcmp(method_name, "flush") == 0 || strcmp(method_name, "close") == 0) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->fp) {
                if (strcmp(method_name, "close") == 0) { fclose(p->fp); p->fp = NULL; }
                else fflush(p->fp);
            } else {
                art_object_t *inner = stream_wrapped_out(this_obj);
                if (inner) {
                    art_value_t dummy = art_val_void();
                    (void)art_vm_invoke_resolved(vm, inner->class_desc, method_name, "()V", inner, NULL, 0, 0, &dummy);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "toString") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->kind == ART_IO_MEM_OUT && p->buf) {
                char *s = (char *)malloc(p->len + 1);
                if (s) {
                    memcpy(s, p->buf, p->len);
                    s[p->len] = '\0';
                    if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, s));
                    free(s);
                    return 1;
                }
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/io/Reader;") == 0 ||
        strcmp(class_desc, "Ljava/io/BufferedReader;") == 0 ||
        strcmp(class_desc, "Ljava/io/InputStreamReader;") == 0 ||
        strcmp(class_desc, "Ljava/io/FileReader;") == 0 ||
        strcmp(class_desc, "Ljava/io/StringReader;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (strcmp(class_desc, "Ljava/io/StringReader;") == 0 && arg_count >= 1 && args[0].v.l) {
                const char *s = art_obj_get_string(args[0].v.l);
                art_io_peer_t *p = io_peer_alloc(ART_IO_MEM_IN);
                if (p && s) {
                    size_t sl = strlen(s);
                    p->buf = (uint8_t *)malloc(sl + 1);
                    if (p->buf) { memcpy(p->buf, s, sl + 1); p->len = sl; p->cap = sl + 1; }
                }
                this_obj->native_peer = p;
            } else if (strcmp(class_desc, "Ljava/io/FileReader;") == 0 && arg_count >= 1 && args[0].v.l) {
                const char *path = art_obj_get_string(args[0].v.l);
                if (!path) {
                    art_value_t pv = art_val_obj(NULL);
                    if (art_obj_get_field(args[0].v.l, "path", &pv) == 0 && pv.v.l) path = art_obj_get_string(pv.v.l);
                }
                FILE *f = path ? fopen(path, "rb") : NULL;
                if (!f) { art_vm_throw(vm, "Ljava/io/FileNotFoundException;", path ? path : "null"); return 1; }
                art_io_peer_t *p = io_peer_alloc(ART_IO_FILE_IN);
                if (p) p->fp = f; else fclose(f);
                this_obj->native_peer = p;
            } else if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__in", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "readLine") == 0 && this_obj) {
            char *line = (char *)malloc(2048);
            if (!line) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            size_t len = 0;
            int got_any = 0;
            while (len + 1 < 2048U) {
                uint8_t b = 0;
                int n = art_stream_read_bytes(vm, this_obj, &b, 1);
                if (n <= 0) break;
                got_any = 1;
                if (b == '\n') break;
                if (b == '\r') continue;
                line[len++] = (char)b;
            }
            line[len] = '\0';
            if (out_ret) *out_ret = got_any ? art_val_obj(art_vm_new_string(vm, line)) : art_val_obj(NULL);
            free(line);
            return 1;
        }
        if (strcmp(method_name, "read") == 0 && this_obj) {
            if (arg_count == 0) {
                uint8_t b = 0;
                int n = art_stream_read_bytes(vm, this_obj, &b, 1);
                if (out_ret) *out_ret = art_val_int(n == 1 ? (int32_t)b : -1);
                return 1;
            }
            if (arg_count >= 1 && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *ca = args[0].v.l;
                int off = (arg_count >= 2) ? args[1].v.i : 0;
                int len = (arg_count >= 3) ? args[2].v.i : (ca->array_len - off);
                if (len <= 0 || off < 0 || off + len > ca->array_len) {
                    if (out_ret) *out_ret = art_val_int(0);
                    return 1;
                }
                uint8_t *tmp = (uint8_t *)malloc((size_t)len);
                int n = tmp ? art_stream_read_bytes(vm, this_obj, tmp, len) : -1;
                for (int i = 0; i < n; i++) ca->array_data[off + i] = art_val_int((int32_t)tmp[i]);
                free(tmp);
                if (out_ret) *out_ret = art_val_int(n);
                return 1;
            }
        }
        if (strcmp(method_name, "close") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->fp) { fclose(p->fp); p->fp = NULL; }
            return 1;
        }
    }

    /* === 6c. android.util.JsonReader (streaming JSON pull parser) === */
    if (strcmp(class_desc, "Landroid/util/JsonReader;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count < 1 || args[0].kind != ART_VAL_OBJECT || !args[0].v.l) {
                art_vm_throw(vm, "Ljava/lang/NullPointerException;", "in == null");
                return 1;
            }
            art_object_t *reader_obj = args[0].v.l;
            art_obj_set_field(this_obj, "__in", args[0]);
            art_io_peer_t *p = io_peer_alloc(ART_IO_JSON_READER);
            if (p) {
                p->json_stack[0] = JSON_SCOPE_EMPTY_DOCUMENT;
                p->json_sp = 1;
                uint8_t *chunk = (uint8_t *)malloc(4096);
                if (chunk) {
                    for (;;) {
                        int n = art_stream_read_bytes(vm, reader_obj, chunk, 4096);
                        if (n <= 0) break;
                        mem_out_append(p, chunk, (size_t)n);
                        if (p->len > 16U * 1024U * 1024U) break;
                    }
                    free(chunk);
                }
                if (p->len == 0 && !vm->pending_exception &&
                    art_vm_find_dex_method(vm, reader_obj->class_desc, "read", "([CII)I", 1)) {
                    art_object_t *ca = art_vm_new_array(vm, "C", 2048);
                    uint8_t *u8 = ca ? (uint8_t *)malloc(8192) : NULL;
                    if (ca && u8) {
                        for (;;) {
                            art_value_t rargs[3] = { art_val_obj(ca), art_val_int(0), art_val_int(2048) };
                            art_value_t rret = art_val_int(-1);
                            if (art_vm_invoke_resolved(vm, reader_obj->class_desc, "read", "([CII)I",
                                                       reader_obj, rargs, 3, 0, &rret) != 0) {
                                break;
                            }
                            if (vm->pending_exception) break;
                            int n = rret.v.i;
                            if (n <= 0) break;
                            if (n > 2048) n = 2048;
                            size_t u8_len = 0;
                            for (int i = 0; i < n; i++) {
                                uint32_t ch = (uint32_t)(ca->array_data[i].v.i & 0xFFFF);
                                if (ch >= 0xD800U && ch <= 0xDBFFU && i + 1 < n) {
                                    uint32_t lo = (uint32_t)(ca->array_data[i + 1].v.i & 0xFFFF);
                                    if (lo >= 0xDC00U && lo <= 0xDFFFU) {
                                        ch = 0x10000U + ((ch - 0xD800U) << 10) + (lo - 0xDC00U);
                                        i++;
                                    }
                                }
                                if (ch < 0x80U) {
                                    u8[u8_len++] = (uint8_t)ch;
                                } else if (ch < 0x800U) {
                                    u8[u8_len++] = (uint8_t)(0xC0U | (ch >> 6));
                                    u8[u8_len++] = (uint8_t)(0x80U | (ch & 0x3FU));
                                } else if (ch < 0x10000U) {
                                    u8[u8_len++] = (uint8_t)(0xE0U | (ch >> 12));
                                    u8[u8_len++] = (uint8_t)(0x80U | ((ch >> 6) & 0x3FU));
                                    u8[u8_len++] = (uint8_t)(0x80U | (ch & 0x3FU));
                                } else {
                                    u8[u8_len++] = (uint8_t)(0xF0U | (ch >> 18));
                                    u8[u8_len++] = (uint8_t)(0x80U | ((ch >> 12) & 0x3FU));
                                    u8[u8_len++] = (uint8_t)(0x80U | ((ch >> 6) & 0x3FU));
                                    u8[u8_len++] = (uint8_t)(0x80U | (ch & 0x3FU));
                                }
                            }
                            if (u8_len > 0) mem_out_append(p, u8, u8_len);
                            if (p->len > 16U * 1024U * 1024U) break;
                        }
                    }
                    free(u8);
                }
                if (p->len >= 3 && p->buf && p->buf[0] == 0xEF && p->buf[1] == 0xBB && p->buf[2] == 0xBF) {
                    p->pos = 3;
                }
            }
            this_obj->native_peer = p;
            return 1;
        }
        art_io_peer_t *p = io_peer_get(this_obj);
        if (strcmp(method_name, "setLenient") == 0) {
            if (p && arg_count >= 1) p->json_lenient = (args[0].v.i != 0) ? 1 : 0;
            return 1;
        }
        if (strcmp(method_name, "isLenient") == 0) {
            if (out_ret) *out_ret = art_val_int((p && p->json_lenient) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "close") == 0) {
            if (p) p->json_closed = 1;
            art_object_t *inner = stream_wrapped_in(this_obj);
            if (inner) {
                art_value_t dummy = art_val_void();
                (void)art_vm_invoke_resolved(vm, inner->class_desc, "close", "()V",
                                             inner, NULL, 0, 0, &dummy);
            }
            return 1;
        }
        if (strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "JsonReader"));
            return 1;
        }
        if (!p || p->kind != ART_IO_JSON_READER || p->json_closed) {
            art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "JsonReader is closed");
            return 1;
        }
        char err[128];
        if (strcmp(method_name, "peek") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            if (out_ret) *out_ret = json_token_singleton(vm, tok);
            return 1;
        }
        if (strcmp(method_name, "hasNext") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            int has = (tok != JTOK_END_OBJECT && tok != JTOK_END_ARRAY && tok != JTOK_END_DOCUMENT) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(has);
            return 1;
        }
        if (strcmp(method_name, "beginObject") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            if (tok != JTOK_BEGIN_OBJECT) {
                art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected BEGIN_OBJECT");
                return 1;
            }
            if (p->json_sp >= (int)sizeof(p->json_stack)) {
                art_vm_throw(vm, "Ljava/io/IOException;", "JSON nesting too deep");
                return 1;
            }
            p->pos = tok_pos + 1;
            p->json_stack[p->json_sp++] = JSON_SCOPE_EMPTY_OBJECT;
            return 1;
        }
        if (strcmp(method_name, "endObject") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            if (tok != JTOK_END_OBJECT) {
                art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected END_OBJECT");
                return 1;
            }
            p->pos = tok_pos + 1;
            if (p->json_sp > 0) p->json_sp--;
            json_finish_value(p);
            return 1;
        }
        if (strcmp(method_name, "beginArray") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            if (tok != JTOK_BEGIN_ARRAY) {
                art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected BEGIN_ARRAY");
                return 1;
            }
            if (p->json_sp >= (int)sizeof(p->json_stack)) {
                art_vm_throw(vm, "Ljava/io/IOException;", "JSON nesting too deep");
                return 1;
            }
            p->pos = tok_pos + 1;
            p->json_stack[p->json_sp++] = JSON_SCOPE_EMPTY_ARRAY;
            return 1;
        }
        if (strcmp(method_name, "endArray") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            if (tok != JTOK_END_ARRAY) {
                art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected END_ARRAY");
                return 1;
            }
            p->pos = tok_pos + 1;
            if (p->json_sp > 0) p->json_sp--;
            json_finish_value(p);
            return 1;
        }
        if (strcmp(method_name, "nextName") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            if (tok != JTOK_NAME) {
                art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected a name");
                return 1;
            }
            char *name = NULL;
            size_t end_pos = tok_pos;
            if (json_parse_string(p, tok_pos, &name, &end_pos) != 0) {
                art_vm_throw(vm, "Ljava/io/IOException;", "Malformed JSON name");
                return 1;
            }
            p->pos = end_pos;
            if (p->json_sp > 0) p->json_stack[p->json_sp - 1] = JSON_SCOPE_DANGLING_NAME;
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, name ? name : ""));
            free(name);
            return 1;
        }
        if (strcmp(method_name, "nextString") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            if (tok == JTOK_STRING) {
                char *str = NULL;
                size_t end_pos = tok_pos;
                if (json_parse_string(p, tok_pos, &str, &end_pos) != 0) {
                    art_vm_throw(vm, "Ljava/io/IOException;", "Malformed JSON string");
                    return 1;
                }
                p->pos = end_pos;
                json_finish_value(p);
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, str ? str : ""));
                free(str);
                return 1;
            }
            if (tok == JTOK_NUMBER) {
                size_t end_pos = tok_pos;
                if (!json_scan_number(p, tok_pos, &end_pos) || end_pos <= tok_pos) {
                    art_vm_throw(vm, "Ljava/io/IOException;", "Malformed JSON number");
                    return 1;
                }
                p->pos = end_pos;
                json_finish_value(p);
                if (out_ret) {
                    *out_ret = art_val_obj(art_new_string_slice(vm, (const char *)(p->buf + tok_pos),
                                                                end_pos - tok_pos));
                }
                return 1;
            }
            if (tok == JTOK_BOOLEAN) {
                int is_true = (p->buf[tok_pos] == 't' || p->buf[tok_pos] == 'T');
                p->pos = tok_pos + (size_t)(is_true ? 4 : 5);
                json_finish_value(p);
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, is_true ? "true" : "false"));
                return 1;
            }
            art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected a string");
            return 1;
        }
        if (strcmp(method_name, "nextBoolean") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            if (tok != JTOK_BOOLEAN) {
                art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected a boolean");
                return 1;
            }
            int is_true = (p->buf[tok_pos] == 't' || p->buf[tok_pos] == 'T');
            p->pos = tok_pos + (size_t)(is_true ? 4 : 5);
            json_finish_value(p);
            if (out_ret) *out_ret = art_val_int(is_true ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "nextNull") == 0) {
            size_t tok_pos = 0;
            json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
            if (tok == JTOK_ERROR) {
                art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                return 1;
            }
            if (tok != JTOK_NULL) {
                art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected null");
                return 1;
            }
            p->pos = tok_pos + 4;
            json_finish_value(p);
            return 1;
        }
        if (strcmp(method_name, "nextDouble") == 0) {
            char *s = NULL;
            size_t end_pos = 0;
            if (json_read_number_or_string(vm, p, &s, &end_pos) != 0) return 1;
            char *ep = NULL;
            errno = 0;
            double dv = strtod(s, &ep);
            int bad = (!ep || ep == s || *ep != '\0');
            if (!bad && !p->json_lenient && ((dv != dv) || ((dv - dv) != 0.0))) {
                free(s);
                art_vm_throw(vm, "Ljava/io/IOException;", "JSON forbids NaN and infinities");
                return 1;
            }
            free(s);
            if (bad) {
                art_vm_throw(vm, "Ljava/lang/NumberFormatException;", "Expected a double");
                return 1;
            }
            p->pos = end_pos;
            json_finish_value(p);
            if (out_ret) *out_ret = art_val_double(dv);
            return 1;
        }
        if (strcmp(method_name, "nextLong") == 0) {
            char *s = NULL;
            size_t end_pos = 0;
            if (json_read_number_or_string(vm, p, &s, &end_pos) != 0) return 1;
            char *ep = NULL;
            errno = 0;
            long long lv = strtoll(s, &ep, 10);
            int ok = (ep && ep != s && *ep == '\0' && errno != ERANGE);
            int64_t res = (int64_t)lv;
            if (!ok) {
                errno = 0;
                double dv = strtod(s, &ep);
                if (ep && ep != s && *ep == '\0' && (dv == dv) && ((dv - dv) == 0.0)) {
                    int64_t iv = (int64_t)dv;
                    if ((double)iv == dv) {
                        res = iv;
                        ok = 1;
                    }
                }
            }
            free(s);
            if (!ok) {
                art_vm_throw(vm, "Ljava/lang/NumberFormatException;", "Expected a long");
                return 1;
            }
            p->pos = end_pos;
            json_finish_value(p);
            if (out_ret) *out_ret = art_val_long(res);
            return 1;
        }
        if (strcmp(method_name, "nextInt") == 0) {
            char *s = NULL;
            size_t end_pos = 0;
            if (json_read_number_or_string(vm, p, &s, &end_pos) != 0) return 1;
            char *ep = NULL;
            errno = 0;
            long long lv = strtoll(s, &ep, 10);
            int ok = (ep && ep != s && *ep == '\0' && errno != ERANGE &&
                      lv >= (long long)INT32_MIN && lv <= (long long)INT32_MAX);
            int32_t res = (int32_t)lv;
            if (!ok) {
                errno = 0;
                double dv = strtod(s, &ep);
                if (ep && ep != s && *ep == '\0' && (dv == dv) && ((dv - dv) == 0.0)) {
                    if (dv >= (double)INT32_MIN && dv <= (double)INT32_MAX) {
                        int32_t iv = (int32_t)dv;
                        if ((double)iv == dv) {
                            res = iv;
                            ok = 1;
                        }
                    }
                }
            }
            free(s);
            if (!ok) {
                art_vm_throw(vm, "Ljava/lang/NumberFormatException;", "Expected an int");
                return 1;
            }
            p->pos = end_pos;
            json_finish_value(p);
            if (out_ret) *out_ret = art_val_int(res);
            return 1;
        }
        if (strcmp(method_name, "skipValue") == 0) {
            int count = 0;
            do {
                    size_t tok_pos = 0;
                json_tok_t tok = json_peek_internal(p, &tok_pos, err, sizeof(err));
                if (tok == JTOK_ERROR) {
                    art_vm_throw(vm, "Ljava/io/IOException;", err[0] ? err : "Malformed JSON");
                    return 1;
                }
                if (tok == JTOK_BEGIN_ARRAY) {
                    if (p->json_sp >= (int)sizeof(p->json_stack)) {
                        art_vm_throw(vm, "Ljava/io/IOException;", "JSON nesting too deep");
                        return 1;
                    }
                    p->pos = tok_pos + 1;
                    p->json_stack[p->json_sp++] = JSON_SCOPE_EMPTY_ARRAY;
                    count++;
                } else if (tok == JTOK_BEGIN_OBJECT) {
                    if (p->json_sp >= (int)sizeof(p->json_stack)) {
                        art_vm_throw(vm, "Ljava/io/IOException;", "JSON nesting too deep");
                        return 1;
                    }
                    p->pos = tok_pos + 1;
                    p->json_stack[p->json_sp++] = JSON_SCOPE_EMPTY_OBJECT;
                    count++;
                } else if (tok == JTOK_END_ARRAY || tok == JTOK_END_OBJECT) {
                    if (count == 0) {
                        art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Expected a value to skip");
                        return 1;
                    }
                    p->pos = tok_pos + 1;
                    if (p->json_sp > 0) p->json_sp--;
                    json_finish_value(p);
                    count--;
                } else if (tok == JTOK_NAME) {
                    size_t end_pos = tok_pos;
                    if (json_parse_string(p, tok_pos, NULL, &end_pos) != 0) {
                        art_vm_throw(vm, "Ljava/io/IOException;", "Malformed JSON name");
                        return 1;
                    }
                    p->pos = end_pos;
                    if (p->json_sp > 0) p->json_stack[p->json_sp - 1] = JSON_SCOPE_DANGLING_NAME;
                } else if (tok == JTOK_STRING) {
                    size_t end_pos = tok_pos;
                    if (json_parse_string(p, tok_pos, NULL, &end_pos) != 0) {
                        art_vm_throw(vm, "Ljava/io/IOException;", "Malformed JSON string");
                        return 1;
                    }
                    p->pos = end_pos;
                    json_finish_value(p);
                } else if (tok == JTOK_NUMBER) {
                    size_t end_pos = tok_pos;
                    if (!json_scan_number(p, tok_pos, &end_pos)) {
                        art_vm_throw(vm, "Ljava/io/IOException;", "Malformed JSON number");
                        return 1;
                    }
                    p->pos = end_pos;
                    json_finish_value(p);
                } else if (tok == JTOK_BOOLEAN) {
                    int is_true = (p->buf[tok_pos] == 't' || p->buf[tok_pos] == 'T');
                    p->pos = tok_pos + (size_t)(is_true ? 4 : 5);
                    json_finish_value(p);
                } else if (tok == JTOK_NULL) {
                    p->pos = tok_pos + 4;
                    json_finish_value(p);
                } else {
                    art_vm_throw(vm, "Ljava/lang/IllegalStateException;", "Unexpected EOF in skipValue");
                    return 1;
                }
            } while (count > 0);
            return 1;
        }
    }

    /* === 7. java.util.zip (Inflater, Deflater, DeflaterOutputStream, GZIPOutputStream) === */
#ifdef HAVE_ZLIB
    if (strcmp(class_desc, "Ljava/util/zip/Inflater;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int nowrap = (arg_count >= 1 && args[0].v.i != 0);
            art_io_peer_t *p = io_peer_alloc(ART_IO_INFLATER);
            if (p && inflateInit2(&p->zst, nowrap ? -MAX_WBITS : MAX_WBITS) == Z_OK) {
                p->z_init = 1;
            }
            this_obj->native_peer = p;
            return 1;
        }
        art_io_peer_t *p = io_peer_get(this_obj);
        if (strcmp(method_name, "setInput") == 0 && p && arg_count >= 1 && args[0].v.l) {
            art_object_t *ba = args[0].v.l;
            int off = (arg_count >= 2) ? args[1].v.i : 0;
            int len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
            if (off < 0) off = 0;
            if (len < 0) len = 0;
            if (off + len > ba->array_len) len = ba->array_len - off;
            free(p->z_in_copy);
            p->z_in_copy = (uint8_t *)malloc((size_t)(len > 0 ? len : 1));
            if (p->z_in_copy) {
                for (int i = 0; i < len; i++) {
                    p->z_in_copy[i] = (uint8_t)(ba->array_data[off + i].v.i & 0xFF);
                }
                p->z_in_len = (size_t)len;
                p->zst.next_in = p->z_in_copy;
                p->zst.avail_in = (uInt)len;
            }
            return 1;
        }
        if (strcmp(method_name, "inflate") == 0 && p && p->z_init && arg_count >= 1 && args[0].v.l) {
            art_object_t *ba = args[0].v.l;
            int off = (arg_count >= 2) ? args[1].v.i : 0;
            int len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
            if (len <= 0 || off < 0 || off + len > ba->array_len) {
                if (out_ret) *out_ret = art_val_int(0);
                return 1;
            }
            uint8_t *tmp = (uint8_t *)malloc((size_t)len);
            if (!tmp) { if (out_ret) *out_ret = art_val_int(0); return 1; }
            p->zst.next_out = tmp;
            p->zst.avail_out = (uInt)len;
            int zrc = inflate(&p->zst, Z_NO_FLUSH);
            int produced = len - (int)p->zst.avail_out;
            if (zrc == Z_STREAM_END) p->z_finished = 1;
            for (int i = 0; i < produced; i++) {
                ba->array_data[off + i] = art_val_int((int8_t)tmp[i]);
            }
            free(tmp);
            if (out_ret) *out_ret = art_val_int(produced);
            return 1;
        }
        if (strcmp(method_name, "finished") == 0) {
            if (out_ret) *out_ret = art_val_int((p && p->z_finished) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "needsInput") == 0) {
            if (out_ret) *out_ret = art_val_int((!p || p->zst.avail_in == 0) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "reset") == 0 && p && p->z_init) {
            inflateReset(&p->zst);
            p->z_finished = 0;
            return 1;
        }
        if (strcmp(method_name, "end") == 0 && p && p->z_init) {
            inflateEnd(&p->zst);
            p->z_init = 0;
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/zip/Deflater;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int level = (arg_count >= 1) ? args[0].v.i : Z_DEFAULT_COMPRESSION;
            int nowrap = (arg_count >= 2 && args[1].v.i != 0);
            art_io_peer_t *p = io_peer_alloc(ART_IO_DEFLATER);
            if (p && deflateInit2(&p->zst, level, Z_DEFLATED,
                                  nowrap ? -MAX_WBITS : MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
                p->z_init = 1;
            }
            this_obj->native_peer = p;
            return 1;
        }
        art_io_peer_t *p = io_peer_get(this_obj);
        if (strcmp(method_name, "setInput") == 0 && p && arg_count >= 1 && args[0].v.l) {
            art_object_t *ba = args[0].v.l;
            int off = (arg_count >= 2) ? args[1].v.i : 0;
            int len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
            if (off < 0) off = 0;
            if (len < 0) len = 0;
            if (off + len > ba->array_len) len = ba->array_len - off;
            free(p->z_in_copy);
            p->z_in_copy = (uint8_t *)malloc((size_t)(len > 0 ? len : 1));
            if (p->z_in_copy) {
                for (int i = 0; i < len; i++) {
                    p->z_in_copy[i] = (uint8_t)(ba->array_data[off + i].v.i & 0xFF);
                }
                p->z_in_len = (size_t)len;
                p->zst.next_in = p->z_in_copy;
                p->zst.avail_in = (uInt)len;
                if (len > 0) p->z_flushed = 0;
            }
            return 1;
        }
        if (strcmp(method_name, "finish") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__finishing", art_val_int(1));
            return 1;
        }
        if (strcmp(method_name, "deflate") == 0 && p && p->z_init && arg_count >= 1 && args[0].v.l) {
            art_object_t *ba = args[0].v.l;
            int off = (arg_count >= 2) ? args[1].v.i : 0;
            int len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
            int flush_mode = Z_NO_FLUSH;
            if (arg_count >= 4) {
                if (args[3].v.i == 2) flush_mode = Z_SYNC_FLUSH;
                else if (args[3].v.i == 3) flush_mode = Z_FULL_FLUSH;
            }
            art_value_t fv = art_val_int(0);
            if (art_obj_get_field(this_obj, "__finishing", &fv) == 0 && fv.v.i) {
                flush_mode = Z_FINISH;
            }
            if (len <= 0 || off < 0 || off + len > ba->array_len || p->z_finished) {
                if (out_ret) *out_ret = art_val_int(0);
                return 1;
            }
            if (flush_mode != Z_FINISH && p->zst.avail_in == 0 && p->z_flushed) {
                if (out_ret) *out_ret = art_val_int(0);
                return 1;
            }
            uint8_t *tmp = (uint8_t *)malloc((size_t)len);
            if (!tmp) { if (out_ret) *out_ret = art_val_int(0); return 1; }
            p->zst.next_out = tmp;
            p->zst.avail_out = (uInt)len;
            int zrc = deflate(&p->zst, flush_mode);
            int produced = len - (int)p->zst.avail_out;
            if (zrc == Z_STREAM_END) {
                p->z_finished = 1;
                p->z_flushed = 1;
            } else if ((flush_mode == Z_SYNC_FLUSH || flush_mode == Z_FULL_FLUSH) &&
                       p->zst.avail_in == 0 && p->zst.avail_out > 0) {
                p->z_flushed = 1;
            }
            for (int i = 0; i < produced; i++) {
                ba->array_data[off + i] = art_val_int((int8_t)tmp[i]);
            }
            free(tmp);
            if (out_ret) *out_ret = art_val_int(produced);
            return 1;
        }
        if (strcmp(method_name, "finished") == 0) {
            if (out_ret) *out_ret = art_val_int((p && p->z_finished) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "reset") == 0 && p && p->z_init) {
            deflateReset(&p->zst);
            p->z_finished = 0;
            p->z_flushed = 0;
            p->zst.next_in = NULL;
            p->zst.avail_in = 0;
            art_obj_set_field(this_obj, "__finishing", art_val_int(0));
            return 1;
        }
        if (strcmp(method_name, "end") == 0 && p && p->z_init) {
            deflateEnd(&p->zst);
            p->z_init = 0;
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/zip/DeflaterOutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/util/zip/GZIPOutputStream;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__out", args[0]);
            art_obj_set_field(this_obj, "out", args[0]);
            int is_gzip = (strcmp(class_desc, "Ljava/util/zip/GZIPOutputStream;") == 0);
            art_object_t *def_obj = NULL;
            if (!is_gzip && arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                def_obj = args[1].v.l;
            } else {
                def_obj = art_vm_new_object(vm, "Ljava/util/zip/Deflater;");
                art_io_peer_t *dp = io_peer_alloc(ART_IO_DEFLATER);
                if (dp && deflateInit2(&dp->zst, Z_DEFAULT_COMPRESSION, Z_DEFLATED,
                                       is_gzip ? (16 + MAX_WBITS) : MAX_WBITS, 8, Z_DEFAULT_STRATEGY) == Z_OK) {
                    dp->z_init = 1;
                }
                if (def_obj) def_obj->native_peer = dp;
            }
            int bsz = 512;
            int sync_flush = 0;
            size_t sig_len = method_sig ? strlen(method_sig) : 0;
            if (sig_len >= 3 && strcmp(method_sig + sig_len - 3, "Z)V") == 0 && arg_count >= 2) {
                sync_flush = (args[arg_count - 1].v.i != 0) ? 1 : 0;
            }
            if (arg_count >= 3 && args[2].kind == ART_VAL_INT && args[2].v.i > 0 &&
                !(sig_len >= 3 && strcmp(method_sig + sig_len - 3, "Z)V") == 0 && arg_count == 3)) {
                bsz = args[2].v.i;
            }
            art_obj_set_field(this_obj, "def", art_val_obj(def_obj));
            art_obj_set_field(this_obj, "buf", art_val_obj(art_vm_new_array(vm, "B", bsz)));
            art_obj_set_field(this_obj, "__syncFlush", art_val_int(sync_flush));
            return 1;
        }
        art_value_t dv = art_val_obj(NULL);
        if (this_obj) art_obj_get_field(this_obj, "def", &dv);
        art_io_peer_t *dp = dv.v.l ? io_peer_get(dv.v.l) : io_peer_get(this_obj);
        if (strcmp(method_name, "write") == 0 && this_obj && arg_count >= 1) {
            art_object_t *inner_out = stream_wrapped_out(this_obj);
            uint8_t single = 0;
            uint8_t *tmp = NULL;
            const uint8_t *src = NULL;
            int len = 0;
            if (args[0].kind == ART_VAL_INT) {
                single = (uint8_t)(args[0].v.i & 0xFF);
                src = &single;
                len = 1;
            } else if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *ba = args[0].v.l;
                int off = (arg_count >= 2) ? args[1].v.i : 0;
                len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
                if (len > 0 && off >= 0 && off + len <= ba->array_len) {
                    tmp = (uint8_t *)malloc((size_t)len);
                    if (tmp) {
                        for (int i = 0; i < len; i++) tmp[i] = (uint8_t)(ba->array_data[off + i].v.i & 0xFF);
                        src = tmp;
                    }
                }
            }
            if (src && len > 0 && dp && dp->z_init) {
                uint8_t *out_chunk = (uint8_t *)malloc(4096);
                if (out_chunk) {
                    dp->z_flushed = 0;
                    dp->zst.next_in = (Bytef *)(uintptr_t)src;
                    dp->zst.avail_in = (uInt)len;
                    while (dp->zst.avail_in > 0) {
                        dp->zst.next_out = out_chunk;
                        dp->zst.avail_out = 4096U;
                        int zrc = deflate(&dp->zst, Z_NO_FLUSH);
                        size_t produced = 4096U - dp->zst.avail_out;
                        if (produced > 0 && inner_out) {
                            (void)art_stream_write_bytes(vm, inner_out, out_chunk, (int)produced);
                        }
                        if (zrc != Z_OK) break;
                    }
                    dp->zst.next_in = NULL;
                    dp->zst.avail_in = 0;
                    free(out_chunk);
                }
            }
            free(tmp);
            return 1;
        }
        if ((strcmp(method_name, "finish") == 0 || strcmp(method_name, "close") == 0) && this_obj) {
            art_object_t *inner_out = stream_wrapped_out(this_obj);
            if (dp && dp->z_init && !dp->z_finished) {
                uint8_t *out_chunk = (uint8_t *)malloc(4096);
                if (out_chunk) {
                    dp->zst.next_in = NULL;
                    dp->zst.avail_in = 0;
                    for (;;) {
                        dp->zst.next_out = out_chunk;
                        dp->zst.avail_out = 4096U;
                        int zrc = deflate(&dp->zst, Z_FINISH);
                        size_t produced = 4096U - dp->zst.avail_out;
                        if (produced > 0 && inner_out) {
                            (void)art_stream_write_bytes(vm, inner_out, out_chunk, (int)produced);
                        }
                        if (zrc == Z_STREAM_END || zrc != Z_OK) break;
                    }
                    free(out_chunk);
                }
                dp->z_finished = 1;
            }
            if (strcmp(method_name, "close") == 0 && inner_out) {
                art_value_t dummy = art_val_void();
                (void)art_vm_invoke_resolved(vm, inner_out->class_desc, "close", "()V",
                                             inner_out, NULL, 0, 0, &dummy);
            }
            return 1;
        }
        if (strcmp(method_name, "flush") == 0 && this_obj) {
            art_object_t *inner_out = stream_wrapped_out(this_obj);
            art_value_t sfv = art_val_int(0);
            art_obj_get_field(this_obj, "__syncFlush", &sfv);
            if (sfv.v.i && dp && dp->z_init && !dp->z_finished && !dp->z_flushed) {
                uint8_t *out_chunk = (uint8_t *)malloc(4096);
                if (out_chunk) {
                    dp->zst.next_in = NULL;
                    dp->zst.avail_in = 0;
                    for (;;) {
                        dp->zst.next_out = out_chunk;
                        dp->zst.avail_out = 4096U;
                        int zrc = deflate(&dp->zst, Z_SYNC_FLUSH);
                        size_t produced = 4096U - dp->zst.avail_out;
                        if (produced > 0 && inner_out) {
                            (void)art_stream_write_bytes(vm, inner_out, out_chunk, (int)produced);
                        }
                        if (zrc != Z_OK || dp->zst.avail_out > 0) break;
                    }
                    dp->z_flushed = 1;
                    free(out_chunk);
                }
            }
            if (inner_out) {
                art_value_t dummy = art_val_void();
                (void)art_vm_invoke_resolved(vm, inner_out->class_desc, "flush", "()V",
                                             inner_out, NULL, 0, 0, &dummy);
            }
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/zip/InflaterInputStream;") == 0 ||
        strcmp(class_desc, "Ljava/util/zip/GZIPInputStream;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__in", args[0]);
            art_obj_set_field(this_obj, "in", args[0]);
            int is_gzip = (strcmp(class_desc, "Ljava/util/zip/GZIPInputStream;") == 0);
            art_object_t *inf_obj = NULL;
            if (!is_gzip && arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                inf_obj = args[1].v.l;
            } else {
                inf_obj = art_vm_new_object(vm, "Ljava/util/zip/Inflater;");
                art_io_peer_t *ip = io_peer_alloc(ART_IO_INFLATER);
                if (ip && inflateInit2(&ip->zst, is_gzip ? (16 + MAX_WBITS) : MAX_WBITS) == Z_OK) {
                    ip->z_init = 1;
                }
                if (inf_obj) inf_obj->native_peer = ip;
            }
            int bsz = (arg_count >= 3 && args[2].kind == ART_VAL_INT && args[2].v.i > 0) ? args[2].v.i : 512;
            art_obj_set_field(this_obj, "inf", art_val_obj(inf_obj));
            art_obj_set_field(this_obj, "buf", art_val_obj(art_vm_new_array(vm, "B", bsz)));
            return 1;
        }
        if (strcmp(method_name, "read") == 0 && this_obj) {
            if (arg_count == 0) {
                uint8_t b = 0;
                int n = art_stream_read_bytes(vm, this_obj, &b, 1);
                if (out_ret) *out_ret = art_val_int(n == 1 ? (int32_t)b : -1);
                return 1;
            }
            if (arg_count >= 1 && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *ba = args[0].v.l;
                int off = (arg_count >= 2) ? args[1].v.i : 0;
                int len = (arg_count >= 3) ? args[2].v.i : (ba->array_len - off);
                if (len <= 0) { if (out_ret) *out_ret = art_val_int(0); return 1; }
                if (off < 0 || off + len > ba->array_len) len = ba->array_len - off;
                uint8_t *tmp = (uint8_t *)malloc((size_t)len);
                if (!tmp) { if (out_ret) *out_ret = art_val_int(-1); return 1; }
                int n = art_stream_read_bytes(vm, this_obj, tmp, len);
                for (int i = 0; i < n; i++) ba->array_data[off + i] = art_val_int((int8_t)tmp[i]);
                free(tmp);
                if (out_ret) *out_ret = art_val_int(n);
                return 1;
            }
        }
        if (strcmp(method_name, "available") == 0 && this_obj) {
            art_value_t iv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "inf", &iv);
            art_io_peer_t *ip = iv.v.l ? io_peer_get(iv.v.l) : NULL;
            if (out_ret) *out_ret = art_val_int((ip && ip->z_finished) ? 0 : 1);
            return 1;
        }
        if (strcmp(method_name, "close") == 0 && this_obj) {
            art_object_t *inner_in = stream_wrapped_in(this_obj);
            if (inner_in) {
                art_value_t dummy = art_val_void();
                (void)art_vm_invoke_resolved(vm, inner_in->class_desc, "close", "()V",
                                             inner_in, NULL, 0, 0, &dummy);
            }
            return 1;
        }
    }
#endif

    if (strcmp(class_desc, "Ljava/util/zip/CRC32;") == 0) {
        if (strcmp(method_name, "<init>") == 0 || strcmp(method_name, "reset") == 0) {
            if (this_obj) art_obj_set_field(this_obj, "__crc", art_val_long(0LL));
            return 1;
        }
        if (strcmp(method_name, "getValue") == 0) {
            art_value_t cv = art_val_long(0);
            if (this_obj) art_obj_get_field(this_obj, "__crc", &cv);
            if (out_ret) *out_ret = art_val_long(cv.v.j & 0xFFFFFFFFLL);
            return 1;
        }
        if (strcmp(method_name, "update") == 0 && this_obj && arg_count >= 1) {
            art_value_t cv = art_val_long(0);
            art_obj_get_field(this_obj, "__crc", &cv);
            uint32_t c = (uint32_t)(cv.v.j & 0xFFFFFFFFULL);
            uint8_t single = 0;
            const uint8_t *ptr = NULL;
            uint8_t *heap = NULL;
            size_t len = 0;
            if (args[0].kind == ART_VAL_INT) {
                single = (uint8_t)(args[0].v.i & 0xFF);
                ptr = &single;
                len = 1;
            } else if (args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                       args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *ba = args[0].v.l;
                int32_t off = (arg_count >= 3) ? args[1].v.i : 0;
                int32_t n = (arg_count >= 3) ? args[2].v.i : ba->array_len;
                if (off < 0) off = 0;
                if (n < 0) n = 0;
                if (off > ba->array_len) off = ba->array_len;
                if (off + n > ba->array_len) n = ba->array_len - off;
                if (n > 0) {
                    heap = (uint8_t *)malloc((size_t)n);
                    if (heap) {
                        for (int32_t i = 0; i < n; i++) {
                            heap[i] = (uint8_t)(ba->array_data[off + i].v.i & 0xFF);
                        }
                        ptr = heap;
                        len = (size_t)n;
                    }
                }
            }
            if (ptr && len > 0) {
#ifdef HAVE_ZLIB
                c = (uint32_t)crc32((uLong)c, ptr, (uInt)len);
#else
                uint32_t crc = ~c;
                for (size_t i = 0; i < len; i++) {
                    crc ^= ptr[i];
                    for (int b = 0; b < 8; b++) {
                        crc = (crc >> 1) ^ (0xEDB88320U & (uint32_t)(-(int32_t)(crc & 1U)));
                    }
                }
                c = ~crc;
#endif
            }
            free(heap);
            art_obj_set_field(this_obj, "__crc", art_val_long((int64_t)(c & 0xFFFFFFFFULL)));
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/content/res/AssetManager;") == 0) {
        if (strcmp(method_name, "open") == 0 && arg_count >= 1 && args[0].v.l) {
            const char *fn = art_obj_get_string(args[0].v.l);
            if (!fn || !*fn) {
                art_vm_throw(vm, "Ljava/io/FileNotFoundException;", "null");
                return 1;
            }
            char *entry = (char *)malloc(512);
            if (!entry) {
                art_vm_throw(vm, "Ljava/io/FileNotFoundException;", fn);
                return 1;
            }
            if (strncmp(fn, "assets/", 7) == 0) snprintf(entry, 512U, "%s", fn);
            else snprintf(entry, 512U, "assets/%s", fn);
            uint8_t *buf = NULL;
            size_t sz = 0;
            int read_ok = (vm->owned_apk && apk_read_entry(vm->owned_apk, entry, &buf, &sz) == 0);
            free(entry);
            if (read_ok) {
                art_object_t *bis = art_vm_new_object(vm, "Ljava/io/ByteArrayInputStream;");
                art_io_peer_t *mp = io_peer_alloc(ART_IO_MEM_IN);
                if (mp) {
                    mp->buf = buf;
                    mp->len = sz;
                    mp->cap = sz;
                } else {
                    free(buf);
                }
                if (bis) bis->native_peer = mp;
                if (out_ret) *out_ret = art_val_obj(bis);
                return 1;
            }
            art_vm_throw(vm, "Ljava/io/FileNotFoundException;", fn);
            return 1;
        }
        if (strcmp(method_name, "list") == 0 && arg_count >= 1) {
            const char *sub = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                              ? art_obj_get_string(args[0].v.l) : "";
            char *prefix = (char *)malloc(512);
            char *child = (char *)malloc(256);
            art_object_t *tmp_list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            if (prefix && child) {
                if (!sub || !*sub) snprintf(prefix, 512U, "assets/");
                else if (strncmp(sub, "assets/", 7) == 0) snprintf(prefix, 512U, "%s/", sub);
                else snprintf(prefix, 512U, "assets/%s/", sub);
                size_t plen = strlen(prefix);
                while (plen >= 2 && prefix[plen - 2] == '/') {
                    prefix[--plen] = '\0';
                    prefix[plen - 1] = '/';
                }
                if (vm->owned_apk && tmp_list) {
                    size_t cnt = apk_entry_count(vm->owned_apk);
                    for (size_t i = 0; i < cnt; i++) {
                        const apk_entry_t *e = apk_entry_at(vm->owned_apk, i);
                        if (!e || strncmp(e->name, prefix, plen) != 0) continue;
                        const char *rest = e->name + plen;
                        if (!*rest) continue;
                        const char *sl = strchr(rest, '/');
                        size_t clen = sl ? (size_t)(sl - rest) : strlen(rest);
                        if (clen == 0 || clen >= 256U) continue;
                        memcpy(child, rest, clen);
                        child[clen] = '\0';
                        int dup = 0;
                        for (size_t k = 0; k < tmp_list->map_count; k++) {
                            const char *prev = art_obj_get_string(tmp_list->map_vals[k].v.l);
                            if (prev && strcmp(prev, child) == 0) { dup = 1; break; }
                        }
                        if (!dup) {
                            art_value_t sv = art_val_obj(art_vm_new_string(vm, child));
                            art_value_t dv = art_val_int(0);
                            (void)art_vm_call_method(vm, tmp_list, "add", "(Ljava/lang/Object;)Z", &sv, 1, &dv);
                        }
                    }
                }
            }
            free(prefix);
            free(child);
            art_object_t *out = art_vm_new_array(vm, "[Ljava/lang/String;",
                                                 tmp_list ? (int32_t)tmp_list->map_count : 0);
            if (out && tmp_list) {
                for (size_t k = 0; k < tmp_list->map_count; k++) {
                    art_array_set(out, (int32_t)k, tmp_list->map_vals[k]);
                }
            }
            if (out_ret) *out_ret = art_val_obj(out);
            return 1;
        }
    }

    /* === 8. java.net.InetAddress & InetSocketAddress === */
    if (strcmp(class_desc, "Ljava/net/InetAddress;") == 0) {
        if ((strcmp(method_name, "getByName") == 0 || strcmp(method_name, "getAllByName") == 0) &&
            arg_count >= 1) {
            const char *host = art_obj_get_string(args[0].v.l);
            if (getenv("ART_TRACE_EXC")) fprintf(stderr, "[ART_NET] InetAddress.%s(%s)\n", method_name, host ? host : "NULL");
            if (!host || !*host) host = "127.0.0.1";
            struct addrinfo hints;
            memset(&hints, 0, sizeof(hints));
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_STREAM;

            int saved = art_vm_unlock_all(vm);
            struct addrinfo *res = NULL;
            int gai = getaddrinfo(host, NULL, &hints, &res);
            uint32_t ips[8];
            char ip_strs[8][64];
            int cnt = 0;
            if (gai == 0 && res) {
                for (struct addrinfo *rp = res; rp && cnt < 8; rp = rp->ai_next) {
                    if (rp->ai_family == AF_INET) {
                        struct sockaddr_in *sin = (struct sockaddr_in *)rp->ai_addr;
                        uint32_t addr = sin->sin_addr.s_addr;
                        int dup = 0;
                        for (int j = 0; j < cnt; j++) if (ips[j] == addr) dup = 1;
                        if (!dup) {
                            ips[cnt] = addr;
                            inet_ntop(AF_INET, &sin->sin_addr, ip_strs[cnt], sizeof(ip_strs[cnt]));
                            cnt++;
                        }
                    }
                }
                freeaddrinfo(res);
            }
            art_vm_relock_all(vm, saved);

            if (cnt == 0) {
                art_vm_throw(vm, "Ljava/net/UnknownHostException;", host);
                return 1;
            }
            if (strcmp(method_name, "getAllByName") == 0) {
                art_object_t *arr = art_vm_new_array(vm, "Ljava/net/InetAddress;", cnt);
                for (int i = 0; i < cnt; i++) {
                    art_object_t *ia = art_vm_new_object(vm, "Ljava/net/InetAddress;");
                    art_obj_set_field(ia, "__host", art_val_obj(art_vm_new_string(vm, host)));
                    art_obj_set_field(ia, "__ip", art_val_obj(art_vm_new_string(vm, ip_strs[i])));
                    art_object_t *ba = art_vm_new_array(vm, "B", 4);
                    const uint8_t *b = (const uint8_t *)&ips[i];
                    for (int k = 0; k < 4; k++) ba->array_data[k] = art_val_int((int8_t)b[k]);
                    art_obj_set_field(ia, "__addr", art_val_obj(ba));
                    arr->array_data[i] = art_val_obj(ia);
                }
                if (out_ret) *out_ret = art_val_obj(arr);
            } else {
                art_object_t *ia = art_vm_new_object(vm, "Ljava/net/InetAddress;");
                art_obj_set_field(ia, "__host", art_val_obj(art_vm_new_string(vm, host)));
                art_obj_set_field(ia, "__ip", art_val_obj(art_vm_new_string(vm, ip_strs[0])));
                art_object_t *ba = art_vm_new_array(vm, "B", 4);
                const uint8_t *b = (const uint8_t *)&ips[0];
                for (int k = 0; k < 4; k++) ba->array_data[k] = art_val_int((int8_t)b[k]);
                art_obj_set_field(ia, "__addr", art_val_obj(ba));
                if (out_ret) *out_ret = art_val_obj(ia);
            }
            return 1;
        }
        if (strcmp(method_name, "getByAddress") == 0 && arg_count >= 1) {
            const char *hname = (arg_count >= 2 && args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                ? art_obj_get_string(args[0].v.l) : NULL;
            art_object_t *ba = (arg_count >= 2) ? args[1].v.l : args[0].v.l;
            char ip[64] = "127.0.0.1";
            if (ba && ba->kind == ART_OBJ_ARRAY && ba->array_len >= 4) {
                snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
                         (unsigned)(ba->array_data[0].v.i & 0xFF),
                         (unsigned)(ba->array_data[1].v.i & 0xFF),
                         (unsigned)(ba->array_data[2].v.i & 0xFF),
                         (unsigned)(ba->array_data[3].v.i & 0xFF));
            }
            art_object_t *ia = art_vm_new_object(vm, "Ljava/net/InetAddress;");
            art_obj_set_field(ia, "__host", art_val_obj(art_vm_new_string(vm, (hname && *hname) ? hname : ip)));
            art_obj_set_field(ia, "__ip", art_val_obj(art_vm_new_string(vm, ip)));
            art_obj_set_field(ia, "__addr", art_val_obj(ba));
            if (out_ret) *out_ret = art_val_obj(ia);
            return 1;
        }
        if (strcmp(method_name, "getHostAddress") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__ip", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, "127.0.0.1"));
            return 1;
        }
        if (strcmp(method_name, "getHostName") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__host", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, "localhost"));
            return 1;
        }
        if (strcmp(method_name, "getAddress") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__addr", &v);
            if (!v.v.l) v = art_val_obj(art_vm_new_array(vm, "B", 4));
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_value_t a = art_val_obj(NULL), b = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__ip", &a);
            art_obj_get_field(args[0].v.l, "__ip", &b);
            const char *sa = art_obj_get_string(a.v.l);
            const char *sb = art_obj_get_string(b.v.l);
            if (out_ret) *out_ret = art_val_int((sa && sb && strcmp(sa, sb) == 0) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0 && this_obj) {
            art_value_t h = art_val_obj(NULL), ip = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__host", &h);
            art_obj_get_field(this_obj, "__ip", &ip);
            char tmp[256];
            snprintf(tmp, sizeof(tmp), "%s/%s",
                     h.v.l ? art_obj_get_string(h.v.l) : "",
                     ip.v.l ? art_obj_get_string(ip.v.l) : "127.0.0.1");
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/net/InetSocketAddress;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                const char *s = art_obj_get_string(args[0].v.l);
                if (s) {
                    art_obj_set_field(this_obj, "__host", args[0]);
                    art_obj_set_field(this_obj, "__sni", args[0]);
                } else {
                    art_obj_set_field(this_obj, "__inetAddr", args[0]);
                    art_value_t ip = art_val_obj(NULL), hn = art_val_obj(NULL);
                    if (art_obj_get_field(args[0].v.l, "__ip", &ip) == 0 && ip.v.l) {
                        art_obj_set_field(this_obj, "__host", ip);
                    }
                    if (art_obj_get_field(args[0].v.l, "__host", &hn) == 0 && hn.v.l) {
                        art_obj_set_field(this_obj, "__sni", hn);
                    }
                }
            }
            art_obj_set_field(this_obj, "__port", args[1]);
            return 1;
        }
        if (strcmp(method_name, "getPort") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__port", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getHostName") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__host", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
        if (strcmp(method_name, "getAddress") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__inetAddr", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
    }

    /* === 9. java.net.Socket & javax.net.ssl.SSLSocket === */
    if (strcmp(class_desc, "Ljava/net/Socket;") == 0 ||
        strcmp(class_desc, "Ljavax/net/ssl/SSLSocket;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (!p) {
                p = io_peer_alloc(ART_IO_SOCKET);
                if (p) p->sock = sock_shared_alloc(vm);
                this_obj->native_peer = p;
            }
            if (arg_count >= 2 && args[0].kind == ART_VAL_OBJECT && args[0].v.l && p && p->sock) {
                const char *host = art_obj_get_string(args[0].v.l);
                if (!host) {
                    art_value_t ip = art_val_obj(NULL);
                    if (art_obj_get_field(args[0].v.l, "__ip", &ip) == 0 && ip.v.l) {
                        host = art_obj_get_string(ip.v.l);
                    }
                }
                int port = args[1].v.i;
                if (host) {
                    snprintf(p->sock->host, sizeof(p->sock->host), "%s", host);
                    p->sock->port = port;
                    int fd = tcp_connect_blocking(vm, host, port, p->sock->timeout_ms);
                    if (fd < 0) {
                        art_vm_throw(vm, "Ljava/io/IOException;", "socket connect failed");
                        return 1;
                    }
                    p->sock->fd = fd;
                    p->sock->connected = 1;
                }
            }
            return 1;
        }
        art_io_peer_t *p = io_peer_get(this_obj);
        if (strcmp(method_name, "connect") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            if (!p) {
                p = io_peer_alloc(ART_IO_SOCKET);
                if (p) p->sock = sock_shared_alloc(vm);
                this_obj->native_peer = p;
            }
            art_value_t hv = art_val_obj(NULL), sniv = art_val_obj(NULL), pv = art_val_int(0), iav = art_val_obj(NULL);
            art_obj_get_field(args[0].v.l, "__host", &hv);
            art_obj_get_field(args[0].v.l, "__sni", &sniv);
            art_obj_get_field(args[0].v.l, "__port", &pv);
            art_obj_get_field(args[0].v.l, "__inetAddr", &iav);
            const char *host = hv.v.l ? art_obj_get_string(hv.v.l) : NULL;
            const char *sni = sniv.v.l ? art_obj_get_string(sniv.v.l) : host;
            int port = pv.v.i;
            int tms = (arg_count >= 2 && args[1].v.i > 0) ? args[1].v.i : 8000;
            if (getenv("ART_TRACE_EXC")) fprintf(stderr, "[ART_NET] Socket.connect(%s [sni=%s]:%d, cls=%s)\n", host ? host : "NULL", sni ? sni : "NULL", port, this_obj->class_desc);
            if (!host || port <= 0) {
                art_vm_throw(vm, "Ljava/io/IOException;", "invalid endpoint");
                return 1;
            }
            int fd = tcp_connect_blocking(vm, host, port, tms);
            if (fd < 0) {
                art_vm_throw(vm, "Ljava/net/ConnectException;", host);
                return 1;
            }
            if (p && p->sock) {
                p->sock->fd = fd;
                p->sock->connected = 1;
                p->sock->closed = 0;
                snprintf(p->sock->host, sizeof(p->sock->host), "%s", sni ? sni : host);
                p->sock->port = port;
                if (strcmp(this_obj->class_desc, "Ljavax/net/ssl/SSLSocket;") == 0 && !p->sock->ssl) {
                    if (ssl_upgrade_socket(vm, p->sock, sni) != 0) {
                        sock_shared_close(p->sock);
                        art_vm_throw(vm, "Ljavax/net/ssl/SSLException;", "TLS handshake failed");
                        return 1;
                    }
                }
                if (iav.v.l) art_obj_set_field(this_obj, "__inetAddr", iav);
                art_obj_set_field(this_obj, "__remoteAddr", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "getInputStream") == 0 && this_obj && p && p->sock) {
            art_object_t *is = art_vm_new_object(vm, "Ljava/io/InputStream;");
            art_io_peer_t *ip = io_peer_alloc(ART_IO_SOCK_IN);
            if (ip) {
                ip->sock = p->sock;
                p->sock->refcount++;
            }
            is->native_peer = ip;
            if (out_ret) *out_ret = art_val_obj(is);
            return 1;
        }
        if (strcmp(method_name, "getOutputStream") == 0 && this_obj && p && p->sock) {
            art_object_t *os = art_vm_new_object(vm, "Ljava/io/OutputStream;");
            art_io_peer_t *op = io_peer_alloc(ART_IO_SOCK_OUT);
            if (op) {
                op->sock = p->sock;
                p->sock->refcount++;
            }
            os->native_peer = op;
            if (out_ret) *out_ret = art_val_obj(os);
            return 1;
        }
        if (strcmp(method_name, "close") == 0 && p && p->sock) {
            sock_shared_close(p->sock);
            return 1;
        }
        if (strcmp(method_name, "setSoTimeout") == 0 && p && p->sock && arg_count >= 1) {
            p->sock->timeout_ms = args[0].v.i > 0 ? args[0].v.i : 12000;
            apply_socket_timeouts(p->sock->fd, p->sock->timeout_ms);
            return 1;
        }
        if (strcmp(method_name, "getSoTimeout") == 0 && p && p->sock) {
            if (out_ret) *out_ret = art_val_int(p->sock->timeout_ms);
            return 1;
        }
        if (strcmp(method_name, "setTcpNoDelay") == 0 && p && p->sock && arg_count >= 1) {
            int on = args[0].v.i ? 1 : 0;
            if (p->sock->fd >= 0) (void)setsockopt(p->sock->fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
            return 1;
        }
        if (strcmp(method_name, "setKeepAlive") == 0 && p && p->sock && arg_count >= 1) {
            int on = args[0].v.i ? 1 : 0;
            if (p->sock->fd >= 0) (void)setsockopt(p->sock->fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
            return 1;
        }
        if (strcmp(method_name, "isConnected") == 0) {
            if (out_ret) *out_ret = art_val_int((p && p->sock && p->sock->connected) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isBound") == 0) {
            if (out_ret) *out_ret = art_val_int((p && p->sock && p->sock->connected) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isClosed") == 0 || strcmp(method_name, "isInputShutdown") == 0 ||
            strcmp(method_name, "isOutputShutdown") == 0) {
            if (out_ret) *out_ret = art_val_int((!p || !p->sock || p->sock->closed) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "getInetAddress") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__inetAddr", &v) != 0 || !v.v.l) {
                art_object_t *ia = art_vm_new_object(vm, "Ljava/net/InetAddress;");
                const char *h = (p && p->sock && p->sock->host[0]) ? p->sock->host : "127.0.0.1";
                art_obj_set_field(ia, "__host", art_val_obj(art_vm_new_string(vm, h)));
                art_obj_set_field(ia, "__ip", art_val_obj(art_vm_new_string(vm, h)));
                v = art_val_obj(ia);
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getLocalAddress") == 0) {
            art_object_t *ia = art_vm_new_object(vm, "Ljava/net/InetAddress;");
            art_obj_set_field(ia, "__host", art_val_obj(art_vm_new_string(vm, "127.0.0.1")));
            art_obj_set_field(ia, "__ip", art_val_obj(art_vm_new_string(vm, "127.0.0.1")));
            if (out_ret) *out_ret = art_val_obj(ia);
            return 1;
        }
        if (strcmp(method_name, "getRemoteSocketAddress") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__remoteAddr", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getSession") == 0 && this_obj) {
            art_object_t *sess = art_vm_new_object(vm, "Ljavax/net/ssl/SSLSession;");
            const char *cipher = (p && p->sock && p->sock->ssl) ? SSL_get_cipher(p->sock->ssl) : "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256";
            const char *proto = (p && p->sock && p->sock->ssl) ? SSL_get_version(p->sock->ssl) : "TLSv1.2";
            art_obj_set_field(sess, "__cipher", art_val_obj(art_vm_new_string(vm, cipher ? cipher : "")));
            art_obj_set_field(sess, "__protocol", art_val_obj(art_vm_new_string(vm, proto ? proto : "TLSv1.2")));
            if (p && p->sock && p->sock->host[0]) {
                art_obj_set_field(sess, "__host", art_val_obj(art_vm_new_string(vm, p->sock->host)));
            }
            if (p && p->sock && p->sock->ssl) {
                X509 *peer = NULL;
                pthread_mutex_lock(&p->sock->ssl_mu);
                if (!p->sock->closed && p->sock->ssl) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
                    peer = SSL_get1_peer_certificate(p->sock->ssl);
#else
                    peer = SSL_get_peer_certificate(p->sock->ssl);
#endif
                }
                pthread_mutex_unlock(&p->sock->ssl_mu);
                if (peer) {
                    int clen = i2d_X509(peer, NULL);
                    if (clen > 0) {
                        uint8_t *cbuf = (uint8_t *)malloc((size_t)clen);
                        if (cbuf) {
                            uint8_t *cp = cbuf;
                            if (i2d_X509(peer, &cp) == clen) {
                                art_object_t *cba = art_vm_new_array(vm, "B", clen);
                                if (cba) {
                                    for (int i = 0; i < clen; i++) {
                                        cba->array_data[i] = art_val_int((int8_t)cbuf[i]);
                                    }
                                    art_obj_set_field(sess, "__peerCertDer", art_val_obj(cba));
                                }
                            }
                            free(cbuf);
                        }
                    }
                    EVP_PKEY *pkey = X509_get_pubkey(peer);
                    if (pkey) {
                        int pklen = i2d_PUBKEY(pkey, NULL);
                        if (pklen > 0) {
                            uint8_t *pbuf = (uint8_t *)malloc((size_t)pklen);
                            if (pbuf) {
                                uint8_t *pp = pbuf;
                                if (i2d_PUBKEY(pkey, &pp) == pklen) {
                                    art_object_t *pba = art_vm_new_array(vm, "B", pklen);
                                    if (pba) {
                                        for (int i = 0; i < pklen; i++) {
                                            pba->array_data[i] = art_val_int((int8_t)pbuf[i]);
                                        }
                                        art_obj_set_field(sess, "__peerPubKeyDer", art_val_obj(pba));
                                    }
                                }
                                free(pbuf);
                            }
                        }
                        EVP_PKEY_free(pkey);
                    }
                    art_object_t *sans_list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
                    if (sans_list) {
                        GENERAL_NAMES *gns = (GENERAL_NAMES *)X509_get_ext_d2i(
                            peer, NID_subject_alt_name, NULL, NULL);
                        if (gns) {
                            int gcnt = sk_GENERAL_NAME_num(gns);
                            for (int gi = 0; gi < gcnt; gi++) {
                                const GENERAL_NAME *gn = sk_GENERAL_NAME_value(gns, gi);
                                if (gn && gn->type == GEN_DNS && gn->d.dNSName) {
#if OPENSSL_VERSION_NUMBER >= 0x10100000L
                                    const unsigned char *s = ASN1_STRING_get0_data(gn->d.dNSName);
#else
                                    const unsigned char *s = ASN1_STRING_data(gn->d.dNSName);
#endif
                                    int slen = ASN1_STRING_length(gn->d.dNSName);
                                    if (s && slen > 0) {
                                        ssl_san_add_dns(vm, sans_list, (const char *)s, slen);
                                    }
                                }
                            }
                            GENERAL_NAMES_free(gns);
                        }
                        if (sans_list->map_count == 0 && p && p->sock && p->sock->host[0]) {
                            ssl_san_add_dns(vm, sans_list, p->sock->host, (int)strlen(p->sock->host));
                        }
                        art_obj_set_field(sess, "__peerSans", art_val_obj(sans_list));
                    }
                    X509_free(peer);
                }
            }
            if (out_ret) *out_ret = art_val_obj(sess);
            return 1;
        }
        if (strcmp(method_name, "startHandshake") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getSSLParameters") == 0 && this_obj) {
            art_value_t pv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__sslParams", &pv) != 0 || !pv.v.l) {
                pv = art_val_obj(art_vm_new_object(vm, "Ljavax/net/ssl/SSLParameters;"));
                art_obj_set_field(this_obj, "__sslParams", pv);
            }
            if (out_ret) *out_ret = pv;
            return 1;
        }
        if (strcmp(method_name, "setSSLParameters") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__sslParams", args[0]);
            return 1;
        }
        if (strcmp(method_name, "setHostname") == 0) {
            if (p && p->sock && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                const char *hn = art_obj_get_string(args[0].v.l);
                if (hn && *hn) snprintf(p->sock->host, sizeof(p->sock->host), "%s", hn);
            }
            return 1;
        }
        if (strcmp(method_name, "setEnabledProtocols") == 0 ||
            strcmp(method_name, "setEnabledCipherSuites") == 0 ||
            strcmp(method_name, "setUseClientMode") == 0 ||
            strcmp(method_name, "setNeedClientAuth") == 0 ||
            strcmp(method_name, "setWantClientAuth") == 0 ||
            strcmp(method_name, "setUseSessionTickets") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getEnabledProtocols") == 0 ||
            strcmp(method_name, "getSupportedProtocols") == 0) {
            art_object_t *arr = art_vm_new_array(vm, "[Ljava/lang/String;", 1);
            art_array_set(arr, 0, art_val_obj(art_vm_new_string(vm, "TLSv1.2")));
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "getEnabledCipherSuites") == 0 ||
            strcmp(method_name, "getSupportedCipherSuites") == 0) {
            art_object_t *arr = art_vm_new_array(vm, "[Ljava/lang/String;", 1);
            art_array_set(arr, 0, art_val_obj(art_vm_new_string(vm, "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256")));
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "getApplicationProtocol") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "http/1.1"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljavax/net/ssl/SSLParameters;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "setEndpointIdentificationAlgorithm") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__algo", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getEndpointIdentificationAlgorithm") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__algo", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setServerNames") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__serverNames", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getServerNames") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__serverNames", &v) != 0 || !v.v.l) {
                v = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setApplicationProtocols") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__alpn", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getApplicationProtocols") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__alpn", &v) != 0 || !v.v.l) {
                v = art_val_obj(art_vm_new_array(vm, "[Ljava/lang/String;", 0));
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setProtocols") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__protos", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getProtocols") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__protos", &v) != 0 || !v.v.l) {
                art_object_t *arr = art_vm_new_array(vm, "[Ljava/lang/String;", 1);
                art_array_set(arr, 0, art_val_obj(art_vm_new_string(vm, "TLSv1.2")));
                v = art_val_obj(arr);
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setCipherSuites") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__ciphers", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getCipherSuites") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__ciphers", &v) != 0 || !v.v.l) {
                art_object_t *arr = art_vm_new_array(vm, "[Ljava/lang/String;", 1);
                art_array_set(arr, 0, art_val_obj(art_vm_new_string(vm, "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256")));
                v = art_val_obj(arr);
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setUseCipherSuitesOrder") == 0) return 1;
    }

    if (strcmp(class_desc, "Ljavax/net/ssl/SNIHostName;") == 0 ||
        strcmp(class_desc, "Ljavax/net/ssl/SNIServerName;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (args[0].v.l->kind == ART_OBJ_STRING) {
                    art_obj_set_field(this_obj, "__host", args[0]);
                } else if (args[0].v.l->kind == ART_OBJ_ARRAY) {
                    int32_t len = args[0].v.l->array_len;
                    char *sbuf = (char *)malloc((size_t)len + 1);
                    if (sbuf) {
                        for (int32_t i = 0; i < len; i++) {
                            sbuf[i] = (char)(args[0].v.l->array_data[i].v.i & 0xFF);
                        }
                        sbuf[len] = '\0';
                        art_obj_set_field(this_obj, "__host", art_val_obj(art_vm_new_string(vm, sbuf)));
                        free(sbuf);
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "getAsciiName") == 0 || strcmp(method_name, "toString") == 0) {
            art_value_t hv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__host", &hv);
            if (out_ret) *out_ret = hv.v.l ? hv : art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
    }

    /* === 10. SSLSocketFactory, SocketFactory, SSLSession, HostnameVerifier === */
    if (strcmp(class_desc, "Ljavax/net/SocketFactory;") == 0 ||
        strcmp(class_desc, "Ljavax/net/ssl/SSLSocketFactory;") == 0 ||
        strcmp(class_desc, "Landroid/net/SSLCertificateSocketFactory;") == 0) {
        if (strcmp(method_name, "getDefault") == 0) {
            art_object_t *sf = art_vm_new_object(vm, "Ljavax/net/ssl/SSLSocketFactory;");
            if (out_ret) *out_ret = art_val_obj(sf);
            return 1;
        }
        if (strcmp(method_name, "createSocket") == 0) {
            int is_ssl_factory = (this_obj &&
                (strcmp(this_obj->class_desc, "Ljavax/net/ssl/SSLSocketFactory;") == 0 ||
                 strcmp(this_obj->class_desc, "Landroid/net/SSLCertificateSocketFactory;") == 0)) ||
                strcmp(class_desc, "Ljavax/net/ssl/SSLSocketFactory;") == 0 ||
                strcmp(class_desc, "Landroid/net/SSLCertificateSocketFactory;") == 0;
            if (arg_count == 0) {
                art_object_t *so = art_vm_new_object(vm, is_ssl_factory
                    ? "Ljavax/net/ssl/SSLSocket;" : "Ljava/net/Socket;");
                art_io_peer_t *p = io_peer_alloc(ART_IO_SOCKET);
                if (p) p->sock = sock_shared_alloc(vm);
                so->native_peer = p;
                if (out_ret) *out_ret = art_val_obj(so);
                return 1;
            }
            /* createSocket(Socket s, String host, int port, boolean autoClose) */
            if (arg_count >= 3 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                io_peer_get(args[0].v.l) != NULL) {
                art_io_peer_t *base_p = io_peer_get(args[0].v.l);
                const char *host = (args[1].v.l) ? art_obj_get_string(args[1].v.l) : "";
                if (getenv("ART_TRACE_EXC")) fprintf(stderr, "[ART_NET] SSLSocketFactory.createSocket(sock, %s:%d)\n", host ? host : "NULL", args[2].v.i);
                if (!base_p || !base_p->sock || base_p->sock->fd < 0) {
                    art_vm_throw(vm, "Ljavax/net/ssl/SSLException;", "base socket not connected");
                    return 1;
                }
                if (!base_p->sock->ssl && ssl_upgrade_socket(vm, base_p->sock, host) != 0) {
                    art_vm_throw(vm, "Ljavax/net/ssl/SSLException;", "TLS handshake failed");
                    return 1;
                }
                art_object_t *sslo = art_vm_new_object(vm, "Ljavax/net/ssl/SSLSocket;");
                art_io_peer_t *np = io_peer_alloc(ART_IO_SOCKET);
                if (np) {
                    np->sock = base_p->sock;
                    base_p->sock->refcount++;
                }
                sslo->native_peer = np;
                if (out_ret) *out_ret = art_val_obj(sslo);
                return 1;
            }
            /* createSocket(String|InetAddress host, int port[, ...]) */
            if (arg_count >= 2 && args[0].v.l) {
                const char *host = art_obj_get_string(args[0].v.l);
                if (!host) {
                    art_value_t hv = art_val_obj(NULL);
                    if (art_obj_get_field(args[0].v.l, "__host", &hv) == 0 && hv.v.l) host = art_obj_get_string(hv.v.l);
                    else if (art_obj_get_field(args[0].v.l, "__ip", &hv) == 0 && hv.v.l) host = art_obj_get_string(hv.v.l);
                }
                int port = args[1].v.i;
                int fd = tcp_connect_blocking(vm, host, port, 10000);
                if (fd < 0) {
                    art_vm_throw(vm, "Ljava/io/IOException;", "TLS TCP connect failed");
                    return 1;
                }
                art_sock_shared_t *s = sock_shared_alloc(vm);
                s->fd = fd;
                s->connected = 1;
                snprintf(s->host, sizeof(s->host), "%s", host ? host : "");
                s->port = port;
                if (is_ssl_factory && ssl_upgrade_socket(vm, s, host) != 0) {
                    sock_shared_release(s);
                    art_vm_throw(vm, "Ljavax/net/ssl/SSLException;", "TLS handshake failed");
                    return 1;
                }
                art_object_t *sslo = art_vm_new_object(vm, is_ssl_factory
                    ? "Ljavax/net/ssl/SSLSocket;" : "Ljava/net/Socket;");
                art_io_peer_t *np = io_peer_alloc(ART_IO_SOCKET);
                if (np) np->sock = s;
                sslo->native_peer = np;
                if (out_ret) *out_ret = art_val_obj(sslo);
                return 1;
            }
        }
    }

    if (strcmp(class_desc, "Ljavax/net/ssl/SSLSession;") == 0) {
        if (strcmp(method_name, "getCipherSuite") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__cipher", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, "TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256"));
            return 1;
        }
        if (strcmp(method_name, "getProtocol") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__protocol", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, "TLSv1.2"));
            return 1;
        }
        if (strcmp(method_name, "getPeerHost") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__host", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
        if (strcmp(method_name, "isValid") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getPeerCertificates") == 0) {
            art_object_t *arr = art_vm_new_array(vm, "Ljava/security/cert/Certificate;", 1);
            art_object_t *cert = art_vm_new_object(vm, "Ljava/security/cert/X509Certificate;");
            if (this_obj && cert) {
                art_value_t cd = art_val_obj(NULL), pkd = art_val_obj(NULL), sd = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__peerCertDer", &cd) == 0 && cd.v.l) {
                    art_obj_set_field(cert, "__encoded", cd);
                }
                if (art_obj_get_field(this_obj, "__peerPubKeyDer", &pkd) == 0 && pkd.v.l) {
                    art_obj_set_field(cert, "__pubKeyEncoded", pkd);
                }
                if (art_obj_get_field(this_obj, "__peerSans", &sd) == 0 && sd.v.l) {
                    art_obj_set_field(cert, "__sans", sd);
                }
            }
            if (arr) arr->array_data[0] = art_val_obj(cert);
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "getLocalCertificates") == 0) {
            art_object_t *arr = art_vm_new_array(vm, "Ljava/security/cert/Certificate;", 0);
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "getPeerPort") == 0) {
            if (out_ret) *out_ret = art_val_int(443);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljavax/net/ssl/HostnameVerifier;") == 0 ||
        strcmp(class_desc, "Lorg/apache/http/conn/ssl/BrowserCompatHostnameVerifier;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "verify") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/security/cert/X509Certificate;") == 0 ||
        strcmp(class_desc, "Ljava/security/cert/Certificate;") == 0) {
        if (strcmp(method_name, "getSubjectX500Principal") == 0 ||
            strcmp(method_name, "getIssuerX500Principal") == 0 ||
            strcmp(method_name, "getSubjectDN") == 0 ||
            strcmp(method_name, "getIssuerDN") == 0) {
            art_object_t *p = art_vm_new_object(vm, "Ljavax/security/auth/x500/X500Principal;");
            if (out_ret) *out_ret = art_val_obj(p);
            return 1;
        }
        if (strcmp(method_name, "getSubjectAlternativeNames") == 0) {
            art_value_t sv = art_val_obj(NULL);
            if (this_obj && art_obj_get_field(this_obj, "__sans", &sv) == 0 && sv.v.l) {
                if (out_ret) *out_ret = sv;
            } else {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            }
            return 1;
        }
        if (strcmp(method_name, "getEncoded") == 0) {
            art_value_t ev = art_val_obj(NULL);
            if (this_obj && art_obj_get_field(this_obj, "__encoded", &ev) == 0 && ev.v.l) {
                if (out_ret) *out_ret = ev;
            } else {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "B", 0));
            }
            return 1;
        }
        if (strcmp(method_name, "checkValidity") == 0 || strcmp(method_name, "verify") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getType") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "X.509"));
            return 1;
        }
        if (strcmp(method_name, "getPublicKey") == 0) {
            art_object_t *pk = art_vm_new_object(vm, "Ljava/security/PublicKey;");
            if (this_obj && pk) {
                art_value_t pkd = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__pubKeyEncoded", &pkd) == 0 && pkd.v.l) {
                    art_obj_set_field(pk, "__encoded", pkd);
                }
            }
            if (out_ret) *out_ret = art_val_obj(pk);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/security/PublicKey;") == 0 ||
        strcmp(class_desc, "Ljava/security/Key;") == 0) {
        if (strcmp(method_name, "getEncoded") == 0) {
            art_value_t ev = art_val_obj(NULL);
            if (this_obj && art_obj_get_field(this_obj, "__encoded", &ev) == 0 && ev.v.l) {
                if (out_ret) *out_ret = ev;
            } else {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "B", 32));
            }
            return 1;
        }
        if (strcmp(method_name, "getAlgorithm") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "EC"));
            return 1;
        }
        if (strcmp(method_name, "getFormat") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "X.509"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljavax/security/auth/x500/X500Principal;") == 0) {
        if (strcmp(method_name, "getName") == 0 || strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "CN=*.facebook.com,O=Meta Platforms, Inc."));
            return 1;
        }
        if (strcmp(method_name, "getEncoded") == 0) {
            const char *dn = "CN=*.facebook.com,O=Meta Platforms, Inc.";
            size_t dnlen = strlen(dn);
            art_object_t *ba = art_vm_new_array(vm, "B", (int32_t)dnlen);
            if (ba) {
                for (size_t i = 0; i < dnlen; i++) ba->array_data[i] = art_val_int((int8_t)dn[i]);
            }
            if (out_ret) *out_ret = art_val_obj(ba);
            return 1;
        }
        if (strcmp(method_name, "equals") == 0) {
            int eq = (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                      strcmp(args[0].v.l->class_desc, "Ljavax/security/auth/x500/X500Principal;") == 0) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
        if (strcmp(method_name, "hashCode") == 0) {
            if (out_ret) *out_ret = art_val_int(0x500CA001);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/security/MessageDigest;") == 0 ||
        strcmp(class_desc, "Ljava/security/MessageDigestSpi;") == 0) {
        return art_invoke_message_digest(vm, method_name, this_obj, args, arg_count, out_ret);
    }

    if (strcmp(class_desc, "Ljava/security/KeyStore;") == 0) {
        if (strcmp(method_name, "getDefaultType") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "BKS"));
            return 1;
        }
        if (strcmp(method_name, "getInstance") == 0) {
            art_object_t *ks = art_vm_new_object(vm, "Ljava/security/KeyStore;");
            if (ks) {
                art_value_t tv = (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                 ? args[0] : art_val_obj(art_vm_new_string(vm, "BKS"));
                art_obj_set_field(ks, "__type", tv);
                art_obj_set_field(ks, "__aliases", art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;")));
                art_obj_set_field(ks, "__certs", art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;")));
            }
            if (out_ret) *out_ret = art_val_obj(ks);
            return 1;
        }
        if (strcmp(method_name, "load") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getType") == 0 && this_obj) {
            art_value_t tv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__type", &tv);
            if (out_ret) *out_ret = tv.v.l ? tv : art_val_obj(art_vm_new_string(vm, "BKS"));
            return 1;
        }
        if (this_obj) {
            art_value_t av = art_val_obj(NULL), cv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__aliases", &av);
            art_obj_get_field(this_obj, "__certs", &cv);
            art_object_t *aliases = av.v.l;
            art_object_t *certs = cv.v.l;
            if (!aliases) {
                aliases = art_vm_new_object(vm, "Ljava/util/ArrayList;");
                art_obj_set_field(this_obj, "__aliases", art_val_obj(aliases));
            }
            if (!certs) {
                certs = art_vm_new_object(vm, "Ljava/util/ArrayList;");
                art_obj_set_field(this_obj, "__certs", art_val_obj(certs));
            }
            if (strcmp(method_name, "size") == 0) {
                if (out_ret) *out_ret = art_val_int(aliases ? (int32_t)aliases->map_count : 0);
                return 1;
            }
            if (strcmp(method_name, "aliases") == 0) {
                art_object_t *snap = art_vm_new_object(vm, "Ljava/util/ArrayList;");
                if (snap && aliases) {
                    for (size_t i = 0; i < aliases->map_count; i++) {
                        art_value_t dv = art_val_int(0);
                        (void)art_vm_call_method(vm, snap, "add", "(Ljava/lang/Object;)Z",
                                                 &aliases->map_vals[i], 1, &dv);
                    }
                }
                art_object_t *en = art_vm_new_object(vm, "Ljava/util/Enumeration;");
                if (en) {
                    art_obj_set_field(en, "__list", art_val_obj(snap));
                    art_obj_set_field(en, "__pos", art_val_int(0));
                }
                if (out_ret) *out_ret = art_val_obj(en);
                return 1;
            }
            if (strcmp(method_name, "setCertificateEntry") == 0 && arg_count >= 2 && aliases && certs) {
                const char *al = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                 ? art_obj_get_string(args[0].v.l) : NULL;
                if (al) {
                    int found = -1;
                    for (size_t i = 0; i < aliases->map_count; i++) {
                        const char *cur = art_obj_get_string(aliases->map_vals[i].v.l);
                        if (cur && strcmp(cur, al) == 0) { found = (int)i; break; }
                    }
                    if (found >= 0 && (size_t)found < certs->map_count) {
                        certs->map_vals[found] = args[1];
                    } else {
                        art_value_t dv = art_val_int(0);
                        (void)art_vm_call_method(vm, aliases, "add", "(Ljava/lang/Object;)Z", &args[0], 1, &dv);
                        (void)art_vm_call_method(vm, certs, "add", "(Ljava/lang/Object;)Z", &args[1], 1, &dv);
                    }
                }
                return 1;
            }
            if (strcmp(method_name, "getCertificate") == 0 && arg_count >= 1 && aliases && certs) {
                const char *al = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                 ? art_obj_get_string(args[0].v.l) : NULL;
                art_value_t res = art_val_obj(NULL);
                if (al) {
                    for (size_t i = 0; i < aliases->map_count && i < certs->map_count; i++) {
                        const char *cur = art_obj_get_string(aliases->map_vals[i].v.l);
                        if (cur && strcmp(cur, al) == 0) { res = certs->map_vals[i]; break; }
                    }
                }
                if (out_ret) *out_ret = res;
                return 1;
            }
            if ((strcmp(method_name, "containsAlias") == 0 ||
                 strcmp(method_name, "isCertificateEntry") == 0) && arg_count >= 1 && aliases) {
                const char *al = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                 ? art_obj_get_string(args[0].v.l) : NULL;
                int found = 0;
                if (al) {
                    for (size_t i = 0; i < aliases->map_count; i++) {
                        const char *cur = art_obj_get_string(aliases->map_vals[i].v.l);
                        if (cur && strcmp(cur, al) == 0) { found = 1; break; }
                    }
                }
                if (out_ret) *out_ret = art_val_int(found);
                return 1;
            }
            if (strcmp(method_name, "isKeyEntry") == 0) {
                if (out_ret) *out_ret = art_val_int(0);
                return 1;
            }
            if (strcmp(method_name, "getCertificateAlias") == 0 && arg_count >= 1 && aliases && certs) {
                art_value_t res = art_val_obj(NULL);
                if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                    for (size_t i = 0; i < aliases->map_count && i < certs->map_count; i++) {
                        if (certs->map_vals[i].v.l == args[0].v.l) { res = aliases->map_vals[i]; break; }
                    }
                }
                if (out_ret) *out_ret = res;
                return 1;
            }
            if (strcmp(method_name, "deleteEntry") == 0 && arg_count >= 1 && aliases && certs) {
                const char *al = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                 ? art_obj_get_string(args[0].v.l) : NULL;
                if (al) {
                    for (size_t i = 0; i < aliases->map_count; i++) {
                        const char *cur = art_obj_get_string(aliases->map_vals[i].v.l);
                        if (cur && strcmp(cur, al) == 0) {
                            art_value_t idxv = art_val_int((int32_t)i);
                            art_value_t dv = art_val_obj(NULL);
                            (void)art_vm_call_method(vm, aliases, "remove", "(I)Ljava/lang/Object;", &idxv, 1, &dv);
                            if (i < certs->map_count) {
                                (void)art_vm_call_method(vm, certs, "remove", "(I)Ljava/lang/Object;", &idxv, 1, &dv);
                            }
                            break;
                        }
                    }
                }
                return 1;
            }
        }
    }

    if (strcmp(class_desc, "Ljavax/net/ssl/TrustManagerFactory;") == 0) {
        if (strcmp(method_name, "getDefaultAlgorithm") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "X509"));
            return 1;
        }
        if (strcmp(method_name, "getInstance") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljavax/net/ssl/TrustManagerFactory;"));
            return 1;
        }
        if (strcmp(method_name, "init") == 0) {
            if (this_obj && arg_count >= 1) art_obj_set_field(this_obj, "__ks", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getTrustManagers") == 0) {
            art_object_t *arr = art_vm_new_array(vm, "Ljavax/net/ssl/TrustManager;", 1);
            art_object_t *tm = art_vm_new_object(vm, "Ljavax/net/ssl/X509TrustManager;");
            if (arr) arr->array_data[0] = art_val_obj(tm);
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljavax/net/ssl/X509TrustManager;") == 0 ||
        strcmp(class_desc, "Ljavax/net/ssl/X509ExtendedTrustManager;") == 0 ||
        strcmp(class_desc, "Ljavax/net/ssl/TrustManager;") == 0) {
        if (strcmp(method_name, "checkServerTrusted") == 0 ||
            strcmp(method_name, "checkClientTrusted") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getAcceptedIssuers") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "Ljava/security/cert/X509Certificate;", 0));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljavax/net/ssl/SSLContext;") == 0) {
        if (strcmp(method_name, "getInstance") == 0 || strcmp(method_name, "getDefault") == 0) {
            art_object_t *ctx = art_vm_new_object(vm, "Ljavax/net/ssl/SSLContext;");
            if (ctx && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(ctx, "__proto", args[0]);
            }
            if (out_ret) *out_ret = art_val_obj(ctx);
            return 1;
        }
        if (strcmp(method_name, "init") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getSocketFactory") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljavax/net/ssl/SSLSocketFactory;"));
            return 1;
        }
        if (strcmp(method_name, "getProtocol") == 0) {
            art_value_t pv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__proto", &pv);
            if (out_ret) *out_ret = pv.v.l ? pv : art_val_obj(art_vm_new_string(vm, "TLS"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/security/cert/CertificateFactory;") == 0) {
        if (strcmp(method_name, "getInstance") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/security/cert/CertificateFactory;"));
            return 1;
        }
        if (strcmp(method_name, "generateCertificate") == 0) {
            art_object_t *cert = art_vm_new_object(vm, "Ljava/security/cert/X509Certificate;");
            if (cert && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                size_t sz = 0;
                uint8_t *raw = art_stream_read_all(vm, args[0].v.l, &sz);
                art_object_t *ba = art_vm_new_array(vm, "B", (int32_t)sz);
                if (ba && raw) {
                    for (size_t i = 0; i < sz; i++) ba->array_data[i] = art_val_int((int8_t)raw[i]);
                }
                free(raw);
                art_obj_set_field(cert, "__encoded", art_val_obj(ba));
            }
            if (out_ret) *out_ret = art_val_obj(cert);
            return 1;
        }
        if (strcmp(method_name, "generateCertificates") == 0) {
            art_object_t *list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            if (list && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                size_t sz = 0;
                uint8_t *raw = art_stream_read_all(vm, args[0].v.l, &sz);
                if (sz > 0) {
                    art_object_t *cert = art_vm_new_object(vm, "Ljava/security/cert/X509Certificate;");
                    art_object_t *ba = art_vm_new_array(vm, "B", (int32_t)sz);
                    if (ba && raw) {
                        for (size_t i = 0; i < sz; i++) ba->array_data[i] = art_val_int((int8_t)raw[i]);
                    }
                    if (cert) {
                        art_obj_set_field(cert, "__encoded", art_val_obj(ba));
                        art_value_t cv = art_val_obj(cert), dv = art_val_int(0);
                        (void)art_vm_call_method(vm, list, "add", "(Ljava/lang/Object;)Z", &cv, 1, &dv);
                    }
                }
                free(raw);
            }
            if (out_ret) *out_ret = art_val_obj(list);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/net/ProxySelector;") == 0) {
        if (strcmp(method_name, "<init>") == 0 || strcmp(method_name, "connectFailed") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getDefault") == 0) {
            (void)ensure_proxy_no_proxy(vm, NULL);
            art_value_t pv = art_val_obj(NULL);
            if (art_vm_get_static_field(vm, "Ljava/net/ProxySelector;", "__default", &pv) != 0 || !pv.v.l) {
                art_object_t *ps = art_vm_new_object(vm, "Ljava/net/ProxySelector;");
                pv = art_val_obj(ps);
                art_vm_set_static_field(vm, "Ljava/net/ProxySelector;", "__default", pv);
            }
            if (out_ret) *out_ret = pv;
            return 1;
        }
        if (strcmp(method_name, "setDefault") == 0 && arg_count >= 1) {
            art_vm_set_static_field(vm, "Ljava/net/ProxySelector;", "__default", args[0]);
            return 1;
        }
        if (strcmp(method_name, "select") == 0) {
            art_object_t *no_proxy = ensure_proxy_no_proxy(vm, NULL);
            art_object_t *list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            if (list && no_proxy) {
                art_value_t pv = art_val_obj(no_proxy), dv = art_val_int(0);
                (void)art_vm_call_method(vm, list, "add", "(Ljava/lang/Object;)Z", &pv, 1, &dv);
            }
            if (out_ret) *out_ret = art_val_obj(list);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/net/Proxy;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_object_t *direct = NULL;
            (void)ensure_proxy_no_proxy(vm, &direct);
            art_obj_set_field(this_obj, "__type",
                              (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                              ? args[0] : art_val_obj(direct));
            art_obj_set_field(this_obj, "__addr",
                              (arg_count >= 2) ? args[1] : art_val_obj(NULL));
            return 1;
        }
        if (strcmp(method_name, "type") == 0) {
            art_object_t *direct = NULL;
            (void)ensure_proxy_no_proxy(vm, &direct);
            art_value_t tv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__type", &tv);
            if (out_ret) *out_ret = tv.v.l ? tv : art_val_obj(direct);
            return 1;
        }
        if (strcmp(method_name, "address") == 0) {
            art_value_t av = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__addr", &av);
            if (out_ret) *out_ret = av;
            return 1;
        }
        if (strcmp(method_name, "equals") == 0) {
            int eq = 0;
            if (this_obj && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (args[0].v.l == this_obj) {
                    eq = 1;
                } else if (strcmp(args[0].v.l->class_desc, "Ljava/net/Proxy;") == 0) {
                    art_value_t t1 = art_val_obj(NULL), t2 = art_val_obj(NULL);
                    art_value_t a1 = art_val_obj(NULL), a2 = art_val_obj(NULL);
                    art_obj_get_field(this_obj, "__type", &t1);
                    art_obj_get_field(args[0].v.l, "__type", &t2);
                    art_obj_get_field(this_obj, "__addr", &a1);
                    art_obj_get_field(args[0].v.l, "__addr", &a2);
                    eq = (t1.v.l == t2.v.l && a1.v.l == a2.v.l) ? 1 : 0;
                }
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "DIRECT"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/net/Proxy$Type;") == 0) {
        if (strcmp(method_name, "values") == 0) {
            (void)ensure_proxy_no_proxy(vm, NULL);
            static const char *const k_proxy_types[3] = { "DIRECT", "HTTP", "SOCKS" };
            art_object_t *arr = art_vm_new_array(vm, "Ljava/net/Proxy$Type;", 3);
            if (arr) {
                for (int i = 0; i < 3; i++) {
                    art_value_t tv = art_val_obj(NULL);
                    (void)art_vm_get_static_field(vm, "Ljava/net/Proxy$Type;", k_proxy_types[i], &tv);
                    arr->array_data[i] = tv;
                }
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if ((strcmp(method_name, "name") == 0 || strcmp(method_name, "toString") == 0) && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__enumName", &nv);
            if (out_ret) *out_ret = nv.v.l ? nv : art_val_obj(art_vm_new_string(vm, "DIRECT"));
            return 1;
        }
        if (strcmp(method_name, "ordinal") == 0 && this_obj) {
            art_value_t ov = art_val_int(0);
            art_obj_get_field(this_obj, "__enumOrdinal", &ov);
            if (out_ret) *out_ret = ov;
            return 1;
        }
    }

    /* === 11. java.net.URL, HttpURLConnection, HttpsURLConnection, URLEncoder === */
    if (strcmp(class_desc, "Ljava/net/URL;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__url", args[0]);
            return 1;
        }
        if (strcmp(method_name, "openConnection") == 0 && this_obj) {
            art_value_t uv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__url", &uv);
            const char *u = uv.v.l ? art_obj_get_string(uv.v.l) : "";
            int is_https = (u && strncmp(u, "https://", 8) == 0);
            art_object_t *conn = art_vm_new_object(vm, is_https
                ? "Ljavax/net/ssl/HttpsURLConnection;" : "Ljava/net/HttpURLConnection;");
            art_io_peer_t *p = io_peer_alloc(ART_IO_HTTP_CONN);
            if (p) {
                snprintf(p->http_url, sizeof(p->http_url), "%s", u ? u : "");
                p->http_timeout_ms = 8000;
            }
            conn->native_peer = p;
            if (out_ret) *out_ret = art_val_obj(conn);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0 && this_obj) {
            art_value_t uv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__url", &uv);
            if (out_ret) *out_ret = uv.v.l ? uv : art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/net/HttpURLConnection;") == 0 ||
        strcmp(class_desc, "Ljavax/net/ssl/HttpsURLConnection;") == 0 ||
        strcmp(class_desc, "Ljava/net/URLConnection;") == 0) {
        if (strcmp(method_name, "getDefaultSSLSocketFactory") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljavax/net/ssl/SSLSocketFactory;"));
            return 1;
        }
        if (strcmp(method_name, "getDefaultHostnameVerifier") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljavax/net/ssl/HostnameVerifier;"));
            return 1;
        }
        art_io_peer_t *p = io_peer_get(this_obj);
        if (strcmp(method_name, "setSSLSocketFactory") == 0) {
            if (this_obj && arg_count >= 1) art_obj_set_field(this_obj, "__sslSocketFactory", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getSSLSocketFactory") == 0) {
            art_value_t fv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__sslSocketFactory", &fv);
            if (out_ret) *out_ret = fv.v.l ? fv : art_val_obj(art_vm_new_object(vm, "Ljavax/net/ssl/SSLSocketFactory;"));
            return 1;
        }
        if (strcmp(method_name, "setHostnameVerifier") == 0) {
            if (this_obj && arg_count >= 1) art_obj_set_field(this_obj, "__hostnameVerifier", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getHostnameVerifier") == 0) {
            art_value_t hv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__hostnameVerifier", &hv);
            if (out_ret) *out_ret = hv.v.l ? hv : art_val_obj(art_vm_new_object(vm, "Ljavax/net/ssl/HostnameVerifier;"));
            return 1;
        }
        if (strcmp(method_name, "setChunkedStreamingMode") == 0 ||
            strcmp(method_name, "setFixedLengthStreamingMode") == 0 ||
            strcmp(method_name, "setInstanceFollowRedirects") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getInstanceFollowRedirects") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "usingProxy") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "setRequestMethod") == 0 && p && arg_count >= 1) {
            const char *m = art_obj_get_string(args[0].v.l);
            if (m) snprintf(p->http_method, sizeof(p->http_method), "%s", m);
            return 1;
        }
        if ((strcmp(method_name, "setRequestProperty") == 0 ||
             strcmp(method_name, "addRequestProperty") == 0) && p && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            const char *v = art_obj_get_string(args[1].v.l);
            if (k && v) {
                size_t cur = strlen(p->http_headers);
                if (cur + strlen(k) + strlen(v) + 8 < sizeof(p->http_headers)) {
                    snprintf(p->http_headers + cur, sizeof(p->http_headers) - cur, "%s: %s\r\n", k, v);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "setConnectTimeout") == 0 || strcmp(method_name, "setReadTimeout") == 0) {
            if (p && arg_count >= 1 && args[0].v.i > 0) p->http_timeout_ms = args[0].v.i;
            return 1;
        }
        if (strcmp(method_name, "setDoOutput") == 0 || strcmp(method_name, "setDoInput") == 0 ||
            strcmp(method_name, "setUseCaches") == 0 || strcmp(method_name, "disconnect") == 0) {
            return 1;
        }
        if (strcmp(method_name, "connect") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getOutputStream") == 0 && this_obj) {
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__reqOut", &rv) == 0 && rv.v.l) {
                if (out_ret) *out_ret = rv;
                return 1;
            }
            art_object_t *os = art_vm_new_object(vm, "Ljava/io/ByteArrayOutputStream;");
            os->native_peer = io_peer_alloc(ART_IO_MEM_OUT);
            art_obj_set_field(this_obj, "__reqOut", art_val_obj(os));
            if (out_ret) *out_ret = art_val_obj(os);
            return 1;
        }
        if (strcmp(method_name, "getResponseCode") == 0 && this_obj && p) {
            http_sync_req_body(this_obj, p);
            execute_http_connection(vm, p);
            if (out_ret) *out_ret = art_val_int(p->http_status);
            return 1;
        }
        if (strcmp(method_name, "getResponseMessage") == 0 && this_obj && p) {
            http_sync_req_body(this_obj, p);
            execute_http_connection(vm, p);
            const char *msg = p->http_resp_msg[0] ? p->http_resp_msg : (p->http_status == 200 ? "OK" : "");
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, msg));
            return 1;
        }
        if (strcmp(method_name, "getInputStream") == 0 && this_obj && p) {
            http_sync_req_body(this_obj, p);
            execute_http_connection(vm, p);
            art_object_t *is = art_vm_new_byte_array_input_stream(vm, p->http_resp_body, p->http_resp_len);
            if (out_ret) *out_ret = art_val_obj(is);
            return 1;
        }
        if (strcmp(method_name, "getErrorStream") == 0 && this_obj && p) {
            http_sync_req_body(this_obj, p);
            execute_http_connection(vm, p);
            art_object_t *es = (p->http_status >= 400)
                ? art_vm_new_byte_array_input_stream(vm, p->http_resp_body, p->http_resp_len)
                : NULL;
            if (out_ret) *out_ret = art_val_obj(es);
            return 1;
        }
        if (strcmp(method_name, "getContentType") == 0 && this_obj && p) {
            http_sync_req_body(this_obj, p);
            execute_http_connection(vm, p);
            const char *val = NULL;
            size_t vlen = 0;
            if (p->http_resp_headers && http_find_resp_header(p->http_resp_headers, "Content-Type", &val, &vlen)) {
                if (out_ret) *out_ret = art_val_obj(art_new_string_slice(vm, val, vlen));
            } else {
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "getContentLength") == 0 && this_obj && p) {
            http_sync_req_body(this_obj, p);
            execute_http_connection(vm, p);
            if (out_ret) *out_ret = art_val_int((int32_t)p->http_resp_len);
            return 1;
        }
        if (strcmp(method_name, "getHeaderField") == 0 && this_obj && p && arg_count >= 1) {
            http_sync_req_body(this_obj, p);
            execute_http_connection(vm, p);
            art_object_t *res = NULL;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && p->http_resp_headers) {
                const char *k = art_obj_get_string(args[0].v.l);
                const char *val = NULL;
                size_t vlen = 0;
                if (k && http_find_resp_header(p->http_resp_headers, k, &val, &vlen)) {
                    res = art_new_string_slice(vm, val, vlen);
                }
            } else if (args[0].kind == ART_VAL_INT && p->http_resp_headers) {
                int idx = args[0].v.i;
                const char *hp = p->http_resp_headers;
                int cur_i = 0;
                while (*hp && cur_i <= idx) {
                    const char *eol = strstr(hp, "\r\n");
                    const char *lend = eol ? eol : (hp + strlen(hp));
                    if (cur_i == idx) {
                        if (idx == 0) {
                            res = art_new_string_slice(vm, hp, (size_t)(lend - hp));
                        } else {
                            const char *col = (const char *)memchr(hp, ':', (size_t)(lend - hp));
                            if (col) {
                                const char *vs = col + 1;
                                while (vs < lend && (*vs == ' ' || *vs == '\t')) vs++;
                                res = art_new_string_slice(vm, vs, (size_t)(lend - vs));
                            }
                        }
                        break;
                    }
                    if (!eol) break;
                    hp = eol + 2;
                    cur_i++;
                }
            }
            if (out_ret) *out_ret = art_val_obj(res);
            return 1;
        }
        if (strcmp(method_name, "getHeaderFieldKey") == 0 && this_obj && p && arg_count >= 1) {
            http_sync_req_body(this_obj, p);
            execute_http_connection(vm, p);
            art_object_t *res = NULL;
            int idx = args[0].v.i;
            if (idx > 0 && p->http_resp_headers) {
                const char *hp = p->http_resp_headers;
                int cur_i = 0;
                while (*hp && cur_i <= idx) {
                    const char *eol = strstr(hp, "\r\n");
                    const char *lend = eol ? eol : (hp + strlen(hp));
                    if (cur_i == idx) {
                        const char *col = (const char *)memchr(hp, ':', (size_t)(lend - hp));
                        if (col) res = art_new_string_slice(vm, hp, (size_t)(col - hp));
                        break;
                    }
                    if (!eol) break;
                    hp = eol + 2;
                    cur_i++;
                }
            }
            if (out_ret) *out_ret = art_val_obj(res);
            return 1;
        }
        if (strcmp(method_name, "getHeaderFields") == 0 && this_obj && p) {
            http_sync_req_body(this_obj, p);
            execute_http_connection(vm, p);
            art_object_t *map = art_vm_new_object(vm, "Ljava/util/HashMap;");
            if (map && p->http_resp_headers) {
                const char *hp = strstr(p->http_resp_headers, "\r\n");
                if (hp) hp += 2;
                while (hp && *hp) {
                    const char *eol = strstr(hp, "\r\n");
                    const char *lend = eol ? eol : (hp + strlen(hp));
                    if (lend == hp) break;
                    const char *col = (const char *)memchr(hp, ':', (size_t)(lend - hp));
                    if (col) {
                        art_object_t *kobj = art_new_string_slice(vm, hp, (size_t)(col - hp));
                        const char *vs = col + 1;
                        while (vs < lend && (*vs == ' ' || *vs == '\t')) vs++;
                        art_object_t *vobj = art_new_string_slice(vm, vs, (size_t)(lend - vs));
                        art_object_t *lst = art_vm_new_object(vm, "Ljava/util/ArrayList;");
                        if (lst) {
                            art_value_t vv = art_val_obj(vobj), dv = art_val_int(0);
                            (void)art_vm_call_method(vm, lst, "add", "(Ljava/lang/Object;)Z", &vv, 1, &dv);
                        }
                        art_value_t pa[2] = { art_val_obj(kobj), art_val_obj(lst) };
                        art_value_t pr = art_val_obj(NULL);
                        (void)art_vm_call_method(vm, map, "put",
                                                 "(Ljava/lang/Object;Ljava/lang/Object;)Ljava/lang/Object;",
                                                 pa, 2, &pr);
                    }
                    if (!eol) break;
                    hp = eol + 2;
                }
            }
            if (out_ret) *out_ret = art_val_obj(map);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/net/URLEncoder;") == 0) {
        if (strcmp(method_name, "encode") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            if (!s) s = "";
            size_t cap = strlen(s) * 3 + 1;
            char *out = (char *)malloc(cap);
            size_t j = 0;
            if (out) {
                for (size_t i = 0; s[i]; i++) {
                    unsigned char c = (unsigned char)s[i];
                    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '*') {
                        out[j++] = (char)c;
                    } else if (c == ' ') {
                        out[j++] = '+';
                    } else {
                        snprintf(out + j, 4, "%%%02X", c);
                        j += 3;
                    }
                }
                out[j] = '\0';
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, out));
                free(out);
            }
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/net/IDN;") == 0) {
        if ((strcmp(method_name, "toASCII") == 0 || strcmp(method_name, "toUnicode") == 0) &&
            arg_count >= 1) {
            if (args[0].kind != ART_VAL_OBJECT || !args[0].v.l) {
                art_vm_throw(vm, "Ljava/lang/NullPointerException;", "IDN input is null");
                return 1;
            }
            if (out_ret) *out_ret = args[0];
            return 1;
        }
    }

    /* === 12. Object.wait / notify / notifyAll === */
    if (strcmp(method_name, "wait") == 0 && this_obj) {
        int64_t tms = (arg_count >= 1) ? args[0].v.j : 0;
        art_vm_wait_cond(vm, tms);
        return 1;
    }
    if ((strcmp(method_name, "notify") == 0 || strcmp(method_name, "notifyAll") == 0) && this_obj) {
        art_vm_notify_cond(vm);
        return 1;
    }

    return 0;
}
