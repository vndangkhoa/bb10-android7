#include "gl_canvas.h"
#include "font_8x16.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef HAVE_ZLIB
#include <zlib.h>
#endif

#ifndef BB10_HEADLESS_TEST
#include <GLES2/gl2.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static inline int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline void unpack_color(uint32_t c, uint8_t *r, uint8_t *g, uint8_t *b, uint8_t *a) {
    *a = (uint8_t)((c >> 24) & 0xFFu);
    *r = (uint8_t)((c >> 16) & 0xFFu);
    *g = (uint8_t)((c >> 8) & 0xFFu);
    *b = (uint8_t)(c & 0xFFu);
}

static inline void blend_pixel_ptr(uint8_t *dst, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    if (a == 255) {
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = 255;
        return;
    }
    unsigned int sa = (unsigned int)a;
    unsigned int da = (unsigned int)dst[3];
    if (da == 255u) {
        unsigned int inv = 255u - sa;
        dst[0] = (uint8_t)((r * sa + dst[0] * inv + 127u) / 255u);
        dst[1] = (uint8_t)((g * sa + dst[1] * inv + 127u) / 255u);
        dst[2] = (uint8_t)((b * sa + dst[2] * inv + 127u) / 255u);
        dst[3] = 255;
        return;
    }
    if (da == 0u) {
        dst[0] = r;
        dst[1] = g;
        dst[2] = b;
        dst[3] = a;
        return;
    }
    unsigned int inv = 255u - sa;
    unsigned int out_a = sa + (da * inv + 127u) / 255u;
    if (out_a == 0u) {
        dst[0] = dst[1] = dst[2] = dst[3] = 0;
        return;
    }
    unsigned int da_w = (da * inv + 127u) / 255u;
    dst[0] = (uint8_t)((r * sa + dst[0] * da_w + out_a / 2u) / out_a);
    dst[1] = (uint8_t)((g * sa + dst[1] * da_w + out_a / 2u) / out_a);
    dst[2] = (uint8_t)((b * sa + dst[2] * da_w + out_a / 2u) / out_a);
    dst[3] = (uint8_t)(out_a > 255u ? 255u : out_a);
}

int canvas_init(canvas_t *c, int width, int height) {
    if (!c || width <= 0 || height <= 0) return -1;
    memset(c, 0, sizeof(*c));
    size_t bytes = (size_t)width * (size_t)height * 4u;
    c->pixels = (uint8_t *)calloc(1, bytes);
    if (!c->pixels) return -1;
    c->width = width;
    c->height = height;
    canvas_clip_reset(c);
    c->dirty = 1;
    return 0;
}

int canvas_resize(canvas_t *c, int width, int height) {
    if (!c || width <= 0 || height <= 0) return -1;
    if (c->width == width && c->height == height && c->pixels) {
        canvas_clip_reset(c);
        return 0;
    }
    size_t bytes = (size_t)width * (size_t)height * 4u;
    uint8_t *buf = (uint8_t *)calloc(1, bytes);
    if (!buf) return -1;
    free(c->pixels);
    c->pixels = buf;
    c->width = width;
    c->height = height;
    canvas_clip_reset(c);
    c->dirty = 1;
    return 0;
}

void canvas_destroy(canvas_t *c) {
    if (!c) return;
    free(c->pixels);
    memset(c, 0, sizeof(*c));
}

void canvas_clip_reset(canvas_t *c) {
    if (!c) return;
    c->clip_depth = 1;
    c->clip_stack[0].x = 0;
    c->clip_stack[0].y = 0;
    c->clip_stack[0].w = c->width;
    c->clip_stack[0].h = c->height;
}

canvas_rect_t canvas_clip_current(const canvas_t *c) {
    canvas_rect_t empty = {0, 0, 0, 0};
    if (!c || c->clip_depth <= 0) return empty;
    return c->clip_stack[c->clip_depth - 1];
}

void canvas_clip_push(canvas_t *c, int x, int y, int w, int h) {
    if (!c || c->clip_depth <= 0 || c->clip_depth >= CANVAS_CLIP_STACK_MAX) return;
    canvas_rect_t cur = c->clip_stack[c->clip_depth - 1];
    int x0 = x > cur.x ? x : cur.x;
    int y0 = y > cur.y ? y : cur.y;
    int x1_new = x + (w > 0 ? w : 0);
    int y1_new = y + (h > 0 ? h : 0);
    int x1_cur = cur.x + cur.w;
    int y1_cur = cur.y + cur.h;
    int x1 = x1_new < x1_cur ? x1_new : x1_cur;
    int y1 = y1_new < y1_cur ? y1_new : y1_cur;

    canvas_rect_t next;
    next.x = x0;
    next.y = y0;
    next.w = x1 > x0 ? (x1 - x0) : 0;
    next.h = y1 > y0 ? (y1 - y0) : 0;
    c->clip_stack[c->clip_depth++] = next;
}

void canvas_clip_pop(canvas_t *c) {
    if (!c || c->clip_depth <= 1) return;
    c->clip_depth--;
}

void canvas_clear(canvas_t *c, uint32_t color) {
    if (!c || !c->pixels) return;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    size_t count = (size_t)c->width * (size_t)c->height;
    uint8_t *p = c->pixels;
    for (size_t i = 0; i < count; i++) {
        p[0] = r;
        p[1] = g;
        p[2] = b;
        p[3] = 255;
        p += 4;
    }
    c->dirty = 1;
}

void canvas_clear_rgba(canvas_t *c, uint32_t color) {
    if (!c || !c->pixels) return;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    size_t count = (size_t)c->width * (size_t)c->height;
    uint8_t *p = c->pixels;
    for (size_t i = 0; i < count; i++) {
        p[0] = r;
        p[1] = g;
        p[2] = b;
        p[3] = a;
        p += 4;
    }
    c->dirty = 1;
}

void canvas_put_pixel(canvas_t *c, int x, int y, uint32_t color) {
    if (!c || !c->pixels) return;
    canvas_rect_t clip = canvas_clip_current(c);
    if (x < clip.x || x >= clip.x + clip.w || y < clip.y || y >= clip.y + clip.h) return;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    uint8_t *dst = c->pixels + ((size_t)y * (size_t)c->width + (size_t)x) * 4u;
    blend_pixel_ptr(dst, r, g, b, a);
    c->dirty = 1;
}

void canvas_put_pixel_raw(canvas_t *c, int x, int y, uint32_t color) {
    if (!c || !c->pixels || x < 0 || x >= c->width || y < 0 || y >= c->height) return;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    uint8_t *dst = c->pixels + ((size_t)y * (size_t)c->width + (size_t)x) * 4u;
    dst[0] = r;
    dst[1] = g;
    dst[2] = b;
    dst[3] = a;
    c->dirty = 1;
}

uint32_t canvas_get_pixel(const canvas_t *c, int x, int y) {
    if (!c || !c->pixels || x < 0 || x >= c->width || y < 0 || y >= c->height) return 0;
    const uint8_t *p = c->pixels + ((size_t)y * (size_t)c->width + (size_t)x) * 4u;
    return CANVAS_COLOR(p[0], p[1], p[2], p[3]);
}

static void fill_span(canvas_t *c, int y, int x0, int x1, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    canvas_rect_t clip = canvas_clip_current(c);
    if (y < clip.y || y >= clip.y + clip.h) return;
    if (x0 < clip.x) x0 = clip.x;
    if (x1 > clip.x + clip.w) x1 = clip.x + clip.w;
    if (x0 >= x1) return;

    uint8_t *dst = c->pixels + ((size_t)y * (size_t)c->width + (size_t)x0) * 4u;
    int len = x1 - x0;
    if (a == 255) {
        for (int i = 0; i < len; i++) {
            dst[0] = r;
            dst[1] = g;
            dst[2] = b;
            dst[3] = 255;
            dst += 4;
        }
    } else if (a > 0) {
        for (int i = 0; i < len; i++) {
            blend_pixel_ptr(dst, r, g, b, a);
            dst += 4;
        }
    }
}

void canvas_fill_rect(canvas_t *c, int x, int y, int w, int h, uint32_t color) {
    if (!c || !c->pixels || w <= 0 || h <= 0) return;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;

    canvas_rect_t clip = canvas_clip_current(c);
    int x0 = x > clip.x ? x : clip.x;
    int y0 = y > clip.y ? y : clip.y;
    int x1 = (x + w) < (clip.x + clip.w) ? (x + w) : (clip.x + clip.w);
    int y1 = (y + h) < (clip.y + clip.h) ? (y + h) : (clip.y + clip.h);
    if (x0 >= x1 || y0 >= y1) return;

    for (int row = y0; row < y1; row++) {
        fill_span(c, row, x0, x1, r, g, b, a);
    }
    c->dirty = 1;
}

static int integer_sqrt(int n) {
    if (n <= 0) return 0;
    int x = n;
    int y = (x + 1) / 2;
    while (y < x) {
        x = y;
        y = (x + n / x) / 2;
    }
    return x;
}

void canvas_fill_round_rect(canvas_t *c, int x, int y, int w, int h, int radius, uint32_t color) {
    if (!c || !c->pixels || w <= 0 || h <= 0) return;
    if (radius <= 0) {
        canvas_fill_rect(c, x, y, w, h, color);
        return;
    }
    int max_r = (w < h ? w : h) / 2;
    if (radius > max_r) radius = max_r;

    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;

    int rr = radius * radius;
    for (int dy = 0; dy < h; dy++) {
        int inset = 0;
        if (dy < radius) {
            int cy = radius - 1 - dy;
            int dx = integer_sqrt(rr - cy * cy);
            inset = radius - dx;
            if (inset < 0) inset = 0;
        } else if (dy >= h - radius) {
            int cy = dy - (h - radius);
            int dx = integer_sqrt(rr - cy * cy);
            inset = radius - dx;
            if (inset < 0) inset = 0;
        }
        fill_span(c, y + dy, x + inset, x + w - inset, r, g, b, a);
    }
    c->dirty = 1;
}

