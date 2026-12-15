#if !defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "android_framework_internal.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef BB10_M5_NO_SOCKETS
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#endif

/* =========================================================================
 * 1. AudioTrack / OpenSL ES -> QNX PCM Bridge (/dev/snd/pcmPreferredp)
 * ========================================================================= */

typedef struct {
    int fd;
    int sample_rate;
    int channels;
    int encoding;
    int hw_open;
    size_t bytes_written;
} m5_audio_track_t;

void *m5_audio_open(void *user_data, int sample_rate, int channels, int encoding) {
    android_runtime_t *rt = (android_runtime_t *)user_data;
    m5_audio_track_t *trk = (m5_audio_track_t *)calloc(1, sizeof(*trk));
    if (!trk) return NULL;

    trk->fd = -1;
    trk->sample_rate = sample_rate > 0 ? sample_rate : 44100;
    trk->channels = channels > 0 ? channels : 2;
    trk->encoding = encoding;

    /* Safely probe QNX preferred playback PCM device when present */
    int fd = open("/dev/snd/pcmPreferredp", O_WRONLY | O_NONBLOCK);
    if (fd >= 0) {
        trk->fd = fd;
        trk->hw_open = 1;
        if (rt) {
            rt->m5_audio_hw_available = 1;
            android_runtime_log(rt, "[M5/Audio] Opened QNX /dev/snd/pcmPreferredp (%dHz ch=%d)",
                                trk->sample_rate, trk->channels);
        }
    } else {
        trk->hw_open = 0;
        if (rt) {
            android_runtime_log(rt, "[M5/Audio] PCM device absent, silent fallback (%dHz ch=%d)",
                                trk->sample_rate, trk->channels);
        }
    }
    return trk;
}

int m5_audio_write(void *user_data, void *audio_peer, const void *pcm_data, int size_bytes) {
    android_runtime_t *rt = (android_runtime_t *)user_data;
    m5_audio_track_t *trk = (m5_audio_track_t *)audio_peer;
    if (!trk || !pcm_data || size_bytes <= 0) return 0;

    int written = size_bytes;
    if (trk->hw_open && trk->fd >= 0) {
        ssize_t n = write(trk->fd, pcm_data, (size_t)size_bytes);
        if (n < 0) {
            /* Graceful fallback to silent sink if device rejects raw PCM */
            if (errno != EAGAIN && errno != EWOULDBLOCK) {
                close(trk->fd);
                trk->fd = -1;
                trk->hw_open = 0;
            }
            written = size_bytes;
        } else {
            written = (int)n;
        }
    }

    trk->bytes_written += (size_t)written;
    if (rt) {
        rt->m5_audio_bytes_written += (size_t)written;
    }
    return written;
}

void m5_audio_close(void *user_data, void *audio_peer) {
    (void)user_data;
    m5_audio_track_t *trk = (m5_audio_track_t *)audio_peer;
    if (!trk) return;
    if (trk->fd >= 0) {
        close(trk->fd);
        trk->fd = -1;
    }
    free(trk);
}

/* =========================================================================
 * 2. HttpURLConnection / WebView Minimal Bridge (HTTP/1.1 + HTML strip)
 * ========================================================================= */

static int parse_http_url(const char *url, char *host, size_t host_sz,
                          char *port, size_t port_sz,
                          char *path, size_t path_sz) {
    if (!url) return -1;
    const char *p = url;
    if (strncmp(p, "http://", 7) == 0) {
        p += 7;
        snprintf(port, port_sz, "80");
    } else if (strncmp(p, "https://", 8) == 0) {
        /* Plain HTTP/1.1 socket bridge does not do TLS; report unsupported */
        return -2;
    } else {
        return -1;
    }

    const char *slash = strchr(p, '/');
    const char *host_end = slash ? slash : (p + strlen(p));
    const char *colon = NULL;
    for (const char *c = p; c < host_end; c++) {
        if (*c == ':') {
            colon = c;
            break;
        }
    }

    size_t hlen = (size_t)((colon ? colon : host_end) - p);
    if (hlen == 0 || hlen >= host_sz) return -1;
    memcpy(host, p, hlen);
    host[hlen] = '\0';

    if (colon) {
        size_t plen = (size_t)(host_end - (colon + 1));
        if (plen == 0 || plen >= port_sz) return -1;
        memcpy(port, colon + 1, plen);
        port[plen] = '\0';
    }

    if (slash) {
        snprintf(path, path_sz, "%s", slash);
    } else {
        snprintf(path, path_sz, "/");
    }
    return 0;
}

