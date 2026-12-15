#include "android_framework_internal.h"
#include "../render/font_8x16.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define ACANVAS_STACK_MAX 32
#define APATH_MAX_PTS     2048
#define APATH_MAX_SUBS    128

/* =========================================================================
 * Bitmap Implementation (android.graphics.Bitmap)
 * ========================================================================= */

struct android_bitmap {
    canvas_t buf;
    int config;
    int is_mutable;
    int recycled;
};

android_bitmap_t *abitmap_create(int w, int h, int config) {
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return NULL;
    android_bitmap_t *bmp = (android_bitmap_t *)calloc(1, sizeof(*bmp));
    if (!bmp) return NULL;
    if (canvas_init(&bmp->buf, w, h) != 0) {
        free(bmp);
        return NULL;
    }
    canvas_clear_rgba(&bmp->buf, 0x00000000u);
    bmp->config = config;
    bmp->is_mutable = 1;
    bmp->recycled = 0;
    return bmp;
}

android_bitmap_t *abitmap_decode_bytes(const uint8_t *data, size_t len, int sample_size) {
    if (!data || len < 4u) return NULL;
    android_bitmap_t *bmp = (android_bitmap_t *)calloc(1, sizeof(*bmp));
    if (!bmp) return NULL;
    if (canvas_decode_image(data, len, sample_size > 1 ? sample_size : 1, &bmp->buf) != 0) {
        free(bmp);
        return NULL;
    }
    bmp->config = 5; /* ARGB_8888 */
    bmp->is_mutable = 0;
    bmp->recycled = 0;
    return bmp;
}

android_bitmap_t *abitmap_copy(const android_bitmap_t *src, int is_mutable) {
    if (!src || src->recycled || !src->buf.pixels) return NULL;
    android_bitmap_t *dst = abitmap_create(src->buf.width, src->buf.height, src->config);
    if (!dst) return NULL;
    size_t bytes = (size_t)src->buf.width * (size_t)src->buf.height * 4u;
    memcpy(dst->buf.pixels, src->buf.pixels, bytes);
    dst->is_mutable = is_mutable ? 1 : 0;
    dst->buf.dirty = 1;
    return dst;
}

void abitmap_recycle(android_bitmap_t *bmp) {
    if (!bmp || bmp->recycled) return;
    canvas_destroy(&bmp->buf);
    bmp->recycled = 1;
}

void abitmap_free(android_bitmap_t *bmp) {
    if (!bmp) return;
    if (!bmp->recycled) {
        canvas_destroy(&bmp->buf);
    }
    free(bmp);
}

int abitmap_get_width(const android_bitmap_t *bmp) {
    return (bmp && !bmp->recycled) ? bmp->buf.width : 0;
}

int abitmap_get_height(const android_bitmap_t *bmp) {
    return (bmp && !bmp->recycled) ? bmp->buf.height : 0;
}

const canvas_t *abitmap_get_canvas(const android_bitmap_t *bmp) {
    if (!bmp || bmp->recycled || !bmp->buf.pixels) return NULL;
    return &bmp->buf;
}

uint32_t abitmap_get_pixel(const android_bitmap_t *bmp, int x, int y) {
    if (!bmp || bmp->recycled) return 0;
    return canvas_get_pixel(&bmp->buf, x, y);
}

void abitmap_set_pixel(android_bitmap_t *bmp, int x, int y, uint32_t argb) {
    if (!bmp || bmp->recycled) return;
    canvas_put_pixel_raw(&bmp->buf, x, y, argb);
}

void abitmap_get_pixels(const android_bitmap_t *bmp, int32_t *dst, int offset, int stride,
                        int x, int y, int w, int h) {
    if (!bmp || bmp->recycled || !bmp->buf.pixels || !dst || w <= 0 || h <= 0) return;
    for (int row = 0; row < h; row++) {
        int sy = y + row;
        if (sy < 0 || sy >= bmp->buf.height) continue;
        int32_t *drow = dst + offset + row * stride;
        for (int col = 0; col < w; col++) {
            int sx = x + col;
            if (sx < 0 || sx >= bmp->buf.width) continue;
            drow[col] = (int32_t)canvas_get_pixel(&bmp->buf, sx, sy);
        }
    }
}

void abitmap_set_pixels(android_bitmap_t *bmp, const int32_t *src, int offset, int stride,
                        int x, int y, int w, int h) {
    if (!bmp || bmp->recycled || !bmp->buf.pixels || !src || w <= 0 || h <= 0) return;
    for (int row = 0; row < h; row++) {
        int dy = y + row;
        if (dy < 0 || dy >= bmp->buf.height) continue;
        const int32_t *srow = src + offset + row * stride;
        for (int col = 0; col < w; col++) {
            int dx = x + col;
            if (dx < 0 || dx >= bmp->buf.width) continue;
            canvas_put_pixel_raw(&bmp->buf, dx, dy, (uint32_t)srow[col]);
        }
    }
}

void abitmap_erase_color(android_bitmap_t *bmp, uint32_t argb) {
    if (!bmp || bmp->recycled) return;
    canvas_clear_rgba(&bmp->buf, argb);
}

/* =========================================================================
 * Paint Text Metrics (exact match with canvas_draw_text_px)
 * ========================================================================= */

static float paint_effective_size(const art_paint_state_t *p) {
    float sz = (p && p->text_size > 0.0f) ? p->text_size : 16.0f;
    if (sz < 4.0f) sz = 4.0f;
    return sz;
}

static int paint_is_bold(const art_paint_state_t *p) {
    return (p && (p->flags & ART_PAINT_FLAG_FAKE_BOLD)) ? 1 : 0;
}