void canvas_stroke_rect(canvas_t *c, int x, int y, int w, int h, int thickness, uint32_t color) {
    if (!c || !c->pixels || w <= 0 || h <= 0 || thickness <= 0) return;
    int t = thickness;
    if (t * 2 >= w || t * 2 >= h) {
        canvas_fill_rect(c, x, y, w, h, color);
        return;
    }
    canvas_fill_rect(c, x, y, w, t, color);
    canvas_fill_rect(c, x, y + h - t, w, t, color);
    canvas_fill_rect(c, x, y + t, t, h - 2 * t, color);
    canvas_fill_rect(c, x + w - t, y + t, t, h - 2 * t, color);
}

void canvas_stroke_round_rect(canvas_t *c, int x, int y, int w, int h, int radius, int thickness, uint32_t color) {
    if (!c || !c->pixels || w <= 0 || h <= 0 || thickness <= 0) return;
    if (radius <= 0) {
        canvas_stroke_rect(c, x, y, w, h, thickness, color);
        return;
    }
    int max_r = (w < h ? w : h) / 2;
    if (radius > max_r) radius = max_r;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;

    int rr_out = radius * radius;
    int inner_r = radius - thickness;
    int rr_in = inner_r > 0 ? inner_r * inner_r : 0;

    for (int dy = 0; dy < h; dy++) {
        int out_inset = 0;
        if (dy < radius) {
            int cy = radius - 1 - dy;
            out_inset = radius - integer_sqrt(rr_out - cy * cy);
        } else if (dy >= h - radius) {
            int cy = dy - (h - radius);
            out_inset = radius - integer_sqrt(rr_out - cy * cy);
        }
        if (out_inset < 0) out_inset = 0;

        if (dy < thickness || dy >= h - thickness) {
            fill_span(c, y + dy, x + out_inset, x + w - out_inset, r, g, b, a);
        } else {
            int in_inset = thickness;
            if (inner_r > 0) {
                if (dy < radius) {
                    int cy = radius - 1 - dy;
                    int d2 = rr_in - cy * cy;
                    in_inset = thickness + (inner_r - (d2 > 0 ? integer_sqrt(d2) : 0));
                } else if (dy >= h - radius) {
                    int cy = dy - (h - radius);
                    int d2 = rr_in - cy * cy;
                    in_inset = thickness + (inner_r - (d2 > 0 ? integer_sqrt(d2) : 0));
                }
            }
            if (in_inset > w / 2) in_inset = w / 2;
            fill_span(c, y + dy, x + out_inset, x + in_inset, r, g, b, a);
            fill_span(c, y + dy, x + w - in_inset, x + w - out_inset, r, g, b, a);
        }
    }
    c->dirty = 1;
}

void canvas_draw_line(canvas_t *c, int x0, int y0, int x1, int y1, int thickness, uint32_t color) {
    if (!c || !c->pixels || thickness <= 0) return;
    int dx = abs(x1 - x0);
    int dy = abs(y1 - y0);
    int sx = x0 < x1 ? 1 : -1;
    int sy = y0 < y1 ? 1 : -1;
    int err = dx - dy;
    int half = thickness / 2;

    for (;;) {
        if (thickness <= 1) {
            canvas_put_pixel(c, x0, y0, color);
        } else {
            canvas_fill_rect(c, x0 - half, y0 - half, thickness, thickness, color);
        }
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 > -dy) {
            err -= dy;
            x0 += sx;
        }
        if (e2 < dx) {
            err += dx;
            y0 += sy;
        }
    }
}

void canvas_fill_circle(canvas_t *c, int cx, int cy, int radius, uint32_t color) {
    if (!c || !c->pixels || radius <= 0) return;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;
    int rr = radius * radius;
    for (int dy = -radius; dy <= radius; dy++) {
        int dx = integer_sqrt(rr - dy * dy);
        fill_span(c, cy + dy, cx - dx, cx + dx + 1, r, g, b, a);
    }
    c->dirty = 1;
}

void canvas_stroke_circle(canvas_t *c, int cx, int cy, int radius, int thickness, uint32_t color) {
    if (!c || !c->pixels || radius <= 0 || thickness <= 0) return;
    if (thickness >= radius) {
        canvas_fill_circle(c, cx, cy, radius, color);
        return;
    }
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;
    int inner_r = radius - thickness;
    int rr_out = radius * radius;
    int rr_in = inner_r * inner_r;
    for (int dy = -radius; dy <= radius; dy++) {
        int dx_out = integer_sqrt(rr_out - dy * dy);
        int rem_in = rr_in - dy * dy;
        if (rem_in <= 0) {
            fill_span(c, cy + dy, cx - dx_out, cx + dx_out + 1, r, g, b, a);
        } else {
            int dx_in = integer_sqrt(rem_in);
            fill_span(c, cy + dy, cx - dx_out, cx - dx_in, r, g, b, a);
            fill_span(c, cy + dy, cx + dx_in + 1, cx + dx_out + 1, r, g, b, a);
        }
    }
    c->dirty = 1;
}

void canvas_fill_trapezoid(canvas_t *c, int y_top, int h,
                           int x_tl, int x_tr, int x_bl, int x_br, uint32_t color) {
    if (!c || !c->pixels || h <= 0) return;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;
    int denom = h > 1 ? (h - 1) : 1;
    for (int dy = 0; dy < h; dy++) {
        int xl = x_tl + ((x_bl - x_tl) * dy) / denom;
        int xr = x_tr + ((x_br - x_tr) * dy) / denom;
        if (xl > xr) {
            int tmp = xl;
            xl = xr;
            xr = tmp;
        }
        fill_span(c, y_top + dy, xl, xr, r, g, b, a);
    }
    c->dirty = 1;
}

void canvas_draw_slanted_edge(canvas_t *c, int y_top, int h,
                              int x_top, int x_bot, int thickness, uint32_t color) {
    if (!c || !c->pixels || h <= 0 || thickness <= 0) return;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;
    int denom = h > 1 ? (h - 1) : 1;
    int half = thickness / 2;
    for (int dy = 0; dy < h; dy++) {
        int xc = x_top + ((x_bot - x_top) * dy) / denom;
        fill_span(c, y_top + dy, xc - half, xc - half + thickness, r, g, b, a);
    }
    c->dirty = 1;
}

void canvas_fill_vgradient(canvas_t *c, int x, int y, int w, int h, uint32_t top_color, uint32_t bot_color) {
    if (!c || !c->pixels || w <= 0 || h <= 0) return;
    uint8_t r0, g0, b0, a0, r1, g1, b1, a1;
    unpack_color(top_color, &r0, &g0, &b0, &a0);
    unpack_color(bot_color, &r1, &g1, &b1, &a1);
    int denom = h > 1 ? (h - 1) : 1;
    for (int dy = 0; dy < h; dy++) {
        uint8_t r = (uint8_t)(r0 + ((int)r1 - (int)r0) * dy / denom);
        uint8_t g = (uint8_t)(g0 + ((int)g1 - (int)g0) * dy / denom);
        uint8_t b = (uint8_t)(b0 + ((int)b1 - (int)b0) * dy / denom);
        uint8_t a = (uint8_t)(a0 + ((int)a1 - (int)a0) * dy / denom);
        fill_span(c, y + dy, x, x + w, r, g, b, a);
    }
    c->dirty = 1;
}

void canvas_measure_text(const char *text, int scale, int *out_w, int *out_h) {
    if (scale < 1) scale = 1;
    if (!text || !*text) {
        if (out_w) *out_w = 0;
        if (out_h) *out_h = FONT8X16_HEIGHT * scale;
        return;
    }
    int max_cols = 0;
    int cur_cols = 0;
    int lines = 1;
    const char *p = text;
    while (*p) {
        uint32_t cp = 0;
        (void)font8x16_next_glyph(&p, &cp);
        if (cp == '\n') {
            if (cur_cols > max_cols) max_cols = cur_cols;
            cur_cols = 0;
            lines++;
        } else if (cp != '\r') {
            cur_cols++;
        }
    }
    if (cur_cols > max_cols) max_cols = cur_cols;
    if (out_w) *out_w = max_cols * FONT8X16_WIDTH * scale;
    if (out_h) *out_h = lines * FONT8X16_HEIGHT * scale;
}

void canvas_draw_text(canvas_t *c, int x, int y, const char *text, int scale, uint32_t color) {
    if (!c || !c->pixels || !text || !*text) return;
    if (scale < 1) scale = 1;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;

    canvas_rect_t clip = canvas_clip_current(c);
    if (clip.w <= 0 || clip.h <= 0) return;

    int adv_x = FONT8X16_WIDTH * scale;
    int adv_y = FONT8X16_HEIGHT * scale;
    int pen_x = x;
    int pen_y = y;

    const char *p = text;
    while (*p) {
        uint32_t cp = 0;
        const uint8_t *glyph = font8x16_next_glyph(&p, &cp);
        if (cp == '\r') continue;
        if (cp == '\n') {
            pen_x = x;
            pen_y += adv_y;
            continue;
        }
        /* Coarse glyph reject against clip rect */
        if (pen_x + adv_x > clip.x && pen_x < clip.x + clip.w &&
            pen_y + adv_y > clip.y && pen_y < clip.y + clip.h) {
            for (int row = 0; row < FONT8X16_HEIGHT; row++) {
                uint8_t bits = glyph[row];
                if (!bits) continue;
                int py0 = pen_y + row * scale;
                for (int col = 0; col < FONT8X16_WIDTH; col++) {
                    if (bits & (uint8_t)(0x80u >> col)) {
                        int px0 = pen_x + col * scale;
                        for (int sy = 0; sy < scale; sy++) {
                            fill_span(c, py0 + sy, px0, px0 + scale, r, g, b, a);
                        }
                    }
                }
            }
        }
        pen_x += adv_x;
    }
    c->dirty = 1;
}