int m5_http_get(void *user_data, const char *url,
                char *resp_buf, size_t resp_buf_sz, int *out_status) {
    android_runtime_t *rt = (android_runtime_t *)user_data;
    if (out_status) *out_status = 0;
    if (resp_buf && resp_buf_sz > 0) resp_buf[0] = '\0';
    if (!url) return -1;

    if (rt) {
        rt->m5_http_requests++;
        android_runtime_log(rt, "[M5/HTTP] GET %s", url);
    }

    char host[256] = {0};
    char port[16] = {0};
    char path[512] = {0};
    int prc = parse_http_url(url, host, sizeof(host), port, sizeof(port), path, sizeof(path));
    if (prc == -2) {
        if (out_status) *out_status = 501;
        if (resp_buf && resp_buf_sz > 0) {
            snprintf(resp_buf, resp_buf_sz, "HTTPS requires TLS bridge (HTTP/1.1 supported)");
        }
        return -2;
    }
    if (prc != 0) return -1;

#ifdef BB10_M5_NO_SOCKETS
    if (out_status) *out_status = 503;
    if (resp_buf && resp_buf_sz > 0) {
        snprintf(resp_buf, resp_buf_sz, "Sockets disabled in build");
    }
    return -1;
#else
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
        return -3;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return -4;
    }

    struct timeval tv;
    tv.tv_sec = 3;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        close(fd);
        freeaddrinfo(res);
        return -5;
    }
    freeaddrinfo(res);

    char req[1024];
    int req_len = snprintf(req, sizeof(req),
                           "GET %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "User-Agent: BB10-Android7/1.0 (Android 7.1.2; API 25)\r\n"
                           "Connection: close\r\n\r\n",
                           path, host);
    if (req_len <= 0 || send(fd, req, (size_t)req_len, 0) < 0) {
        close(fd);
        return -6;
    }

    char raw[8192];
    size_t total = 0;
    while (total + 1 < sizeof(raw)) {
        ssize_t n = recv(fd, raw + total, sizeof(raw) - 1 - total, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    raw[total] = '\0';
    close(fd);

    int status = 0;
    if (sscanf(raw, "HTTP/%*d.%*d %d", &status) == 1 && out_status) {
        *out_status = status;
    }

    const char *body = strstr(raw, "\r\n\r\n");
    if (body) {
        body += 4;
    } else {
        body = raw;
    }
    if (resp_buf && resp_buf_sz > 0) {
        snprintf(resp_buf, resp_buf_sz, "%s", body);
    }
    return 0;
#endif
}

int m5_webview_extract_text(const char *html, char *out_text, size_t out_sz) {
    if (!out_text || out_sz == 0) return -1;
    out_text[0] = '\0';
    if (!html) return 0;

    int in_tag = 0;
    int last_space = 1;
    size_t pos = 0;

    for (const char *p = html; *p && pos + 1 < out_sz; p++) {
        if (*p == '<') {
            in_tag = 1;
            if (!last_space && pos + 1 < out_sz) {
                out_text[pos++] = ' ';
                last_space = 1;
            }
            continue;
        }
        if (*p == '>') {
            in_tag = 0;
            continue;
        }
        if (in_tag) continue;

        unsigned char ch = (unsigned char)*p;
        if (isspace(ch)) {
            if (!last_space) {
                out_text[pos++] = ' ';
                last_space = 1;
            }
        } else {
            out_text[pos++] = (char)ch;
            last_space = 0;
        }
    }
    while (pos > 0 && out_text[pos - 1] == ' ') pos--;
    out_text[pos] = '\0';
    return (int)pos;
}

/* =========================================================================
 * 3. microG / GoogleApiAvailability Stubs
 * ========================================================================= */

int m5_gms_is_available(void *user_data) {
    android_runtime_t *rt = (android_runtime_t *)user_data;
    if (rt) {
        rt->m5_gms_calls++;
    }
    /* com.google.android.gms.common.ConnectionResult.SUCCESS == 0 */
    return 0;
}

const char *m5_gms_get_stub_account(void) {
    return "bb10-user@microg.local";
}

const char *m5_gms_get_stub_gcm_token(void) {
    return "microg-bb10-api25-stub-token-0001";
}