void apaint_get_font_metrics(const art_paint_state_t *p, art_font_metrics_t *out_fm) {
    if (!out_fm) return;
    float sz = paint_effective_size(p);
    out_fm->top     = -0.95f * sz;
    out_fm->ascent  = -0.80f * sz;
    out_fm->descent =  0.20f * sz;
    out_fm->bottom  =  0.25f * sz;
    out_fm->leading =  0.0f;
}

float apaint_measure_text(const art_paint_state_t *p, const char *utf8, size_t len) {
    if (!utf8 || len == 0) return 0.0f;
    return canvas_measure_text_px(utf8, len, paint_effective_size(p), paint_is_bold(p));
}

int apaint_get_text_widths(const art_paint_state_t *p, const char *utf8, size_t len,
                           float *widths, int max_w) {
    if (!utf8 || len == 0 || max_w <= 0) return 0;
    float sz = paint_effective_size(p);
    int bold = paint_is_bold(p);
    float adv = sz * 0.5f * (bold ? 1.04f : 1.0f);

    const char *cur = utf8;
    const char *end = utf8 + len;
    int count = 0;
    while (cur < end && *cur && count < max_w) {
        uint32_t cp = 0;
        (void)font8x16_next_glyph(&cur, &cp);
        if (widths) {
            widths[count] = (cp == '\r' || cp == '\n') ? 0.0f : adv;
        }
        count++;
    }
    return count;
}

void apaint_get_text_bounds(const art_paint_state_t *p, const char *utf8, size_t len,
                            int *l, int *t, int *r, int *b) {
    art_font_metrics_t fm;
    apaint_get_font_metrics(p, &fm);
    float w = apaint_measure_text(p, utf8, len);
    if (l) *l = 0;
    if (t) *t = (int)floorf(fm.ascent);
    if (r) *r = (int)ceilf(w);
    if (b) *b = (int)ceilf(fm.descent);
}

int apaint_break_text(const art_paint_state_t *p, const char *utf8, size_t len,
                      float max_w, float *out_w) {
    if (!utf8 || len == 0 || max_w <= 0.0f) {
        if (out_w) *out_w = 0.0f;
        return 0;
    }
    float sz = paint_effective_size(p);
    int bold = paint_is_bold(p);
    float adv = sz * 0.5f * (bold ? 1.04f : 1.0f);

    const char *cur = utf8;
    const char *end = utf8 + len;
    float used = 0.0f;
    int chars = 0;
    while (cur < end && *cur) {
        uint32_t cp = 0;
        (void)font8x16_next_glyph(&cur, &cp);
        float w = (cp == '\r' || cp == '\n') ? 0.0f : adv;
        if (used + w > max_w && chars > 0) {
            break;
        }
        if (used + w > max_w && chars == 0) {
            break;
        }
        used += w;
        chars++;
    }
    if (out_w) *out_w = used;
    return chars;
}

/* =========================================================================
 * Android Canvas Context (Transform Stack, Clip Stack, Full 2D Draw Ops)
 * ========================================================================= */

typedef struct {
    /* 2D affine matrix: x' = m[0]*x + m[1]*y + m[2], y' = m[3]*x + m[4]*y + m[5] */
    float m[6];
    canvas_rect_t clip;
} acanvas_state_t;

struct android_canvas_ctx {
    canvas_t *target;
    android_bitmap_t *bound_bitmap;
    acanvas_state_t stack[ACANVAS_STACK_MAX];
    int depth; /* 1..ACANVAS_STACK_MAX */
};

static void mat_identity(float m[6]) {
    m[0] = 1.0f; m[1] = 0.0f; m[2] = 0.0f;
    m[3] = 0.0f; m[4] = 1.0f; m[5] = 0.0f;
}

static void mat_mul(float out[6], const float a[6], const float b[6]) {
    float r[6];
    r[0] = a[0] * b[0] + a[1] * b[3];
    r[1] = a[0] * b[1] + a[1] * b[4];
    r[2] = a[0] * b[2] + a[1] * b[5] + a[2];
    r[3] = a[3] * b[0] + a[4] * b[3];
    r[4] = a[3] * b[1] + a[4] * b[4];
    r[5] = a[3] * b[2] + a[4] * b[5] + a[5];
    memcpy(out, r, sizeof(r));
}

static void mat_apply(const float m[6], float x, float y, float *ox, float *oy) {
    *ox = m[0] * x + m[1] * y + m[2];
    *oy = m[3] * x + m[4] * y + m[5];
}

static int mat_is_axis_aligned(const float m[6]) {
    return (fabsf(m[1]) < 1e-4f && fabsf(m[3]) < 1e-4f && m[0] > 0.0f && m[4] > 0.0f);
}

static float mat_avg_scale(const float m[6]) {
    float sx = sqrtf(m[0] * m[0] + m[3] * m[3]);
    float sy = sqrtf(m[1] * m[1] + m[4] * m[4]);
    float s = (sx + sy) * 0.5f;
    return s > 1e-4f ? s : 1.0f;
}

static void acanvas_reset_state(android_canvas_ctx_t *ctx) {
    if (!ctx) return;
    ctx->depth = 1;
    mat_identity(ctx->stack[0].m);
    ctx->stack[0].clip.x = 0;
    ctx->stack[0].clip.y = 0;
    ctx->stack[0].clip.w = ctx->target ? ctx->target->width : 0;
    ctx->stack[0].clip.h = ctx->target ? ctx->target->height : 0;
}

static void acanvas_sync_target_clip(android_canvas_ctx_t *ctx) {
    if (!ctx || !ctx->target) return;
    canvas_rect_t clip = ctx->stack[ctx->depth - 1].clip;
    canvas_clip_reset(ctx->target);
    canvas_clip_push(ctx->target, clip.x, clip.y, clip.w, clip.h);
}