void canvas_draw_text_bold(canvas_t *c, int x, int y, const char *text, int scale, uint32_t color) {
    if (!c || !text || !*text) return;
    if (scale < 1) scale = 1;
    int dx = (scale + 1) / 2;
    if (dx < 1) dx = 1;
    canvas_draw_text(c, x, y, text, scale, color);
    canvas_draw_text(c, x + dx, y, text, scale, color);
}

int canvas_draw_text_wrapped(canvas_t *c, int x, int y, int max_w, int max_h,
                             const char *text, int scale, int line_gap, uint32_t color) {
    if (!c || !text || !*text || max_w <= 0) return 0;
    if (scale < 1) scale = 1;
    int char_w = FONT8X16_WIDTH * scale;
    int line_h = FONT8X16_HEIGHT * scale + line_gap;
    int max_chars = max_w / char_w;
    if (max_chars < 1) max_chars = 1;

    char line[512];
    int pen_y = y;
    const char *p = text;

    while (*p) {
        if (max_h > 0 && (pen_y - y) + FONT8X16_HEIGHT * scale > max_h) break;
        const char *scan = p;
        const char *last_space_ptr = NULL;
        int cols = 0;
        while (*scan && *scan != '\n' && cols < max_chars &&
               (size_t)(scan - p) < sizeof(line) - 5u) {
            const char *cur = scan;
            uint32_t cp = 0;
            (void)font8x16_next_glyph(&scan, &cp);
            if (cp == ' ') last_space_ptr = cur;
            cols++;
        }
        size_t emit = (size_t)(scan - p);
        const char *next_p = scan;
        if (*scan == '\n') {
            next_p = scan + 1;
        } else if (*scan != '\0' && last_space_ptr != NULL && last_space_ptr > p) {
            emit = (size_t)(last_space_ptr - p);
            next_p = last_space_ptr + 1;
        }
        if (emit >= sizeof(line)) emit = sizeof(line) - 1u;
        memcpy(line, p, emit);
        line[emit] = '\0';
        canvas_draw_text(c, x, pen_y, line, scale, color);
        pen_y += line_h;
        p = next_p;
    }
    return pen_y - y;
}

void canvas_fill_oval(canvas_t *c, int x, int y, int w, int h, uint32_t color) {
    if (!c || !c->pixels || w <= 0 || h <= 0) return;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;

    float rx = (float)w * 0.5f;
    float ry = (float)h * 0.5f;
    float cx = (float)x + rx;
    float cy = (float)y + ry;
    if (rx <= 0.0f || ry <= 0.0f) return;

    for (int py = y; py < y + h; py++) {
        float dy = ((float)py + 0.5f - cy) / ry;
        float rem = 1.0f - dy * dy;
        if (rem <= 0.0f) continue;
        float span = rx * sqrtf(rem);
        int x0 = (int)floorf(cx - span + 0.5f);
        int x1 = (int)floorf(cx + span + 0.5f);
        fill_span(c, py, x0, x1, r, g, b, a);
    }
    c->dirty = 1;
}

void canvas_stroke_oval(canvas_t *c, int x, int y, int w, int h, int thickness, uint32_t color) {
    if (!c || !c->pixels || w <= 0 || h <= 0 || thickness <= 0) return;
    if (thickness * 2 >= w || thickness * 2 >= h) {
        canvas_fill_oval(c, x, y, w, h, color);
        return;
    }
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;

    float rx_o = (float)w * 0.5f;
    float ry_o = (float)h * 0.5f;
    float rx_i = rx_o - (float)thickness;
    float ry_i = ry_o - (float)thickness;
    float cx = (float)x + rx_o;
    float cy = (float)y + ry_o;

    for (int py = y; py < y + h; py++) {
        float dy_o = ((float)py + 0.5f - cy) / ry_o;
        float rem_o = 1.0f - dy_o * dy_o;
        if (rem_o <= 0.0f) continue;
        float span_o = rx_o * sqrtf(rem_o);
        int ox0 = (int)floorf(cx - span_o + 0.5f);
        int ox1 = (int)floorf(cx + span_o + 0.5f);

        float dy_i = (ry_i > 0.0f) ? (((float)py + 0.5f - cy) / ry_i) : 2.0f;
        float rem_i = 1.0f - dy_i * dy_i;
        if (rem_i <= 0.0f || rx_i <= 0.0f) {
            fill_span(c, py, ox0, ox1, r, g, b, a);
        } else {
            float span_i = rx_i * sqrtf(rem_i);
            int ix0 = (int)floorf(cx - span_i + 0.5f);
            int ix1 = (int)floorf(cx + span_i + 0.5f);
            fill_span(c, py, ox0, ix0, r, g, b, a);
            fill_span(c, py, ix1, ox1, r, g, b, a);
        }
    }
    c->dirty = 1;
}

static int angle_in_sweep(float deg, float start_deg, float sweep_deg) {
    if (sweep_deg >= 360.0f || sweep_deg <= -360.0f) return 1;
    if (sweep_deg == 0.0f) return 0;
    float s = fmodf(start_deg, 360.0f);
    if (s < 0.0f) s += 360.0f;
    float d = fmodf(deg, 360.0f);
    if (d < 0.0f) d += 360.0f;
    if (sweep_deg > 0.0f) {
        float rel = d - s;
        if (rel < 0.0f) rel += 360.0f;
        return rel <= sweep_deg;
    } else {
        float rel = s - d;
        if (rel < 0.0f) rel += 360.0f;
        return rel <= -sweep_deg;
    }
}

void canvas_fill_arc(canvas_t *c, int x, int y, int w, int h,
                     float start_deg, float sweep_deg, int use_center, uint32_t color) {
    (void)use_center;
    if (!c || !c->pixels || w <= 0 || h <= 0 || sweep_deg == 0.0f) return;
    if (sweep_deg >= 360.0f || sweep_deg <= -360.0f) {
        canvas_fill_oval(c, x, y, w, h, color);
        return;
    }
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;

    canvas_rect_t clip = canvas_clip_current(c);
    float rx = (float)w * 0.5f;
    float ry = (float)h * 0.5f;
    float cx = (float)x + rx;
    float cy = (float)y + ry;

    int y0 = y > clip.y ? y : clip.y;
    int y1 = (y + h) < (clip.y + clip.h) ? (y + h) : (clip.y + clip.h);
    int x0 = x > clip.x ? x : clip.x;
    int x1 = (x + w) < (clip.x + clip.w) ? (x + w) : (clip.x + clip.w);

    for (int py = y0; py < y1; py++) {
        float ny = ((float)py + 0.5f - cy) / ry;
        float ny2 = ny * ny;
        if (ny2 > 1.0f) continue;
        uint8_t *row = c->pixels + ((size_t)py * (size_t)c->width) * 4u;
        for (int px = x0; px < x1; px++) {
            float nx = ((float)px + 0.5f - cx) / rx;
            if (nx * nx + ny2 > 1.0f) continue;
            float ang = atan2f(ny, nx) * (float)(180.0 / M_PI);
            if (angle_in_sweep(ang, start_deg, sweep_deg)) {
                blend_pixel_ptr(row + (size_t)px * 4u, r, g, b, a);
            }
        }
    }
    c->dirty = 1;
}

void canvas_stroke_arc(canvas_t *c, int x, int y, int w, int h,
                       float start_deg, float sweep_deg, int thickness, uint32_t color) {
    if (!c || !c->pixels || w <= 0 || h <= 0 || thickness <= 0 || sweep_deg == 0.0f) return;
    if (sweep_deg >= 360.0f || sweep_deg <= -360.0f) {
        canvas_stroke_oval(c, x, y, w, h, thickness, color);
        return;
    }
    float rx = (float)w * 0.5f;
    float ry = (float)h * 0.5f;
    float cx = (float)x + rx;
    float cy = (float)y + ry;
    int steps = (int)(fabsf(sweep_deg) / 3.0f) + 8;
    if (steps > 180) steps = 180;
    float prev_x = 0.0f, prev_y = 0.0f;
    for (int i = 0; i <= steps; i++) {
        float deg = start_deg + sweep_deg * ((float)i / (float)steps);
        float rad = deg * (float)(M_PI / 180.0);
        float px = cx + rx * cosf(rad);
        float py = cy + ry * sinf(rad);
        if (i > 0) {
            canvas_draw_line(c, (int)floorf(prev_x + 0.5f), (int)floorf(prev_y + 0.5f),
                             (int)floorf(px + 0.5f), (int)floorf(py + 0.5f),
                             thickness, color);
        }
        prev_x = px;
        prev_y = py;
    }
}

