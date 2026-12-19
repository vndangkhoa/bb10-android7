#include "bb_safe_printf.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct {
    char *buf;
    size_t cap;
    size_t len;
} bb_out_t;

static void bb_out_append(bb_out_t *out, const char *s, size_t slen) {
    if (slen == 0) return;
    if (out->buf && out->cap > 1 && out->len < out->cap - 1) {
        size_t avail = (out->cap - 1) - out->len;
        size_t copy = slen < avail ? slen : avail;
        memcpy(out->buf + out->len, s, copy);
    }
    out->len += slen;
}

static void bb_out_putc(bb_out_t *out, char c) {
    if (out->buf && out->cap > 1 && out->len < out->cap - 1) {
        out->buf[out->len] = c;
    }
    out->len += 1;
}

static void bb_put_spec(bb_out_t *out, const char *spec, ...) {
    char stack_buf[256];
    va_list ap, ap2;
    va_start(ap, spec);
    va_copy(ap2, ap);
    int n = vsnprintf(stack_buf, sizeof(stack_buf), spec, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    if ((size_t)n < sizeof(stack_buf)) {
        va_end(ap2);
        bb_out_append(out, stack_buf, (size_t)n);
        return;
    }
    char *heap_buf = (char *)malloc((size_t)n + 1);
    if (heap_buf) {
        int n2 = vsnprintf(heap_buf, (size_t)n + 1, spec, ap2);
        if (n2 > 0) {
            bb_out_append(out, heap_buf, (size_t)n2);
        }
        free(heap_buf);
    }
    va_end(ap2);
}

enum {
    LEN_NONE = 0,
    LEN_HH,
    LEN_H,
    LEN_L,
    LEN_LL,
    LEN_BIGL,
    LEN_Z,
    LEN_T
};

int bb_safe_vsnprintf(char *buf, size_t n, const char *fmt, va_list ap) {
    if (!fmt) fmt = "";

    if (strchr(fmt, '$') != NULL) {
        va_list ap_pos;
        va_copy(ap_pos, ap);
        int r = vsnprintf(buf, n, fmt, ap_pos);
        va_end(ap_pos);
        return r;
    }

    bb_out_t out;
    out.buf = buf;
    out.cap = n;
    out.len = 0;

    va_list va;
    va_copy(va, ap);

    const char *p = fmt;
    while (*p) {
        if (*p != '%') {
            const char *next = strchr(p, '%');
            size_t run = next ? (size_t)(next - p) : strlen(p);
            bb_out_append(&out, p, run);
            p += run;
            continue;
        }

        const char *pct = p++;
        if (*p == '%') {
            bb_out_putc(&out, '%');
            p++;
            continue;
        }

        /* Flags */
        int flag_minus = 0, flag_plus = 0, flag_space = 0, flag_hash = 0, flag_zero = 0, flag_quote = 0;
        for (; *p; p++) {
            if (*p == '-') flag_minus = 1;
            else if (*p == '+') flag_plus = 1;
            else if (*p == ' ') flag_space = 1;
            else if (*p == '#') flag_hash = 1;
            else if (*p == '0') flag_zero = 1;
            else if (*p == '\'') flag_quote = 1;
            else break;
        }

        /* Width */
        int has_width = 0;
        unsigned long width_val = 0;
        if (*p == '*') {
            int w = va_arg(va, int);
            has_width = 1;
            if (w < 0) {
                flag_minus = 1;
                width_val = (unsigned long)(-(long long)w);
            } else {
                width_val = (unsigned long)w;
            }
            p++;
        } else if (*p >= '0' && *p <= '9') {
            has_width = 1;
            while (*p >= '0' && *p <= '9') {
                width_val = width_val * 10UL + (unsigned long)(*p - '0');
                p++;
            }
        }

        /* Precision */
        int has_prec = 0;
        unsigned long prec_val = 0;
        if (*p == '.') {
            p++;
            if (*p == '*') {
                int pr = va_arg(va, int);
                if (pr >= 0) {
                    has_prec = 1;
                    prec_val = (unsigned long)pr;
                }
                p++;
            } else {
                has_prec = 1;
                while (*p >= '0' && *p <= '9') {
                    prec_val = prec_val * 10UL + (unsigned long)(*p - '0');
                    p++;
                }
            }
        }

        /* Length modifier */
        int len_mod = LEN_NONE;
        if (*p == 'h') {
            p++;
            if (*p == 'h') { len_mod = LEN_HH; p++; }
            else { len_mod = LEN_H; }
        } else if (*p == 'l') {
            p++;
            if (*p == 'l') { len_mod = LEN_LL; p++; }
            else { len_mod = LEN_L; }
        } else if (*p == 'q' || *p == 'j') {
            len_mod = LEN_LL;
            p++;
        } else if (*p == 'L') {
            len_mod = LEN_BIGL;
            p++;
        } else if (*p == 'z') {
            len_mod = LEN_Z;
            p++;
        } else if (*p == 't') {
            len_mod = LEN_T;
            p++;
        }

        char conv = *p;
        if (!conv) {
            bb_out_append(&out, pct, (size_t)(p - pct));
            break;
        }
        p++;

        /* Build single-conversion spec string */
        char prefix[96];
        size_t pi = 0;
        prefix[pi++] = '%';
        if (flag_minus) prefix[pi++] = '-';
        if (flag_plus) prefix[pi++] = '+';
        if (flag_space) prefix[pi++] = ' ';
        if (flag_hash) prefix[pi++] = '#';
        if (flag_zero) prefix[pi++] = '0';
        if (flag_quote) prefix[pi++] = '\'';
        if (has_width) {
            int wn = snprintf(prefix + pi, sizeof(prefix) - pi, "%lu", width_val);
            if (wn > 0) pi += (size_t)wn;
        }
        if (has_prec) {
            int pn = snprintf(prefix + pi, sizeof(prefix) - pi, ".%lu", prec_val);
            if (pn > 0) pi += (size_t)pn;
        }
        prefix[pi] = '\0';

        char spec[112];
        const char *lstr = "";
        int mapped_mod = len_mod;
        if (len_mod == LEN_Z || len_mod == LEN_T) {
#if UINTPTR_MAX > 0xffffffffU
            mapped_mod = (sizeof(size_t) > sizeof(long)) ? LEN_LL : LEN_L;
#else
            mapped_mod = LEN_NONE;
#endif
        }
        if (mapped_mod == LEN_HH) lstr = "hh";
        else if (mapped_mod == LEN_H) lstr = "h";
        else if (mapped_mod == LEN_L) lstr = "l";
        else if (mapped_mod == LEN_LL) lstr = "ll";
        else if (mapped_mod == LEN_BIGL) lstr = "L";

        switch (conv) {
            case 'd':
            case 'i': {
                snprintf(spec, sizeof(spec), "%s%s%c", prefix, lstr, conv);
                if (mapped_mod == LEN_LL) {
                    long long v = va_arg(va, long long);
                    bb_put_spec(&out, spec, v);
                } else if (mapped_mod == LEN_L) {
                    long v = va_arg(va, long);
                    bb_put_spec(&out, spec, v);
                } else {
                    int v = va_arg(va, int);
                    bb_put_spec(&out, spec, v);
                }
                break;
            }
            case 'o':
            case 'u':
            case 'x':
            case 'X': {
                snprintf(spec, sizeof(spec), "%s%s%c", prefix, lstr, conv);
                if (mapped_mod == LEN_LL) {
                    unsigned long long v = va_arg(va, unsigned long long);
                    bb_put_spec(&out, spec, v);
                } else if (mapped_mod == LEN_L) {
                    unsigned long v = va_arg(va, unsigned long);
                    bb_put_spec(&out, spec, v);
                } else {
                    unsigned int v = va_arg(va, unsigned int);
                    bb_put_spec(&out, spec, v);
                }
                break;
            }
            case 'c': {
                if (len_mod == LEN_L) {
                    wint_t v = va_arg(va, wint_t);
                    snprintf(spec, sizeof(spec), "%slc", prefix);
                    bb_put_spec(&out, spec, v);
                } else {
                    int v = va_arg(va, int);
                    snprintf(spec, sizeof(spec), "%sc", prefix);
                    bb_put_spec(&out, spec, v);
                }
                break;
            }
            case 's': {
                const void *ptr = va_arg(va, const void *);
                if (!ptr) {
                    snprintf(spec, sizeof(spec), "%ss", prefix);
                    bb_put_spec(&out, spec, "(null)");
                } else if (len_mod == LEN_L) {
                    snprintf(spec, sizeof(spec), "%sls", prefix);
                    bb_put_spec(&out, spec, (const wchar_t *)ptr);
                } else {
                    snprintf(spec, sizeof(spec), "%ss", prefix);
                    bb_put_spec(&out, spec, (const char *)ptr);
                }
                break;
            }
            case 'p': {
                const void *ptr = va_arg(va, const void *);
                snprintf(spec, sizeof(spec), "%sp", prefix);
                bb_put_spec(&out, spec, ptr);
                break;
            }
            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G':
            case 'a':
            case 'A': {
                if (len_mod == LEN_BIGL) {
                    long double v = va_arg(va, long double);
                    snprintf(spec, sizeof(spec), "%sL%c", prefix, conv);
                    bb_put_spec(&out, spec, v);
                } else {
                    double v = va_arg(va, double);
                    snprintf(spec, sizeof(spec), "%s%s%c", prefix, (len_mod == LEN_L) ? "l" : "", conv);
                    bb_put_spec(&out, spec, v);
                }
                break;
            }
            case 'n': {
                void *np = va_arg(va, void *);
                if (np) {
                    if (len_mod == LEN_HH) *(signed char *)np = (signed char)out.len;
                    else if (len_mod == LEN_H) *(short *)np = (short)out.len;
                    else if (len_mod == LEN_L) *(long *)np = (long)out.len;
                    else if (len_mod == LEN_LL) *(long long *)np = (long long)out.len;
                    else if (len_mod == LEN_Z) *(size_t *)np = out.len;
                    else if (len_mod == LEN_T) *(ptrdiff_t *)np = (ptrdiff_t)out.len;
                    else *(int *)np = (int)out.len;
                }
                break;
            }
            case 'm': {
                const char *errstr = strerror(errno);
                snprintf(spec, sizeof(spec), "%ss", prefix);
                bb_put_spec(&out, spec, errstr ? errstr : "");
                break;
            }
            default: {
                bb_out_append(&out, pct, (size_t)(p - pct));
                break;
            }
        }
    }

    va_end(va);
    if (buf && n > 0) {
        size_t nul_pos = (out.len < n - 1) ? out.len : (n - 1);
        buf[nul_pos] = '\0';
    }
    return (out.len > (size_t)INT_MAX) ? INT_MAX : (int)out.len;
}

int bb_safe_snprintf(char *buf, size_t n, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = bb_safe_vsnprintf(buf, n, fmt, ap);
    va_end(ap);
    return r;
}