android_canvas_ctx_t *acanvas_create_for_surface(canvas_t *backing) {
    android_canvas_ctx_t *ctx = (android_canvas_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->target = backing;
    ctx->bound_bitmap = NULL;
    acanvas_reset_state(ctx);
    return ctx;
}

android_canvas_ctx_t *acanvas_create_for_bitmap(android_bitmap_t *bmp) {
    android_canvas_ctx_t *ctx = (android_canvas_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) return NULL;
    ctx->bound_bitmap = bmp;
    ctx->target = (bmp && !bmp->recycled) ? &bmp->buf : NULL;
    acanvas_reset_state(ctx);
    return ctx;
}

void acanvas_set_bitmap(android_canvas_ctx_t *ctx, android_bitmap_t *bmp) {
    if (!ctx) return;
    ctx->bound_bitmap = bmp;
    ctx->target = (bmp && !bmp->recycled) ? &bmp->buf : NULL;
    acanvas_reset_state(ctx);
}

void acanvas_rebind_surface(android_canvas_ctx_t *ctx, canvas_t *backing) {
    if (!ctx) return;
    ctx->bound_bitmap = NULL;
    ctx->target = backing;
    acanvas_reset_state(ctx);
}

void acanvas_destroy(android_canvas_ctx_t *ctx) {
    free(ctx);
}

int acanvas_get_width(const android_canvas_ctx_t *ctx) {
    if (!ctx || !ctx->target) return 0;
    return ctx->target->width;
}

int acanvas_get_height(const android_canvas_ctx_t *ctx) {
    if (!ctx || !ctx->target) return 0;
    return ctx->target->height;
}

int acanvas_save(android_canvas_ctx_t *ctx) {
    if (!ctx) return 0;
    int prev = ctx->depth;
    if (ctx->depth < ACANVAS_STACK_MAX) {
        ctx->stack[ctx->depth] = ctx->stack[ctx->depth - 1];
        ctx->depth++;
    }
    return prev;
}

void acanvas_restore(android_canvas_ctx_t *ctx) {
    if (!ctx || ctx->depth <= 1) return;
    ctx->depth--;
}

void acanvas_restore_to_count(android_canvas_ctx_t *ctx, int count) {
    if (!ctx) return;
    if (count < 1) count = 1;
    if (count < ctx->depth) {
        ctx->depth = count;
    }
}

int acanvas_get_save_count(const android_canvas_ctx_t *ctx) {
    return ctx ? ctx->depth : 0;
}

void acanvas_translate(android_canvas_ctx_t *ctx, float dx, float dy) {
    if (!ctx || ctx->depth <= 0) return;
    float t[6] = {1.0f, 0.0f, dx, 0.0f, 1.0f, dy};
    float *cur = ctx->stack[ctx->depth - 1].m;
    mat_mul(cur, cur, t);
}

void acanvas_scale(android_canvas_ctx_t *ctx, float sx, float sy, float px, float py) {
    if (!ctx || ctx->depth <= 0) return;
    if (px != 0.0f || py != 0.0f) {
        acanvas_translate(ctx, px, py);
    }
    float s[6] = {sx, 0.0f, 0.0f, 0.0f, sy, 0.0f};
    float *cur = ctx->stack[ctx->depth - 1].m;
    mat_mul(cur, cur, s);
    if (px != 0.0f || py != 0.0f) {
        acanvas_translate(ctx, -px, -py);
    }
}

void acanvas_rotate(android_canvas_ctx_t *ctx, float deg, float px, float py) {
    if (!ctx || ctx->depth <= 0) return;
    if (px != 0.0f || py != 0.0f) {
        acanvas_translate(ctx, px, py);
    }
    float rad = deg * (float)(M_PI / 180.0);
    float c = cosf(rad);
    float s = sinf(rad);
    float r[6] = {c, -s, 0.0f, s, c, 0.0f};
    float *cur = ctx->stack[ctx->depth - 1].m;
    mat_mul(cur, cur, r);
    if (px != 0.0f || py != 0.0f) {
        acanvas_translate(ctx, -px, -py);
    }
}

int acanvas_clip_rect(android_canvas_ctx_t *ctx, float l, float t, float r, float b) {
    if (!ctx || ctx->depth <= 0 || !ctx->target) return 0;
    const float *m = ctx->stack[ctx->depth - 1].m;
    float xs[4], ys[4];
    mat_apply(m, l, t, &xs[0], &ys[0]);
    mat_apply(m, r, t, &xs[1], &ys[1]);
    mat_apply(m, r, b, &xs[2], &ys[2]);
    mat_apply(m, l, b, &xs[3], &ys[3]);
    float min_x = xs[0], max_x = xs[0], min_y = ys[0], max_y = ys[0];
    for (int i = 1; i < 4; i++) {
        if (xs[i] < min_x) min_x = xs[i];
        if (xs[i] > max_x) max_x = xs[i];
        if (ys[i] < min_y) min_y = ys[i];
        if (ys[i] > max_y) max_y = ys[i];
    }

    canvas_rect_t *cur = &ctx->stack[ctx->depth - 1].clip;
    int nx0 = (int)floorf(min_x + 0.5f);
    int ny0 = (int)floorf(min_y + 0.5f);
    int nx1 = (int)floorf(max_x + 0.5f);
    int ny1 = (int)floorf(max_y + 0.5f);

    int x0 = nx0 > cur->x ? nx0 : cur->x;
    int y0 = ny0 > cur->y ? ny0 : cur->y;
    int x1 = nx1 < (cur->x + cur->w) ? nx1 : (cur->x + cur->w);
    int y1 = ny1 < (cur->y + cur->h) ? ny1 : (cur->y + cur->h);

    cur->x = x0;
    cur->y = y0;
    cur->w = x1 > x0 ? (x1 - x0) : 0;
    cur->h = y1 > y0 ? (y1 - y0) : 0;
    return (cur->w > 0 && cur->h > 0) ? 1 : 0;
}

int acanvas_get_clip_bounds(const android_canvas_ctx_t *ctx, int *l, int *t, int *r, int *b) {
    if (!ctx || ctx->depth <= 0) return 0;
    canvas_rect_t clip = ctx->stack[ctx->depth - 1].clip;
    if (l) *l = clip.x;
    if (t) *t = clip.y;
    if (r) *r = clip.x + clip.w;
    if (b) *b = clip.y + clip.h;
    return (clip.w > 0 && clip.h > 0) ? 1 : 0;
}

/* Scanline polygon filler (even-odd rule) for rotated rects & paths */
static void fill_polygon_pts(canvas_t *c, const float *px, const float *py,
                             const size_t *sub_starts, const size_t *sub_counts,
                             size_t sub_num, uint32_t color) {
    if (!c || !c->pixels || sub_num == 0) return;
    canvas_rect_t clip = canvas_clip_current(c);
    if (clip.w <= 0 || clip.h <= 0) return;

    float min_y = 1e9f, max_y = -1e9f;
    for (size_t s = 0; s < sub_num; s++) {
        size_t st = sub_starts[s];
        size_t cnt = sub_counts[s];
        if (cnt < 3) continue;
        for (size_t i = 0; i < cnt; i++) {
            float yv = py[st + i];
            if (yv < min_y) min_y = yv;
            if (yv > max_y) max_y = yv;
        }
    }
    if (min_y > max_y) return;

    int y0 = (int)floorf(min_y);
    int y1 = (int)ceilf(max_y);
    if (y0 < clip.y) y0 = clip.y;
    if (y1 > clip.y + clip.h) y1 = clip.y + clip.h;

    float nodes[256];
    for (int row = y0; row < y1; row++) {
        float sy = (float)row + 0.5f;
        int n_nodes = 0;
        for (size_t s = 0; s < sub_num; s++) {
            size_t st = sub_starts[s];
            size_t cnt = sub_counts[s];
            if (cnt < 3) continue;
            size_t j = cnt - 1;
            for (size_t i = 0; i < cnt; i++) {
                float yi = py[st + i];
                float yj = py[st + j];
                if (((yi < sy && yj >= sy) || (yj < sy && yi >= sy)) && n_nodes < 256) {
                    float xi = px[st + i];
                    float xj = px[st + j];
                    nodes[n_nodes++] = xi + (sy - yi) / (yj - yi) * (xj - xi);
                }
                j = i;
            }
        }
        /* Insertion sort intersections */
        for (int i = 1; i < n_nodes; i++) {
            float key = nodes[i];
            int k = i - 1;
            while (k >= 0 && nodes[k] > key) {
                nodes[k + 1] = nodes[k];
                k--;
            }
            nodes[k + 1] = key;
        }
        for (int i = 0; i + 1 < n_nodes; i += 2) {
            int x0 = (int)floorf(nodes[i] + 0.5f);
            int x1 = (int)floorf(nodes[i + 1] + 0.5f);
            if (x1 > x0) {
                canvas_fill_rect(c, x0, row, x1 - x0, 1, color);
            }
        }
    }
}

static art_paint_state_t default_paint_state(const art_paint_state_t *p) {
    if (p) return *p;
    art_paint_state_t d;
    d.color = 0xFF000000u;
    d.stroke_width = 1.0f;
    d.text_size = 16.0f;
    d.style = ART_PAINT_STYLE_FILL;
    d.text_align = ART_PAINT_ALIGN_LEFT;
    d.flags = ART_PAINT_FLAG_AA;
    return d;
}

static int effective_stroke_px(const android_canvas_ctx_t *ctx, const art_paint_state_t *p) {
    float sw = (p && p->stroke_width > 0.0f) ? p->stroke_width : 1.0f;
    float s = mat_avg_scale(ctx->stack[ctx->depth - 1].m);
    int t = (int)floorf(sw * s + 0.5f);
    return t < 1 ? 1 : t;
}

void acanvas_draw_color(android_canvas_ctx_t *ctx, uint32_t argb, int mode) {
    if (!ctx || !ctx->target || !ctx->target->pixels) return;
    canvas_rect_t clip = ctx->stack[ctx->depth - 1].clip;
    if (clip.w <= 0 || clip.h <= 0) return;

    if (mode == 1 /* CLEAR */ || mode == 2 /* SRC */) {
        uint32_t col = (mode == 1) ? 0x00000000u : argb;
        int x0 = clip.x < 0 ? 0 : clip.x;
        int y0 = clip.y < 0 ? 0 : clip.y;
        int x1 = (clip.x + clip.w) > ctx->target->width ? ctx->target->width : (clip.x + clip.w);
        int y1 = (clip.y + clip.h) > ctx->target->height ? ctx->target->height : (clip.y + clip.h);
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                canvas_put_pixel_raw(ctx->target, x, y, col);
            }
        }
        return;
    }

    acanvas_sync_target_clip(ctx);
    canvas_fill_rect(ctx->target, clip.x, clip.y, clip.w, clip.h, argb);
}