void canvas_blit(canvas_t *dst, const canvas_t *src,
                 int src_x, int src_y, int src_w, int src_h,
                 int dst_x, int dst_y, int dst_w, int dst_h,
                 uint8_t global_alpha) {
    if (!dst || !dst->pixels || !src || !src->pixels) return;
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0 || global_alpha == 0) return;

    canvas_rect_t clip = canvas_clip_current(dst);
    int dx0 = dst_x > clip.x ? dst_x : clip.x;
    int dy0 = dst_y > clip.y ? dst_y : clip.y;
    int dx1 = (dst_x + dst_w) < (clip.x + clip.w) ? (dst_x + dst_w) : (clip.x + clip.w);
    int dy1 = (dst_y + dst_h) < (clip.y + clip.h) ? (dst_y + dst_h) : (clip.y + clip.h);
    if (dx0 >= dx1 || dy0 >= dy1) return;

    /* Fast path: 1:1 unscaled copy/blend */
    if (src_w == dst_w && src_h == dst_h) {
        for (int dy = dy0; dy < dy1; dy++) {
            int sy = src_y + (dy - dst_y);
            if (sy < 0 || sy >= src->height) continue;
            const uint8_t *srow = src->pixels + ((size_t)sy * (size_t)src->width) * 4u;
            uint8_t *drow = dst->pixels + ((size_t)dy * (size_t)dst->width) * 4u;
            for (int dx = dx0; dx < dx1; dx++) {
                int sx = src_x + (dx - dst_x);
                if (sx < 0 || sx >= src->width) continue;
                const uint8_t *sp = srow + (size_t)sx * 4u;
                uint8_t sa = sp[3];
                if (sa == 0) continue;
                if (global_alpha < 255) {
                    sa = (uint8_t)(((unsigned int)sa * (unsigned int)global_alpha + 127u) / 255u);
                    if (sa == 0) continue;
                }
                blend_pixel_ptr(drow + (size_t)dx * 4u, sp[0], sp[1], sp[2], sa);
            }
        }
        dst->dirty = 1;
        return;
    }

    /* General scaled path using 16.16 fixed-point sampling */
    int64_t step_x = ((int64_t)src_w << 16) / (int64_t)dst_w;
    int64_t step_y = ((int64_t)src_h << 16) / (int64_t)dst_h;
    int64_t base_sy = ((int64_t)src_y << 16) + (int64_t)(dy0 - dst_y) * step_y;
    int64_t base_sx = ((int64_t)src_x << 16) + (int64_t)(dx0 - dst_x) * step_x;

    for (int dy = dy0; dy < dy1; dy++) {
        int sy = (int)(base_sy >> 16);
        base_sy += step_y;
        if (sy < 0) sy = 0;
        if (sy >= src->height) sy = src->height - 1;
        const uint8_t *srow = src->pixels + ((size_t)sy * (size_t)src->width) * 4u;
        uint8_t *drow = dst->pixels + ((size_t)dy * (size_t)dst->width) * 4u;
        int64_t cur_sx = base_sx;
        for (int dx = dx0; dx < dx1; dx++) {
            int sx = (int)(cur_sx >> 16);
            cur_sx += step_x;
            if (sx < 0) sx = 0;
            if (sx >= src->width) sx = src->width - 1;
            const uint8_t *sp = srow + (size_t)sx * 4u;
            uint8_t sa = sp[3];
            if (sa == 0) continue;
            if (global_alpha < 255) {
                sa = (uint8_t)(((unsigned int)sa * (unsigned int)global_alpha + 127u) / 255u);
                if (sa == 0) continue;
            }
            blend_pixel_ptr(drow + (size_t)dx * 4u, sp[0], sp[1], sp[2], sa);
        }
    }
    dst->dirty = 1;
}

float canvas_measure_text_px(const char *utf8, size_t byte_len, float text_size_px, int bold) {
    if (!utf8 || byte_len == 0) return 0.0f;
    if (text_size_px < 4.0f) text_size_px = 4.0f;
    float glyph_adv = text_size_px * 0.5f;
    if (bold) glyph_adv *= 1.04f;
    const char *p = utf8;
    const char *end = utf8 + byte_len;
    int cols = 0;
    while (p < end && *p) {
        uint32_t cp = 0;
        (void)font8x16_next_glyph(&p, &cp);
        if (cp == '\r' || cp == '\n') continue;
        cols++;
    }
    return (float)cols * glyph_adv;
}

void canvas_draw_text_px(canvas_t *c, float x, float top_y,
                         const char *utf8, size_t byte_len,
                         float text_size_px, uint32_t color, int bold) {
    if (!c || !c->pixels || !utf8 || byte_len == 0) return;
    if (text_size_px < 4.0f) text_size_px = 4.0f;
    uint8_t r, g, b, a;
    unpack_color(color, &r, &g, &b, &a);
    if (a == 0) return;

    canvas_rect_t clip = canvas_clip_current(c);
    if (clip.w <= 0 || clip.h <= 0) return;

    float glyph_h = text_size_px;
    float glyph_w = text_size_px * 0.5f;
    float adv_x = bold ? (glyph_w * 1.04f) : glyph_w;
    int gw_i = (int)ceilf(glyph_w);
    int gh_i = (int)ceilf(glyph_h);
    if (gw_i < 1) gw_i = 1;
    if (gh_i < 1) gh_i = 1;
    int bold_dx = bold ? (int)floorf(glyph_w * 0.12f + 0.5f) : 0;
    if (bold && bold_dx < 1) bold_dx = 1;

    float pen_x = x;
    const char *p = utf8;
    const char *end = utf8 + byte_len;
    while (p < end && *p) {
        uint32_t cp = 0;
        const uint8_t *glyph = font8x16_next_glyph(&p, &cp);
        if (cp == '\r' || cp == '\n') continue;

        int gx0 = (int)floorf(pen_x + 0.5f);
        int gy0 = (int)floorf(top_y + 0.5f);
        if (gx0 + gw_i + bold_dx > clip.x && gx0 < clip.x + clip.w &&
            gy0 + gh_i > clip.y && gy0 < clip.y + clip.h) {
            int dy0 = gy0 < clip.y ? (clip.y - gy0) : 0;
            int dy1 = (gy0 + gh_i) > (clip.y + clip.h) ? (clip.y + clip.h - gy0) : gh_i;
            int dx0 = gx0 < clip.x ? (clip.x - gx0) : 0;
            int dx1 = (gx0 + gw_i) > (clip.x + clip.w) ? (clip.x + clip.w - gx0) : gw_i;

            for (int dy = dy0; dy < dy1; dy++) {
                int src_row = (dy * FONT8X16_HEIGHT) / gh_i;
                if (src_row >= FONT8X16_HEIGHT) src_row = FONT8X16_HEIGHT - 1;
                uint8_t bits = glyph[src_row];
                if (!bits) continue;
                uint8_t *row_ptr = c->pixels + ((size_t)(gy0 + dy) * (size_t)c->width) * 4u;
                for (int dx = dx0; dx < dx1; dx++) {
                    int src_col = (dx * FONT8X16_WIDTH) / gw_i;
                    if (src_col >= FONT8X16_WIDTH) src_col = FONT8X16_WIDTH - 1;
                    if (bits & (uint8_t)(0x80u >> src_col)) {
                        int px = gx0 + dx;
                        blend_pixel_ptr(row_ptr + (size_t)px * 4u, r, g, b, a);
                        if (bold_dx > 0 && px + bold_dx < clip.x + clip.w) {
                            blend_pixel_ptr(row_ptr + (size_t)(px + bold_dx) * 4u, r, g, b, a);
                        }
                    }
                }
            }
        }
        pen_x += adv_x;
    }
    c->dirty = 1;
}

/* =========================================================================
 * Image Decoders: PNG (zlib, all color types + Adam7), Baseline JPEG, BMP
 * ========================================================================= */

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

