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
#include <time.h>
#include <unistd.h>

#ifdef HAVE_ZLIB
#include <zlib.h>
#endif

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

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
    ART_IO_HTTP_CONN
} art_io_kind_t;

typedef struct art_sock_shared {
    int refcount;
    int fd;
    SSL *ssl;
    int is_ssl;
    int connected;
    int closed;
    int timeout_ms;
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
    int http_status;
    int http_executed;
    int http_timeout_ms;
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

static art_sock_shared_t *sock_shared_alloc(art_vm_t *vm) {
    art_sock_shared_t *s = (art_sock_shared_t *)calloc(1, sizeof(art_sock_shared_t));
    if (!s) return NULL;
    s->refcount = 1;
    s->fd = -1;
    s->timeout_ms = 12000;
    s->vm = vm;
    return s;
}

static void sock_shared_close(art_sock_shared_t *s) {
    if (!s || s->closed) return;
    s->closed = 1;
    s->connected = 0;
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
}

static void sock_shared_release(art_sock_shared_t *s) {
    if (!s) return;
    s->refcount--;
    if (s->refcount <= 0) {
        sock_shared_close(s);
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

static int ssl_upgrade_socket(art_vm_t *vm, art_sock_shared_t *s, const char *sni_host) {
    if (!s || s->fd < 0) return -1;
    SSL_CTX *ctx = art_get_ssl_ctx();
    if (!ctx) return -1;
    SSL *ssl = SSL_new(ctx);
    if (!ssl) return -1;
    SSL_set_fd(ssl, s->fd);
    if (sni_host && *sni_host) {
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
    s->ssl = ssl;
    s->is_ssl = 1;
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

int art_stream_read_bytes(art_vm_t *vm, art_object_t *stream_obj, uint8_t *dst, int max_len) {
    if (!vm || !stream_obj || !dst || max_len <= 0) return -1;
    art_io_peer_t *p = io_peer_get(stream_obj);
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
        if (p->kind == ART_IO_SOCK_IN && p->sock) {
            art_sock_shared_t *s = p->sock;
            if (s->closed || s->fd < 0) return -1;
            int fd = s->fd;
            SSL *ssl = s->ssl;
            int saved = art_vm_unlock_all(vm);
            int n = -1;
            int err_code = 0;
            if (ssl) {
                n = SSL_read(ssl, dst, max_len);
                if (n <= 0) {
                    int serr = SSL_get_error(ssl, n);
                    if (serr == SSL_ERROR_SYSCALL) err_code = errno;
                    if (serr == SSL_ERROR_ZERO_RETURN) n = 0;
                }
            } else {
                ssize_t r = recv(fd, dst, (size_t)max_len, 0);
                if (r < 0) err_code = errno;
                n = (int)r;
            }
            art_vm_relock_all(vm, saved);
            if (getenv("ART_TRACE_EXC")) fprintf(stderr, "[ART_NET] sock_read -> %d (err=%d)\n", n, err_code);
            if (n > 0) return n;
            if (n == 0) return -1; /* EOF */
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

static int art_stream_write_bytes(art_vm_t *vm, art_object_t *stream_obj, const uint8_t *src, int len) {
    if (!vm || !stream_obj || !src || len <= 0) return 0;
    art_io_peer_t *p = io_peer_get(stream_obj);
    if (p) {
        if (p->kind == ART_IO_MEM_OUT) {
            mem_out_append(p, src, (size_t)len);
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
            int fd = s->fd;
            SSL *ssl = s->ssl;
            int saved = art_vm_unlock_all(vm);
            int sent = 0;
            int fail = 0;
            while (sent < len && !vm->shutting_down) {
                int w = ssl ? SSL_write(ssl, src + sent, len - sent)
                            : (int)send(fd, src + sent, (size_t)(len - sent), 0);
                if (w <= 0) { fail = 1; break; }
                sent += w;
            }
            art_vm_relock_all(vm, saved);
            if (getenv("ART_TRACE_EXC")) fprintf(stderr, "[ART_NET] sock_write %d bytes -> fail=%d\n", sent, fail);
            if (fail) {
                art_vm_throw(vm, "Ljava/io/IOException;", "socket write error");
                return -1;
            }
            return 0;
        }
#ifdef HAVE_ZLIB
        if (p->kind == ART_IO_DEFLATER && p->z_init) {
            art_object_t *inner_out = stream_wrapped_out(stream_obj);
            uint8_t out_chunk[4096];
            p->zst.next_in = (Bytef *)(uintptr_t)src;
            p->zst.avail_in = (uInt)len;
            while (p->zst.avail_in > 0) {
                p->zst.next_out = out_chunk;
                p->zst.avail_out = sizeof(out_chunk);
                int zrc = deflate(&p->zst, Z_NO_FLUSH);
                size_t produced = sizeof(out_chunk) - p->zst.avail_out;
                if (produced > 0 && inner_out) {
                    if (art_stream_write_bytes(vm, inner_out, out_chunk, (int)produced) != 0) return -1;
                }
                if (zrc != Z_OK) break;
            }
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
    uint8_t chunk[4096];
    for (;;) {
        int n = art_stream_read_bytes(vm, stream_obj, chunk, (int)sizeof(chunk));
        if (n <= 0) break;
        if (len + (size_t)n > cap) {
            size_t ncap = cap * 2;
            while (ncap < len + (size_t)n) ncap *= 2;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) { free(buf); return NULL; }
            buf = nb;
            cap = ncap;
        }
        memcpy(buf + len, chunk, (size_t)n);
        len += (size_t)n;
        if (len > 16U * 1024U * 1024U) break;
    }
    if (out_len) *out_len = len;
    return buf;
}

/* --- Simple HTTP/HTTPS Executor for HttpURLConnection --- */

static void execute_http_connection(art_vm_t *vm, art_io_peer_t *p) {
    if (!p || p->http_executed) return;
    p->http_executed = 1;
    p->http_status = 0;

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
    if (is_https && ssl_upgrade_socket(vm, s, host) != 0) {
        sock_shared_release(s);
        return;
    }

    char req_hdr[4096];
    const char *meth = p->http_method[0] ? p->http_method : (p->http_req_len > 0 ? "POST" : "GET");
    int h_n = snprintf(req_hdr, sizeof(req_hdr),
                       "%s %s HTTP/1.1\r\n"
                       "Host: %s\r\n"
                       "User-Agent: FacebookLite/1.12 (Android; BB10)\r\n"
                       "Connection: close\r\n"
                       "%s",
                       meth, path, host, p->http_headers);
    if (p->http_req_len > 0) {
        h_n += snprintf(req_hdr + h_n, sizeof(req_hdr) - (size_t)h_n,
                        "Content-Length: %zu\r\n", p->http_req_len);
    }
    h_n += snprintf(req_hdr + h_n, sizeof(req_hdr) - (size_t)h_n, "\r\n");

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

    size_t rcap = 8192, rlen = 0;
    uint8_t *rbuf = (uint8_t *)malloc(rcap);
    if (rbuf) {
        uint8_t chunk[4096];
        while (!vm->shutting_down) {
            int n = s->ssl ? SSL_read(s->ssl, chunk, sizeof(chunk))
                           : (int)recv(s->fd, chunk, sizeof(chunk), 0);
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
    art_vm_relock_all(vm, saved);
    sock_shared_release(s);

    if (rbuf && rlen > 12) {
        const char *sp = strchr((const char *)rbuf, ' ');
        if (sp) p->http_status = atoi(sp + 1);
        const char *hdr_end = strstr((const char *)rbuf, "\r\n\r\n");
        if (hdr_end) {
            size_t body_off = (size_t)(hdr_end + 4 - (const char *)rbuf);
            size_t blen = (rlen > body_off) ? (rlen - body_off) : 0;
            p->http_resp_body = (uint8_t *)malloc(blen + 1);
            if (p->http_resp_body) {
                if (blen > 0) memcpy(p->http_resp_body, rbuf + body_off, blen);
                p->http_resp_body[blen] = '\0';
                p->http_resp_len = blen;
            }
        }
    }
    free(rbuf);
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
            if (strcmp(this_obj->class_desc, "Landroid/os/HandlerThread;") == 0) {
                art_object_t *looper = art_vm_new_object(vm, "Landroid/os/Looper;");
                art_obj_set_field(this_obj, "__looper", art_val_obj(looper));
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
                if (!vm->main_looper_obj) vm->main_looper_obj = art_vm_new_object(vm, "Landroid/os/Looper;");
                lv = art_val_obj(vm->main_looper_obj);
                art_obj_set_field(this_obj, "__looper", lv);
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
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__looper", args[0]);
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

    if (strcmp(class_desc, "Ljava/util/concurrent/ExecutorService;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/Executor;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/AbstractExecutorService;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ThreadPoolExecutor;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ScheduledExecutorService;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ScheduledThreadPoolExecutor;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if ((strcmp(method_name, "execute") == 0 || strcmp(method_name, "submit") == 0) &&
            arg_count >= 1 && args[0].v.l) {
            /* Spawn a real worker thread if a slot is available, else queue on main looper */
            art_object_t *t = art_vm_new_object(vm, "Ljava/lang/Thread;");
            if (art_vm_spawn_thread(vm, t, args[0].v.l) != 0) {
                art_vm_post_message(vm, NULL, args[0].v.l, NULL, 0, 0);
            }
            if (strcmp(method_name, "submit") == 0 && out_ret) {
                *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/FutureTask;"));
            }
            return 1;
        }
        if (strcmp(method_name, "schedule") == 0 && arg_count >= 2 && args[0].v.l) {
            int64_t delay = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
            art_vm_post_message(vm, NULL, args[0].v.l, NULL, 0, delay);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/ScheduledFuture;"));
            return 1;
        }
        if (strcmp(method_name, "shutdown") == 0 || strcmp(method_name, "shutdownNow") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/Future;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/FutureTask;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ScheduledFuture;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__task", args[0]);
            return 1;
        }
        if (strcmp(method_name, "cancel") == 0 || strcmp(method_name, "isDone") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "isCancelled") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "get") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
    }

    /* === 4. java.io.File (real POSIX filesystem) === */
    if (strcmp(class_desc, "Ljava/io/File;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            char pbuf[512] = "data/files";
            if (arg_count == 1 && args[0].v.l) {
                const char *s = art_obj_get_string(args[0].v.l);
                snprintf(pbuf, sizeof(pbuf), "%s", s ? s : "data/files");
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
                snprintf(pbuf, sizeof(pbuf), "%s/%s", p1 ? p1 : "data/files", p2 ? p2 : "");
            }
            art_obj_set_field(this_obj, "path", art_val_obj(art_vm_new_string(vm, pbuf)));
            return 1;
        }
        art_value_t pv = art_val_obj(NULL);
        if (this_obj) art_obj_get_field(this_obj, "path", &pv);
        const char *path = pv.v.l ? art_obj_get_string(pv.v.l) : "data/files";
        if (strcmp(method_name, "getPath") == 0 || strcmp(method_name, "getAbsolutePath") == 0 ||
            strcmp(method_name, "getCanonicalPath") == 0 || strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, path));
            return 1;
        }
        if (strcmp(method_name, "getName") == 0) {
            const char *sl = strrchr(path, '/');
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sl ? sl + 1 : path));
            return 1;
        }
        if (strcmp(method_name, "getParentFile") == 0) {
            char parent[512];
            snprintf(parent, sizeof(parent), "%s", path);
            char *sl = strrchr(parent, '/');
            if (sl && sl != parent) *sl = '\0';
            art_object_t *pf = art_vm_new_object(vm, "Ljava/io/File;");
            art_obj_set_field(pf, "path", art_val_obj(art_vm_new_string(vm, parent)));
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
                char names[64][256];
                int cnt = 0;
                struct dirent *de;
                while ((de = readdir(d)) != NULL && cnt < 64) {
                    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
                    snprintf(names[cnt++], sizeof(names[0]), "%s", de->d_name);
                }
                closedir(d);
                arr = art_vm_new_array(vm,
                    strcmp(method_name, "list") == 0 ? "Ljava/lang/String;" : "Ljava/io/File;", cnt);
                for (int i = 0; i < cnt; i++) {
                    if (strcmp(method_name, "list") == 0) {
                        arr->array_data[i] = art_val_obj(art_vm_new_string(vm, names[i]));
                    } else {
                        char fp[512];
                        snprintf(fp, sizeof(fp), "%.250s/%.250s", path, names[i]);
                        art_object_t *fo = art_vm_new_object(vm, "Ljava/io/File;");
                        art_obj_set_field(fo, "path", art_val_obj(art_vm_new_string(vm, fp)));
                        arr->array_data[i] = art_val_obj(fo);
                    }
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
            uint8_t tmp[512];
            while (skipped < n) {
                int want = (n - skipped > (int64_t)sizeof(tmp)) ? (int)sizeof(tmp) : (int)(n - skipped);
                int r = art_stream_read_bytes(vm, this_obj, tmp, want);
                if (r <= 0) break;
                skipped += r;
            }
            if (out_ret) *out_ret = art_val_long(skipped);
            return 1;
        }
        if (strcmp(method_name, "skipBytes") == 0 && this_obj && arg_count >= 1) {
            int n = args[0].v.i;
            int skipped = 0;
            uint8_t tmp[512];
            while (skipped < n) {
                int want = (n - skipped > (int)sizeof(tmp)) ? (int)sizeof(tmp) : (n - skipped);
                int r = art_stream_read_bytes(vm, this_obj, tmp, want);
                if (r <= 0) break;
                skipped += r;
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
                this_obj->native_peer = io_peer_alloc(ART_IO_MEM_OUT);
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
            if (p && p->kind == ART_IO_MEM_OUT) p->len = 0;
            return 1;
        }
        if (strcmp(method_name, "flush") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->fp) fflush(p->fp);
            return 1;
        }
        if (strcmp(method_name, "close") == 0 && this_obj) {
            art_io_peer_t *p = io_peer_get(this_obj);
            if (p && p->fp) { fclose(p->fp); p->fp = NULL; }
            return 1;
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
            char line[2048];
            size_t len = 0;
            int got_any = 0;
            while (len + 1 < sizeof(line)) {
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
            if (len <= 0 || off < 0 || off + len > ba->array_len) {
                if (out_ret) *out_ret = art_val_int(0);
                return 1;
            }
            uint8_t *tmp = (uint8_t *)malloc((size_t)len);
            if (!tmp) { if (out_ret) *out_ret = art_val_int(0); return 1; }
            p->zst.next_out = tmp;
            p->zst.avail_out = (uInt)len;
            int zrc = deflate(&p->zst, flush_mode);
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
        if (strcmp(method_name, "reset") == 0 && p && p->z_init) {
            deflateReset(&p->zst);
            p->z_finished = 0;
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
            int bsz = (arg_count >= 3 && args[2].kind == ART_VAL_INT && args[2].v.i > 0) ? args[2].v.i : 512;
            art_obj_set_field(this_obj, "def", art_val_obj(def_obj));
            art_obj_set_field(this_obj, "buf", art_val_obj(art_vm_new_array(vm, "B", bsz)));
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
                uint8_t out_chunk[4096];
                dp->zst.next_in = (Bytef *)(uintptr_t)src;
                dp->zst.avail_in = (uInt)len;
                while (dp->zst.avail_in > 0) {
                    dp->zst.next_out = out_chunk;
                    dp->zst.avail_out = sizeof(out_chunk);
                    int zrc = deflate(&dp->zst, Z_NO_FLUSH);
                    size_t produced = sizeof(out_chunk) - dp->zst.avail_out;
                    if (produced > 0 && inner_out) {
                        (void)art_stream_write_bytes(vm, inner_out, out_chunk, (int)produced);
                    }
                    if (zrc != Z_OK) break;
                }
            }
            free(tmp);
            return 1;
        }
        if ((strcmp(method_name, "finish") == 0 || strcmp(method_name, "close") == 0) && this_obj) {
            art_object_t *inner_out = stream_wrapped_out(this_obj);
            if (dp && dp->z_init && !dp->z_finished) {
                uint8_t out_chunk[4096];
                dp->zst.next_in = NULL;
                dp->zst.avail_in = 0;
                for (;;) {
                    dp->zst.next_out = out_chunk;
                    dp->zst.avail_out = sizeof(out_chunk);
                    int zrc = deflate(&dp->zst, Z_FINISH);
                    size_t produced = sizeof(out_chunk) - dp->zst.avail_out;
                    if (produced > 0 && inner_out) {
                        (void)art_stream_write_bytes(vm, inner_out, out_chunk, (int)produced);
                    }
                    if (zrc == Z_STREAM_END || zrc != Z_OK) break;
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
            if (inner_out) {
                art_value_t dummy = art_val_void();
                (void)art_vm_invoke_resolved(vm, inner_out->class_desc, "flush", "()V",
                                             inner_out, NULL, 0, 0, &dummy);
            }
            return 1;
        }
    }
#endif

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
            art_obj_set_field(ia, "__host", art_val_obj(art_vm_new_string(vm, ip)));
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
            art_obj_set_field(sess, "__cipher", art_val_obj(art_vm_new_string(vm, cipher ? cipher : "")));
            if (p && p->sock && p->sock->host[0]) {
                art_obj_set_field(sess, "__host", art_val_obj(art_vm_new_string(vm, p->sock->host)));
            }
            if (out_ret) *out_ret = art_val_obj(sess);
            return 1;
        }
        if (strcmp(method_name, "startHandshake") == 0) {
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
                if (ssl_upgrade_socket(vm, base_p->sock, host) != 0) {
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
        if (strcmp(method_name, "getPeerCertificates") == 0) {
            art_object_t *arr = art_vm_new_array(vm, "Ljava/security/cert/Certificate;", 1);
            art_object_t *cert = art_vm_new_object(vm, "Ljava/security/cert/X509Certificate;");
            arr->array_data[0] = art_val_obj(cert);
            if (out_ret) *out_ret = art_val_obj(arr);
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
        if (strcmp(method_name, "getSubjectX500Principal") == 0) {
            art_object_t *p = art_vm_new_object(vm, "Ljavax/security/auth/x500/X500Principal;");
            if (out_ret) *out_ret = art_val_obj(p);
            return 1;
        }
        if (strcmp(method_name, "getSubjectAlternativeNames") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljavax/security/auth/x500/X500Principal;") == 0) {
        if (strcmp(method_name, "getName") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "CN=*.facebook.com,O=Meta Platforms, Inc."));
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
        art_io_peer_t *p = io_peer_get(this_obj);
        if (strcmp(method_name, "setRequestMethod") == 0 && p && arg_count >= 1) {
            const char *m = art_obj_get_string(args[0].v.l);
            if (m) snprintf(p->http_method, sizeof(p->http_method), "%s", m);
            return 1;
        }
        if (strcmp(method_name, "setRequestProperty") == 0 && p && arg_count >= 2) {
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
        if (strcmp(method_name, "getOutputStream") == 0 && this_obj) {
            art_object_t *os = art_vm_new_object(vm, "Ljava/io/ByteArrayOutputStream;");
            os->native_peer = io_peer_alloc(ART_IO_MEM_OUT);
            art_obj_set_field(this_obj, "__reqOut", art_val_obj(os));
            if (out_ret) *out_ret = art_val_obj(os);
            return 1;
        }
        if (strcmp(method_name, "getResponseCode") == 0 && this_obj && p) {
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__reqOut", &rv) == 0 && rv.v.l) {
                art_io_peer_t *op = io_peer_get(rv.v.l);
                if (op && op->buf && op->len > 0 && !p->http_req_body) {
                    p->http_req_body = (uint8_t *)malloc(op->len);
                    if (p->http_req_body) {
                        memcpy(p->http_req_body, op->buf, op->len);
                        p->http_req_len = op->len;
                    }
                }
            }
            execute_http_connection(vm, p);
            if (out_ret) *out_ret = art_val_int(p->http_status);
            return 1;
        }
        if (strcmp(method_name, "getInputStream") == 0 && this_obj && p) {
            execute_http_connection(vm, p);
            art_object_t *is = art_vm_new_byte_array_input_stream(vm, p->http_resp_body, p->http_resp_len);
            if (out_ret) *out_ret = art_val_obj(is);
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