void acanvas_draw_rect(android_canvas_ctx_t *ctx, float l, float t, float r, float b,
                       const art_paint_state_t *paint_in) {
    if (!ctx || !ctx->target || !ctx->target->pixels) return;
    art_paint_state_t p = default_paint_state(paint_in);
    const float *m = ctx->stack[ctx->depth - 1].m;
    acanvas_sync_target_clip(ctx);

    if (mat_is_axis_aligned(m)) {
        float x0, y0, x1, y1;
        mat_apply(m, l, t, &x0, &y0);
        mat_apply(m, r, b, &x1, &y1);
        if (x0 > x1) { float tmp = x0; x0 = x1; x1 = tmp; }
        if (y0 > y1) { float tmp = y0; y0 = y1; y1 = tmp; }
        int ix = (int)floorf(x0 + 0.5f);
        int iy = (int)floorf(y0 + 0.5f);
        int iw = (int)floorf(x1 + 0.5f) - ix;
        int ih = (int)floorf(y1 + 0.5f) - iy;
        if (iw <= 0 || ih <= 0) return;

        if (p.style == ART_PAINT_STYLE_FILL || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
            canvas_fill_rect(ctx->target, ix, iy, iw, ih, p.color);
        }
        if (p.style == ART_PAINT_STYLE_STROKE || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
            canvas_stroke_rect(ctx->target, ix, iy, iw, ih, effective_stroke_px(ctx, &p), p.color);
        }
        return;
    }

    /* Rotated/skewed rect -> 4-point polygon */
    float px[4], py[4];
    mat_apply(m, l, t, &px[0], &py[0]);
    mat_apply(m, r, t, &px[1], &py[1]);
    mat_apply(m, r, b, &px[2], &py[2]);
    mat_apply(m, l, b, &px[3], &py[3]);
    if (p.style == ART_PAINT_STYLE_FILL || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        size_t st = 0, cnt = 4;
        fill_polygon_pts(ctx->target, px, py, &st, &cnt, 1, p.color);
    }
    if (p.style == ART_PAINT_STYLE_STROKE || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        int thick = effective_stroke_px(ctx, &p);
        for (int i = 0; i < 4; i++) {
            int j = (i + 1) & 3;
            canvas_draw_line(ctx->target, (int)floorf(px[i] + 0.5f), (int)floorf(py[i] + 0.5f),
                             (int)floorf(px[j] + 0.5f), (int)floorf(py[j] + 0.5f), thick, p.color);
        }
    }
}