static uint16_t read_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint16_t read_le16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint8_t png_paeth(uint8_t a, uint8_t b, uint8_t c) {
    int p = (int)a + (int)b - (int)c;
    int pa = abs(p - (int)a);
    int pb = abs(p - (int)b);
    int pc = abs(p - (int)c);
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static int png_unfilter_pass(uint8_t *raw, size_t pass_w, size_t pass_h,
                             size_t bpp, size_t row_bytes) {
    uint8_t *prev = NULL;
    for (size_t y = 0; y < pass_h; y++) {
        uint8_t *line = raw + y * (1u + row_bytes);
        uint8_t ftype = line[0];
        uint8_t *cur = line + 1;
        if (ftype == 0) {
            /* None */
        } else if (ftype == 1) {
            for (size_t i = bpp; i < row_bytes; i++) {
                cur[i] = (uint8_t)(cur[i] + cur[i - bpp]);
            }
        } else if (ftype == 2) {
            if (prev) {
                for (size_t i = 0; i < row_bytes; i++) {
                    cur[i] = (uint8_t)(cur[i] + prev[i]);
                }
            }
        } else if (ftype == 3) {
            for (size_t i = 0; i < row_bytes; i++) {
                uint8_t left = (i >= bpp) ? cur[i - bpp] : 0;
                uint8_t up = prev ? prev[i] : 0;
                cur[i] = (uint8_t)(cur[i] + (uint8_t)(((unsigned int)left + (unsigned int)up) >> 1));
            }
        } else if (ftype == 4) {
            for (size_t i = 0; i < row_bytes; i++) {
                uint8_t left = (i >= bpp) ? cur[i - bpp] : 0;
                uint8_t up = prev ? prev[i] : 0;
                uint8_t ul = (prev && i >= bpp) ? prev[i - bpp] : 0;
                cur[i] = (uint8_t)(cur[i] + png_paeth(left, up, ul));
            }
        } else {
            return -1;
        }
        prev = cur;
        (void)pass_w;
    }
    return 0;
}

static uint32_t png_sample_bits(const uint8_t *row, size_t x, int bit_depth) {
    if (bit_depth == 8) return row[x];
    if (bit_depth == 16) return ((uint32_t)row[x * 2u] << 8) | row[x * 2u + 1u];
    int ppb = 8 / bit_depth;
    uint8_t byte = row[x / (size_t)ppb];
    int shift = (ppb - 1 - (int)(x % (size_t)ppb)) * bit_depth;
    return (uint32_t)((byte >> shift) & ((1u << bit_depth) - 1u));
}

static uint8_t png_scale_to_8(uint32_t val, int bit_depth) {
    if (bit_depth == 8) return (uint8_t)val;
    if (bit_depth == 16) return (uint8_t)(val >> 8);
    if (bit_depth == 4) return (uint8_t)(val * 17u);
    if (bit_depth == 2) return (uint8_t)(val * 85u);
    return val ? 255u : 0u;
}

static void png_emit_row(uint8_t *dst_pixels, int img_w, int y_out, int x0, int x_step,
                         const uint8_t *row, size_t pass_w, int bit_depth, int color_type,
                         const uint8_t *plte, size_t plte_entries,
                         const uint8_t *trns, size_t trns_len) {
    for (size_t px = 0; px < pass_w; px++) {
        int x_out = x0 + (int)px * x_step;
        uint8_t *dp = dst_pixels + ((size_t)y_out * (size_t)img_w + (size_t)x_out) * 4u;
        uint8_t r = 0, g = 0, b = 0, a = 255;

        if (color_type == 0) {
            uint32_t v = png_sample_bits(row, px, bit_depth);
            uint8_t gray = png_scale_to_8(v, bit_depth);
            r = g = b = gray;
            if (trns && trns_len >= 2u) {
                uint32_t key = read_be16(trns);
                if (v == key) a = 0;
            }
        } else if (color_type == 2) {
            if (bit_depth == 8) {
                r = row[px * 3u + 0];
                g = row[px * 3u + 1];
                b = row[px * 3u + 2];
                if (trns && trns_len >= 6u &&
                    r == trns[1] && g == trns[3] && b == trns[5]) {
                    a = 0;
                }
            } else {
                uint16_t r16 = read_be16(row + px * 6u + 0);
                uint16_t g16 = read_be16(row + px * 6u + 2);
                uint16_t b16 = read_be16(row + px * 6u + 4);
                r = (uint8_t)(r16 >> 8);
                g = (uint8_t)(g16 >> 8);
                b = (uint8_t)(b16 >> 8);
                if (trns && trns_len >= 6u &&
                    r16 == read_be16(trns) && g16 == read_be16(trns + 2) &&
                    b16 == read_be16(trns + 4)) {
                    a = 0;
                }
            }
        } else if (color_type == 3) {
            uint32_t idx = png_sample_bits(row, px, bit_depth);
            if (plte && idx < plte_entries) {
                r = plte[idx * 3u + 0];
                g = plte[idx * 3u + 1];
                b = plte[idx * 3u + 2];
            }
            if (trns && idx < trns_len) {
                a = trns[idx];
            }
        } else if (color_type == 4) {
            if (bit_depth == 8) {
                r = g = b = row[px * 2u + 0];
                a = row[px * 2u + 1];
            } else {
                r = g = b = row[px * 4u + 0];
                a = row[px * 4u + 2];
            }
        } else if (color_type == 6) {
            if (bit_depth == 8) {
                r = row[px * 4u + 0];
                g = row[px * 4u + 1];
                b = row[px * 4u + 2];
                a = row[px * 4u + 3];
            } else {
                r = row[px * 8u + 0];
                g = row[px * 8u + 2];
                b = row[px * 8u + 4];
                a = row[px * 8u + 6];
            }
        }
        dp[0] = r;
        dp[1] = g;
        dp[2] = b;
        dp[3] = a;
    }
}

int canvas_decode_png(const uint8_t *data, size_t len, canvas_t *out) {
#ifndef HAVE_ZLIB
    (void)data; (void)len; (void)out;
    return -1;
#else
    if (!data || !out || len < 33u) return -1;
    static const uint8_t k_sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (memcmp(data, k_sig, 8) != 0) return -1;

    uint32_t w = 0, h = 0;
    int bit_depth = 0, color_type = 0, interlace = 0;
    int got_ihdr = 0;
    const uint8_t *plte = NULL;
    size_t plte_entries = 0;
    const uint8_t *trns = NULL;
    size_t trns_len = 0;

    uint8_t *idat = NULL;
    size_t idat_len = 0, idat_cap = 0;

    size_t pos = 8u;
    while (pos + 12u <= len) {
        uint32_t clen = read_be32(data + pos);
        const uint8_t *ctype = data + pos + 4u;
        const uint8_t *cdata = data + pos + 8u;
        if (pos + 12u + (size_t)clen > len) break;

        if (memcmp(ctype, "IHDR", 4) == 0 && clen >= 13u) {
            w = read_be32(cdata + 0);
            h = read_be32(cdata + 4);
            bit_depth = cdata[8];
            color_type = cdata[9];
            interlace = cdata[12];
            got_ihdr = 1;
        } else if (memcmp(ctype, "PLTE", 4) == 0) {
            plte = cdata;
            plte_entries = clen / 3u;
        } else if (memcmp(ctype, "tRNS", 4) == 0) {
            trns = cdata;
            trns_len = clen;
        } else if (memcmp(ctype, "IDAT", 4) == 0 && clen > 0) {
            if (idat_len + clen > idat_cap) {
                size_t next_cap = idat_cap == 0 ? (clen + 4096u) : (idat_cap * 2u + clen);
                uint8_t *nb = (uint8_t *)realloc(idat, next_cap);
                if (!nb) {
                    free(idat);
                    return -1;
                }
                idat = nb;
                idat_cap = next_cap;
            }
            memcpy(idat + idat_len, cdata, clen);
            idat_len += clen;
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            break;
        }
        pos += 12u + (size_t)clen;
    }

    if (!got_ihdr || !idat || w == 0 || h == 0 || w > 8192u || h > 8192u ||
        (interlace != 0 && interlace != 1)) {
        free(idat);
        return -1;
    }

    size_t channels = 0;
    if (color_type == 0) channels = 1;
    else if (color_type == 2) channels = 3;
    else if (color_type == 3) channels = 1;
    else if (color_type == 4) channels = 2;
    else if (color_type == 6) channels = 4;
    else {
        free(idat);
        return -1;
    }
    if (bit_depth != 1 && bit_depth != 2 && bit_depth != 4 && bit_depth != 8 && bit_depth != 16) {
        free(idat);
        return -1;
    }

    size_t bits_per_pixel = channels * (size_t)bit_depth;
    size_t bpp = (bits_per_pixel + 7u) / 8u;
    if (bpp < 1u) bpp = 1u;

    static const int k_a7_x0[7] = {0, 4, 0, 2, 0, 1, 0};
    static const int k_a7_y0[7] = {0, 0, 4, 0, 2, 0, 1};
    static const int k_a7_xs[7] = {8, 8, 4, 4, 2, 2, 1};
    static const int k_a7_ys[7] = {8, 8, 8, 4, 4, 2, 2};

    size_t raw_expected = 0;
    if (interlace == 0) {
        size_t row_bytes = (w * bits_per_pixel + 7u) / 8u;
        raw_expected = (size_t)h * (1u + row_bytes);
    } else {
        for (int pass = 0; pass < 7; pass++) {
            size_t pw = ((int)w > k_a7_x0[pass]) ? (((size_t)w - (size_t)k_a7_x0[pass] + (size_t)k_a7_xs[pass] - 1u) / (size_t)k_a7_xs[pass]) : 0u;
            size_t ph = ((int)h > k_a7_y0[pass]) ? (((size_t)h - (size_t)k_a7_y0[pass] + (size_t)k_a7_ys[pass] - 1u) / (size_t)k_a7_ys[pass]) : 0u;
            if (pw > 0 && ph > 0) {
                size_t rb = (pw * bits_per_pixel + 7u) / 8u;
                raw_expected += ph * (1u + rb);
            }
        }
    }

    uint8_t *raw = (uint8_t *)malloc(raw_expected + 16u);
    if (!raw) {
        free(idat);
        return -1;
    }

    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    zs.next_in = idat;
    zs.avail_in = (uInt)idat_len;
    zs.next_out = raw;
    zs.avail_out = (uInt)(raw_expected + 16u);
    if (inflateInit(&zs) != Z_OK) {
        free(raw);
        free(idat);
        return -1;
    }
    int zrc = inflate(&zs, Z_FINISH);
    size_t inflated_len = (size_t)zs.total_out;
    inflateEnd(&zs);
    free(idat);

    if ((zrc != Z_STREAM_END && zrc != Z_OK) || inflated_len < raw_expected) {
        free(raw);
        return -1;
    }

    if (canvas_init(out, (int)w, (int)h) != 0) {
        free(raw);
        return -1;
    }

    if (interlace == 0) {
        size_t row_bytes = (w * bits_per_pixel + 7u) / 8u;
        if (png_unfilter_pass(raw, w, h, bpp, row_bytes) != 0) {
            canvas_destroy(out);
            free(raw);
            return -1;
        }
        for (size_t y = 0; y < h; y++) {
            const uint8_t *row = raw + y * (1u + row_bytes) + 1u;
            png_emit_row(out->pixels, (int)w, (int)y, 0, 1, row, w,
                         bit_depth, color_type, plte, plte_entries, trns, trns_len);
        }
    } else {
        size_t off = 0;
        for (int pass = 0; pass < 7; pass++) {
            size_t pw = ((int)w > k_a7_x0[pass]) ? (((size_t)w - (size_t)k_a7_x0[pass] + (size_t)k_a7_xs[pass] - 1u) / (size_t)k_a7_xs[pass]) : 0u;
            size_t ph = ((int)h > k_a7_y0[pass]) ? (((size_t)h - (size_t)k_a7_y0[pass] + (size_t)k_a7_ys[pass] - 1u) / (size_t)k_a7_ys[pass]) : 0u;
            if (pw == 0 || ph == 0) continue;
            size_t rb = (pw * bits_per_pixel + 7u) / 8u;
            if (png_unfilter_pass(raw + off, pw, ph, bpp, rb) != 0) {
                canvas_destroy(out);
                free(raw);
                return -1;
            }
            for (size_t py = 0; py < ph; py++) {
                int y_out = k_a7_y0[pass] + (int)py * k_a7_ys[pass];
                const uint8_t *row = raw + off + py * (1u + rb) + 1u;
                png_emit_row(out->pixels, (int)w, y_out, k_a7_x0[pass], k_a7_xs[pass],
                             row, pw, bit_depth, color_type, plte, plte_entries, trns, trns_len);
            }
            off += ph * (1u + rb);
        }
    }

    free(raw);
    out->dirty = 1;
    return 0;
#endif
}

/* Compact self-contained C99 Baseline DCT JPEG decoder (SOF0/SOF1, gray & YCbCr) */
typedef struct {
    int defined;
    int max_code[17];
    int val_ptr[17];
    int min_code[17];
    uint8_t huff_val[256];
} jpg_huff_t;

typedef struct {
    int id;
    int h_samp;
    int v_samp;
    int q_id;
    int dc_id;
    int ac_id;
    int dc_pred;
} jpg_comp_t;

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t pos;
    uint32_t bitbuf;
    int bitcnt;
} jpg_bits_t;

