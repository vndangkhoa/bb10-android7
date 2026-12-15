#ifndef BB10_GL_CANVAS_H
#define BB10_GL_CANVAS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Colors are packed as Android ARGB8888: 0xAARRGGBB */
#define CANVAS_COLOR(r, g, b, a) \
    ((((uint32_t)(a) & 0xFFu) << 24) | (((uint32_t)(r) & 0xFFu) << 16) | \
     (((uint32_t)(g) & 0xFFu) << 8)  |  ((uint32_t)(b) & 0xFFu))
#define CANVAS_RGB(r, g, b) CANVAS_COLOR((r), (g), (b), 0xFFu)

#define CANVAS_CLIP_STACK_MAX 16

typedef struct {
    int x;
    int y;
    int w;
    int h;
} canvas_rect_t;

typedef struct {
    int width;
    int height;
    uint8_t *pixels; /* RGBA8888 byte order: [R, G, B, A] per pixel */
    canvas_rect_t clip_stack[CANVAS_CLIP_STACK_MAX];
    int clip_depth;
    int dirty;
} canvas_t;

/* Lifecycle */
int canvas_init(canvas_t *c, int width, int height);
int canvas_resize(canvas_t *c, int width, int height);
void canvas_destroy(canvas_t *c);

/* Clip stack */
void canvas_clip_reset(canvas_t *c);
void canvas_clip_push(canvas_t *c, int x, int y, int w, int h);
void canvas_clip_pop(canvas_t *c);
canvas_rect_t canvas_clip_current(const canvas_t *c);

/* 2D drawing primitives */
void canvas_clear(canvas_t *c, uint32_t color);
void canvas_clear_rgba(canvas_t *c, uint32_t color);
void canvas_put_pixel(canvas_t *c, int x, int y, uint32_t color);
void canvas_put_pixel_raw(canvas_t *c, int x, int y, uint32_t color);
uint32_t canvas_get_pixel(const canvas_t *c, int x, int y);
void canvas_fill_rect(canvas_t *c, int x, int y, int w, int h, uint32_t color);
void canvas_fill_round_rect(canvas_t *c, int x, int y, int w, int h, int radius, uint32_t color);
void canvas_stroke_rect(canvas_t *c, int x, int y, int w, int h, int thickness, uint32_t color);
void canvas_stroke_round_rect(canvas_t *c, int x, int y, int w, int h, int radius, int thickness, uint32_t color);
void canvas_draw_line(canvas_t *c, int x0, int y0, int x1, int y1, int thickness, uint32_t color);
void canvas_fill_circle(canvas_t *c, int cx, int cy, int radius, uint32_t color);
void canvas_stroke_circle(canvas_t *c, int cx, int cy, int radius, int thickness, uint32_t color);
void canvas_fill_oval(canvas_t *c, int x, int y, int w, int h, uint32_t color);
void canvas_stroke_oval(canvas_t *c, int x, int y, int w, int h, int thickness, uint32_t color);
void canvas_fill_arc(canvas_t *c, int x, int y, int w, int h,
                     float start_deg, float sweep_deg, int use_center, uint32_t color);
void canvas_stroke_arc(canvas_t *c, int x, int y, int w, int h,
                       float start_deg, float sweep_deg, int thickness, uint32_t color);
void canvas_fill_trapezoid(canvas_t *c, int y_top, int h,
                           int x_tl, int x_tr, int x_bl, int x_br, uint32_t color);
void canvas_draw_slanted_edge(canvas_t *c, int y_top, int h,
                              int x_top, int x_bot, int thickness, uint32_t color);
void canvas_fill_vgradient(canvas_t *c, int x, int y, int w, int h, uint32_t top_color, uint32_t bot_color);

/* Scaled RGBA8888 blit with straight-alpha blending & global alpha (0..255) */
void canvas_blit(canvas_t *dst, const canvas_t *src,
                 int src_x, int src_y, int src_w, int src_h,
                 int dst_x, int dst_y, int dst_w, int dst_h,
                 uint8_t global_alpha);

/* Bitmap text rendering (8x16 integer-scaled font, UTF-8 bullet/dash aware) */
void canvas_draw_text(canvas_t *c, int x, int y, const char *text, int scale, uint32_t color);
void canvas_draw_text_bold(canvas_t *c, int x, int y, const char *text, int scale, uint32_t color);
int canvas_draw_text_wrapped(canvas_t *c, int x, int y, int max_w, int max_h,
                             const char *text, int scale, int line_gap, uint32_t color);
void canvas_measure_text(const char *text, int scale, int *out_w, int *out_h);

/* Arbitrary pixel-height font rendering & measurement (matches Android Paint metrics) */
float canvas_measure_text_px(const char *utf8, size_t byte_len, float text_size_px, int bold);
void canvas_draw_text_px(canvas_t *c, float x, float top_y,
                         const char *utf8, size_t byte_len,
                         float text_size_px, uint32_t color, int bold);

/* Image decoders (PNG via zlib, self-contained C99 baseline JPEG, BMP) -> RGBA8888 canvas_t */
int canvas_decode_png(const uint8_t *data, size_t len, canvas_t *out);
int canvas_decode_jpeg(const uint8_t *data, size_t len, canvas_t *out);
int canvas_decode_bmp(const uint8_t *data, size_t len, canvas_t *out);
int canvas_decode_image(const uint8_t *data, size_t len, int sample_size, canvas_t *out);

/* Inspection & headless export helpers */
uint32_t canvas_checksum(const canvas_t *c);
uint32_t canvas_region_checksum(const canvas_t *c, int x, int y, int w, int h);
int canvas_write_ppm(const canvas_t *c, const char *path);
int canvas_write_png(const canvas_t *c, const char *path);

/* OpenGL ES 2.0 full-screen textured quad presenter */
typedef struct {
    int initialized;
    int tex_width;
    int tex_height;
    uint32_t program;
    uint32_t tex_id;
    uint32_t vbo_id;
    int loc_pos;
    int loc_uv;
    int loc_tex;
    char error[256];
} gl_presenter_t;

int gl_presenter_init(gl_presenter_t *p, int width, int height);
int gl_presenter_present(gl_presenter_t *p, const canvas_t *c);
void gl_presenter_destroy(gl_presenter_t *p);

#ifdef __cplusplus
}
#endif

#endif /* BB10_GL_CANVAS_H */