void acanvas_draw_round_rect(android_canvas_ctx_t *ctx, float l, float t, float r, float b,
                             float rx, float ry, const art_paint_state_t *paint_in) {
    if (!ctx || !ctx->target || !ctx->target->pixels) return;
    art_paint_state_t p = default_paint_state(paint_in);
    const float *m = ctx->stack[ctx->depth - 1].m;
    acanvas_sync_target_clip(ctx);

    float x0, y0, x1, y1;
    mat_apply(m, l, t, &x0, &y0);
    mat_apply(m, r, b, &x1, &y1);
    if (x0 > x1) { float tmp = x0; x0 = x1; x1 = tmp; }
    if (y0 > y1) { float tmp = y0; y0 = y1; y1 = tmp; }
    int ix = (int)floorf(x0 + 0.5f);
    int iy = (int)floorf(y0 + 0.5f);
    int iw = (int)floorf(x1 + 0.5f) - ix;
    int ih = (int)floorf(y1 + 0.5f) - iy;
    if (iw <= 0 || ih <= 0) return;

    float avg_r = (rx + ry) * 0.5f * mat_avg_scale(m);
    int rad = (int)floorf(avg_r + 0.5f);
    if (rad < 0) rad = 0;

    if (p.style == ART_PAINT_STYLE_FILL || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        canvas_fill_round_rect(ctx->target, ix, iy, iw, ih, rad, p.color);
    }
    if (p.style == ART_PAINT_STYLE_STROKE || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        canvas_stroke_round_rect(ctx->target, ix, iy, iw, ih, rad,
                                 effective_stroke_px(ctx, &p), p.color);
    }
}

void acanvas_draw_line(android_canvas_ctx_t *ctx, float x0, float y0, float x1, float y1,
                       const art_paint_state_t *paint_in) {
    if (!ctx || !ctx->target || !ctx->target->pixels) return;
    art_paint_state_t p = default_paint_state(paint_in);
    const float *m = ctx->stack[ctx->depth - 1].m;
    acanvas_sync_target_clip(ctx);

    float tx0, ty0, tx1, ty1;
    mat_apply(m, x0, y0, &tx0, &ty0);
    mat_apply(m, x1, y1, &tx1, &ty1);
    canvas_draw_line(ctx->target,
                     (int)floorf(tx0 + 0.5f), (int)floorf(ty0 + 0.5f),
                     (int)floorf(tx1 + 0.5f), (int)floorf(ty1 + 0.5f),
                     effective_stroke_px(ctx, &p), p.color);
}

void acanvas_draw_circle(android_canvas_ctx_t *ctx, float cx, float cy, float rad,
                         const art_paint_state_t *paint_in) {
    if (!ctx || !ctx->target || !ctx->target->pixels || rad <= 0.0f) return;
    art_paint_state_t p = default_paint_state(paint_in);
    const float *m = ctx->stack[ctx->depth - 1].m;
    acanvas_sync_target_clip(ctx);

    float tcx, tcy;
    mat_apply(m, cx, cy, &tcx, &tcy);
    int icx = (int)floorf(tcx + 0.5f);
    int icy = (int)floorf(tcy + 0.5f);
    int ir = (int)floorf(rad * mat_avg_scale(m) + 0.5f);
    if (ir <= 0) return;

    if (p.style == ART_PAINT_STYLE_FILL || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        canvas_fill_circle(ctx->target, icx, icy, ir, p.color);
    }
    if (p.style == ART_PAINT_STYLE_STROKE || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        canvas_stroke_circle(ctx->target, icx, icy, ir, effective_stroke_px(ctx, &p), p.color);
    }
}