static const uint8_t k_jpg_zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

static int jpg_next_byte(jpg_bits_t *b) {
    if (b->pos >= b->len) return 0;
    uint8_t c = b->data[b->pos++];
    if (c == 0xFF) {
        while (b->pos < b->len && b->data[b->pos] == 0xFF) b->pos++;
        if (b->pos < b->len && b->data[b->pos] == 0x00) {
            b->pos++;
            return 0xFF;
        }
        /* Reached marker; rewind two bytes so restart handler can see it */
        if (b->pos >= 2u) b->pos -= 2u;
        return 0;
    }
    return (int)c;
}

static int jpg_get_bits(jpg_bits_t *b, int n) {
    while (b->bitcnt < n) {
        int nb = jpg_next_byte(b);
        b->bitbuf = (b->bitbuf << 8) | (uint32_t)nb;
        b->bitcnt += 8;
    }
    b->bitcnt -= n;
    return (int)((b->bitbuf >> b->bitcnt) & ((1u << n) - 1u));
}

static int jpg_decode_huff(jpg_bits_t *b, const jpg_huff_t *h) {
    int code = 0;
    for (int len = 1; len <= 16; len++) {
        code = (code << 1) | jpg_get_bits(b, 1);
        if (code <= h->max_code[len]) {
            int idx = h->val_ptr[len] + (code - h->min_code[len]);
            if (idx >= 0 && idx < 256) return (int)h->huff_val[idx];
            return -1;
        }
    }
    return -1;
}

static int jpg_extend(int v, int t) {
    if (t <= 0) return 0;
    int vt = 1 << (t - 1);
    if (v < vt) return v - (1 << t) + 1;
    return v;
}

static void jpg_idct_8x8(const int coeff[64], uint8_t out[64]) {
    static int cos_init = 0;
    static float cos_tbl[8][8];
    if (!cos_init) {
        for (int u = 0; u < 8; u++) {
            float cu = (u == 0) ? 0.35355339f : 0.5f;
            for (int x = 0; x < 8; x++) {
                cos_tbl[u][x] = cu * cosf((float)((2 * x + 1) * u) * (float)M_PI / 16.0f);
            }
        }
        cos_init = 1;
    }
    float tmp[64];
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            float sum = 0.0f;
            for (int u = 0; u < 8; u++) {
                int c = coeff[y * 8 + u];
                if (c != 0) sum += (float)c * cos_tbl[u][x];
            }
            tmp[y * 8 + x] = sum;
        }
    }
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            float sum = 0.0f;
            for (int v = 0; v < 8; v++) {
                sum += tmp[v * 8 + x] * cos_tbl[v][y];
            }
            int iv = (int)floorf(sum + 128.5f);
            if (iv < 0) iv = 0;
            if (iv > 255) iv = 255;
            out[y * 8 + x] = (uint8_t)iv;
        }
    }
}

static int jpg_decode_block(jpg_bits_t *b, const jpg_huff_t *dc_h, const jpg_huff_t *ac_h,
                            const uint16_t qtbl[64], int *dc_pred, uint8_t out[64]) {
    int coeff[64];
    memset(coeff, 0, sizeof(coeff));

    int t = jpg_decode_huff(b, dc_h);
    if (t < 0 || t > 15) return -1;
    int diff = (t > 0) ? jpg_extend(jpg_get_bits(b, t), t) : 0;
    *dc_pred += diff;
    coeff[0] = (*dc_pred) * (int)qtbl[0];

    int k = 1;
    while (k < 64) {
        int rs = jpg_decode_huff(b, ac_h);
        if (rs < 0) return -1;
        if (rs == 0) break; /* EOB */
        int run = (rs >> 4) & 0x0F;
        int sz = rs & 0x0F;
        if (rs == 0xF0) {
            k += 16;
            continue;
        }
        k += run;
        if (k >= 64) break;
        int val = jpg_extend(jpg_get_bits(b, sz), sz);
        coeff[k_jpg_zigzag[k]] = val * (int)qtbl[k_jpg_zigzag[k]];
        k++;
    }
    jpg_idct_8x8(coeff, out);
    return 0;
}

int canvas_decode_jpeg(const uint8_t *data, size_t len, canvas_t *out) {
    if (!data || !out || len < 4u || data[0] != 0xFF || data[1] != 0xD8) return -1;

    uint16_t qtables[4][64];
    int qdef[4] = {0, 0, 0, 0};
    jpg_huff_t dc_huff[4], ac_huff[4];
    memset(qtables, 0, sizeof(qtables));
    memset(dc_huff, 0, sizeof(dc_huff));
    memset(ac_huff, 0, sizeof(ac_huff));

    int img_w = 0, img_h = 0, ncomp = 0;
    jpg_comp_t comps[3];
    memset(comps, 0, sizeof(comps));
    int restart_interval = 0;
    size_t sos_data_pos = 0;
    int got_sof = 0, got_sos = 0;

    size_t pos = 2u;
    while (pos + 2u <= len) {
        if (data[pos] != 0xFF) {
            pos++;
            continue;
        }
        while (pos < len && data[pos] == 0xFF) pos++;
        if (pos >= len) break;
        uint8_t marker = data[pos++];
        if (marker == 0xD9) break;
        if (marker == 0x00 || (marker >= 0xD0 && marker <= 0xD8)) continue;
        if (pos + 2u > len) break;
        uint16_t mlen = read_be16(data + pos);
        if (mlen < 2u || pos + mlen > len) break;
        const uint8_t *seg = data + pos + 2u;
        size_t seglen = (size_t)mlen - 2u;

        if (marker == 0xDB) { /* DQT */
            size_t p = 0;
            while (p < seglen) {
                uint8_t pq_tq = seg[p++];
                int pq = (pq_tq >> 4) & 0x0F;
                int tq = pq_tq & 0x0F;
                if (tq > 3) return -1;
                size_t need = (pq == 0) ? 64u : 128u;
                if (p + need > seglen) return -1;
                for (int i = 0; i < 64; i++) {
                    if (pq == 0) {
                        qtables[tq][k_jpg_zigzag[i]] = seg[p + (size_t)i];
                    } else {
                        qtables[tq][k_jpg_zigzag[i]] = read_be16(seg + p + (size_t)i * 2u);
                    }
                }
                qdef[tq] = 1;
                p += need;
            }
        } else if (marker == 0xC4) { /* DHT */
            size_t p = 0;
            while (p + 17u <= seglen) {
                uint8_t tc_th = seg[p++];
                int tc = (tc_th >> 4) & 0x0F;
                int th = tc_th & 0x0F;
                if (tc > 1 || th > 3) return -1;
                jpg_huff_t *ht = (tc == 0) ? &dc_huff[th] : &ac_huff[th];
                uint8_t counts[16];
                size_t total = 0;
                for (int i = 0; i < 16; i++) {
                    counts[i] = seg[p++];
                    total += counts[i];
                }
                if (total > 256u || p + total > seglen) return -1;
                memcpy(ht->huff_val, seg + p, total);
                p += total;
                int code = 0;
                int idx = 0;
                for (int bits = 1; bits <= 16; bits++) {
                    if (counts[bits - 1] == 0) {
                        ht->max_code[bits] = -1;
                        ht->min_code[bits] = 0;
                        ht->val_ptr[bits] = 0;
                    } else {
                        ht->val_ptr[bits] = idx;
                        ht->min_code[bits] = code;
                        code += counts[bits - 1];
                        ht->max_code[bits] = code - 1;
                        idx += counts[bits - 1];
                    }
                    code <<= 1;
                }
                ht->defined = 1;
            }
        } else if (marker == 0xDD && seglen >= 2u) { /* DRI */
            restart_interval = (int)read_be16(seg);
        } else if ((marker == 0xC0 || marker == 0xC1) && seglen >= 6u) { /* SOF0 / SOF1 */
            int prec = seg[0];
            img_h = (int)read_be16(seg + 1);
            img_w = (int)read_be16(seg + 3);
            ncomp = seg[5];
            if (prec != 8 || (ncomp != 1 && ncomp != 3) ||
                img_w <= 0 || img_h <= 0 || img_w > 8192 || img_h > 8192 ||
                seglen < (size_t)(6 + ncomp * 3)) {
                return -1;
            }
            for (int i = 0; i < ncomp; i++) {
                comps[i].id = seg[6 + i * 3];
                comps[i].h_samp = (seg[7 + i * 3] >> 4) & 0x0F;
                comps[i].v_samp = seg[7 + i * 3] & 0x0F;
                comps[i].q_id = seg[8 + i * 3];
                if (comps[i].h_samp < 1 || comps[i].h_samp > 4 ||
                    comps[i].v_samp < 1 || comps[i].v_samp > 4 ||
                    comps[i].q_id > 3) {
                    return -1;
                }
            }
            got_sof = 1;
        } else if (marker == 0xDA && seglen >= 4u) { /* SOS */
            int ns = seg[0];
            if (!got_sof || ns != ncomp || seglen < (size_t)(1 + ns * 2 + 3)) return -1;
            for (int i = 0; i < ns; i++) {
                int cid = seg[1 + i * 2];
                int td = (seg[2 + i * 2] >> 4) & 0x0F;
                int ta = seg[2 + i * 2] & 0x0F;
                if (td > 3 || ta > 3) return -1;
                for (int j = 0; j < ncomp; j++) {
                    if (comps[j].id == cid) {
                        comps[j].dc_id = td;
                        comps[j].ac_id = ta;
                    }
                }
            }
            sos_data_pos = pos + mlen;
            got_sos = 1;
            break;
        }
        pos += mlen;
    }

    if (!got_sof || !got_sos) return -1;
    for (int i = 0; i < ncomp; i++) {
        if (!qdef[comps[i].q_id] || !dc_huff[comps[i].dc_id].defined ||
            !ac_huff[comps[i].ac_id].defined) {
            return -1;
        }
    }

    int max_h = 1, max_v = 1;
    for (int i = 0; i < ncomp; i++) {
        if (comps[i].h_samp > max_h) max_h = comps[i].h_samp;
        if (comps[i].v_samp > max_v) max_v = comps[i].v_samp;
    }
    int mcu_w = max_h * 8;
    int mcu_h = max_v * 8;
    int mcus_x = (img_w + mcu_w - 1) / mcu_w;
    int mcus_y = (img_h + mcu_h - 1) / mcu_h;

    if (canvas_init(out, img_w, img_h) != 0) return -1;

    jpg_bits_t bits;
    memset(&bits, 0, sizeof(bits));
    bits.data = data;
    bits.len = len;
    bits.pos = sos_data_pos;

    uint8_t cbuf[3][32 * 32]; /* max 4x4 blocks * 8x8 = 32x32 per component in one MCU */
    int mcu_count = 0;

    for (int my = 0; my < mcus_y; my++) {
        for (int mx = 0; mx < mcus_x; mx++) {
            if (restart_interval > 0 && mcu_count > 0 && (mcu_count % restart_interval) == 0) {
                bits.bitcnt = 0;
                bits.bitbuf = 0;
                /* Advance past RSTn marker if present */
                if (bits.pos + 2u <= bits.len && bits.data[bits.pos] == 0xFF &&
                    bits.data[bits.pos + 1u] >= 0xD0 && bits.data[bits.pos + 1u] <= 0xD7) {
                    bits.pos += 2u;
                }
                for (int c = 0; c < ncomp; c++) comps[c].dc_pred = 0;
            }

            for (int c = 0; c < ncomp; c++) {
                int cw = comps[c].h_samp * 8;
                for (int bv = 0; bv < comps[c].v_samp; bv++) {
                    for (int bh = 0; bh < comps[c].h_samp; bh++) {
                        uint8_t blk[64];
                        if (jpg_decode_block(&bits, &dc_huff[comps[c].dc_id],
                                             &ac_huff[comps[c].ac_id],
                                             qtables[comps[c].q_id],
                                             &comps[c].dc_pred, blk) != 0) {
                            canvas_destroy(out);
                            return -1;
                        }
                        for (int by = 0; by < 8; by++) {
                            memcpy(cbuf[c] + (size_t)(bv * 8 + by) * (size_t)cw + (size_t)(bh * 8),
                                   blk + by * 8, 8);
                        }
                    }
                }
            }

            int base_x = mx * mcu_w;
            int base_y = my * mcu_h;
            for (int py = 0; py < mcu_h; py++) {
                int iy = base_y + py;
                if (iy >= img_h) break;
                uint8_t *dst_row = out->pixels + ((size_t)iy * (size_t)img_w) * 4u;
                for (int px = 0; px < mcu_w; px++) {
                    int ix = base_x + px;
                    if (ix >= img_w) break;
                    uint8_t *dp = dst_row + (size_t)ix * 4u;
                    if (ncomp == 1) {
                        uint8_t yv = cbuf[0][py * mcu_w + px];
                        dp[0] = yv;
                        dp[1] = yv;
                        dp[2] = yv;
                        dp[3] = 255;
                    } else {
                        int yx = (px * comps[0].h_samp) / max_h;
                        int yy = (py * comps[0].v_samp) / max_v;
                        int bx = (px * comps[1].h_samp) / max_h;
                        int by = (py * comps[1].v_samp) / max_v;
                        int rx = (px * comps[2].h_samp) / max_h;
                        int ry = (py * comps[2].v_samp) / max_v;

                        float yv = (float)cbuf[0][yy * (comps[0].h_samp * 8) + yx];
                        float cb = (float)cbuf[1][by * (comps[1].h_samp * 8) + bx] - 128.0f;
                        float cr = (float)cbuf[2][ry * (comps[2].h_samp * 8) + rx] - 128.0f;

                        int r = (int)floorf(yv + 1.402f * cr + 0.5f);
                        int g = (int)floorf(yv - 0.344136f * cb - 0.714136f * cr + 0.5f);
                        int b = (int)floorf(yv + 1.772f * cb + 0.5f);
                        dp[0] = (uint8_t)clamp_int(r, 0, 255);
                        dp[1] = (uint8_t)clamp_int(g, 0, 255);
                        dp[2] = (uint8_t)clamp_int(b, 0, 255);
                        dp[3] = 255;
                    }
                }
            }
            mcu_count++;
        }
    }

    out->dirty = 1;
    return 0;
}

