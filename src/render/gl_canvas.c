#include "gl_canvas.h"
#include "font_8x16.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef BB10_HEADLESS_TEST
#include <GLES2/gl2.h>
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
    unsigned int alpha = (unsigned int)a;
    unsigned int inv = 255u - alpha;
    dst[0] = (uint8_t)((r * alpha + dst[0] * inv + 127u) / 255u);
    dst[1] = (uint8_t)((g * alpha + dst[1] * inv + 127u) / 255u);
    dst[2] = (uint8_t)((b * alpha + dst[2] * inv + 127u) / 255u);
    dst[3] = 255;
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
        unsigned int alpha = (unsigned int)a;
        unsigned int inv = 255u - alpha;
        for (int i = 0; i < len; i++) {
            dst[0] = (uint8_t)((r * alpha + dst[0] * inv + 127u) / 255u);
            dst[1] = (uint8_t)((g * alpha + dst[1] * inv + 127u) / 255u);
            dst[2] = (uint8_t)((b * alpha + dst[2] * inv + 127u) / 255u);
            dst[3] = 255;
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