void acanvas_draw_oval(android_canvas_ctx_t *ctx, float l, float t, float r, float b,
                       const art_paint_state_t *paint_in) {
    if (!ctx || !ctx->target || !ctx->target->pixels) return;
    art_paint_state_t p = default_paint_state(paint_in);
    const float *m = ctx->stack[ctx->depth - 1].m;
    acanvas_sync_target_clip(ctx);

    float x0, y0, x1, y1;
    mat_apply(m, l, t, &x0, &y0);
    mat_apply(m, r, b, &x1, &y1);
    if (x0 > x1) { float tmp = x0; x0 = x1; x1 = tmp; }
    if (y0 > y1) { float tmp = y0; y0 = y1; y1 = tmp; }
    int ix = (int)floorf(x0 + 0.5f);
    int iy = (int)floorf(y0 + 0.5f);
    int iw = (int)floorf(x1 + 0.5f) - ix;
    int ih = (int)floorf(y1 + 0.5f) - iy;
    if (iw <= 0 || ih <= 0) return;

    if (p.style == ART_PAINT_STYLE_FILL || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        canvas_fill_oval(ctx->target, ix, iy, iw, ih, p.color);
    }
    if (p.style == ART_PAINT_STYLE_STROKE || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        canvas_stroke_oval(ctx->target, ix, iy, iw, ih, effective_stroke_px(ctx, &p), p.color);
    }
}

void acanvas_draw_arc(android_canvas_ctx_t *ctx, float l, float t, float r, float b,
                      float start_deg, float sweep_deg, int use_center,
                      const art_paint_state_t *paint_in) {
    if (!ctx || !ctx->target || !ctx->target->pixels) return;
    art_paint_state_t p = default_paint_state(paint_in);
    const float *m = ctx->stack[ctx->depth - 1].m;
    acanvas_sync_target_clip(ctx);

    float x0, y0, x1, y1;
    mat_apply(m, l, t, &x0, &y0);
    mat_apply(m, r, b, &x1, &y1);
    if (x0 > x1) { float tmp = x0; x0 = x1; x1 = tmp; }
    if (y0 > y1) { float tmp = y0; y0 = y1; y1 = tmp; }
    int ix = (int)floorf(x0 + 0.5f);
    int iy = (int)floorf(y0 + 0.5f);
    int iw = (int)floorf(x1 + 0.5f) - ix;
    int ih = (int)floorf(y1 + 0.5f) - iy;
    if (iw <= 0 || ih <= 0) return;

    if (p.style == ART_PAINT_STYLE_FILL || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        canvas_fill_arc(ctx->target, ix, iy, iw, ih, start_deg, sweep_deg, use_center, p.color);
    }
    if (p.style == ART_PAINT_STYLE_STROKE || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        canvas_stroke_arc(ctx->target, ix, iy, iw, ih, start_deg, sweep_deg,
                          effective_stroke_px(ctx, &p), p.color);
    }
}

void acanvas_draw_path(android_canvas_ctx_t *ctx, const art_path_cmd_t *cmds, size_t n,
                       const art_paint_state_t *paint_in) {
    if (!ctx || !ctx->target || !ctx->target->pixels || !cmds || n == 0) return;
    art_paint_state_t p = default_paint_state(paint_in);
    const float *m = ctx->stack[ctx->depth - 1].m;
    acanvas_sync_target_clip(ctx);

    float px[APATH_MAX_PTS], py[APATH_MAX_PTS];
    size_t pt_cnt = 0;
    size_t sub_starts[APATH_MAX_SUBS];
    size_t sub_counts[APATH_MAX_SUBS];
    int sub_closed[APATH_MAX_SUBS];
    size_t sub_num = 0;

    float cur_x = 0.0f, cur_y = 0.0f;
    float start_x = 0.0f, start_y = 0.0f;

    for (size_t i = 0; i < n; i++) {
        const art_path_cmd_t *cmd = &cmds[i];
        if (cmd->op == ART_PATH_OP_MOVE_TO) {
            if (sub_num >= APATH_MAX_SUBS || pt_cnt >= APATH_MAX_PTS) break;
            sub_starts[sub_num] = pt_cnt;
            sub_counts[sub_num] = 0;
            sub_closed[sub_num] = 0;
            sub_num++;
            cur_x = start_x = cmd->x1;
            cur_y = start_y = cmd->y1;
            mat_apply(m, cur_x, cur_y, &px[pt_cnt], &py[pt_cnt]);
            pt_cnt++;
            sub_counts[sub_num - 1]++;
        } else if (cmd->op == ART_PATH_OP_LINE_TO) {
            if (sub_num == 0) {
                if (pt_cnt >= APATH_MAX_PTS) break;
                sub_starts[0] = pt_cnt;
                sub_counts[0] = 0;
                sub_closed[0] = 0;
                sub_num = 1;
                mat_apply(m, 0.0f, 0.0f, &px[pt_cnt], &py[pt_cnt]);
                pt_cnt++;
                sub_counts[0]++;
            }
            if (pt_cnt < APATH_MAX_PTS) {
                cur_x = cmd->x1;
                cur_y = cmd->y1;
                mat_apply(m, cur_x, cur_y, &px[pt_cnt], &py[pt_cnt]);
                pt_cnt++;
                sub_counts[sub_num - 1]++;
            }
        } else if (cmd->op == ART_PATH_OP_QUAD_TO && sub_num > 0) {
            float x0 = cur_x, y0 = cur_y;
            const int segs = 12;
            for (int s = 1; s <= segs && pt_cnt < APATH_MAX_PTS; s++) {
                float t = (float)s / (float)segs;
                float u = 1.0f - t;
                float bx = u * u * x0 + 2.0f * u * t * cmd->x1 + t * t * cmd->x2;
                float by = u * u * y0 + 2.0f * u * t * cmd->y1 + t * t * cmd->y2;
                mat_apply(m, bx, by, &px[pt_cnt], &py[pt_cnt]);
                pt_cnt++;
                sub_counts[sub_num - 1]++;
            }
            cur_x = cmd->x2;
            cur_y = cmd->y2;
        } else if (cmd->op == ART_PATH_OP_CUBIC_TO && sub_num > 0) {
            float x0 = cur_x, y0 = cur_y;
            const int segs = 16;
            for (int s = 1; s <= segs && pt_cnt < APATH_MAX_PTS; s++) {
                float t = (float)s / (float)segs;
                float u = 1.0f - t;
                float bx = u * u * u * x0 + 3.0f * u * u * t * cmd->x1 +
                           3.0f * u * t * t * cmd->x2 + t * t * t * cmd->x3;
                float by = u * u * u * y0 + 3.0f * u * u * t * cmd->y1 +
                           3.0f * u * t * t * cmd->y2 + t * t * t * cmd->y3;
                mat_apply(m, bx, by, &px[pt_cnt], &py[pt_cnt]);
                pt_cnt++;
                sub_counts[sub_num - 1]++;
            }
            cur_x = cmd->x3;
            cur_y = cmd->y3;
        } else if (cmd->op == ART_PATH_OP_CLOSE && sub_num > 0) {
            sub_closed[sub_num - 1] = 1;
            cur_x = start_x;
            cur_y = start_y;
        }
    }

    if (p.style == ART_PAINT_STYLE_FILL || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        fill_polygon_pts(ctx->target, px, py, sub_starts, sub_counts, sub_num, p.color);
    }
    if (p.style == ART_PAINT_STYLE_STROKE || p.style == ART_PAINT_STYLE_FILL_AND_STROKE) {
        int thick = effective_stroke_px(ctx, &p);
        for (size_t s = 0; s < sub_num; s++) {
            size_t st = sub_starts[s];
            size_t cnt = sub_counts[s];
            if (cnt < 2) continue;
            for (size_t i = 0; i + 1 < cnt; i++) {
                canvas_draw_line(ctx->target,
                                 (int)floorf(px[st + i] + 0.5f), (int)floorf(py[st + i] + 0.5f),
                                 (int)floorf(px[st + i + 1] + 0.5f), (int)floorf(py[st + i + 1] + 0.5f),
                                 thick, p.color);
            }
            if (sub_closed[s] && cnt >= 2) {
                canvas_draw_line(ctx->target,
                                 (int)floorf(px[st + cnt - 1] + 0.5f), (int)floorf(py[st + cnt - 1] + 0.5f),
                                 (int)floorf(px[st] + 0.5f), (int)floorf(py[st] + 0.5f),
                                 thick, p.color);
            }
        }
    }
}