int canvas_decode_bmp(const uint8_t *data, size_t len, canvas_t *out) {
    if (!data || !out || len < 54u || data[0] != 'B' || data[1] != 'M') return -1;
    uint32_t pix_off = read_le32(data + 10);
    uint32_t hdr_sz = read_le32(data + 14);
    if (hdr_sz < 40u || pix_off >= len) return -1;
    int32_t w = (int32_t)read_le32(data + 18);
    int32_t h_raw = (int32_t)read_le32(data + 22);
    uint16_t bpp = read_le16(data + 28);
    uint32_t comp = read_le32(data + 30);
    if (comp != 0u || (bpp != 24u && bpp != 32u) || w <= 0 || h_raw == 0) return -1;
    int top_down = (h_raw < 0);
    int h = top_down ? -h_raw : h_raw;
    if (w > 8192 || h > 8192) return -1;
    size_t src_stride = (bpp == 24u) ? ((((size_t)w * 3u) + 3u) & ~3u) : ((size_t)w * 4u);
    if (pix_off + src_stride * (size_t)h > len) return -1;

    if (canvas_init(out, w, h) != 0) return -1;
    for (int y = 0; y < h; y++) {
        int sy = top_down ? y : (h - 1 - y);
        const uint8_t *sp = data + pix_off + (size_t)sy * src_stride;
        uint8_t *dp = out->pixels + (size_t)y * (size_t)w * 4u;
        for (int x = 0; x < w; x++) {
            if (bpp == 24u) {
                dp[x * 4 + 0] = sp[x * 3 + 2];
                dp[x * 4 + 1] = sp[x * 3 + 1];
                dp[x * 4 + 2] = sp[x * 3 + 0];
                dp[x * 4 + 3] = 255;
            } else {
                dp[x * 4 + 0] = sp[x * 4 + 2];
                dp[x * 4 + 1] = sp[x * 4 + 1];
                dp[x * 4 + 2] = sp[x * 4 + 0];
                dp[x * 4 + 3] = sp[x * 4 + 3];
            }
        }
    }
    out->dirty = 1;
    return 0;
}

int canvas_decode_image(const uint8_t *data, size_t len, int sample_size, canvas_t *out) {
    if (!data || !out || len < 4u) return -1;
    canvas_t full;
    memset(&full, 0, sizeof(full));
    int rc = -1;
    if (len >= 8u && data[0] == 137 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G') {
        rc = canvas_decode_png(data, len, &full);
    } else if (data[0] == 0xFF && data[1] == 0xD8) {
        rc = canvas_decode_jpeg(data, len, &full);
    } else if (data[0] == 'B' && data[1] == 'M') {
        rc = canvas_decode_bmp(data, len, &full);
    }
    if (rc != 0) return -1;

    if (sample_size <= 1) {
        *out = full;
        return 0;
    }
    int dw = full.width / sample_size;
    int dh = full.height / sample_size;
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (canvas_init(out, dw, dh) != 0) {
        canvas_destroy(&full);
        return -1;
    }
    canvas_clear_rgba(out, 0);
    canvas_blit(out, &full, 0, 0, full.width, full.height, 0, 0, dw, dh, 255);
    canvas_destroy(&full);
    return 0;
}

uint32_t canvas_checksum(const canvas_t *c) {
    if (!c || !c->pixels) return 0;
    return canvas_region_checksum(c, 0, 0, c->width, c->height);
}

uint32_t canvas_region_checksum(const canvas_t *c, int x, int y, int w, int h) {
    if (!c || !c->pixels || w <= 0 || h <= 0) return 0;
    int x0 = clamp_int(x, 0, c->width);
    int y0 = clamp_int(y, 0, c->height);
    int x1 = clamp_int(x + w, 0, c->width);
    int y1 = clamp_int(y + h, 0, c->height);
    uint32_t hash = 2166136261u;
    for (int row = y0; row < y1; row++) {
        const uint8_t *p = c->pixels + ((size_t)row * (size_t)c->width + (size_t)x0) * 4u;
        size_t bytes = (size_t)(x1 - x0) * 4u;
        for (size_t i = 0; i < bytes; i++) {
            hash ^= p[i];
            hash *= 16777619u;
        }
    }
    return hash;
}

int canvas_write_ppm(const canvas_t *c, const char *path) {
    if (!c || !c->pixels || !path) return -1;
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    fprintf(fp, "P6\n%d %d\n255\n", c->width, c->height);
    size_t count = (size_t)c->width * (size_t)c->height;
    for (size_t i = 0; i < count; i++) {
        const uint8_t *p = c->pixels + i * 4u;
        if (fwrite(p, 1, 3, fp) != 3) {
            fclose(fp);
            return -1;
        }
    }
    fclose(fp);
    return 0;
}