void acanvas_draw_text(android_canvas_ctx_t *ctx, const char *utf8, size_t len,
                       float x, float y, const art_paint_state_t *paint_in) {
    if (!ctx || !ctx->target || !ctx->target->pixels || !utf8 || len == 0) return;
    art_paint_state_t p = default_paint_state(paint_in);
    const float *m = ctx->stack[ctx->depth - 1].m;
    acanvas_sync_target_clip(ctx);

    float scale = mat_avg_scale(m);
    float eff_size = paint_effective_size(&p) * scale;
    int bold = paint_is_bold(&p);

    art_paint_state_t scaled_p = p;
    scaled_p.text_size = eff_size;
    art_font_metrics_t fm;
    apaint_get_font_metrics(&scaled_p, &fm);

    float tw = canvas_measure_text_px(utf8, len, eff_size, bold);
    float tx, ty;
    mat_apply(m, x, y, &tx, &ty);

    if (p.text_align == ART_PAINT_ALIGN_CENTER) {
        tx -= tw * 0.5f;
    } else if (p.text_align == ART_PAINT_ALIGN_RIGHT) {
        tx -= tw;
    }

    /* Android Canvas.drawText y is the text baseline; top_y = baseline + ascent */
    float top_y = ty + fm.ascent;
    canvas_draw_text_px(ctx->target, tx, top_y, utf8, len, eff_size, p.color, bold);

    int line_h = (int)floorf(eff_size * 0.07f + 0.5f);
    if (line_h < 1) line_h = 1;
    if (p.flags & ART_PAINT_FLAG_UNDERLINE) {
        int uy = (int)floorf(ty + fm.descent * 0.45f + 0.5f);
        canvas_fill_rect(ctx->target, (int)floorf(tx + 0.5f), uy,
                         (int)ceilf(tw), line_h, p.color);
    }
    if (p.flags & ART_PAINT_FLAG_STRIKE_THRU) {
        int sy = (int)floorf(ty + fm.ascent * 0.35f + 0.5f);
        canvas_fill_rect(ctx->target, (int)floorf(tx + 0.5f), sy,
                         (int)ceilf(tw), line_h, p.color);
    }
}

void acanvas_draw_bitmap(android_canvas_ctx_t *ctx, const android_bitmap_t *bmp,
                         int has_src, int sl, int st, int sr, int sb,
                         float dl, float dt, float dr, float db,
                         const art_paint_state_t *paint_in) {
    if (!ctx || !ctx->target || !ctx->target->pixels || !bmp || bmp->recycled || !bmp->buf.pixels) {
        return;
    }
    const canvas_t *src = &bmp->buf;
    int sx = has_src ? sl : 0;
    int sy = has_src ? st : 0;
    int sw = has_src ? (sr - sl) : src->width;
    int sh = has_src ? (sb - st) : src->height;
    if (sw <= 0 || sh <= 0) return;

    float dst_l = dl, dst_t = dt, dst_r = dr, dst_b = db;
    if (dst_r <= dst_l || dst_b <= dst_t) {
        dst_r = dst_l + (float)sw;
        dst_b = dst_t + (float)sh;
    }

    uint8_t global_alpha = paint_in ? (uint8_t)((paint_in->color >> 24) & 0xFFu) : 255u;
    if (global_alpha == 0) return;

    const float *m = ctx->stack[ctx->depth - 1].m;
    acanvas_sync_target_clip(ctx);

    if (mat_is_axis_aligned(m)) {
        float tx0, ty0, tx1, ty1;
        mat_apply(m, dst_l, dst_t, &tx0, &ty0);
        mat_apply(m, dst_r, dst_b, &tx1, &ty1);
        int ix = (int)floorf(tx0 + 0.5f);
        int iy = (int)floorf(ty0 + 0.5f);
        int iw = (int)floorf(tx1 + 0.5f) - ix;
        int ih = (int)floorf(ty1 + 0.5f) - iy;
        if (iw <= 0 || ih <= 0) return;
        canvas_blit(ctx->target, src, sx, sy, sw, sh, ix, iy, iw, ih, global_alpha);
        return;
    }

    /* General rotated/flipped affine bitmap blit via inverse matrix mapping */
    float det = m[0] * m[4] - m[1] * m[3];
    if (fabsf(det) < 1e-6f) return;
    float inv_det = 1.0f / det;
    float im0 =  m[4] * inv_det;
    float im1 = -m[1] * inv_det;
    float im3 = -m[3] * inv_det;
    float im4 =  m[0] * inv_det;

    float cx[4], cy[4];
    mat_apply(m, dst_l, dst_t, &cx[0], &cy[0]);
    mat_apply(m, dst_r, dst_t, &cx[1], &cy[1]);
    mat_apply(m, dst_r, dst_b, &cx[2], &cy[2]);
    mat_apply(m, dst_l, dst_b, &cx[3], &cy[3]);
    float min_x = cx[0], max_x = cx[0], min_y = cy[0], max_y = cy[0];
    for (int i = 1; i < 4; i++) {
        if (cx[i] < min_x) min_x = cx[i];
        if (cx[i] > max_x) max_x = cx[i];
        if (cy[i] < min_y) min_y = cy[i];
        if (cy[i] > max_y) max_y = cy[i];
    }

    canvas_rect_t clip = canvas_clip_current(ctx->target);
    int bx0 = (int)floorf(min_x);
    int by0 = (int)floorf(min_y);
    int bx1 = (int)ceilf(max_x);
    int by1 = (int)ceilf(max_y);
    if (bx0 < clip.x) bx0 = clip.x;
    if (by0 < clip.y) by0 = clip.y;
    if (bx1 > clip.x + clip.w) bx1 = clip.x + clip.w;
    if (by1 > clip.y + clip.h) by1 = clip.y + clip.h;

    float dw = dst_r - dst_l;
    float dh = dst_b - dst_t;
    for (int dy = by0; dy < by1; dy++) {
        float wy = (float)dy + 0.5f - m[5];
        for (int dx = bx0; dx < bx1; dx++) {
            float wx = (float)dx + 0.5f - m[2];
            float lx = im0 * wx + im1 * wy;
            float ly = im3 * wx + im4 * wy;
            if (lx < dst_l || lx >= dst_r || ly < dst_t || ly >= dst_b) continue;
            int px = sx + (int)floorf(((lx - dst_l) / dw) * (float)sw);
            int py = sy + (int)floorf(((ly - dst_t) / dh) * (float)sh);
            if (px < 0 || px >= src->width || py < 0 || py >= src->height) continue;
            uint32_t col = canvas_get_pixel(src, px, py);
            uint8_t sa = (uint8_t)((col >> 24) & 0xFFu);
            if (sa == 0) continue;
            if (global_alpha < 255) {
                sa = (uint8_t)(((unsigned int)sa * (unsigned int)global_alpha + 127u) / 255u);
                if (sa == 0) continue;
                col = (col & 0x00FFFFFFu) | ((uint32_t)sa << 24);
            }
            canvas_put_pixel(ctx->target, dx, dy, col);
        }
    }
    ctx->target->dirty = 1;
}

/* =========================================================================
 * SurfaceView Backing Buffer Lifecycle Helpers
 * ========================================================================= */

int asurface_ensure_buffer(android_view_t *v, int w, int h) {
    if (!v || w <= 0 || h <= 0) return -1;
    if (v->surface_initialized && v->surface_buf.pixels &&
        v->surface_buf.width == w && v->surface_buf.height == h) {
        return 0;
    }
    if (!v->surface_initialized) {
        if (canvas_init(&v->surface_buf, w, h) != 0) return -1;
        canvas_clear(&v->surface_buf, 0xFF000000u);
        v->surface_initialized = 1;
    } else {
        if (canvas_resize(&v->surface_buf, w, h) != 0) return -1;
        canvas_clear(&v->surface_buf, 0xFF000000u);
    }
    if (v->surface_canvas_ctx) {
        acanvas_rebind_surface(v->surface_canvas_ctx, &v->surface_buf);
    }
    return 0;
}

android_canvas_ctx_t *asurface_lock_canvas(android_view_t *v, int has_dirty,
                                           int l, int t, int r, int b) {
    if (!v) return NULL;
    int bw = v->w > 0 ? v->w : (v->measured_w > 0 ? v->measured_w : 720);
    int bh = v->h > 0 ? v->h : (v->measured_h > 0 ? v->measured_h : 720);
    if (asurface_ensure_buffer(v, bw, bh) != 0) return NULL;

    if (!v->surface_canvas_ctx) {
        v->surface_canvas_ctx = acanvas_create_for_surface(&v->surface_buf);
        if (!v->surface_canvas_ctx) return NULL;
    } else {
        acanvas_rebind_surface(v->surface_canvas_ctx, &v->surface_buf);
    }

    if (has_dirty && r > l && b > t) {
        acanvas_clip_rect(v->surface_canvas_ctx, (float)l, (float)t, (float)r, (float)b);
    }
    v->surface_locked = 1;
    return v->surface_canvas_ctx;
}

void asurface_unlock_canvas_and_post(android_view_t *v, android_canvas_ctx_t *ctx) {
    (void)ctx;
    if (!v) return;
    v->surface_locked = 0;
    if (v->surface_initialized && v->surface_buf.pixels) {
        v->surface_has_content = 1;
        v->surface_buf.dirty = 1;
    }
}