/* Self-contained uncompressed-zlib PNG writer (zero external library dependency) */
static uint32_t png_crc32(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

static void write_be32(uint8_t *dst, uint32_t v) {
    dst[0] = (uint8_t)((v >> 24) & 0xFFu);
    dst[1] = (uint8_t)((v >> 16) & 0xFFu);
    dst[2] = (uint8_t)((v >> 8) & 0xFFu);
    dst[3] = (uint8_t)(v & 0xFFu);
}

static int png_write_chunk(FILE *fp, const char type[4], const uint8_t *data, size_t len) {
    uint8_t hdr[8];
    write_be32(hdr, (uint32_t)len);
    memcpy(hdr + 4, type, 4);
    if (fwrite(hdr, 1, 8, fp) != 8) return -1;
    if (len > 0 && fwrite(data, 1, len, fp) != len) return -1;

    uint8_t *crc_buf = (uint8_t *)malloc(4u + len);
    if (!crc_buf) return -1;
    memcpy(crc_buf, type, 4);
    if (len > 0) memcpy(crc_buf + 4, data, len);
    uint32_t crc = png_crc32(crc_buf, 4u + len);
    free(crc_buf);

    uint8_t crc_be[4];
    write_be32(crc_be, crc);
    if (fwrite(crc_be, 1, 4, fp) != 4) return -1;
    return 0;
}

int canvas_write_png(const canvas_t *c, const char *path) {
    if (!c || !c->pixels || !path) return -1;
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;

    static const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    if (fwrite(sig, 1, 8, fp) != 8) {
        fclose(fp);
        return -1;
    }

    uint8_t ihdr[13];
    write_be32(ihdr + 0, (uint32_t)c->width);
    write_be32(ihdr + 4, (uint32_t)c->height);
    ihdr[8] = 8;  /* bit depth */
    ihdr[9] = 6;  /* RGBA */
    ihdr[10] = 0; /* deflate */
    ihdr[11] = 0; /* filter */
    ihdr[12] = 0; /* interlace */
    if (png_write_chunk(fp, "IHDR", ihdr, sizeof(ihdr)) != 0) {
        fclose(fp);
        return -1;
    }

    /* Raw scanlines: 1 filter byte (0) + RGBA row */
    size_t row_bytes = 1u + (size_t)c->width * 4u;
    size_t raw_len = row_bytes * (size_t)c->height;
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) {
        fclose(fp);
        return -1;
    }

    uint32_t s1 = 1u, s2 = 0u;
    for (int y = 0; y < c->height; y++) {
        uint8_t *dst = raw + (size_t)y * row_bytes;
        dst[0] = 0;
        memcpy(dst + 1, c->pixels + (size_t)y * (size_t)c->width * 4u, (size_t)c->width * 4u);
        for (size_t i = 0; i < row_bytes; i++) {
            s1 = (s1 + dst[i]) % 65521u;
            s2 = (s2 + s1) % 65521u;
        }
    }

    /* Wrap in valid stored (non-compressed) zlib stream */
    size_t num_blocks = (raw_len + 65534u) / 65535u;
    if (num_blocks == 0) num_blocks = 1;
    size_t zlen = 2u + num_blocks * 5u + raw_len + 4u;
    uint8_t *zbuf = (uint8_t *)malloc(zlen);
    if (!zbuf) {
        free(raw);
        fclose(fp);
        return -1;
    }

    size_t pos = 0;
    zbuf[pos++] = 0x78; /* CMF */
    zbuf[pos++] = 0x01; /* FLG (no compression, valid check bits) */
    size_t off = 0;
    while (off < raw_len) {
        size_t chunk = raw_len - off;
        if (chunk > 65535u) chunk = 65535u;
        int is_last = (off + chunk >= raw_len);
        zbuf[pos++] = is_last ? 0x01 : 0x00;
        zbuf[pos++] = (uint8_t)(chunk & 0xFFu);
        zbuf[pos++] = (uint8_t)((chunk >> 8) & 0xFFu);
        uint16_t nlen = (uint16_t)(~chunk);
        zbuf[pos++] = (uint8_t)(nlen & 0xFFu);
        zbuf[pos++] = (uint8_t)((nlen >> 8) & 0xFFu);
        memcpy(zbuf + pos, raw + off, chunk);
        pos += chunk;
        off += chunk;
    }
    write_be32(zbuf + pos, (s2 << 16) | s1);
    pos += 4;

    int rc = png_write_chunk(fp, "IDAT", zbuf, pos);
    free(zbuf);
    free(raw);
    if (rc == 0) rc = png_write_chunk(fp, "IEND", NULL, 0);
    fclose(fp);
    return rc;
}

/* =========================================================================
 * OpenGL ES 2.0 Textured Quad Presenter
 * Compatible with QNX Adreno 330, BB10 Sim Mesa 9.1.2, and Docker Mesa 22.3
 * ========================================================================= */

#ifndef BB10_HEADLESS_TEST

static const char *k_vert_src =
    "attribute vec2 a_pos;\n"
    "attribute vec2 a_uv;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "    v_uv = a_uv;\n"
    "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char *k_frag_src =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "void main() {\n"
    "    gl_FragColor = texture2D(u_tex, v_uv);\n"
    "}\n";

static GLuint compile_shader(GLenum type, const char *src, char *err, size_t err_sz) {
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        if (err && err_sz > 0) {
            glGetShaderInfoLog(sh, (GLsizei)err_sz, NULL, err);
        }
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

int gl_presenter_init(gl_presenter_t *p, int width, int height) {
    if (!p || width <= 0 || height <= 0) return -1;
    memset(p, 0, sizeof(*p));

    GLuint vs = compile_shader(GL_VERTEX_SHADER, k_vert_src, p->error, sizeof(p->error));
    if (!vs) return -1;
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, k_frag_src, p->error, sizeof(p->error));
    if (!fs) {
        glDeleteShader(vs);
        return -1;
    }

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);

    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        glGetProgramInfoLog(prog, (GLsizei)sizeof(p->error), NULL, p->error);
        glDeleteProgram(prog);
        return -1;
    }

    p->program = (uint32_t)prog;
    p->loc_pos = glGetAttribLocation(prog, "a_pos");
    p->loc_uv  = glGetAttribLocation(prog, "a_uv");
    p->loc_tex = glGetUniformLocation(prog, "u_tex");

    /* Full-screen quad: (x_ndc, y_ndc, u, v) with top-down canvas mapping */
    static const GLfloat quad[16] = {
        -1.0f, -1.0f,  0.0f, 1.0f,
         1.0f, -1.0f,  1.0f, 1.0f,
        -1.0f,  1.0f,  0.0f, 0.0f,
         1.0f,  1.0f,  1.0f, 0.0f
    };

    GLuint vbo = 0;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    p->vbo_id = (uint32_t)vbo;

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    /* NPOT-safe parameters required by GLES2 spec (Adreno 330 + Mesa 9.1.2) */
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0,
                 GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindTexture(GL_TEXTURE_2D, 0);

    p->tex_id = (uint32_t)tex;
    p->tex_width = width;
    p->tex_height = height;
    p->initialized = 1;
    return 0;
}

int gl_presenter_present(gl_presenter_t *p, const canvas_t *c) {
    if (!p || !p->initialized || !c || !c->pixels) return -1;

    glViewport(0, 0, c->width, c->height);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)p->tex_id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    if (p->tex_width != c->width || p->tex_height != c->height) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, c->width, c->height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, c->pixels);
        p->tex_width = c->width;
        p->tex_height = c->height;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, c->width, c->height,
                        GL_RGBA, GL_UNSIGNED_BYTE, c->pixels);
    }

    glUseProgram((GLuint)p->program);
    glUniform1i(p->loc_tex, 0);

    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)p->vbo_id);
    if (p->loc_pos >= 0) {
        glEnableVertexAttribArray((GLuint)p->loc_pos);
        glVertexAttribPointer((GLuint)p->loc_pos, 2, GL_FLOAT, GL_FALSE,
                              4 * (GLsizei)sizeof(GLfloat), (const void *)0);
    }
    if (p->loc_uv >= 0) {
        glEnableVertexAttribArray((GLuint)p->loc_uv);
        glVertexAttribPointer((GLuint)p->loc_uv, 2, GL_FLOAT, GL_FALSE,
                              4 * (GLsizei)sizeof(GLfloat),
                              (const void *)(2 * sizeof(GLfloat)));
    }

    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    if (p->loc_pos >= 0) glDisableVertexAttribArray((GLuint)p->loc_pos);
    if (p->loc_uv >= 0) glDisableVertexAttribArray((GLuint)p->loc_uv);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    return 0;
}

void gl_presenter_destroy(gl_presenter_t *p) {
    if (!p || !p->initialized) return;
    if (p->tex_id) {
        GLuint t = (GLuint)p->tex_id;
        glDeleteTextures(1, &t);
    }
    if (p->vbo_id) {
        GLuint v = (GLuint)p->vbo_id;
        glDeleteBuffers(1, &v);
    }
    if (p->program) {
        glDeleteProgram((GLuint)p->program);
    }
    memset(p, 0, sizeof(*p));
}

#else /* BB10_HEADLESS_TEST */

int gl_presenter_init(gl_presenter_t *p, int width, int height) {
    if (!p || width <= 0 || height <= 0) return -1;
    memset(p, 0, sizeof(*p));
    p->tex_width = width;
    p->tex_height = height;
    p->initialized = 1;
    return 0;
}

int gl_presenter_present(gl_presenter_t *p, const canvas_t *c) {
    if (!p || !p->initialized || !c || !c->pixels) return -1;
    p->tex_width = c->width;
    p->tex_height = c->height;
    return 0;
}

void gl_presenter_destroy(gl_presenter_t *p) {
    if (!p) return;
    memset(p, 0, sizeof(*p));
}

#endif /* BB10_HEADLESS_TEST */
