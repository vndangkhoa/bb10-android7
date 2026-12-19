#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "art_internal.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define ART_GFX_PATH_MAGIC   0x41475031U /* 'AGP1' */
#define ART_GFX_MATRIX_MAGIC 0x41474D31U /* 'AGM1' */
#define ART_GFX_SCRATCH_MAX  (2048 * 2048)

typedef struct {
    uint32_t magic;
    art_path_cmd_t *cmds;
    size_t count;
    size_t cap;
} art_path_peer_t;

typedef struct {
    uint32_t magic;
    float m[9]; /* row-major 3x3: [sx, skx, tx, sky, sy, ty, 0, 0, 1] */
} art_matrix_peer_t;

/* --- Helpers --- */

static art_matrix_peer_t *matrix_peer_ensure(art_object_t *obj) {
    if (!obj) return NULL;
    art_matrix_peer_t *p = (art_matrix_peer_t *)obj->native_peer;
    if (p && p->magic == ART_GFX_MATRIX_MAGIC) return p;
    p = (art_matrix_peer_t *)calloc(1, sizeof(art_matrix_peer_t));
    if (!p) return NULL;
    p->magic = ART_GFX_MATRIX_MAGIC;
    p->m[0] = 1.0f; p->m[4] = 1.0f; p->m[8] = 1.0f;
    obj->native_peer = p;
    return p;
}

static void matrix_mul(float out[9], const float a[9], const float b[9]) {
    float r[9];
    for (int row = 0; row < 3; row++) {
        for (int col = 0; col < 3; col++) {
            r[row * 3 + col] = a[row * 3 + 0] * b[0 * 3 + col] +
                               a[row * 3 + 1] * b[1 * 3 + col] +
                               a[row * 3 + 2] * b[2 * 3 + col];
        }
    }
    memcpy(out, r, sizeof(r));
}

static art_path_peer_t *path_peer_ensure(art_object_t *obj) {
    if (!obj) return NULL;
    art_path_peer_t *p = (art_path_peer_t *)obj->native_peer;
    if (p && p->magic == ART_GFX_PATH_MAGIC) return p;
    p = (art_path_peer_t *)calloc(1, sizeof(art_path_peer_t));
    if (!p) return NULL;
    p->magic = ART_GFX_PATH_MAGIC;
    obj->native_peer = p;
    return p;
}

static void path_push_cmd(art_path_peer_t *p, art_path_cmd_t cmd) {
    if (!p) return;
    if (p->count >= p->cap) {
        size_t ncap = p->cap ? p->cap * 2 : 16;
        art_path_cmd_t *nc = (art_path_cmd_t *)realloc(p->cmds, ncap * sizeof(art_path_cmd_t));
        if (!nc) return;
        p->cmds = nc;
        p->cap = ncap;
    }
    p->cmds[p->count++] = cmd;
}

static void paint_extract_state(art_object_t *paint_obj, art_paint_state_t *st) {
    st->color = 0xFF000000U;
    st->stroke_width = 1.0f;
    st->text_size = 16.0f;
    st->style = ART_PAINT_STYLE_FILL;
    st->text_align = ART_PAINT_ALIGN_LEFT;
    st->flags = ART_PAINT_FLAG_AA;
    if (!paint_obj) return;
    art_value_t v;
    if (art_obj_get_field(paint_obj, "__color", &v) == 0) st->color = (uint32_t)v.v.i;
    if (art_obj_get_field(paint_obj, "__strokeW", &v) == 0) st->stroke_width = v.v.f;
    if (art_obj_get_field(paint_obj, "__textSize", &v) == 0) st->text_size = v.v.f;
    if (art_obj_get_field(paint_obj, "__style", &v) == 0) st->style = v.v.i;
    if (art_obj_get_field(paint_obj, "__align", &v) == 0) st->text_align = v.v.i;
    if (art_obj_get_field(paint_obj, "__flags", &v) == 0) st->flags = v.v.i;
}

typedef struct {
    int32_t start;
    int32_t end;
    int is_replacement;
    float repl_width;
    float ascent;
    float descent;
    art_paint_state_t pst;
} art_mt_run_t;

typedef struct {
    art_mt_run_t *runs;
    size_t count;
    size_t cap;
} art_mt_builder_t;

typedef struct {
    int32_t len;
    uint16_t *chars;
    float *widths;
    float text_size;
    float ascent;
    float descent;
} art_measured_text_t;

typedef struct {
    int32_t line_count;
    int32_t cap;
    int32_t *offsets;
    float *widths;
    float *ascents;
    float *descents;
    int32_t *flags;
} art_lb_result_t;

static void art_paint_metrics(art_vm_t *vm, const art_paint_state_t *st, art_font_metrics_t *fm) {
    if (!fm) return;
    if (vm && vm->has_bridge && vm->bridge.paint_get_font_metrics) {
        vm->bridge.paint_get_font_metrics(vm->bridge.user_data, st, fm);
        return;
    }
    float sz = (st && st->text_size > 0.0f) ? st->text_size : 16.0f;
    fm->top = -sz * 0.95f;
    fm->ascent = -sz * 0.80f;
    fm->descent = sz * 0.22f;
    fm->bottom = sz * 0.28f;
    fm->leading = 0.0f;
}

static size_t append_u16_char_utf8(uint16_t u16, const uint16_t *next_u16, int *consumed_pair, char *out) {
    *consumed_pair = 0;
    uint32_t cp = u16;
    if (u16 >= 0xD800U && u16 <= 0xDBFFU && next_u16 &&
        *next_u16 >= 0xDC00U && *next_u16 <= 0xDFFFU) {
        cp = 0x10000U + (((uint32_t)(u16 - 0xD800U) << 10) | (uint32_t)(*next_u16 - 0xDC00U));
        *consumed_pair = 1;
    }
    if (cp < 0x80U) {
        out[0] = (char)cp;
        return 1;
    } else if (cp < 0x800U) {
        out[0] = (char)(0xC0U | (cp >> 6));
        out[1] = (char)(0x80U | (cp & 0x3FU));
        return 2;
    } else if (cp < 0x10000U) {
        out[0] = (char)(0xE0U | (cp >> 12));
        out[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        out[2] = (char)(0x80U | (cp & 0x3FU));
        return 3;
    }
    out[0] = (char)(0xF0U | (cp >> 18));
    out[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
    out[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
    out[3] = (char)(0x80U | (cp & 0x3FU));
    return 4;
}

static char *mt_encode_raw_u16_to_utf8(const uint16_t *u16, int32_t count, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!u16 || count <= 0) {
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    char *buf = (char *)malloc((size_t)count * 3U + 2U);
    if (!buf) return NULL;
    size_t pos = 0;
    for (int32_t i = 0; i < count; i++) {
        int pair = 0;
        const uint16_t *nxt = (i + 1 < count) ? &u16[i + 1] : NULL;
        pos += append_u16_char_utf8(u16[i], nxt, &pair, buf + pos);
        if (pair) i++;
    }
    buf[pos] = '\0';
    if (out_len) *out_len = pos;
    return buf;
}

static char *mt_encode_u16_arr_to_utf8(const art_object_t *carr, int32_t start, int32_t end, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!carr || carr->kind != ART_OBJ_ARRAY) {
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    if (start < 0) start = 0;
    if (end > carr->array_len) end = carr->array_len;
    if (end <= start) {
        char *empty = (char *)malloc(1);
        if (empty) empty[0] = '\0';
        return empty;
    }
    int32_t count = end - start;
    char *buf = (char *)malloc((size_t)count * 3U + 2U);
    if (!buf) return NULL;
    size_t pos = 0;
    for (int32_t i = 0; i < count; i++) {
        uint16_t u0 = (uint16_t)carr->array_data[start + i].v.i;
        uint16_t u1 = (i + 1 < count) ? (uint16_t)carr->array_data[start + i + 1].v.i : 0;
        int pair = 0;
        pos += append_u16_char_utf8(u0, (i + 1 < count) ? &u1 : NULL, &pair, buf + pos);
        if (pair) i++;
    }
    buf[pos] = '\0';
    if (out_len) *out_len = pos;
    return buf;
}

static size_t utf8_byte_off_for_u16(const char *s, int32_t u16_target) {
    if (!s || u16_target <= 0) return 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t i = 0;
    int32_t u16 = 0;
    while (u[i] && u16 < u16_target) {
        unsigned char c = u[i];
        if (c < 0x80U) { i += 1; u16 += 1; }
        else if ((c & 0xE0U) == 0xC0U) { i += (u[i + 1] ? 2 : 1); u16 += 1; }
        else if ((c & 0xF0U) == 0xE0U) { i += ((u[i + 1] && u[i + 2]) ? 3 : 1); u16 += 1; }
        else if ((c & 0xF8U) == 0xF0U) { i += ((u[i + 1] && u[i + 2] && u[i + 3]) ? 4 : 1); u16 += 2; }
        else { i += 1; u16 += 1; }
    }
    return i;
}

static const char *art_extract_charseq_text(art_vm_t *vm, art_object_t *obj, char **out_owned) {
    if (out_owned) *out_owned = NULL;
    if (!obj) return NULL;
    const char *s = art_obj_get_string(obj);
    if (s) return s;
    if (strcmp(obj->class_desc, "Landroid/graphics/text/MeasuredText;") == 0) {
        art_value_t fv = art_val_obj(NULL);
        if (art_obj_get_field(obj, "mChars", &fv) == 0 && fv.kind == ART_VAL_OBJECT && fv.v.l) {
            char *enc = mt_encode_u16_arr_to_utf8(fv.v.l, 0, fv.v.l->array_len, NULL);
            if (out_owned) *out_owned = enc;
            return enc;
        }
    }
    if (vm && !vm->pending_exception) {
        art_value_t sv = art_val_obj(NULL);
        if (art_vm_invoke_resolved(vm, obj->class_desc, "toString", "()Ljava/lang/String;",
                                   obj, NULL, 0, 0, &sv) == 0 &&
            sv.kind == ART_VAL_OBJECT && sv.v.l) {
            const char *ts = art_obj_get_string(sv.v.l);
            if (ts) return ts;
        }
    }
    return NULL;
}

static int lb_result_push(art_lb_result_t *res, int32_t offset, float width,
                          float ascent, float descent, int32_t flags) {
    if (!res) return -1;
    if (res->line_count >= res->cap) {
        int32_t ncap = res->cap ? res->cap * 2 : 8;
        int32_t *no = (int32_t *)realloc(res->offsets, (size_t)ncap * sizeof(int32_t));
        float *nw = (float *)realloc(res->widths, (size_t)ncap * sizeof(float));
        float *na = (float *)realloc(res->ascents, (size_t)ncap * sizeof(float));
        float *nd = (float *)realloc(res->descents, (size_t)ncap * sizeof(float));
        int32_t *nf = (int32_t *)realloc(res->flags, (size_t)ncap * sizeof(int32_t));
        if (no) res->offsets = no;
        if (nw) res->widths = nw;
        if (na) res->ascents = na;
        if (nd) res->descents = nd;
        if (nf) res->flags = nf;
        if (!no || !nw || !na || !nd || !nf) return -1;
        res->cap = ncap;
    }
    int32_t idx = res->line_count++;
    res->offsets[idx] = offset;
    res->widths[idx] = width;
    res->ascents[idx] = ascent;
    res->descents[idx] = descent;
    res->flags[idx] = flags;
    return 0;
}

static art_object_t *make_enum_singleton(art_vm_t *vm, const char *cls, const char *name, int ordinal) {
    if (vm && cls && name) {
        char key[256];
        snprintf(key, sizeof(key), "%s->%s", cls, name);
        for (size_t i = 0; i < vm->static_count; i++) {
            if (strcmp(vm->statics[i].key, key) == 0 &&
                vm->statics[i].val.kind == ART_VAL_OBJECT && vm->statics[i].val.v.l) {
                return vm->statics[i].val.v.l;
            }
        }
    }
    art_object_t *e = art_vm_new_object(vm, cls);
    if (e) {
        art_value_t ns = art_val_obj(art_vm_new_string(vm, name));
        art_obj_set_field(e, "__name", ns);
        art_obj_set_field(e, "__enumName", ns);
        art_obj_set_field(e, "__ordinal", art_val_int(ordinal));
        art_obj_set_field(e, "__enumOrdinal", art_val_int(ordinal));
        if (vm && cls && name) {
            art_vm_set_static_field(vm, cls, name, art_val_obj(e));
        }
    }
    return e;
}

static void rect_get_i(art_object_t *r, int *l, int *t, int *ri, int *b) {
    *l = *t = *ri = *b = 0;
    if (!r) return;
    art_value_t v;
    if (art_obj_get_field(r, "left", &v) == 0) *l = v.v.i;
    if (art_obj_get_field(r, "top", &v) == 0) *t = v.v.i;
    if (art_obj_get_field(r, "right", &v) == 0) *ri = v.v.i;
    if (art_obj_get_field(r, "bottom", &v) == 0) *b = v.v.i;
}

static void rectf_get_f(art_object_t *r, float *l, float *t, float *ri, float *b) {
    *l = *t = *ri = *b = 0.0f;
    if (!r) return;
    art_value_t v;
    if (art_obj_get_field(r, "left", &v) == 0) *l = (v.kind == ART_VAL_FLOAT) ? v.v.f : (float)v.v.i;
    if (art_obj_get_field(r, "top", &v) == 0) *t = (v.kind == ART_VAL_FLOAT) ? v.v.f : (float)v.v.i;
    if (art_obj_get_field(r, "right", &v) == 0) *ri = (v.kind == ART_VAL_FLOAT) ? v.v.f : (float)v.v.i;
    if (art_obj_get_field(r, "bottom", &v) == 0) *b = (v.kind == ART_VAL_FLOAT) ? v.v.f : (float)v.v.i;
}

static art_object_t *wrap_bitmap_peer(art_vm_t *vm, void *bmp_peer, int w, int h) {
    if (!bmp_peer && (w <= 0 || h <= 0)) return NULL;
    art_object_t *bo = art_vm_new_object(vm, "Landroid/graphics/Bitmap;");
    if (!bo) return NULL;
    bo->native_peer = bmp_peer;
    if (bmp_peer && vm->has_bridge) {
        if (w <= 0 && vm->bridge.bitmap_get_width) w = vm->bridge.bitmap_get_width(vm->bridge.user_data, bmp_peer);
        if (h <= 0 && vm->bridge.bitmap_get_height) h = vm->bridge.bitmap_get_height(vm->bridge.user_data, bmp_peer);
    }
    art_obj_set_field(bo, "__width", art_val_int(w > 0 ? w : 1));
    art_obj_set_field(bo, "__height", art_val_int(h > 0 ? h : 1));
    art_obj_set_field(bo, "__recycled", art_val_int(0));
    art_obj_set_field(bo, "__mutable", art_val_int(1));
    art_obj_set_field(bo, "__hasAlpha", art_val_int(1));
    return bo;
}

static void apply_matrix_to_canvas(art_vm_t *vm, void *cnv_peer, art_object_t *mat_obj) {
    if (!vm || !vm->has_bridge || !cnv_peer || !mat_obj) return;
    art_matrix_peer_t *mp = (art_matrix_peer_t *)mat_obj->native_peer;
    if (!mp || mp->magic != ART_GFX_MATRIX_MAGIC) return;
    float tx = mp->m[2], ty = mp->m[5];
    if ((tx != 0.0f || ty != 0.0f) && vm->bridge.canvas_translate) {
        vm->bridge.canvas_translate(vm->bridge.user_data, cnv_peer, tx, ty);
    }
    float sx = sqrtf(mp->m[0] * mp->m[0] + mp->m[3] * mp->m[3]);
    float sy = sqrtf(mp->m[1] * mp->m[1] + mp->m[4] * mp->m[4]);
    float det = mp->m[0] * mp->m[4] - mp->m[1] * mp->m[3];
    if (det < 0.0f) sy = -sy;
    float rot = atan2f(mp->m[3], mp->m[0]) * (float)(180.0 / M_PI);
    if (fabsf(rot) > 0.01f && vm->bridge.canvas_rotate) {
        vm->bridge.canvas_rotate(vm->bridge.user_data, cnv_peer, rot, 0.0f, 0.0f);
    }
    if ((fabsf(sx - 1.0f) > 0.001f || fabsf(sy - 1.0f) > 0.001f) && vm->bridge.canvas_scale) {
        vm->bridge.canvas_scale(vm->bridge.user_data, cnv_peer, sx, sy, 0.0f, 0.0f);
    }
}

/* Cleanup any graphics peer owned by obj when VM is destroyed */
void art_graphics_cleanup_object(art_vm_t *vm, art_object_t *obj) {
    if (!obj || !obj->native_peer) return;
    if (strcmp(obj->class_desc, "Landroid/graphics/Path;") == 0) {
        art_path_peer_t *p = (art_path_peer_t *)obj->native_peer;
        if (p->magic == ART_GFX_PATH_MAGIC) {
            free(p->cmds);
            p->magic = 0;
            free(p);
            obj->native_peer = NULL;
        }
        return;
    }
    if (strcmp(obj->class_desc, "Landroid/graphics/Matrix;") == 0) {
        art_matrix_peer_t *p = (art_matrix_peer_t *)obj->native_peer;
        if (p->magic == ART_GFX_MATRIX_MAGIC) {
            p->magic = 0;
            free(p);
            obj->native_peer = NULL;
        }
        return;
    }
    if (vm && vm->has_bridge) {
        if (strcmp(obj->class_desc, "Landroid/graphics/Bitmap;") == 0 && vm->bridge.bitmap_recycle) {
            vm->bridge.bitmap_recycle(vm->bridge.user_data, obj->native_peer);
            obj->native_peer = NULL;
        } else if (strcmp(obj->class_desc, "Landroid/graphics/Canvas;") == 0 && vm->bridge.canvas_destroy_peer) {
            art_value_t bv = art_val_int(0);
            if (art_obj_get_field(obj, "__borrowed", &bv) != 0 || !bv.v.i) {
                vm->bridge.canvas_destroy_peer(vm->bridge.user_data, obj->native_peer);
            }
            obj->native_peer = NULL;
        }
    }
}

/* --- Static Fields for Graphics & Input Enums/Constants --- */

int art_graphics_get_static_field(art_vm_t *vm, const char *class_desc,
                                  const char *field_name, art_value_t *out) {
    if (!vm || !class_desc || !field_name || !out) return 0;

    if (strcmp(class_desc, "Landroid/graphics/Bitmap$Config;") == 0) {
        int ord = 0;
        if (strcmp(field_name, "ALPHA_8") == 0) ord = 0;
        else if (strcmp(field_name, "RGB_565") == 0) ord = 1;
        else if (strcmp(field_name, "ARGB_4444") == 0) ord = 2;
        else if (strcmp(field_name, "ARGB_8888") == 0) ord = 3;
        else if (strcmp(field_name, "RGBA_F16") == 0) ord = 4;
        else if (strcmp(field_name, "HARDWARE") == 0) ord = 5;
        else return 0;
        *out = art_val_obj(make_enum_singleton(vm, class_desc, field_name, ord));
        return 1;
    }
    if (strcmp(class_desc, "Landroid/graphics/Paint$Style;") == 0) {
        int ord = 0;
        if (strcmp(field_name, "FILL") == 0) ord = ART_PAINT_STYLE_FILL;
        else if (strcmp(field_name, "STROKE") == 0) ord = ART_PAINT_STYLE_STROKE;
        else if (strcmp(field_name, "FILL_AND_STROKE") == 0) ord = ART_PAINT_STYLE_FILL_AND_STROKE;
        else return 0;
        *out = art_val_obj(make_enum_singleton(vm, class_desc, field_name, ord));
        return 1;
    }
    if (strcmp(class_desc, "Landroid/graphics/Paint$Align;") == 0) {
        int ord = 0;
        if (strcmp(field_name, "LEFT") == 0) ord = ART_PAINT_ALIGN_LEFT;
        else if (strcmp(field_name, "CENTER") == 0) ord = ART_PAINT_ALIGN_CENTER;
        else if (strcmp(field_name, "RIGHT") == 0) ord = ART_PAINT_ALIGN_RIGHT;
        else return 0;
        *out = art_val_obj(make_enum_singleton(vm, class_desc, field_name, ord));
        return 1;
    }
    if (strcmp(class_desc, "Landroid/graphics/Bitmap$CompressFormat;") == 0) {
        int ord = (strcmp(field_name, "PNG") == 0) ? 1 : ((strcmp(field_name, "WEBP") == 0) ? 2 : 0);
        *out = art_val_obj(make_enum_singleton(vm, class_desc, field_name, ord));
        return 1;
    }
    if (strcmp(class_desc, "Landroid/graphics/Matrix$ScaleToFit;") == 0) {
        int ord = (strcmp(field_name, "CENTER") == 0) ? 2 : ((strcmp(field_name, "START") == 0) ? 1 : 0);
        *out = art_val_obj(make_enum_singleton(vm, class_desc, field_name, ord));
        return 1;
    }
    if (strcmp(class_desc, "Landroid/graphics/Typeface;") == 0) {
        if (strcmp(field_name, "NORMAL") == 0) { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "BOLD") == 0) { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "ITALIC") == 0) { *out = art_val_int(2); return 1; }
        if (strcmp(field_name, "BOLD_ITALIC") == 0) { *out = art_val_int(3); return 1; }
        art_object_t *tf = art_vm_new_object(vm, class_desc);
        art_obj_set_field(tf, "__style", art_val_int(strcmp(field_name, "DEFAULT_BOLD") == 0 ? 1 : 0));
        *out = art_val_obj(tf);
        return 1;
    }
    if (strcmp(class_desc, "Landroid/graphics/PixelFormat;") == 0) {
        if (strcmp(field_name, "RGBA_8888") == 0) { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "RGBX_8888") == 0) { *out = art_val_int(2); return 1; }
        if (strcmp(field_name, "RGB_888") == 0)   { *out = art_val_int(3); return 1; }
        if (strcmp(field_name, "RGB_565") == 0)   { *out = art_val_int(4); return 1; }
        if (strcmp(field_name, "TRANSLUCENT") == 0) { *out = art_val_int(-3); return 1; }
        if (strcmp(field_name, "TRANSPARENT") == 0) { *out = art_val_int(-2); return 1; }
        if (strcmp(field_name, "OPAQUE") == 0) { *out = art_val_int(-1); return 1; }
    }
    if (strcmp(class_desc, "Landroid/view/MotionEvent;") == 0) {
        if (strcmp(field_name, "ACTION_DOWN") == 0)   { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "ACTION_UP") == 0)     { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "ACTION_MOVE") == 0)   { *out = art_val_int(2); return 1; }
        if (strcmp(field_name, "ACTION_CANCEL") == 0) { *out = art_val_int(3); return 1; }
        if (strcmp(field_name, "ACTION_MASK") == 0)   { *out = art_val_int(0xFF); return 1; }
    }
    if (strcmp(class_desc, "Landroid/view/KeyEvent;") == 0) {
        if (strcmp(field_name, "ACTION_DOWN") == 0)  { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "ACTION_UP") == 0)    { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "KEYCODE_BACK") == 0) { *out = art_val_int(4); return 1; }
        if (strcmp(field_name, "KEYCODE_ENTER") == 0){ *out = art_val_int(66); return 1; }
        if (strcmp(field_name, "KEYCODE_DEL") == 0)  { *out = art_val_int(67); return 1; }
    }
    if (strcmp(class_desc, "Landroid/graphics/drawable/GradientDrawable$Orientation;") == 0) {
        int ord = 0;
        if (strcmp(field_name, "TOP_BOTTOM") == 0) ord = 0;
        else if (strcmp(field_name, "TR_BL") == 0) ord = 1;
        else if (strcmp(field_name, "RIGHT_LEFT") == 0) ord = 2;
        else if (strcmp(field_name, "BR_TL") == 0) ord = 3;
        else if (strcmp(field_name, "BOTTOM_TOP") == 0) ord = 4;
        else if (strcmp(field_name, "BL_TR") == 0) ord = 5;
        else if (strcmp(field_name, "LEFT_RIGHT") == 0) ord = 6;
        else if (strcmp(field_name, "TL_BR") == 0) ord = 7;
        else return 0;
        *out = art_val_obj(make_enum_singleton(vm, class_desc, field_name, ord));
        return 1;
    }
    if (strcmp(class_desc, "Landroid/graphics/drawable/GradientDrawable;") == 0) {
        if (strcmp(field_name, "RECTANGLE") == 0 || strcmp(field_name, "LINEAR_GRADIENT") == 0) { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "OVAL") == 0 || strcmp(field_name, "RADIAL_GRADIENT") == 0) { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "LINE") == 0 || strcmp(field_name, "SWEEP_GRADIENT") == 0) { *out = art_val_int(2); return 1; }
        if (strcmp(field_name, "RING") == 0) { *out = art_val_int(3); return 1; }
    }
    if (strcmp(class_desc, "Landroid/view/SurfaceHolder;") == 0) {
        if (strcmp(field_name, "SURFACE_TYPE_NORMAL") == 0)       { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "SURFACE_TYPE_PUSH_BUFFERS") == 0) { *out = art_val_int(3); return 1; }
    }
    return 0;
}

static float drawable_extract_first_radius(art_object_t *arr) {
    if (!arr || arr->kind != ART_OBJ_ARRAY || arr->array_len <= 0) return 0.0f;
    for (int32_t i = 0; i < arr->array_len; i++) {
        float r = arr->array_data[i].v.f;
        if (r > 0.0f) return r;
    }
    return 0.0f;
}

static uint32_t drawable_modulate_alpha(uint32_t color, art_object_t *dr) {
    if (!dr) return color;
    art_value_t av = art_val_int(255);
    if (art_obj_get_field(dr, "__alpha", &av) == 0 && av.v.i >= 0 && av.v.i < 255) {
        uint32_t a = (color >> 24) & 0xFFU;
        a = (a * (uint32_t)av.v.i) / 255U;
        color = (a << 24) | (color & 0x00FFFFFFU);
    }
    return color;
}

static int drawable_get_bounds_f(art_object_t *dr, float *l, float *t, float *r, float *b) {
    *l = 0.0f; *t = 0.0f; *r = 0.0f; *b = 0.0f;
    if (!dr) return 0;
    art_value_t rcv = art_val_obj(NULL);
    if (art_obj_get_field(dr, "__bounds", &rcv) == 0 && rcv.v.l) {
        rectf_get_f(rcv.v.l, l, t, r, b);
        return (*r > *l && *b > *t);
    }
    return 0;
}

static __attribute__((noinline)) int art_graphics_invoke_drawable(art_vm_t *vm,
                                                                  const char *class_desc,
                                                                  const char *method_name,
                                                                  const char *method_sig,
                                                                  art_object_t *this_obj,
                                                                  const art_value_t *args,
                                                                  int arg_count,
                                                                  art_value_t *out_ret) {
    (void)method_sig;

    /* Shapes: Shape, RectShape, OvalShape, RoundRectShape */
    if (strcmp(class_desc, "Landroid/graphics/drawable/shapes/RoundRectShape;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                float cr = drawable_extract_first_radius(args[0].v.l);
                art_obj_set_field(this_obj, "__cornerRadius", art_val_float(cr));
            }
            art_obj_set_field(this_obj, "__rect", art_val_obj(art_vm_new_object(vm, "Landroid/graphics/RectF;")));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/graphics/drawable/shapes/OvalShape;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/shapes/RectShape;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/shapes/Shape;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__rect", &rv) != 0 || !rv.v.l) {
                art_obj_set_field(this_obj, "__rect", art_val_obj(art_vm_new_object(vm, "Landroid/graphics/RectF;")));
            }
            return 1;
        }
        if (strcmp(method_name, "rect") == 0 && this_obj) {
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__rect", &rv) != 0 || !rv.v.l) {
                rv = art_val_obj(art_vm_new_object(vm, "Landroid/graphics/RectF;"));
                art_obj_set_field(this_obj, "__rect", rv);
            }
            if (out_ret) *out_ret = rv;
            return 1;
        }
        if (strcmp(method_name, "resize") == 0 && this_obj && arg_count >= 2) {
            float w = args[0].v.f, h = args[1].v.f;
            if (w < 0.0f) w = 0.0f;
            if (h < 0.0f) h = 0.0f;
            art_obj_set_field(this_obj, "__width", art_val_float(w));
            art_obj_set_field(this_obj, "__height", art_val_float(h));
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__rect", &rv) != 0 || !rv.v.l) {
                rv = art_val_obj(art_vm_new_object(vm, "Landroid/graphics/RectF;"));
                art_obj_set_field(this_obj, "__rect", rv);
            }
            if (rv.v.l) {
                art_obj_set_field(rv.v.l, "left", art_val_float(0.0f));
                art_obj_set_field(rv.v.l, "top", art_val_float(0.0f));
                art_obj_set_field(rv.v.l, "right", art_val_float(w));
                art_obj_set_field(rv.v.l, "bottom", art_val_float(h));
            }
            return 1;
        }
        if (strcmp(method_name, "getWidth") == 0 && this_obj) {
            art_value_t v = art_val_float(0.0f);
            art_obj_get_field(this_obj, "__width", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getHeight") == 0 && this_obj) {
            art_value_t v = art_val_float(0.0f);
            art_obj_get_field(this_obj, "__height", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "onResize") == 0) return 1;
        if (strcmp(method_name, "clone") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
    }

    /* GradientDrawable$Orientation */
    if (strcmp(class_desc, "Landroid/graphics/drawable/GradientDrawable$Orientation;") == 0) {
        if (strcmp(method_name, "valueOf") == 0 && arg_count >= 1 && args[0].v.l) {
            const char *nm = art_obj_get_string(args[0].v.l);
            art_value_t ev = art_val_obj(NULL);
            if (nm && art_graphics_get_static_field(vm, class_desc, nm, &ev)) {
                if (out_ret) *out_ret = ev;
                return 1;
            }
            if (out_ret) *out_ret = art_val_obj(make_enum_singleton(vm, class_desc, nm ? nm : "TOP_BOTTOM", 0));
            return 1;
        }
    }

    if (strcmp(method_name, "draw") == 0 && this_obj && getenv("ART_TRACE_EXC")) {
        static int s_drw_log = 0;
        if (s_drw_log < 40) {
            s_drw_log++;
            float dl = 0, dt = 0, dr = 0, db = 0;
            int has_b = drawable_get_bounds_f(this_obj, &dl, &dt, &dr, &db);
            fprintf(stderr, "[ART_DRAWABLE] draw cls=%s target=%s bounds(%d)=%.0f,%.0f,%.0f,%.0f\n",
                    this_obj->class_desc, class_desc, has_b, dl, dt, dr, db);
        }
    }

    /* ShapeDrawable & PaintDrawable */
    if (strcmp(class_desc, "Landroid/graphics/drawable/ShapeDrawable;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/PaintDrawable;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_object_t *p = art_vm_new_object(vm, "Landroid/graphics/Paint;");
            if (p) {
                art_obj_set_field(p, "__color", art_val_int((int32_t)0xFF000000U));
                art_obj_set_field(p, "__style", art_val_int(ART_PAINT_STYLE_FILL));
            }
            if (strcmp(class_desc, "Landroid/graphics/drawable/PaintDrawable;") == 0) {
                if (arg_count >= 1 && args[0].kind == ART_VAL_INT && p) {
                    art_obj_set_field(p, "__color", args[0]);
                }
            } else if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__shape", args[0]);
            }
            art_obj_set_field(this_obj, "__paint", art_val_obj(p));
            return 1;
        }
        if (strcmp(method_name, "getPaint") == 0 && this_obj) {
            art_value_t pv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__paint", &pv) != 0 || !pv.v.l) {
                art_object_t *p = art_vm_new_object(vm, "Landroid/graphics/Paint;");
                if (p) {
                    art_obj_set_field(p, "__color", art_val_int((int32_t)0xFF000000U));
                    art_obj_set_field(p, "__style", art_val_int(ART_PAINT_STYLE_FILL));
                }
                pv = art_val_obj(p);
                art_obj_set_field(this_obj, "__paint", pv);
            }
            if (out_ret) *out_ret = pv;
            return 1;
        }
        if (strcmp(method_name, "setShape") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__shape", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getShape") == 0 && this_obj) {
            art_value_t sv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__shape", &sv);
            if (out_ret) *out_ret = sv;
            return 1;
        }
        if (strcmp(method_name, "setIntrinsicWidth") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__intrinsicW", args[0]);
            return 1;
        }
        if (strcmp(method_name, "setIntrinsicHeight") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__intrinsicH", args[0]);
            return 1;
        }
        if (strcmp(method_name, "setCornerRadius") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__cornerRadius", art_val_float(args[0].v.f));
            return 1;
        }
        if (strcmp(method_name, "setCornerRadii") == 0 && this_obj && arg_count >= 1) {
            float cr = (args[0].kind == ART_VAL_OBJECT) ? drawable_extract_first_radius(args[0].v.l) : 0.0f;
            art_obj_set_field(this_obj, "__cornerRadius", art_val_float(cr));
            return 1;
        }
        if (strcmp(method_name, "setPadding") == 0 && this_obj) {
            art_object_t *rc = art_vm_new_object(vm, "Landroid/graphics/Rect;");
            if (rc && arg_count >= 4) {
                art_obj_set_field(rc, "left", args[0]);
                art_obj_set_field(rc, "top", args[1]);
                art_obj_set_field(rc, "right", args[2]);
                art_obj_set_field(rc, "bottom", args[3]);
                art_obj_set_field(this_obj, "__padding", art_val_obj(rc));
            } else if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__padding", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "draw") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            void *cnv = args[0].v.l->native_peer;
            float l, t, r, b;
            if (cnv && vm->has_bridge && drawable_get_bounds_f(this_obj, &l, &t, &r, &b)) {
                art_value_t pv = art_val_obj(NULL), sv = art_val_obj(NULL), crv = art_val_float(0.0f);
                art_obj_get_field(this_obj, "__paint", &pv);
                art_obj_get_field(this_obj, "__shape", &sv);
                art_obj_get_field(this_obj, "__cornerRadius", &crv);
                art_paint_state_t pst;
                paint_extract_state(pv.v.l, &pst);
                pst.color = drawable_modulate_alpha(pst.color, this_obj);
                if (sv.v.l && art_obj_is_instance_of(vm, sv.v.l, "Landroid/graphics/drawable/shapes/OvalShape;")) {
                    if (vm->bridge.canvas_draw_oval) {
                        vm->bridge.canvas_draw_oval(vm->bridge.user_data, cnv, l, t, r, b, &pst);
                    }
                } else {
                    float cr = crv.v.f;
                    if (cr <= 0.0f && sv.v.l) {
                        art_value_t scr = art_val_float(0.0f);
                        if (art_obj_get_field(sv.v.l, "__cornerRadius", &scr) == 0) cr = scr.v.f;
                    }
                    if (cr > 0.5f && vm->bridge.canvas_draw_round_rect) {
                        vm->bridge.canvas_draw_round_rect(vm->bridge.user_data, cnv, l, t, r, b, cr, cr, &pst);
                    } else if (vm->bridge.canvas_draw_rect) {
                        vm->bridge.canvas_draw_rect(vm->bridge.user_data, cnv, l, t, r, b, &pst);
                    }
                }
            }
            return 1;
        }
    }

    /* ColorDrawable */
    if (strcmp(class_desc, "Landroid/graphics/drawable/ColorDrawable;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int32_t col = (arg_count >= 1) ? args[0].v.i : 0;
            art_obj_set_field(this_obj, "__color", art_val_int(col));
            return 1;
        }
        if (strcmp(method_name, "setColor") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__color", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getColor") == 0 && this_obj) {
            art_value_t cv = art_val_int(0);
            art_obj_get_field(this_obj, "__color", &cv);
            if (out_ret) *out_ret = cv;
            return 1;
        }
        if (strcmp(method_name, "draw") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            void *cnv = args[0].v.l->native_peer;
            float l, t, r, b;
            if (cnv && vm->has_bridge && vm->bridge.canvas_draw_rect &&
                drawable_get_bounds_f(this_obj, &l, &t, &r, &b)) {
                art_value_t cv = art_val_int(0);
                art_obj_get_field(this_obj, "__color", &cv);
                uint32_t col = drawable_modulate_alpha((uint32_t)cv.v.i, this_obj);
                if ((col >> 24) != 0U) {
                    art_paint_state_t pst;
                    paint_extract_state(NULL, &pst);
                    pst.color = col;
                    pst.style = ART_PAINT_STYLE_FILL;
                    vm->bridge.canvas_draw_rect(vm->bridge.user_data, cnv, l, t, r, b, &pst);
                }
            }
            return 1;
        }
    }

    /* GradientDrawable */
    if (strcmp(class_desc, "Landroid/graphics/drawable/GradientDrawable;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l &&
                args[1].v.l->kind == ART_OBJ_ARRAY && args[1].v.l->array_len > 0) {
                art_obj_set_field(this_obj, "__color", args[1].v.l->array_data[0]);
                art_obj_set_field(this_obj, "__hasColor", art_val_int(1));
            }
            return 1;
        }
        if (strcmp(method_name, "setColor") == 0 && this_obj && arg_count >= 1) {
            if (args[0].kind == ART_VAL_INT) {
                art_obj_set_field(this_obj, "__color", args[0]);
                art_obj_set_field(this_obj, "__hasColor", art_val_int(1));
            } else if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t dc = art_val_int(0);
                if (art_obj_get_field(args[0].v.l, "__defaultColor", &dc) == 0) {
                    art_obj_set_field(this_obj, "__color", dc);
                    art_obj_set_field(this_obj, "__hasColor", art_val_int(1));
                }
            }
            return 1;
        }
        if (strcmp(method_name, "setColors") == 0 && this_obj && arg_count >= 1 &&
            args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
            args[0].v.l->kind == ART_OBJ_ARRAY && args[0].v.l->array_len > 0) {
            art_obj_set_field(this_obj, "__color", args[0].v.l->array_data[0]);
            art_obj_set_field(this_obj, "__hasColor", art_val_int(1));
            return 1;
        }
        if (strcmp(method_name, "setCornerRadius") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__cornerRadius", art_val_float(args[0].v.f));
            return 1;
        }
        if (strcmp(method_name, "setCornerRadii") == 0 && this_obj && arg_count >= 1) {
            float cr = (args[0].kind == ART_VAL_OBJECT) ? drawable_extract_first_radius(args[0].v.l) : 0.0f;
            art_obj_set_field(this_obj, "__cornerRadius", art_val_float(cr));
            return 1;
        }
        if (strcmp(method_name, "setStroke") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "__strokeWidth", args[0]);
            if (args[1].kind == ART_VAL_INT) {
                art_obj_set_field(this_obj, "__strokeColor", args[1]);
            } else if (args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                art_value_t dc = art_val_int(0);
                if (art_obj_get_field(args[1].v.l, "__defaultColor", &dc) == 0) {
                    art_obj_set_field(this_obj, "__strokeColor", dc);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "setShape") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__gdShape", args[0]);
            return 1;
        }
        if (strcmp(method_name, "setSize") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "__intrinsicW", args[0]);
            art_obj_set_field(this_obj, "__intrinsicH", args[1]);
            return 1;
        }
        if (strcmp(method_name, "setPadding") == 0 && this_obj && arg_count >= 4) {
            art_object_t *rc = art_vm_new_object(vm, "Landroid/graphics/Rect;");
            if (rc) {
                art_obj_set_field(rc, "left", args[0]);
                art_obj_set_field(rc, "top", args[1]);
                art_obj_set_field(rc, "right", args[2]);
                art_obj_set_field(rc, "bottom", args[3]);
                art_obj_set_field(this_obj, "__padding", art_val_obj(rc));
            }
            return 1;
        }
        if (strcmp(method_name, "setGradientType") == 0 ||
            strcmp(method_name, "setOrientation") == 0 ||
            strcmp(method_name, "setUseLevel") == 0 ||
            strcmp(method_name, "setGradientRadius") == 0) {
            return 1;
        }
        if (strcmp(method_name, "draw") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            void *cnv = args[0].v.l->native_peer;
            float l, t, r, b;
            if (cnv && vm->has_bridge && drawable_get_bounds_f(this_obj, &l, &t, &r, &b)) {
                art_value_t cv = art_val_int(0), hcv = art_val_int(0), shv = art_val_int(0);
                art_value_t crv = art_val_float(0.0f), swv = art_val_int(0), scv = art_val_int(0);
                art_obj_get_field(this_obj, "__color", &cv);
                art_obj_get_field(this_obj, "__hasColor", &hcv);
                art_obj_get_field(this_obj, "__gdShape", &shv);
                art_obj_get_field(this_obj, "__cornerRadius", &crv);
                art_obj_get_field(this_obj, "__strokeWidth", &swv);
                art_obj_get_field(this_obj, "__strokeColor", &scv);
                uint32_t col = drawable_modulate_alpha((uint32_t)cv.v.i, this_obj);
                if (hcv.v.i && (col >> 24) != 0U) {
                    art_paint_state_t pst;
                    paint_extract_state(NULL, &pst);
                    pst.color = col;
                    pst.style = ART_PAINT_STYLE_FILL;
                    if (shv.v.i == 1 && vm->bridge.canvas_draw_oval) {
                        vm->bridge.canvas_draw_oval(vm->bridge.user_data, cnv, l, t, r, b, &pst);
                    } else if (crv.v.f > 0.5f && vm->bridge.canvas_draw_round_rect) {
                        vm->bridge.canvas_draw_round_rect(vm->bridge.user_data, cnv, l, t, r, b, crv.v.f, crv.v.f, &pst);
                    } else if (vm->bridge.canvas_draw_rect) {
                        vm->bridge.canvas_draw_rect(vm->bridge.user_data, cnv, l, t, r, b, &pst);
                    }
                }
                uint32_t scol = drawable_modulate_alpha((uint32_t)scv.v.i, this_obj);
                if (swv.v.i > 0 && (scol >> 24) != 0U) {
                    art_paint_state_t pst;
                    paint_extract_state(NULL, &pst);
                    pst.color = scol;
                    pst.style = ART_PAINT_STYLE_STROKE;
                    pst.stroke_width = (float)swv.v.i;
                    if (shv.v.i == 1 && vm->bridge.canvas_draw_oval) {
                        vm->bridge.canvas_draw_oval(vm->bridge.user_data, cnv, l, t, r, b, &pst);
                    } else if (crv.v.f > 0.5f && vm->bridge.canvas_draw_round_rect) {
                        vm->bridge.canvas_draw_round_rect(vm->bridge.user_data, cnv, l, t, r, b, crv.v.f, crv.v.f, &pst);
                    } else if (vm->bridge.canvas_draw_rect) {
                        vm->bridge.canvas_draw_rect(vm->bridge.user_data, cnv, l, t, r, b, &pst);
                    }
                }
            }
            return 1;
        }
    }

    /* BitmapDrawable & NinePatchDrawable */
    if (strcmp(class_desc, "Landroid/graphics/drawable/BitmapDrawable;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/NinePatchDrawable;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count == 1) art_obj_set_field(this_obj, "__bitmap", args[0]);
            else if (arg_count >= 2) art_obj_set_field(this_obj, "__bitmap", args[1]);
            if (arg_count >= 4 && args[3].kind == ART_VAL_OBJECT && args[3].v.l) {
                art_obj_set_field(this_obj, "__padding", args[3]);
            }
            return 1;
        }
        if (strcmp(method_name, "getBitmap") == 0 && this_obj) {
            art_value_t bv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__bitmap", &bv);
            if (out_ret) *out_ret = bv;
            return 1;
        }
        if (strcmp(method_name, "draw") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_value_t bv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__bitmap", &bv) == 0 && bv.v.l && bv.v.l->native_peer &&
                args[0].v.l->native_peer && vm->has_bridge && vm->bridge.canvas_draw_bitmap) {
                float dl = 0, dt = 0, dr = 48, db = 48;
                if (!drawable_get_bounds_f(this_obj, &dl, &dt, &dr, &db)) {
                    art_value_t wv = art_val_int(48), hv = art_val_int(48);
                    art_obj_get_field(bv.v.l, "__width", &wv);
                    art_obj_get_field(bv.v.l, "__height", &hv);
                    dr = (float)(wv.v.i > 0 ? wv.v.i : 48);
                    db = (float)(hv.v.i > 0 ? hv.v.i : 48);
                }
                art_paint_state_t pst;
                paint_extract_state(NULL, &pst);
                pst.color = drawable_modulate_alpha(pst.color, this_obj);
                vm->bridge.canvas_draw_bitmap(vm->bridge.user_data, args[0].v.l->native_peer,
                                              bv.v.l->native_peer, 0, 0, 0, 0, 0,
                                              dl, dt, dr, db, &pst);
            }
            return 1;
        }
    }

    /* LayerDrawable, RippleDrawable, InsetDrawable, StateListDrawable, DrawableContainer, ClipDrawable, ScaleDrawable */
    if (strcmp(class_desc, "Landroid/graphics/drawable/LayerDrawable;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/RippleDrawable;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (strcmp(class_desc, "Landroid/graphics/drawable/RippleDrawable;") == 0) {
                if (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                    art_obj_set_field(this_obj, "__drawable", args[1]);
                }
            } else if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__layers", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "getDrawable") == 0 && this_obj && arg_count >= 1) {
            art_value_t lv = art_val_obj(NULL);
            art_object_t *res = NULL;
            if (art_obj_get_field(this_obj, "__layers", &lv) == 0 && lv.v.l &&
                lv.v.l->kind == ART_OBJ_ARRAY && args[0].v.i >= 0 && args[0].v.i < lv.v.l->array_len) {
                res = lv.v.l->array_data[args[0].v.i].v.l;
            }
            if (out_ret) *out_ret = art_val_obj(res);
            return 1;
        }
        if (strcmp(method_name, "findDrawableByLayerId") == 0 && this_obj) {
            art_value_t lv = art_val_obj(NULL);
            art_object_t *res = NULL;
            if (art_obj_get_field(this_obj, "__layers", &lv) == 0 && lv.v.l &&
                lv.v.l->kind == ART_OBJ_ARRAY && lv.v.l->array_len > 0) {
                res = lv.v.l->array_data[0].v.l;
            }
            if (out_ret) *out_ret = art_val_obj(res);
            return 1;
        }
        if (strcmp(method_name, "setId") == 0 || strcmp(method_name, "setLayerInset") == 0) return 1;
        if (strcmp(method_name, "draw") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_value_t bv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__bounds", &bv);
            art_value_t dv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__drawable", &dv) == 0 && dv.v.l) {
                art_value_t dummy = art_val_void();
                if (bv.v.l) art_obj_set_field(dv.v.l, "__bounds", bv);
                (void)art_vm_invoke_resolved(vm, dv.v.l->class_desc, "draw", "(Landroid/graphics/Canvas;)V",
                                             dv.v.l, args, 1, 0, &dummy);
                return 1;
            }
            art_value_t lv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__layers", &lv) == 0 && lv.v.l && lv.v.l->kind == ART_OBJ_ARRAY) {
                for (int32_t i = 0; i < lv.v.l->array_len; i++) {
                    art_object_t *ld = lv.v.l->array_data[i].v.l;
                    if (ld) {
                        art_value_t dummy = art_val_void();
                        if (bv.v.l) art_obj_set_field(ld, "__bounds", bv);
                        (void)art_vm_invoke_resolved(vm, ld->class_desc, "draw", "(Landroid/graphics/Canvas;)V",
                                                     ld, args, 1, 0, &dummy);
                    }
                }
            }
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/graphics/drawable/InsetDrawable;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/StateListDrawable;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/DrawableContainer;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/ClipDrawable;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/ScaleDrawable;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__drawable", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "addState") == 0 && this_obj && arg_count >= 2) {
            art_value_t cur = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__drawable", &cur) != 0 || !cur.v.l) {
                art_obj_set_field(this_obj, "__drawable", args[1]);
            }
            return 1;
        }
        if (strcmp(method_name, "setDrawable") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__drawable", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getDrawable") == 0 && this_obj) {
            art_value_t dv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__drawable", &dv);
            if (out_ret) *out_ret = dv;
            return 1;
        }
        if (strcmp(method_name, "draw") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_value_t dv = art_val_obj(NULL), bv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__drawable", &dv) == 0 && dv.v.l) {
                if (art_obj_get_field(this_obj, "__bounds", &bv) == 0 && bv.v.l) {
                    art_obj_set_field(dv.v.l, "__bounds", bv);
                }
                art_value_t dummy = art_val_void();
                (void)art_vm_invoke_resolved(vm, dv.v.l->class_desc, "draw", "(Landroid/graphics/Canvas;)V",
                                             dv.v.l, args, 1, 0, &dummy);
            }
            return 1;
        }
    }

    /* Base Drawable (fallback for all Drawable subclasses) */
    if (strcmp(class_desc, "Landroid/graphics/drawable/Drawable;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "setBounds") == 0 && this_obj) {
            art_object_t *rc = NULL;
            if (arg_count >= 4) {
                rc = art_vm_new_object(vm, "Landroid/graphics/Rect;");
                if (rc) {
                    art_obj_set_field(rc, "left", args[0]);
                    art_obj_set_field(rc, "top", args[1]);
                    art_obj_set_field(rc, "right", args[2]);
                    art_obj_set_field(rc, "bottom", args[3]);
                }
            } else if (arg_count >= 1 && args[0].v.l) {
                int l, t, r, b;
                rect_get_i(args[0].v.l, &l, &t, &r, &b);
                rc = art_vm_new_object(vm, "Landroid/graphics/Rect;");
                if (rc) {
                    art_obj_set_field(rc, "left", art_val_int(l));
                    art_obj_set_field(rc, "top", art_val_int(t));
                    art_obj_set_field(rc, "right", art_val_int(r));
                    art_obj_set_field(rc, "bottom", art_val_int(b));
                }
            }
            if (rc) {
                art_obj_set_field(this_obj, "__bounds", art_val_obj(rc));
                if (art_vm_find_dex_method(vm, this_obj->class_desc, "onBoundsChange",
                                           "(Landroid/graphics/Rect;)V", 1) != NULL) {
                    art_value_t ba = art_val_obj(rc);
                    art_value_t dummy = art_val_void();
                    (void)art_vm_invoke_resolved(vm, this_obj->class_desc, "onBoundsChange",
                                                 "(Landroid/graphics/Rect;)V",
                                                 this_obj, &ba, 1, 0, &dummy);
                }
            }
            return 1;
        }
        if ((strcmp(method_name, "getBounds") == 0 ||
             strcmp(method_name, "getDirtyBounds") == 0 ||
             strcmp(method_name, "copyBounds") == 0) && this_obj) {
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__bounds", &rv) != 0 || !rv.v.l) {
                rv = art_val_obj(art_vm_new_object(vm, "Landroid/graphics/Rect;"));
                art_obj_set_field(this_obj, "__bounds", rv);
            }
            if (strcmp(method_name, "copyBounds") == 0 && arg_count >= 1 && args[0].v.l) {
                int l, t, r, b;
                rect_get_i(rv.v.l, &l, &t, &r, &b);
                art_obj_set_field(args[0].v.l, "left", art_val_int(l));
                art_obj_set_field(args[0].v.l, "top", art_val_int(t));
                art_obj_set_field(args[0].v.l, "right", art_val_int(r));
                art_obj_set_field(args[0].v.l, "bottom", art_val_int(b));
                return 1;
            }
            if (out_ret) *out_ret = rv;
            return 1;
        }
        if (strcmp(method_name, "setAlpha") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__alpha", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getAlpha") == 0 && this_obj) {
            art_value_t av = art_val_int(255);
            art_obj_get_field(this_obj, "__alpha", &av);
            if (out_ret) *out_ret = av;
            return 1;
        }
        if (strcmp(method_name, "setColorFilter") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__colorFilter", args[0]);
            return 1;
        }
        if (strcmp(method_name, "clearColorFilter") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__colorFilter", art_val_obj(NULL));
            return 1;
        }
        if (strcmp(method_name, "getColorFilter") == 0 && this_obj) {
            art_value_t cf = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__colorFilter", &cf);
            if (out_ret) *out_ret = cf;
            return 1;
        }
        if (strcmp(method_name, "setCallback") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__callback", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getCallback") == 0 && this_obj) {
            art_value_t cb = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__callback", &cb);
            if (out_ret) *out_ret = cb;
            return 1;
        }
        if (strcmp(method_name, "invalidateSelf") == 0 && this_obj) {
            art_value_t cb = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__callback", &cb) == 0 && cb.v.l) {
                art_value_t da = art_val_obj(this_obj);
                art_value_t dummy = art_val_void();
                (void)art_vm_invoke_resolved(vm, cb.v.l->class_desc, "invalidateDrawable",
                                             "(Landroid/graphics/drawable/Drawable;)V",
                                             cb.v.l, &da, 1, 0, &dummy);
            }
            return 1;
        }
        if (strcmp(method_name, "scheduleSelf") == 0 && this_obj && arg_count >= 2) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                int64_t delay = args[1].v.j - art_vm_now_ms();
                art_vm_post_message(vm, NULL, args[0].v.l, NULL, 0, delay > 0 ? delay : 0);
            }
            return 1;
        }
        if (strcmp(method_name, "unscheduleSelf") == 0) return 1;
        if (strcmp(method_name, "mutate") == 0 || strcmp(method_name, "getCurrent") == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "getIntrinsicWidth") == 0 ||
             strcmp(method_name, "getIntrinsicHeight") == 0) && this_obj) {
            int is_w = (strcmp(method_name, "getIntrinsicWidth") == 0);
            art_value_t iv = art_val_int(-1);
            if (art_obj_get_field(this_obj, is_w ? "__intrinsicW" : "__intrinsicH", &iv) == 0) {
                if (out_ret) *out_ret = iv;
                return 1;
            }
            art_value_t bv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__bitmap", &bv) == 0 && bv.v.l) {
                art_value_t dv = art_val_int(48);
                art_obj_get_field(bv.v.l, is_w ? "__width" : "__height", &dv);
                if (out_ret) *out_ret = dv;
                return 1;
            }
            if (out_ret) *out_ret = art_val_int(-1);
            return 1;
        }
        if (strcmp(method_name, "getMinimumWidth") == 0 || strcmp(method_name, "getMinimumHeight") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getPadding") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_value_t pv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__padding", &pv) == 0 && pv.v.l) {
                int l, t, r, b;
                rect_get_i(pv.v.l, &l, &t, &r, &b);
                art_obj_set_field(args[0].v.l, "left", art_val_int(l));
                art_obj_set_field(args[0].v.l, "top", art_val_int(t));
                art_obj_set_field(args[0].v.l, "right", art_val_int(r));
                art_obj_set_field(args[0].v.l, "bottom", art_val_int(b));
                if (out_ret) *out_ret = art_val_int((l | t | r | b) != 0 ? 1 : 0);
                return 1;
            }
            art_obj_set_field(args[0].v.l, "left", art_val_int(0));
            art_obj_set_field(args[0].v.l, "top", art_val_int(0));
            art_obj_set_field(args[0].v.l, "right", art_val_int(0));
            art_obj_set_field(args[0].v.l, "bottom", art_val_int(0));
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getState") == 0 && this_obj) {
            art_value_t sv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__state", &sv) != 0 || !sv.v.l) {
                sv = art_val_obj(art_vm_new_array(vm, "[I", 0));
                art_obj_set_field(this_obj, "__state", sv);
            }
            if (out_ret) *out_ret = sv;
            return 1;
        }
        if (strcmp(method_name, "setState") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__state", args[0]);
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "setLevel") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__level", args[0]);
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getLevel") == 0 && this_obj) {
            art_value_t lv = art_val_int(0);
            art_obj_get_field(this_obj, "__level", &lv);
            if (out_ret) *out_ret = lv;
            return 1;
        }
        if (strcmp(method_name, "isVisible") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getOpacity") == 0) {
            if (out_ret) *out_ret = art_val_int(-3); /* PixelFormat.TRANSLUCENT */
            return 1;
        }
        if (strcmp(method_name, "resolveOpacity") == 0 && arg_count >= 2) {
            int32_t op = (args[0].v.i == args[1].v.i) ? args[0].v.i : -3;
            if (out_ret) *out_ret = art_val_int(op);
            return 1;
        }
        if (strcmp(method_name, "isStateful") == 0 ||
            strcmp(method_name, "setVisible") == 0 ||
            strcmp(method_name, "canApplyTheme") == 0 ||
            strcmp(method_name, "isAutoMirrored") == 0 ||
            strcmp(method_name, "isFilterBitmap") == 0 ||
            strcmp(method_name, "isProjected") == 0 ||
            strcmp(method_name, "hasFocusStateSpecified") == 0 ||
            strcmp(method_name, "onStateChange") == 0 ||
            strcmp(method_name, "onLevelChange") == 0 ||
            strcmp(method_name, "onLayoutDirectionChanged") == 0 ||
            strcmp(method_name, "getChangingConfigurations") == 0 ||
            strcmp(method_name, "getLayoutDirection") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getConstantState") == 0 ||
            strcmp(method_name, "getTransparentRegion") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "setTint") == 0 ||
            strcmp(method_name, "setTintList") == 0 ||
            strcmp(method_name, "setTintMode") == 0 ||
            strcmp(method_name, "setTintBlendMode") == 0 ||
            strcmp(method_name, "setAutoMirrored") == 0 ||
            strcmp(method_name, "setFilterBitmap") == 0 ||
            strcmp(method_name, "setDither") == 0 ||
            strcmp(method_name, "setHotspot") == 0 ||
            strcmp(method_name, "setHotspotBounds") == 0 ||
            strcmp(method_name, "getHotspotBounds") == 0 ||
            strcmp(method_name, "setChangingConfigurations") == 0 ||
            strcmp(method_name, "setLayoutDirection") == 0 ||
            strcmp(method_name, "jumpToCurrentState") == 0 ||
            strcmp(method_name, "applyTheme") == 0 ||
            strcmp(method_name, "getOutline") == 0 ||
            strcmp(method_name, "onBoundsChange") == 0 ||
            strcmp(method_name, "inflate") == 0 ||
            strcmp(method_name, "draw") == 0) {
            return 1;
        }
    }
    return 0;
}

/* --- Main Graphics, Surface, Resources, Input Dispatcher --- */

int art_graphics_invoke(art_vm_t *vm,
                        const char *class_desc,
                        const char *method_name,
                        const char *method_sig,
                        art_object_t *this_obj,
                        const art_value_t *args,
                        int arg_count,
                        art_value_t *out_ret) {
    (void)method_sig;

    /* === 1. android.view.SurfaceHolder & Surface === */
    if (strcmp(class_desc, "Landroid/view/SurfaceHolder;") == 0) {
        art_value_t vv = art_val_obj(NULL);
        if (this_obj) art_obj_get_field(this_obj, "__view", &vv);
        art_object_t *view_obj = vv.v.l;
        void *view_peer = view_obj ? view_obj->native_peer : NULL;

        if (strcmp(method_name, "addCallback") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            if (this_obj->map_count >= this_obj->map_cap) {
                size_t ncap = this_obj->map_cap ? this_obj->map_cap * 2 : 4;
                art_value_t *nv = (art_value_t *)realloc(this_obj->map_vals, ncap * sizeof(art_value_t));
                if (nv) { this_obj->map_vals = nv; this_obj->map_cap = ncap; }
            }
            if (this_obj->map_count < this_obj->map_cap) {
                this_obj->map_vals[this_obj->map_count++] = args[0];
            }
            if (vm->has_bridge && vm->bridge.surface_add_callback) {
                vm->bridge.surface_add_callback(vm->bridge.user_data, view_peer, this_obj, args[0].v.l);
            }
            return 1;
        }
        if (strcmp(method_name, "removeCallback") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (this_obj->map_vals[i].v.l == args[0].v.l) {
                    this_obj->map_vals[i] = art_val_obj(NULL);
                }
            }
            if (vm->has_bridge && vm->bridge.surface_remove_callback) {
                vm->bridge.surface_remove_callback(vm->bridge.user_data, view_peer, args[0].v.l);
            }
            return 1;
        }
        if (strcmp(method_name, "getSurface") == 0) {
            art_object_t *sf = art_vm_new_object(vm, "Landroid/view/Surface;");
            art_obj_set_field(sf, "__valid", art_val_int(1));
            if (out_ret) *out_ret = art_val_obj(sf);
            return 1;
        }
        if (strcmp(method_name, "lockCanvas") == 0) {
            int has_dirty = 0, l = 0, t = 0, r = 0, b = 0;
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                has_dirty = 1;
                rect_get_i(args[0].v.l, &l, &t, &r, &b);
            }
            void *cnv_peer = NULL;
            if (vm->has_bridge && vm->bridge.surface_lock_canvas) {
                cnv_peer = vm->bridge.surface_lock_canvas(vm->bridge.user_data, view_peer,
                                                          has_dirty, l, t, r, b);
            }
            art_object_t *cnv = art_vm_new_object(vm, "Landroid/graphics/Canvas;");
            if (cnv) {
                cnv->native_peer = cnv_peer;
                art_obj_set_field(cnv, "__borrowed", art_val_int(1));
                art_obj_set_field(cnv, "__holder", art_val_obj(this_obj));
                int sw = 0, sh = 0;
                if (vm->has_bridge && vm->bridge.surface_get_size) {
                    vm->bridge.surface_get_size(vm->bridge.user_data, view_peer, &sw, &sh);
                }
                if (sw <= 0 || sh <= 0) {
                    art_value_t wv = art_val_int(1440), hv = art_val_int(1248);
                    if (this_obj) {
                        art_obj_get_field(this_obj, "__width", &wv);
                        art_obj_get_field(this_obj, "__height", &hv);
                    }
                    sw = wv.v.i > 0 ? wv.v.i : 1440;
                    sh = hv.v.i > 0 ? hv.v.i : 1248;
                }
                art_obj_set_field(cnv, "__width", art_val_int(sw));
                art_obj_set_field(cnv, "__height", art_val_int(sh));
            }
            if (out_ret) *out_ret = art_val_obj(cnv);
            return 1;
        }
        if (strcmp(method_name, "unlockCanvasAndPost") == 0 && arg_count >= 1 && args[0].v.l) {
            if (vm->has_bridge && vm->bridge.surface_unlock_canvas_and_post) {
                vm->bridge.surface_unlock_canvas_and_post(vm->bridge.user_data, view_peer,
                                                          args[0].v.l->native_peer);
            }
            return 1;
        }
        if (strcmp(method_name, "getSurfaceFrame") == 0) {
            int sw = 1440, sh = 1248;
            if (vm->has_bridge && vm->bridge.surface_get_size) {
                vm->bridge.surface_get_size(vm->bridge.user_data, view_peer, &sw, &sh);
            }
            art_object_t *rc = art_vm_new_object(vm, "Landroid/graphics/Rect;");
            art_obj_set_field(rc, "left", art_val_int(0));
            art_obj_set_field(rc, "top", art_val_int(0));
            art_obj_set_field(rc, "right", art_val_int(sw));
            art_obj_set_field(rc, "bottom", art_val_int(sh));
            if (out_ret) *out_ret = art_val_obj(rc);
            return 1;
        }
        if (strcmp(method_name, "setFormat") == 0 || strcmp(method_name, "setType") == 0 ||
            strcmp(method_name, "setFixedSize") == 0 || strcmp(method_name, "setSizeFromLayout") == 0 ||
            strcmp(method_name, "setKeepScreenOn") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/view/Surface;") == 0) {
        if (strcmp(method_name, "isValid") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "release") == 0) return 1;
    }

    if (strcmp(class_desc, "Landroid/view/Choreographer;") == 0) {
        if (strcmp(method_name, "getInstance") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, class_desc));
            return 1;
        }
        if (strcmp(method_name, "postFrameCallback") == 0 && arg_count >= 1 && args[0].v.l) {
            art_vm_add_frame_callback(vm, args[0].v.l, 0);
            return 1;
        }
        if (strcmp(method_name, "postFrameCallbackDelayed") == 0 && arg_count >= 2 && args[0].v.l) {
            int64_t d = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
            art_vm_add_frame_callback(vm, args[0].v.l, d);
            return 1;
        }
        if (strcmp(method_name, "removeFrameCallback") == 0 && arg_count >= 1 && args[0].v.l) {
            art_vm_remove_frame_callback(vm, args[0].v.l);
            return 1;
        }
    }

    /* === 2. android.graphics.Paint & TextPaint & Typeface === */
    if (strcmp(class_desc, "Landroid/graphics/Paint;") == 0 ||
        strcmp(class_desc, "Landroid/text/TextPaint;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state((arg_count >= 1 && args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL, &st);
            if (arg_count >= 1 && args[0].kind == ART_VAL_INT) st.flags = args[0].v.i;
            art_obj_set_field(this_obj, "__color", art_val_int((int32_t)st.color));
            art_obj_set_field(this_obj, "__strokeW", art_val_float(st.stroke_width));
            art_obj_set_field(this_obj, "__textSize", art_val_float(st.text_size));
            art_obj_set_field(this_obj, "__style", art_val_int(st.style));
            art_obj_set_field(this_obj, "__align", art_val_int(st.text_align));
            art_obj_set_field(this_obj, "__flags", art_val_int(st.flags));
            return 1;
        }
        if (strcmp(method_name, "set") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_paint_state_t st;
            paint_extract_state(args[0].v.l, &st);
            art_obj_set_field(this_obj, "__color", art_val_int((int32_t)st.color));
            art_obj_set_field(this_obj, "__strokeW", art_val_float(st.stroke_width));
            art_obj_set_field(this_obj, "__textSize", art_val_float(st.text_size));
            art_obj_set_field(this_obj, "__style", art_val_int(st.style));
            art_obj_set_field(this_obj, "__align", art_val_int(st.text_align));
            art_obj_set_field(this_obj, "__flags", art_val_int(st.flags));
            const char *cp_fields[] = {
                "__typeface", "__letterSpacing", "__wordSpacing",
                "__textScaleX", "__textSkewX", "__startHyphenEdit", "__endHyphenEdit",
                "bgColor", "baselineShift", "linkColor", "density"
            };
            for (size_t fi = 0; fi < sizeof(cp_fields) / sizeof(cp_fields[0]); fi++) {
                art_value_t fv;
                if (art_obj_get_field(args[0].v.l, cp_fields[fi], &fv) == 0) {
                    art_obj_set_field(this_obj, cp_fields[fi], fv);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "getNativeInstance") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_long((int64_t)(uintptr_t)this_obj);
            return 1;
        }
        if (strcmp(method_name, "setColor") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__color", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getColor") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (out_ret) *out_ret = art_val_int((int32_t)st.color);
            return 1;
        }
        if (strcmp(method_name, "setAlpha") == 0 && this_obj && arg_count >= 1) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            uint32_t c = (st.color & 0x00FFFFFFU) | ((uint32_t)(args[0].v.i & 0xFF) << 24);
            art_obj_set_field(this_obj, "__color", art_val_int((int32_t)c));
            return 1;
        }
        if (strcmp(method_name, "getAlpha") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (out_ret) *out_ret = art_val_int((int32_t)((st.color >> 24) & 0xFFU));
            return 1;
        }
        if (strcmp(method_name, "setARGB") == 0 && this_obj && arg_count >= 4) {
            uint32_t c = ((uint32_t)(args[0].v.i & 0xFF) << 24) |
                         ((uint32_t)(args[1].v.i & 0xFF) << 16) |
                         ((uint32_t)(args[2].v.i & 0xFF) << 8)  |
                          (uint32_t)(args[3].v.i & 0xFF);
            art_obj_set_field(this_obj, "__color", art_val_int((int32_t)c));
            return 1;
        }
        if (strcmp(method_name, "setStrokeWidth") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__strokeW", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getStrokeWidth") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (out_ret) *out_ret = art_val_float(st.stroke_width);
            return 1;
        }
        if (strcmp(method_name, "setTextSize") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__textSize", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getTextSize") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (out_ret) *out_ret = art_val_float(st.text_size);
            return 1;
        }
        if (strcmp(method_name, "setStyle") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_value_t ov = art_val_int(0);
            art_obj_get_field(args[0].v.l, "__ordinal", &ov);
            art_obj_set_field(this_obj, "__style", ov);
            return 1;
        }
        if (strcmp(method_name, "setTextAlign") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_value_t ov = art_val_int(0);
            art_obj_get_field(args[0].v.l, "__ordinal", &ov);
            art_obj_set_field(this_obj, "__align", ov);
            return 1;
        }
        if (strcmp(method_name, "setAntiAlias") == 0 && this_obj && arg_count >= 1) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (args[0].v.i) st.flags |= ART_PAINT_FLAG_AA; else st.flags &= ~ART_PAINT_FLAG_AA;
            art_obj_set_field(this_obj, "__flags", art_val_int(st.flags));
            return 1;
        }
        if (strcmp(method_name, "setFakeBoldText") == 0 && this_obj && arg_count >= 1) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (args[0].v.i) st.flags |= ART_PAINT_FLAG_FAKE_BOLD; else st.flags &= ~ART_PAINT_FLAG_FAKE_BOLD;
            art_obj_set_field(this_obj, "__flags", art_val_int(st.flags));
            return 1;
        }
        if (strcmp(method_name, "setUnderlineText") == 0 && this_obj && arg_count >= 1) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (args[0].v.i) st.flags |= ART_PAINT_FLAG_UNDERLINE; else st.flags &= ~ART_PAINT_FLAG_UNDERLINE;
            art_obj_set_field(this_obj, "__flags", art_val_int(st.flags));
            return 1;
        }
        if (strcmp(method_name, "setTypeface") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__typeface", args[0]);
            if (args[0].v.l) {
                art_value_t sv = art_val_int(0);
                if (art_obj_get_field(args[0].v.l, "__style", &sv) == 0 && (sv.v.i & 1)) {
                    art_paint_state_t st;
                    paint_extract_state(this_obj, &st);
                    st.flags |= ART_PAINT_FLAG_FAKE_BOLD;
                    art_obj_set_field(this_obj, "__flags", art_val_int(st.flags));
                }
            }
            if (out_ret) *out_ret = args[0];
            return 1;
        }
        if (strcmp(method_name, "setFilterBitmap") == 0 || strcmp(method_name, "setDither") == 0 ||
            strcmp(method_name, "setSubpixelText") == 0 || strcmp(method_name, "setXfermode") == 0 ||
            strcmp(method_name, "setColorFilter") == 0 || strcmp(method_name, "setShader") == 0 ||
            strcmp(method_name, "setShadowLayer") == 0) {
            if (out_ret && arg_count >= 1) *out_ret = args[0];
            return 1;
        }
        if (strcmp(method_name, "measureText") == 0 && arg_count >= 1) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            const char *txt = NULL;
            char *tmp_buf = NULL;
            size_t len = 0;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (args[0].v.l->kind == ART_OBJ_ARRAY) {
                    int idx = (arg_count >= 2) ? args[1].v.i : 0;
                    int cnt = (arg_count >= 3) ? args[2].v.i : (args[0].v.l->array_len - idx);
                    if (idx < 0) idx = 0;
                    if (cnt < 0) cnt = 0;
                    if (idx + cnt > args[0].v.l->array_len) cnt = args[0].v.l->array_len - idx;
                    tmp_buf = (char *)malloc((size_t)cnt + 1);
                    if (tmp_buf) {
                        for (int i = 0; i < cnt; i++) {
                            int ch = args[0].v.l->array_data[idx + i].v.i;
                            tmp_buf[i] = (ch >= 32 && ch < 127) ? (char)ch : '?';
                        }
                        tmp_buf[cnt] = '\0';
                        txt = tmp_buf;
                        len = (size_t)cnt;
                    }
                } else {
                    const char *s = art_obj_get_string(args[0].v.l);
                    if (s) {
                        size_t slen = strlen(s);
                        size_t st_i = (arg_count >= 3 && args[1].v.i > 0) ? (size_t)args[1].v.i : 0;
                        size_t en_i = (arg_count >= 3 && args[2].v.i >= 0) ? (size_t)args[2].v.i : slen;
                        if (st_i > slen) st_i = slen;
                        if (en_i > slen) en_i = slen;
                        if (en_i < st_i) en_i = st_i;
                        txt = s + st_i;
                        len = en_i - st_i;
                    }
                }
            }
            float w = 0.0f;
            if (txt && len > 0) {
                if (vm->has_bridge && vm->bridge.paint_measure_text) {
                    w = vm->bridge.paint_measure_text(vm->bridge.user_data, &st, txt, len);
                } else {
                    w = (float)len * st.text_size * 0.55f;
                }
            }
            free(tmp_buf);
            if (out_ret) *out_ret = art_val_float(w);
            return 1;
        }
        if (strcmp(method_name, "ascent") == 0 || strcmp(method_name, "descent") == 0) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            art_font_metrics_t fm;
            if (vm->has_bridge && vm->bridge.paint_get_font_metrics) {
                vm->bridge.paint_get_font_metrics(vm->bridge.user_data, &st, &fm);
            } else {
                fm.top = -st.text_size * 0.95f;
                fm.ascent = -st.text_size * 0.80f;
                fm.descent = st.text_size * 0.22f;
                fm.bottom = st.text_size * 0.28f;
                fm.leading = 0.0f;
            }
            if (out_ret) *out_ret = art_val_float(strcmp(method_name, "ascent") == 0 ? fm.ascent : fm.descent);
            return 1;
        }
        if (strcmp(method_name, "getFontMetrics") == 0 || strcmp(method_name, "getFontMetricsInt") == 0) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            art_font_metrics_t fm;
            if (vm->has_bridge && vm->bridge.paint_get_font_metrics) {
                vm->bridge.paint_get_font_metrics(vm->bridge.user_data, &st, &fm);
            } else {
                fm.top = -st.text_size * 0.95f;
                fm.ascent = -st.text_size * 0.80f;
                fm.descent = st.text_size * 0.22f;
                fm.bottom = st.text_size * 0.28f;
                fm.leading = 0.0f;
            }
            int is_int = (strcmp(method_name, "getFontMetricsInt") == 0);
            art_object_t *fmo = (arg_count >= 1 && args[0].v.l) ? args[0].v.l
                                : art_vm_new_object(vm, is_int ? "Landroid/graphics/Paint$FontMetricsInt;"
                                                               : "Landroid/graphics/Paint$FontMetrics;");
            if (fmo) {
                if (is_int) {
                    art_obj_set_field(fmo, "top", art_val_int((int32_t)fm.top));
                    art_obj_set_field(fmo, "ascent", art_val_int((int32_t)fm.ascent));
                    art_obj_set_field(fmo, "descent", art_val_int((int32_t)fm.descent));
                    art_obj_set_field(fmo, "bottom", art_val_int((int32_t)fm.bottom));
                    art_obj_set_field(fmo, "leading", art_val_int((int32_t)fm.leading));
                } else {
                    art_obj_set_field(fmo, "top", art_val_float(fm.top));
                    art_obj_set_field(fmo, "ascent", art_val_float(fm.ascent));
                    art_obj_set_field(fmo, "descent", art_val_float(fm.descent));
                    art_obj_set_field(fmo, "bottom", art_val_float(fm.bottom));
                    art_obj_set_field(fmo, "leading", art_val_float(fm.leading));
                }
            }
            if (arg_count >= 1) {
                float spacing = fm.descent - fm.ascent + fm.leading;
                if (out_ret) *out_ret = is_int ? art_val_int((int32_t)spacing) : art_val_float(spacing);
            } else {
                if (out_ret) *out_ret = art_val_obj(fmo);
            }
            return 1;
        }
        if (strcmp(method_name, "getTextBounds") == 0 && arg_count >= 4 && args[3].v.l) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            const char *s = art_obj_get_string(args[0].v.l);
            int l = 0, t = -(int)st.text_size, r = 0, b = (int)(st.text_size * 0.25f);
            if (s) {
                size_t slen = strlen(s);
                size_t si = args[1].v.i > 0 ? (size_t)args[1].v.i : 0;
                size_t ei = args[2].v.i >= 0 ? (size_t)args[2].v.i : slen;
                if (si > slen) si = slen;
                if (ei > slen) ei = slen;
                if (ei < si) ei = si;
                if (vm->has_bridge && vm->bridge.paint_get_text_bounds) {
                    vm->bridge.paint_get_text_bounds(vm->bridge.user_data, &st, s + si, ei - si, &l, &t, &r, &b);
                } else {
                    r = (int)((float)(ei - si) * st.text_size * 0.55f);
                }
            }
            art_obj_set_field(args[3].v.l, "left", art_val_int(l));
            art_obj_set_field(args[3].v.l, "top", art_val_int(t));
            art_obj_set_field(args[3].v.l, "right", art_val_int(r));
            art_obj_set_field(args[3].v.l, "bottom", art_val_int(b));
            return 1;
        }
        if (strcmp(method_name, "getTextWidths") == 0 && arg_count >= 2) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            const char *s = art_obj_get_string(args[0].v.l);
            art_object_t *wa = (arg_count >= 4) ? args[3].v.l : args[1].v.l;
            int cnt = 0;
            if (s && wa && wa->kind == ART_OBJ_ARRAY) {
                size_t len = strlen(s);
                float *wf = (float *)calloc(wa->array_len > 0 ? (size_t)wa->array_len : 1, sizeof(float));
                if (wf) {
                    if (vm->has_bridge && vm->bridge.paint_get_text_widths) {
                        cnt = vm->bridge.paint_get_text_widths(vm->bridge.user_data, &st, s, len, wf, wa->array_len);
                    } else {
                        cnt = ((int)len < wa->array_len) ? (int)len : wa->array_len;
                        for (int i = 0; i < cnt; i++) wf[i] = st.text_size * 0.55f;
                    }
                    for (int i = 0; i < cnt && i < wa->array_len; i++) wa->array_data[i] = art_val_float(wf[i]);
                    free(wf);
                }
            }
            if (out_ret) *out_ret = art_val_int(cnt);
            return 1;
        }
        if (strcmp(method_name, "breakText") == 0 && arg_count >= 3) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            const char *s = art_obj_get_string(args[0].v.l);
            float max_w = (arg_count >= 5) ? args[4].v.f : args[2].v.f;
            float mw = 0.0f;
            int n = 0;
            if (s) {
                size_t len = strlen(s);
                if (vm->has_bridge && vm->bridge.paint_break_text) {
                    n = vm->bridge.paint_break_text(vm->bridge.user_data, &st, s, len, max_w, &mw);
                } else {
                    float cw = st.text_size * 0.55f;
                    n = (cw > 0.0f) ? (int)(max_w / cw) : (int)len;
                    if (n > (int)len) n = (int)len;
                    mw = (float)n * cw;
                }
            }
            if (out_ret) *out_ret = art_val_int(n);
            return 1;
        }
        if (strcmp(method_name, "getTypeface") == 0 && this_obj) {
            art_value_t tf = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__typeface", &tf);
            if (out_ret) *out_ret = tf;
            return 1;
        }
        if (strcmp(method_name, "getFlags") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (out_ret) *out_ret = art_val_int(st.flags);
            return 1;
        }
        if (strcmp(method_name, "setFlags") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__flags", art_val_int(args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "isAntiAlias") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (out_ret) *out_ret = art_val_int((st.flags & ART_PAINT_FLAG_AA) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isFakeBoldText") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (out_ret) *out_ret = art_val_int((st.flags & ART_PAINT_FLAG_FAKE_BOLD) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isUnderlineText") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (out_ret) *out_ret = art_val_int((st.flags & ART_PAINT_FLAG_UNDERLINE) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isStrikeThruText") == 0 && this_obj) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (out_ret) *out_ret = art_val_int((st.flags & ART_PAINT_FLAG_STRIKE_THRU) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setStrikeThruText") == 0 && this_obj && arg_count >= 1) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            if (args[0].v.i) st.flags |= ART_PAINT_FLAG_STRIKE_THRU; else st.flags &= ~ART_PAINT_FLAG_STRIKE_THRU;
            art_obj_set_field(this_obj, "__flags", art_val_int(st.flags));
            return 1;
        }
        if (strcmp(method_name, "getStartHyphenEdit") == 0 && this_obj) {
            art_value_t hv = art_val_int(0);
            art_obj_get_field(this_obj, "__startHyphenEdit", &hv);
            if (out_ret) *out_ret = hv;
            return 1;
        }
        if (strcmp(method_name, "setStartHyphenEdit") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__startHyphenEdit", art_val_int(args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "getEndHyphenEdit") == 0 && this_obj) {
            art_value_t hv = art_val_int(0);
            art_obj_get_field(this_obj, "__endHyphenEdit", &hv);
            if (out_ret) *out_ret = hv;
            return 1;
        }
        if (strcmp(method_name, "setEndHyphenEdit") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__endHyphenEdit", art_val_int(args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "getLetterSpacing") == 0 && this_obj) {
            art_value_t lv = art_val_float(0.0f);
            art_obj_get_field(this_obj, "__letterSpacing", &lv);
            if (out_ret) *out_ret = lv;
            return 1;
        }
        if (strcmp(method_name, "setLetterSpacing") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__letterSpacing", art_val_float(args[0].v.f));
            return 1;
        }
        if (strcmp(method_name, "getWordSpacing") == 0 && this_obj) {
            art_value_t wv = art_val_float(0.0f);
            art_obj_get_field(this_obj, "__wordSpacing", &wv);
            if (out_ret) *out_ret = wv;
            return 1;
        }
        if (strcmp(method_name, "setWordSpacing") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__wordSpacing", art_val_float(args[0].v.f));
            return 1;
        }
        if (strcmp(method_name, "getTextScaleX") == 0 && this_obj) {
            art_value_t sv = art_val_float(1.0f);
            art_obj_get_field(this_obj, "__textScaleX", &sv);
            if (out_ret) *out_ret = sv;
            return 1;
        }
        if (strcmp(method_name, "setTextScaleX") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__textScaleX", art_val_float(args[0].v.f));
            return 1;
        }
        if (strcmp(method_name, "getTextSkewX") == 0 && this_obj) {
            art_value_t kv = art_val_float(0.0f);
            art_obj_get_field(this_obj, "__textSkewX", &kv);
            if (out_ret) *out_ret = kv;
            return 1;
        }
        if (strcmp(method_name, "setTextSkewX") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__textSkewX", art_val_float(args[0].v.f));
            return 1;
        }
        if (strcmp(method_name, "getFontFeatureSettings") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "setFontFeatureSettings") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getFontSpacing") == 0) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            art_font_metrics_t fm;
            art_paint_metrics(vm, &st, &fm);
            if (out_ret) *out_ret = art_val_float(fm.descent - fm.ascent + fm.leading);
            return 1;
        }
        if (strcmp(method_name, "getRunAdvance") == 0 && arg_count >= 7) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            int32_t start = args[1].v.i;
            int32_t end = args[2].v.i;
            int32_t off = args[6].v.i;
            if (start < 0) start = 0;
            if (end < start) end = start;
            if (off < start) off = start;
            if (off > end) off = end;
            float w = 0.0f;
            if (off > start && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (args[0].v.l->kind == ART_OBJ_ARRAY) {
                    size_t ulen = 0;
                    char *utf8 = mt_encode_u16_arr_to_utf8(args[0].v.l, start, off, &ulen);
                    if (utf8 && ulen > 0 && vm->has_bridge && vm->bridge.paint_measure_text) {
                        w = vm->bridge.paint_measure_text(vm->bridge.user_data, &st, utf8, ulen);
                    } else {
                        w = (float)(off - start) * st.text_size * 0.55f;
                    }
                    free(utf8);
                } else {
                    char *owned = NULL;
                    const char *s = art_extract_charseq_text(vm, args[0].v.l, &owned);
                    if (s) {
                        size_t b0 = utf8_byte_off_for_u16(s, start);
                        size_t b1 = utf8_byte_off_for_u16(s, off);
                        if (b1 > b0) {
                            if (vm->has_bridge && vm->bridge.paint_measure_text) {
                                w = vm->bridge.paint_measure_text(vm->bridge.user_data, &st, s + b0, b1 - b0);
                            } else {
                                w = (float)(off - start) * st.text_size * 0.55f;
                            }
                        }
                    }
                    free(owned);
                }
            }
            if (out_ret) *out_ret = art_val_float(w);
            return 1;
        }
        if (strcmp(method_name, "getTextRunAdvances") == 0 && arg_count >= 8) {
            art_paint_state_t st;
            paint_extract_state(this_obj, &st);
            float total = 0.0f;
            art_object_t *adv_arr = (args[6].kind == ART_VAL_OBJECT) ? args[6].v.l : NULL;
            int32_t adv_idx = args[7].v.i;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (args[0].v.l->kind == ART_OBJ_ARRAY) {
                    int32_t start = args[1].v.i, count = args[2].v.i;
                    if (start < 0) start = 0;
                    if (count < 0) count = 0;
                    if (start + count > args[0].v.l->array_len) count = args[0].v.l->array_len - start;
                    size_t ulen = 0;
                    char *utf8 = mt_encode_u16_arr_to_utf8(args[0].v.l, start, start + count, &ulen);
                    float *wf = (count > 0) ? (float *)calloc((size_t)count, sizeof(float)) : NULL;
                    int got = 0;
                    if (wf && utf8 && ulen > 0 && vm->has_bridge && vm->bridge.paint_get_text_widths) {
                        got = vm->bridge.paint_get_text_widths(vm->bridge.user_data, &st, utf8, ulen, wf, count);
                    }
                    for (int32_t i = 0; i < count; i++) {
                        uint16_t ch = (uint16_t)args[0].v.l->array_data[start + i].v.i;
                        float cw = (i < got) ? wf[i] : ((ch == '\n' || ch == '\r') ? 0.0f : st.text_size * 0.55f);
                        total += cw;
                        if (adv_arr && adv_arr->kind == ART_OBJ_ARRAY && adv_idx + i >= 0 && adv_idx + i < adv_arr->array_len) {
                            adv_arr->array_data[adv_idx + i] = art_val_float(cw);
                        }
                    }
                    free(wf);
                    free(utf8);
                } else {
                    int32_t start = args[1].v.i, end = args[2].v.i;
                    if (start < 0) start = 0;
                    if (end < start) end = start;
                    int32_t count = end - start;
                    char *owned = NULL;
                    const char *s = art_extract_charseq_text(vm, args[0].v.l, &owned);
                    if (s && count > 0) {
                        size_t b0 = utf8_byte_off_for_u16(s, start);
                        size_t b1 = utf8_byte_off_for_u16(s, end);
                        float *wf = (float *)calloc((size_t)count, sizeof(float));
                        int got = 0;
                        if (wf && b1 > b0 && vm->has_bridge && vm->bridge.paint_get_text_widths) {
                            got = vm->bridge.paint_get_text_widths(vm->bridge.user_data, &st, s + b0, b1 - b0, wf, count);
                        }
                        for (int32_t i = 0; i < count; i++) {
                            float cw = (i < got) ? wf[i] : st.text_size * 0.55f;
                            total += cw;
                            if (adv_arr && adv_arr->kind == ART_OBJ_ARRAY && adv_idx + i >= 0 && adv_idx + i < adv_arr->array_len) {
                                adv_arr->array_data[adv_idx + i] = art_val_float(cw);
                            }
                        }
                        free(wf);
                    }
                    free(owned);
                }
            }
            if (out_ret) *out_ret = art_val_float(total);
            return 1;
        }
        if (strcmp(method_name, "getTextRunCursor") == 0 && arg_count >= 5) {
            int32_t off = args[4].v.i;
            if (off < 0) off = 0;
            if (out_ret) *out_ret = art_val_int(off);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/graphics/Typeface;") == 0) {
        if (strcmp(method_name, "create") == 0 || strcmp(method_name, "defaultFromStyle") == 0) {
            int style = 0;
            if (arg_count == 1) style = args[0].v.i;
            else if (arg_count >= 2) style = args[1].v.i;
            art_object_t *tf = art_vm_new_object(vm, class_desc);
            art_obj_set_field(tf, "__style", art_val_int(style));
            if (out_ret) *out_ret = art_val_obj(tf);
            return 1;
        }
        if (strcmp(method_name, "getStyle") == 0 && this_obj) {
            art_value_t sv = art_val_int(0);
            art_obj_get_field(this_obj, "__style", &sv);
            if (out_ret) *out_ret = sv;
            return 1;
        }
        if (strcmp(method_name, "isBold") == 0 && this_obj) {
            art_value_t sv = art_val_int(0);
            art_obj_get_field(this_obj, "__style", &sv);
            if (out_ret) *out_ret = art_val_int((sv.v.i & 1) ? 1 : 0);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/graphics/text/MeasuredText$Builder;") == 0) {
        if (strcmp(method_name, "nInitBuilder") == 0) {
            art_mt_builder_t *b = (art_mt_builder_t *)calloc(1, sizeof(art_mt_builder_t));
            if (out_ret) *out_ret = art_val_long((int64_t)(uintptr_t)b);
            return 1;
        }
        if (strcmp(method_name, "nAddStyleRun") == 0 && arg_count >= 4) {
            art_mt_builder_t *b = (art_mt_builder_t *)(uintptr_t)args[0].v.j;
            art_object_t *paint_obj = (art_object_t *)(uintptr_t)args[1].v.j;
            if (b) {
                if (b->count >= b->cap) {
                    size_t ncap = b->cap ? b->cap * 2 : 8;
                    art_mt_run_t *nr = (art_mt_run_t *)realloc(b->runs, ncap * sizeof(art_mt_run_t));
                    if (nr) { b->runs = nr; b->cap = ncap; }
                }
                if (b->count < b->cap) {
                    art_mt_run_t *r = &b->runs[b->count++];
                    memset(r, 0, sizeof(*r));
                    r->start = args[2].v.i;
                    r->end = args[3].v.i;
                    r->is_replacement = 0;
                    paint_extract_state(paint_obj, &r->pst);
                    art_font_metrics_t fm;
                    art_paint_metrics(vm, &r->pst, &fm);
                    r->ascent = fm.ascent;
                    r->descent = fm.descent;
                }
            }
            return 1;
        }
        if (strcmp(method_name, "nAddReplacementRun") == 0 && arg_count >= 5) {
            art_mt_builder_t *b = (art_mt_builder_t *)(uintptr_t)args[0].v.j;
            art_object_t *paint_obj = (art_object_t *)(uintptr_t)args[1].v.j;
            if (b) {
                if (b->count >= b->cap) {
                    size_t ncap = b->cap ? b->cap * 2 : 8;
                    art_mt_run_t *nr = (art_mt_run_t *)realloc(b->runs, ncap * sizeof(art_mt_run_t));
                    if (nr) { b->runs = nr; b->cap = ncap; }
                }
                if (b->count < b->cap) {
                    art_mt_run_t *r = &b->runs[b->count++];
                    memset(r, 0, sizeof(*r));
                    r->start = args[2].v.i;
                    r->end = args[3].v.i;
                    r->is_replacement = 1;
                    r->repl_width = args[4].v.f;
                    paint_extract_state(paint_obj, &r->pst);
                    art_font_metrics_t fm;
                    art_paint_metrics(vm, &r->pst, &fm);
                    r->ascent = fm.ascent;
                    r->descent = fm.descent;
                }
            }
            return 1;
        }
        if (strcmp(method_name, "nBuildMeasuredText") == 0 && arg_count >= 3) {
            art_mt_builder_t *b = (art_mt_builder_t *)(uintptr_t)args[0].v.j;
            art_object_t *carr = (args[2].kind == ART_VAL_OBJECT) ? args[2].v.l : NULL;
            int32_t len = (carr && carr->kind == ART_OBJ_ARRAY) ? carr->array_len : 0;
            art_measured_text_t *mt = (art_measured_text_t *)calloc(1, sizeof(art_measured_text_t));
            if (mt) {
                mt->len = len;
                mt->text_size = 16.0f;
                mt->ascent = -12.8f;
                mt->descent = 3.52f;
                if (len > 0) {
                    mt->chars = (uint16_t *)calloc((size_t)len, sizeof(uint16_t));
                    mt->widths = (float *)calloc((size_t)len, sizeof(float));
                    if (mt->chars && mt->widths) {
                        for (int32_t i = 0; i < len; i++) {
                            mt->chars[i] = (uint16_t)carr->array_data[i].v.i;
                            mt->widths[i] = (mt->chars[i] == '\n' || mt->chars[i] == '\r') ? 0.0f : (16.0f * 0.55f);
                        }
                        if (b) {
                            int first_run = 1;
                            for (size_t ri = 0; ri < b->count; ri++) {
                                art_mt_run_t *r = &b->runs[ri];
                                int32_t rs = r->start < 0 ? 0 : r->start;
                                int32_t re = r->end > len ? len : r->end;
                                if (re <= rs) continue;
                                if (first_run) {
                                    mt->text_size = r->pst.text_size;
                                    mt->ascent = r->ascent;
                                    mt->descent = r->descent;
                                    first_run = 0;
                                } else {
                                    if (r->ascent < mt->ascent) mt->ascent = r->ascent;
                                    if (r->descent > mt->descent) mt->descent = r->descent;
                                }
                                if (r->is_replacement) {
                                    mt->widths[rs] = r->repl_width;
                                    for (int32_t k = rs + 1; k < re; k++) mt->widths[k] = 0.0f;
                                } else {
                                    int32_t span = re - rs;
                                    size_t ulen = 0;
                                    char *utf8 = mt_encode_raw_u16_to_utf8(mt->chars + rs, span, &ulen);
                                    float *wf = (float *)calloc((size_t)span, sizeof(float));
                                    int got = 0;
                                    if (wf && utf8 && ulen > 0 && vm->has_bridge && vm->bridge.paint_get_text_widths) {
                                        got = vm->bridge.paint_get_text_widths(vm->bridge.user_data, &r->pst, utf8, ulen, wf, span);
                                    }
                                    for (int32_t k = 0; k < span; k++) {
                                        uint16_t ch = mt->chars[rs + k];
                                        if (k < got) {
                                            mt->widths[rs + k] = wf[k];
                                        } else if (ch == '\n' || ch == '\r') {
                                            mt->widths[rs + k] = 0.0f;
                                        } else if (ch == ' ') {
                                            mt->widths[rs + k] = r->pst.text_size * 0.30f;
                                        } else {
                                            mt->widths[rs + k] = r->pst.text_size * 0.55f;
                                        }
                                    }
                                    free(wf);
                                    free(utf8);
                                }
                            }
                        }
                    }
                }
            }
            if (out_ret) *out_ret = art_val_long((int64_t)(uintptr_t)mt);
            return 1;
        }
        if (strcmp(method_name, "nFreeBuilder") == 0 && arg_count >= 1) {
            art_mt_builder_t *b = (art_mt_builder_t *)(uintptr_t)args[0].v.j;
            if (b) {
                free(b->runs);
                free(b);
            }
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/graphics/text/MeasuredText;") == 0) {
        if (strcmp(method_name, "nGetReleaseFunc") == 0) {
            if (out_ret) *out_ret = art_val_long(1LL);
            return 1;
        }
        if (strcmp(method_name, "nGetWidth") == 0 && arg_count >= 3) {
            art_measured_text_t *mt = (art_measured_text_t *)(uintptr_t)args[0].v.j;
            float w = 0.0f;
            if (mt && mt->widths) {
                int32_t s = args[1].v.i < 0 ? 0 : args[1].v.i;
                int32_t e = args[2].v.i > mt->len ? mt->len : args[2].v.i;
                for (int32_t i = s; i < e; i++) w += mt->widths[i];
            }
            if (out_ret) *out_ret = art_val_float(w);
            return 1;
        }
        if (strcmp(method_name, "nGetCharWidthAt") == 0 && arg_count >= 2) {
            art_measured_text_t *mt = (art_measured_text_t *)(uintptr_t)args[0].v.j;
            int32_t off = args[1].v.i;
            float w = (mt && mt->widths && off >= 0 && off < mt->len) ? mt->widths[off] : 0.0f;
            if (out_ret) *out_ret = art_val_float(w);
            return 1;
        }
        if (strcmp(method_name, "nGetBounds") == 0 && arg_count >= 5) {
            art_measured_text_t *mt = (art_measured_text_t *)(uintptr_t)args[0].v.j;
            art_object_t *rect = (args[4].kind == ART_VAL_OBJECT) ? args[4].v.l : NULL;
            float w = 0.0f;
            int32_t top = -13, bot = 4;
            if (mt) {
                if (mt->widths) {
                    int32_t s = args[2].v.i < 0 ? 0 : args[2].v.i;
                    int32_t e = args[3].v.i > mt->len ? mt->len : args[3].v.i;
                    for (int32_t i = s; i < e; i++) w += mt->widths[i];
                }
                top = (int32_t)floorf(mt->ascent);
                bot = (int32_t)ceilf(mt->descent);
            }
            if (rect) {
                art_obj_set_field(rect, "left", art_val_int(0));
                art_obj_set_field(rect, "top", art_val_int(top));
                art_obj_set_field(rect, "right", art_val_int((int32_t)ceilf(w)));
                art_obj_set_field(rect, "bottom", art_val_int(bot));
            }
            return 1;
        }
        if (strcmp(method_name, "nGetMemoryUsage") == 0 && arg_count >= 1) {
            art_measured_text_t *mt = (art_measured_text_t *)(uintptr_t)args[0].v.j;
            int32_t mem = mt ? (mt->len * (int32_t)sizeof(float)) : 0;
            if (out_ret) *out_ret = art_val_int(mem);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/graphics/text/LineBreaker;") == 0) {
        if (strcmp(method_name, "nGetReleaseFunc") == 0) {
            if (out_ret) *out_ret = art_val_long(1LL);
            return 1;
        }
        if (strcmp(method_name, "nGetReleaseResultFunc") == 0) {
            if (out_ret) *out_ret = art_val_long(2LL);
            return 1;
        }
        if (strcmp(method_name, "nInit") == 0) {
            if (out_ret) *out_ret = art_val_long(0x1001LL);
            return 1;
        }
        if (strcmp(method_name, "nComputeLineBreaks") == 0 && arg_count >= 7) {
            art_object_t *carr = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            art_measured_text_t *mt = (art_measured_text_t *)(uintptr_t)args[2].v.j;
            int32_t len = args[3].v.i;
            float firstW = args[4].v.f;
            int32_t firstCount = args[5].v.i;
            float restW = args[6].v.f;
            art_lb_result_t *res = (art_lb_result_t *)calloc(1, sizeof(art_lb_result_t));
            float asc = mt ? mt->ascent : -12.8f;
            float dsc = mt ? mt->descent : 3.52f;
            if (res && len > 0) {
                int32_t pos = 0;
                while (pos < len) {
                    float limit = (res->line_count < firstCount) ? firstW : restW;
                    if (limit <= 0.0f) limit = 1e9f;
                    float w = 0.0f;
                    int32_t last_break_idx = -1;
                    float last_break_w = 0.0f;
                    int broke = 0;
                    for (int32_t i = pos; i < len; i++) {
                        uint16_t ch = ' ';
                        if (carr && carr->kind == ART_OBJ_ARRAY && i < carr->array_len) {
                            ch = (uint16_t)carr->array_data[i].v.i;
                        } else if (mt && mt->chars && i < mt->len) {
                            ch = mt->chars[i];
                        }
                        if (ch == '\n') {
                            lb_result_push(res, i + 1, w, asc, dsc, 0);
                            pos = i + 1;
                            broke = 1;
                            break;
                        }
                        float cw = (mt && mt->widths && i < mt->len) ? mt->widths[i] : 8.8f;
                        if (w + cw > limit && i > pos) {
                            if (last_break_idx > pos) {
                                lb_result_push(res, last_break_idx, last_break_w, asc, dsc, 0);
                                pos = last_break_idx;
                            } else {
                                lb_result_push(res, i, w, asc, dsc, 0);
                                pos = i;
                            }
                            broke = 1;
                            break;
                        }
                        w += cw;
                        if (ch == ' ' || ch == '\t' || ch == '-') {
                            last_break_idx = i + 1;
                            last_break_w = (ch == '-') ? w : (w - cw);
                        }
                    }
                    if (!broke) {
                        lb_result_push(res, len, w, asc, dsc, 0);
                        pos = len;
                    }
                }
            }
            if (out_ret) *out_ret = art_val_long((int64_t)(uintptr_t)res);
            return 1;
        }
        if (strcmp(method_name, "nGetLineCount") == 0 && arg_count >= 1) {
            art_lb_result_t *res = (art_lb_result_t *)(uintptr_t)args[0].v.j;
            if (out_ret) *out_ret = art_val_int(res ? res->line_count : 0);
            return 1;
        }
        if (strcmp(method_name, "nGetLineBreakOffset") == 0 && arg_count >= 2) {
            art_lb_result_t *res = (art_lb_result_t *)(uintptr_t)args[0].v.j;
            int32_t idx = args[1].v.i;
            int32_t v = (res && res->offsets && idx >= 0 && idx < res->line_count) ? res->offsets[idx] : 0;
            if (out_ret) *out_ret = art_val_int(v);
            return 1;
        }
        if (strcmp(method_name, "nGetLineWidth") == 0 && arg_count >= 2) {
            art_lb_result_t *res = (art_lb_result_t *)(uintptr_t)args[0].v.j;
            int32_t idx = args[1].v.i;
            float v = (res && res->widths && idx >= 0 && idx < res->line_count) ? res->widths[idx] : 0.0f;
            if (out_ret) *out_ret = art_val_float(v);
            return 1;
        }
        if (strcmp(method_name, "nGetLineAscent") == 0 && arg_count >= 2) {
            art_lb_result_t *res = (art_lb_result_t *)(uintptr_t)args[0].v.j;
            int32_t idx = args[1].v.i;
            float v = (res && res->ascents && idx >= 0 && idx < res->line_count) ? res->ascents[idx] : -12.8f;
            if (out_ret) *out_ret = art_val_float(v);
            return 1;
        }
        if (strcmp(method_name, "nGetLineDescent") == 0 && arg_count >= 2) {
            art_lb_result_t *res = (art_lb_result_t *)(uintptr_t)args[0].v.j;
            int32_t idx = args[1].v.i;
            float v = (res && res->descents && idx >= 0 && idx < res->line_count) ? res->descents[idx] : 3.52f;
            if (out_ret) *out_ret = art_val_float(v);
            return 1;
        }
        if (strcmp(method_name, "nGetLineFlag") == 0 && arg_count >= 2) {
            art_lb_result_t *res = (art_lb_result_t *)(uintptr_t)args[0].v.j;
            int32_t idx = args[1].v.i;
            int32_t v = (res && res->flags && idx >= 0 && idx < res->line_count) ? res->flags[idx] : 0;
            if (out_ret) *out_ret = art_val_int(v);
            return 1;
        }
    }

    /* === 3. android.graphics.Bitmap & BitmapFactory === */
    if (strcmp(class_desc, "Landroid/graphics/Bitmap;") == 0) {
        if (strcmp(method_name, "createBitmap") == 0) {
            /* createBitmap(int w, int h, Config) */
            if (arg_count == 3 && args[0].kind == ART_VAL_INT && args[1].kind == ART_VAL_INT) {
                int w = args[0].v.i > 0 ? args[0].v.i : 1;
                int h = args[1].v.i > 0 ? args[1].v.i : 1;
                int cfg = 0;
                if (args[2].v.l) {
                    art_value_t ov = art_val_int(0);
                    art_obj_get_field(args[2].v.l, "__ordinal", &ov);
                    cfg = ov.v.i;
                }
                void *bp = (vm->has_bridge && vm->bridge.bitmap_create)
                           ? vm->bridge.bitmap_create(vm->bridge.user_data, w, h, cfg) : NULL;
                if (out_ret) *out_ret = art_val_obj(wrap_bitmap_peer(vm, bp, w, h));
                return 1;
            }
            /* createBitmap(Bitmap src, int x, int y, int w, int h[, Matrix, boolean]) */
            if (arg_count >= 5 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_object_t *src = args[0].v.l;
                int sx = args[1].v.i, sy = args[2].v.i;
                int w = args[3].v.i > 0 ? args[3].v.i : 1;
                int h = args[4].v.i > 0 ? args[4].v.i : 1;
                void *bp = (vm->has_bridge && vm->bridge.bitmap_create)
                           ? vm->bridge.bitmap_create(vm->bridge.user_data, w, h, 0) : NULL;
                if (bp && src->native_peer && vm->has_bridge &&
                    vm->bridge.canvas_create_for_bitmap && vm->bridge.canvas_draw_bitmap) {
                    void *cnv = vm->bridge.canvas_create_for_bitmap(vm->bridge.user_data, bp);
                    if (cnv) {
                        art_paint_state_t pst;
                        paint_extract_state(NULL, &pst);
                        if (arg_count >= 6 && args[5].v.l) apply_matrix_to_canvas(vm, cnv, args[5].v.l);
                        vm->bridge.canvas_draw_bitmap(vm->bridge.user_data, cnv, src->native_peer,
                                                      1, sx, sy, sx + w, sy + h,
                                                      0.0f, 0.0f, (float)w, (float)h, &pst);
                        if (vm->bridge.canvas_destroy_peer) {
                            vm->bridge.canvas_destroy_peer(vm->bridge.user_data, cnv);
                        }
                    }
                }
                if (out_ret) *out_ret = art_val_obj(wrap_bitmap_peer(vm, bp, w, h));
                return 1;
            }
            /* createBitmap(int[] colors, int w, int h, Config) */
            if (arg_count >= 4 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                args[0].v.l->kind == ART_OBJ_ARRAY) {
                int w = (arg_count >= 6) ? args[3].v.i : args[1].v.i;
                int h = (arg_count >= 6) ? args[4].v.i : args[2].v.i;
                int off = (arg_count >= 6) ? args[1].v.i : 0;
                int stride = (arg_count >= 6) ? args[2].v.i : w;
                if (w <= 0) w = 1;
                if (h <= 0) h = 1;
                void *bp = (vm->has_bridge && vm->bridge.bitmap_create)
                           ? vm->bridge.bitmap_create(vm->bridge.user_data, w, h, 0) : NULL;
                if (bp && vm->has_bridge && vm->bridge.bitmap_set_pixels) {
                    int32_t *px = (int32_t *)malloc((size_t)args[0].v.l->array_len * sizeof(int32_t));
                    if (px) {
                        for (int32_t i = 0; i < args[0].v.l->array_len; i++) px[i] = args[0].v.l->array_data[i].v.i;
                        vm->bridge.bitmap_set_pixels(vm->bridge.user_data, bp, px, off, stride, 0, 0, w, h);
                        free(px);
                    }
                }
                if (out_ret) *out_ret = art_val_obj(wrap_bitmap_peer(vm, bp, w, h));
                return 1;
            }
        }
        if (strcmp(method_name, "createScaledBitmap") == 0 && arg_count >= 3 && args[0].v.l) {
            art_object_t *src = args[0].v.l;
            int w = args[1].v.i > 0 ? args[1].v.i : 1;
            int h = args[2].v.i > 0 ? args[2].v.i : 1;
            void *bp = (vm->has_bridge && vm->bridge.bitmap_create)
                       ? vm->bridge.bitmap_create(vm->bridge.user_data, w, h, 0) : NULL;
            if (bp && src->native_peer && vm->has_bridge &&
                vm->bridge.canvas_create_for_bitmap && vm->bridge.canvas_draw_bitmap) {
                void *cnv = vm->bridge.canvas_create_for_bitmap(vm->bridge.user_data, bp);
                if (cnv) {
                    art_paint_state_t pst;
                    paint_extract_state(NULL, &pst);
                    vm->bridge.canvas_draw_bitmap(vm->bridge.user_data, cnv, src->native_peer,
                                                  0, 0, 0, 0, 0,
                                                  0.0f, 0.0f, (float)w, (float)h, &pst);
                    if (vm->bridge.canvas_destroy_peer) vm->bridge.canvas_destroy_peer(vm->bridge.user_data, cnv);
                }
            }
            if (out_ret) *out_ret = art_val_obj(wrap_bitmap_peer(vm, bp, w, h));
            return 1;
        }
        if (strcmp(method_name, "copy") == 0 && this_obj && arg_count >= 2) {
            void *bp = (vm->has_bridge && vm->bridge.bitmap_copy && this_obj->native_peer)
                       ? vm->bridge.bitmap_copy(vm->bridge.user_data, this_obj->native_peer, args[1].v.i) : NULL;
            art_value_t wv = art_val_int(1), hv = art_val_int(1);
            art_obj_get_field(this_obj, "__width", &wv);
            art_obj_get_field(this_obj, "__height", &hv);
            if (out_ret) *out_ret = art_val_obj(wrap_bitmap_peer(vm, bp, wv.v.i, hv.v.i));
            return 1;
        }
        if (strcmp(method_name, "getWidth") == 0 && this_obj) {
            int w = 1;
            if (vm->has_bridge && vm->bridge.bitmap_get_width && this_obj->native_peer) {
                w = vm->bridge.bitmap_get_width(vm->bridge.user_data, this_obj->native_peer);
            } else {
                art_value_t v = art_val_int(1);
                art_obj_get_field(this_obj, "__width", &v);
                w = v.v.i;
            }
            if (out_ret) *out_ret = art_val_int(w);
            return 1;
        }
        if (strcmp(method_name, "getHeight") == 0 && this_obj) {
            int h = 1;
            if (vm->has_bridge && vm->bridge.bitmap_get_height && this_obj->native_peer) {
                h = vm->bridge.bitmap_get_height(vm->bridge.user_data, this_obj->native_peer);
            } else {
                art_value_t v = art_val_int(1);
                art_obj_get_field(this_obj, "__height", &v);
                h = v.v.i;
            }
            if (out_ret) *out_ret = art_val_int(h);
            return 1;
        }
        if (strcmp(method_name, "getRowBytes") == 0 && this_obj) {
            int w = (vm->has_bridge && vm->bridge.bitmap_get_width && this_obj->native_peer)
                    ? vm->bridge.bitmap_get_width(vm->bridge.user_data, this_obj->native_peer) : 1;
            if (out_ret) *out_ret = art_val_int(w * 4);
            return 1;
        }
        if (strcmp(method_name, "getByteCount") == 0 && this_obj) {
            int w = (vm->has_bridge && vm->bridge.bitmap_get_width && this_obj->native_peer)
                    ? vm->bridge.bitmap_get_width(vm->bridge.user_data, this_obj->native_peer) : 1;
            int h = (vm->has_bridge && vm->bridge.bitmap_get_height && this_obj->native_peer)
                    ? vm->bridge.bitmap_get_height(vm->bridge.user_data, this_obj->native_peer) : 1;
            if (out_ret) *out_ret = art_val_int(w * h * 4);
            return 1;
        }
        if (strcmp(method_name, "getConfig") == 0) {
            if (out_ret) *out_ret = art_val_obj(make_enum_singleton(vm, "Landroid/graphics/Bitmap$Config;", "ARGB_8888", 0));
            return 1;
        }
        if (strcmp(method_name, "getPixel") == 0 && this_obj && arg_count >= 2) {
            uint32_t c = (vm->has_bridge && vm->bridge.bitmap_get_pixel && this_obj->native_peer)
                         ? vm->bridge.bitmap_get_pixel(vm->bridge.user_data, this_obj->native_peer,
                                                       args[0].v.i, args[1].v.i) : 0;
            if (out_ret) *out_ret = art_val_int((int32_t)c);
            return 1;
        }
        if (strcmp(method_name, "setPixel") == 0 && this_obj && arg_count >= 3) {
            if (vm->has_bridge && vm->bridge.bitmap_set_pixel && this_obj->native_peer) {
                vm->bridge.bitmap_set_pixel(vm->bridge.user_data, this_obj->native_peer,
                                            args[0].v.i, args[1].v.i, (uint32_t)args[2].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "getPixels") == 0 && this_obj && arg_count >= 7 && args[0].v.l) {
            art_object_t *dst = args[0].v.l;
            int off = args[1].v.i, stride = args[2].v.i;
            int x = args[3].v.i, y = args[4].v.i, w = args[5].v.i, h = args[6].v.i;
            if (dst->kind == ART_OBJ_ARRAY && dst->array_len > 0 &&
                vm->has_bridge && vm->bridge.bitmap_get_pixels && this_obj->native_peer) {
                int32_t *tmp = (int32_t *)calloc((size_t)dst->array_len, sizeof(int32_t));
                if (tmp) {
                    for (int32_t i = 0; i < dst->array_len; i++) tmp[i] = dst->array_data[i].v.i;
                    vm->bridge.bitmap_get_pixels(vm->bridge.user_data, this_obj->native_peer,
                                                 tmp, off, stride, x, y, w, h);
                    for (int32_t i = 0; i < dst->array_len; i++) {
                        dst->array_data[i] = art_val_int(tmp[i]);
                    }
                    free(tmp);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "setPixels") == 0 && this_obj && arg_count >= 7 && args[0].v.l) {
            art_object_t *src = args[0].v.l;
            int off = args[1].v.i, stride = args[2].v.i;
            int x = args[3].v.i, y = args[4].v.i, w = args[5].v.i, h = args[6].v.i;
            if (src->kind == ART_OBJ_ARRAY && src->array_len > 0 &&
                vm->has_bridge && vm->bridge.bitmap_set_pixels && this_obj->native_peer) {
                int32_t *tmp = (int32_t *)malloc((size_t)src->array_len * sizeof(int32_t));
                if (tmp) {
                    for (int32_t i = 0; i < src->array_len; i++) tmp[i] = src->array_data[i].v.i;
                    vm->bridge.bitmap_set_pixels(vm->bridge.user_data, this_obj->native_peer,
                                                 tmp, off, stride, x, y, w, h);
                    free(tmp);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "eraseColor") == 0 && this_obj && arg_count >= 1) {
            if (vm->has_bridge && vm->bridge.bitmap_erase_color && this_obj->native_peer) {
                vm->bridge.bitmap_erase_color(vm->bridge.user_data, this_obj->native_peer, (uint32_t)args[0].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "recycle") == 0 && this_obj) {
            if (vm->has_bridge && vm->bridge.bitmap_recycle && this_obj->native_peer) {
                vm->bridge.bitmap_recycle(vm->bridge.user_data, this_obj->native_peer);
                this_obj->native_peer = NULL;
            }
            art_obj_set_field(this_obj, "__recycled", art_val_int(1));
            return 1;
        }
        if (strcmp(method_name, "isRecycled") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__recycled", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "isMutable") == 0) { if (out_ret) *out_ret = art_val_int(1); return 1; }
        if (strcmp(method_name, "hasAlpha") == 0) { if (out_ret) *out_ret = art_val_int(1); return 1; }
        if (strcmp(method_name, "setHasAlpha") == 0 || strcmp(method_name, "copyPixelsFromBuffer") == 0 ||
            strcmp(method_name, "copyPixelsToBuffer") == 0) {
            return 1;
        }
        if (strcmp(method_name, "compress") == 0) { if (out_ret) *out_ret = art_val_int(1); return 1; }
    }

    if (strcmp(class_desc, "Landroid/graphics/BitmapFactory$Options;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_obj_set_field(this_obj, "inSampleSize", art_val_int(1));
            art_obj_set_field(this_obj, "inJustDecodeBounds", art_val_int(0));
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/graphics/BitmapFactory;") == 0) {
        if (strcmp(method_name, "decodeByteArray") == 0 && arg_count >= 3 && args[0].v.l) {
            art_object_t *ba = args[0].v.l;
            int off = args[1].v.i, len = args[2].v.i;
            art_object_t *opts = (arg_count >= 4) ? args[3].v.l : NULL;
            int sample = 1, just_bounds = 0;
            if (opts) {
                art_value_t sv = art_val_int(1), jv = art_val_int(0);
                if (art_obj_get_field(opts, "inSampleSize", &sv) == 0 && sv.v.i > 0) sample = sv.v.i;
                if (art_obj_get_field(opts, "inJustDecodeBounds", &jv) == 0) just_bounds = jv.v.i;
            }
            if (getenv("ART_TRACE_EXC")) {
                fprintf(stderr, "[ART_BMP] decodeByteArray len=%d off=%d jb=%d arr_len=%d\n",
                        len, off, just_bounds, ba->array_len);
            }
            art_object_t *res_bmp = NULL;
            if (off >= 0 && len > 0 && off + len <= ba->array_len) {
                uint8_t *raw = (uint8_t *)malloc((size_t)len);
                if (raw) {
                    for (int i = 0; i < len; i++) raw[i] = (uint8_t)(ba->array_data[off + i].v.i & 0xFF);
                    void *bp = (vm->has_bridge && vm->bridge.bitmap_decode_bytes)
                               ? vm->bridge.bitmap_decode_bytes(vm->bridge.user_data, raw, (size_t)len, sample) : NULL;
                    free(raw);
                    if (bp) {
                        int w = vm->bridge.bitmap_get_width ? vm->bridge.bitmap_get_width(vm->bridge.user_data, bp) : 0;
                        int h = vm->bridge.bitmap_get_height ? vm->bridge.bitmap_get_height(vm->bridge.user_data, bp) : 0;
                        if (opts) {
                            art_obj_set_field(opts, "outWidth", art_val_int(w));
                            art_obj_set_field(opts, "outHeight", art_val_int(h));
                        }
                        if (just_bounds) {
                            if (vm->bridge.bitmap_recycle) vm->bridge.bitmap_recycle(vm->bridge.user_data, bp);
                        } else {
                            res_bmp = wrap_bitmap_peer(vm, bp, w, h);
                        }
                    }
                }
            }
            if (out_ret) *out_ret = art_val_obj(res_bmp);
            return 1;
        }
        if (strcmp(method_name, "decodeStream") == 0 && arg_count >= 1 && args[0].v.l) {
            art_object_t *opts = (arg_count >= 3) ? args[2].v.l : NULL;
            int sample = 1, just_bounds = 0;
            if (opts) {
                art_value_t sv = art_val_int(1), jv = art_val_int(0);
                if (art_obj_get_field(opts, "inSampleSize", &sv) == 0 && sv.v.i > 0) sample = sv.v.i;
                if (art_obj_get_field(opts, "inJustDecodeBounds", &jv) == 0) just_bounds = jv.v.i;
            }
            size_t len = 0;
            uint8_t *raw = art_stream_read_all(vm, args[0].v.l, &len);
            if (getenv("ART_TRACE_EXC")) {
                fprintf(stderr, "[ART_BMP] decodeStream len=%zu jb=%d\n", len, just_bounds);
            }
            art_object_t *res_bmp = NULL;
            if (raw && len > 0) {
                void *bp = (vm->has_bridge && vm->bridge.bitmap_decode_bytes)
                           ? vm->bridge.bitmap_decode_bytes(vm->bridge.user_data, raw, len, sample) : NULL;
                if (bp) {
                    int w = vm->bridge.bitmap_get_width ? vm->bridge.bitmap_get_width(vm->bridge.user_data, bp) : 0;
                    int h = vm->bridge.bitmap_get_height ? vm->bridge.bitmap_get_height(vm->bridge.user_data, bp) : 0;
                    if (opts) {
                        art_obj_set_field(opts, "outWidth", art_val_int(w));
                        art_obj_set_field(opts, "outHeight", art_val_int(h));
                    }
                    if (just_bounds) {
                        if (vm->bridge.bitmap_recycle) vm->bridge.bitmap_recycle(vm->bridge.user_data, bp);
                    } else {
                        res_bmp = wrap_bitmap_peer(vm, bp, w, h);
                    }
                }
            }
            free(raw);
            if (out_ret) *out_ret = art_val_obj(res_bmp);
            return 1;
        }
        if (strcmp(method_name, "decodeFile") == 0 && arg_count >= 1 && args[0].v.l) {
            const char *path = art_obj_get_string(args[0].v.l);
            art_object_t *opts = (arg_count >= 2) ? args[1].v.l : NULL;
            int sample = 1;
            if (opts) {
                art_value_t sv = art_val_int(1);
                if (art_obj_get_field(opts, "inSampleSize", &sv) == 0 && sv.v.i > 0) sample = sv.v.i;
            }
            art_object_t *res_bmp = NULL;
            FILE *f = path ? fopen(path, "rb") : NULL;
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (sz > 0 && sz < 16 * 1024 * 1024) {
                    uint8_t *raw = (uint8_t *)malloc((size_t)sz);
                    if (raw && fread(raw, 1, (size_t)sz, f) == (size_t)sz) {
                        void *bp = (vm->has_bridge && vm->bridge.bitmap_decode_bytes)
                                   ? vm->bridge.bitmap_decode_bytes(vm->bridge.user_data, raw, (size_t)sz, sample) : NULL;
                        if (bp) res_bmp = wrap_bitmap_peer(vm, bp, 0, 0);
                    }
                    free(raw);
                }
                fclose(f);
            }
            if (out_ret) *out_ret = art_val_obj(res_bmp);
            return 1;
        }
        if (strcmp(method_name, "decodeResource") == 0 && arg_count >= 2) {
            int32_t res_id = args[1].v.i;
            void *bp = NULL;
            if (vm->has_bridge && vm->bridge.bitmap_decode_resource) {
                bp = vm->bridge.bitmap_decode_resource(vm->bridge.user_data, res_id, 1);
            }
            if (!bp && vm->owned_apk && vm->owned_res && vm->has_bridge && vm->bridge.bitmap_decode_bytes) {
                const char *ep = apk_resources_get_string(vm->owned_res, (uint32_t)res_id);
                if (ep && *ep) {
                    uint8_t *raw = NULL;
                    size_t rsz = 0;
                    if (apk_read_entry(vm->owned_apk, ep, &raw, &rsz) == 0 && raw) {
                        bp = vm->bridge.bitmap_decode_bytes(vm->bridge.user_data, raw, rsz, 1);
                        free(raw);
                    }
                }
            }
            if (out_ret) *out_ret = art_val_obj(bp ? wrap_bitmap_peer(vm, bp, 0, 0) : NULL);
            return 1;
        }
    }

    /* === 4. android.graphics.Canvas === */
    if (strcmp(class_desc, "Landroid/graphics/Canvas;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1 && args[0].v.l && args[0].v.l->native_peer &&
                vm->has_bridge && vm->bridge.canvas_create_for_bitmap) {
                this_obj->native_peer = vm->bridge.canvas_create_for_bitmap(
                    vm->bridge.user_data, args[0].v.l->native_peer);
            }
            return 1;
        }
        void *cnv = this_obj ? this_obj->native_peer : NULL;
        if (strcmp(method_name, "setBitmap") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            if (vm->has_bridge && vm->bridge.canvas_set_bitmap && cnv) {
                vm->bridge.canvas_set_bitmap(vm->bridge.user_data, cnv, args[0].v.l->native_peer);
            } else if (vm->has_bridge && vm->bridge.canvas_create_for_bitmap && args[0].v.l->native_peer) {
                this_obj->native_peer = vm->bridge.canvas_create_for_bitmap(
                    vm->bridge.user_data, args[0].v.l->native_peer);
            }
            return 1;
        }
        if (strcmp(method_name, "getWidth") == 0) {
            int w = 0;
            if (vm->has_bridge && vm->bridge.canvas_get_width && cnv) {
                w = vm->bridge.canvas_get_width(vm->bridge.user_data, cnv);
            } else if (this_obj) {
                art_value_t v = art_val_int(1440);
                art_obj_get_field(this_obj, "__width", &v);
                w = v.v.i;
            }
            if (out_ret) *out_ret = art_val_int(w);
            return 1;
        }
        if (strcmp(method_name, "getHeight") == 0) {
            int h = 0;
            if (vm->has_bridge && vm->bridge.canvas_get_height && cnv) {
                h = vm->bridge.canvas_get_height(vm->bridge.user_data, cnv);
            } else if (this_obj) {
                art_value_t v = art_val_int(1248);
                art_obj_get_field(this_obj, "__height", &v);
                h = v.v.i;
            }
            if (out_ret) *out_ret = art_val_int(h);
            return 1;
        }
        if (strcmp(method_name, "save") == 0) {
            int sc = (vm->has_bridge && vm->bridge.canvas_save && cnv)
                     ? vm->bridge.canvas_save(vm->bridge.user_data, cnv) : 1;
            if (out_ret) *out_ret = art_val_int(sc);
            return 1;
        }
        if (strcmp(method_name, "restore") == 0) {
            if (vm->has_bridge && vm->bridge.canvas_restore && cnv) {
                vm->bridge.canvas_restore(vm->bridge.user_data, cnv);
            }
            return 1;
        }
        if (strcmp(method_name, "restoreToCount") == 0 && arg_count >= 1) {
            if (vm->has_bridge && vm->bridge.canvas_restore_to_count && cnv) {
                vm->bridge.canvas_restore_to_count(vm->bridge.user_data, cnv, args[0].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "getSaveCount") == 0) {
            int sc = (vm->has_bridge && vm->bridge.canvas_get_save_count && cnv)
                     ? vm->bridge.canvas_get_save_count(vm->bridge.user_data, cnv) : 1;
            if (out_ret) *out_ret = art_val_int(sc);
            return 1;
        }
        if (strcmp(method_name, "translate") == 0 && arg_count >= 2) {
            if (vm->has_bridge && vm->bridge.canvas_translate && cnv) {
                vm->bridge.canvas_translate(vm->bridge.user_data, cnv, args[0].v.f, args[1].v.f);
            }
            return 1;
        }
        if (strcmp(method_name, "scale") == 0 && arg_count >= 2) {
            float px = (arg_count >= 4) ? args[2].v.f : 0.0f;
            float py = (arg_count >= 4) ? args[3].v.f : 0.0f;
            if (vm->has_bridge && vm->bridge.canvas_scale && cnv) {
                vm->bridge.canvas_scale(vm->bridge.user_data, cnv, args[0].v.f, args[1].v.f, px, py);
            }
            return 1;
        }
        if (strcmp(method_name, "rotate") == 0 && arg_count >= 1) {
            float px = (arg_count >= 3) ? args[1].v.f : 0.0f;
            float py = (arg_count >= 3) ? args[2].v.f : 0.0f;
            if (vm->has_bridge && vm->bridge.canvas_rotate && cnv) {
                vm->bridge.canvas_rotate(vm->bridge.user_data, cnv, args[0].v.f, px, py);
            }
            return 1;
        }
        if (strcmp(method_name, "concat") == 0 && arg_count >= 1 && args[0].v.l) {
            apply_matrix_to_canvas(vm, cnv, args[0].v.l);
            return 1;
        }
        if (strcmp(method_name, "clipRect") == 0) {
            float l = 0, t = 0, r = 0, b = 0;
            if (arg_count >= 4) {
                l = (args[0].kind == ART_VAL_FLOAT) ? args[0].v.f : (float)args[0].v.i;
                t = (args[1].kind == ART_VAL_FLOAT) ? args[1].v.f : (float)args[1].v.i;
                r = (args[2].kind == ART_VAL_FLOAT) ? args[2].v.f : (float)args[2].v.i;
                b = (args[3].kind == ART_VAL_FLOAT) ? args[3].v.f : (float)args[3].v.i;
            } else if (arg_count >= 1 && args[0].v.l) {
                rectf_get_f(args[0].v.l, &l, &t, &r, &b);
            }
            int non_empty = (vm->has_bridge && vm->bridge.canvas_clip_rect && cnv)
                            ? vm->bridge.canvas_clip_rect(vm->bridge.user_data, cnv, l, t, r, b) : 1;
            if (out_ret) *out_ret = art_val_int(non_empty);
            return 1;
        }
        if (strcmp(method_name, "getClipBounds") == 0) {
            int l = 0, t = 0, r = 1440, b = 1248;
            if (vm->has_bridge && vm->bridge.canvas_get_clip_bounds && cnv) {
                (void)vm->bridge.canvas_get_clip_bounds(vm->bridge.user_data, cnv, &l, &t, &r, &b);
            }
            if (arg_count >= 1 && args[0].v.l) {
                art_obj_set_field(args[0].v.l, "left", art_val_int(l));
                art_obj_set_field(args[0].v.l, "top", art_val_int(t));
                art_obj_set_field(args[0].v.l, "right", art_val_int(r));
                art_obj_set_field(args[0].v.l, "bottom", art_val_int(b));
                if (out_ret) *out_ret = art_val_int((r > l && b > t) ? 1 : 0);
            } else {
                art_object_t *rc = art_vm_new_object(vm, "Landroid/graphics/Rect;");
                art_obj_set_field(rc, "left", art_val_int(l));
                art_obj_set_field(rc, "top", art_val_int(t));
                art_obj_set_field(rc, "right", art_val_int(r));
                art_obj_set_field(rc, "bottom", art_val_int(b));
                if (out_ret) *out_ret = art_val_obj(rc);
            }
            return 1;
        }
        if (strncmp(method_name, "draw", 4) == 0 && getenv("ART_TRACE_EXC")) {
            static int s_cnv_draw_log = 0;
            if (s_cnv_draw_log < 40) {
                s_cnv_draw_log++;
                if (strcmp(method_name, "drawBitmap") == 0 && arg_count >= 8) {
                    art_object_t *a0 = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
                    fprintf(stderr, "[ART_CANVAS] drawBitmap argc=%d cnv=%p arr=%p kind=%d w=%d h=%d\n",
                            arg_count, cnv, (void *)a0, a0 ? (int)a0->kind : -1,
                            args[5].v.i, args[6].v.i);
                } else {
                    fprintf(stderr, "[ART_CANVAS] %s argc=%d cnv=%p\n", method_name, arg_count, cnv);
                }
            }
        }
        if (strcmp(method_name, "drawColor") == 0 && arg_count >= 1) {
            if (vm->has_bridge && vm->bridge.canvas_draw_color && cnv) {
                vm->bridge.canvas_draw_color(vm->bridge.user_data, cnv, (uint32_t)args[0].v.i, 0);
            }
            return 1;
        }
        if (strcmp(method_name, "drawARGB") == 0 && arg_count >= 4) {
            uint32_t col = ((uint32_t)(args[0].v.i & 0xFF) << 24) |
                           ((uint32_t)(args[1].v.i & 0xFF) << 16) |
                           ((uint32_t)(args[2].v.i & 0xFF) << 8)  |
                            (uint32_t)(args[3].v.i & 0xFF);
            if (vm->has_bridge && vm->bridge.canvas_draw_color && cnv) {
                vm->bridge.canvas_draw_color(vm->bridge.user_data, cnv, col, 0);
            }
            return 1;
        }
        if (strcmp(method_name, "drawRGB") == 0 && arg_count >= 3) {
            uint32_t col = 0xFF000000U |
                           ((uint32_t)(args[0].v.i & 0xFF) << 16) |
                           ((uint32_t)(args[1].v.i & 0xFF) << 8)  |
                            (uint32_t)(args[2].v.i & 0xFF);
            if (vm->has_bridge && vm->bridge.canvas_draw_color && cnv) {
                vm->bridge.canvas_draw_color(vm->bridge.user_data, cnv, col, 0);
            }
            return 1;
        }
        if (strcmp(method_name, "drawRect") == 0) {
            float l = 0, t = 0, r = 0, b = 0;
            art_object_t *po = NULL;
            if (arg_count >= 5) {
                l = args[0].v.f; t = args[1].v.f; r = args[2].v.f; b = args[3].v.f;
                po = args[4].v.l;
            } else if (arg_count >= 2 && args[0].v.l) {
                rectf_get_f(args[0].v.l, &l, &t, &r, &b);
                po = args[1].v.l;
            }
            if (vm->has_bridge && vm->bridge.canvas_draw_rect && cnv) {
                art_paint_state_t pst;
                paint_extract_state(po, &pst);
                vm->bridge.canvas_draw_rect(vm->bridge.user_data, cnv, l, t, r, b, &pst);
            }
            return 1;
        }
        if (strcmp(method_name, "drawRoundRect") == 0 && arg_count >= 4) {
            float l = 0, t = 0, r = 0, b = 0, rx = 0, ry = 0;
            art_object_t *po = NULL;
            if (arg_count >= 7) {
                l = args[0].v.f; t = args[1].v.f; r = args[2].v.f; b = args[3].v.f;
                rx = args[4].v.f; ry = args[5].v.f; po = args[6].v.l;
            } else if (args[0].v.l) {
                rectf_get_f(args[0].v.l, &l, &t, &r, &b);
                rx = args[1].v.f; ry = args[2].v.f; po = args[3].v.l;
            }
            if (vm->has_bridge && vm->bridge.canvas_draw_round_rect && cnv) {
                art_paint_state_t pst;
                paint_extract_state(po, &pst);
                vm->bridge.canvas_draw_round_rect(vm->bridge.user_data, cnv, l, t, r, b, rx, ry, &pst);
            }
            return 1;
        }
        if (strcmp(method_name, "drawLine") == 0 && arg_count >= 5) {
            if (vm->has_bridge && vm->bridge.canvas_draw_line && cnv) {
                art_paint_state_t pst;
                paint_extract_state(args[4].v.l, &pst);
                vm->bridge.canvas_draw_line(vm->bridge.user_data, cnv,
                                            args[0].v.f, args[1].v.f, args[2].v.f, args[3].v.f, &pst);
            }
            return 1;
        }
        if (strcmp(method_name, "drawCircle") == 0 && arg_count >= 4) {
            if (vm->has_bridge && vm->bridge.canvas_draw_circle && cnv) {
                art_paint_state_t pst;
                paint_extract_state(args[3].v.l, &pst);
                vm->bridge.canvas_draw_circle(vm->bridge.user_data, cnv,
                                              args[0].v.f, args[1].v.f, args[2].v.f, &pst);
            }
            return 1;
        }
        if (strcmp(method_name, "drawOval") == 0 && arg_count >= 2 && args[0].v.l) {
            float l = 0, t = 0, r = 0, b = 0;
            rectf_get_f(args[0].v.l, &l, &t, &r, &b);
            if (vm->has_bridge && vm->bridge.canvas_draw_oval && cnv) {
                art_paint_state_t pst;
                paint_extract_state(args[1].v.l, &pst);
                vm->bridge.canvas_draw_oval(vm->bridge.user_data, cnv, l, t, r, b, &pst);
            }
            return 1;
        }
        if (strcmp(method_name, "drawArc") == 0 && arg_count >= 5 && args[0].v.l) {
            float l = 0, t = 0, r = 0, b = 0;
            rectf_get_f(args[0].v.l, &l, &t, &r, &b);
            if (vm->has_bridge && vm->bridge.canvas_draw_arc && cnv) {
                art_paint_state_t pst;
                paint_extract_state(args[4].v.l, &pst);
                vm->bridge.canvas_draw_arc(vm->bridge.user_data, cnv, l, t, r, b,
                                           args[1].v.f, args[2].v.f, args[3].v.i, &pst);
            }
            return 1;
        }
        if (strcmp(method_name, "drawPath") == 0 && arg_count >= 2 && args[0].v.l) {
            art_path_peer_t *pp = (art_path_peer_t *)args[0].v.l->native_peer;
            if (pp && pp->magic == ART_GFX_PATH_MAGIC && vm->has_bridge && vm->bridge.canvas_draw_path && cnv) {
                art_paint_state_t pst;
                paint_extract_state(args[1].v.l, &pst);
                vm->bridge.canvas_draw_path(vm->bridge.user_data, cnv, pp->cmds, pp->count, &pst);
            }
            return 1;
        }
        if (strcmp(method_name, "drawText") == 0 && arg_count >= 4) {
            const char *txt = NULL;
            char *tmp_buf = NULL;
            size_t len = 0;
            float x = 0, y = 0;
            art_object_t *po = NULL;
            if (arg_count == 4) {
                txt = art_extract_charseq_text(vm, args[0].v.l, &tmp_buf);
                if (txt) len = strlen(txt);
                x = args[1].v.f; y = args[2].v.f; po = args[3].v.l;
            } else if (arg_count >= 6) {
                x = args[3].v.f; y = args[4].v.f; po = args[5].v.l;
                if (args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                    int idx = args[1].v.i, cnt = args[2].v.i;
                    if (idx < 0) idx = 0;
                    if (cnt < 0) cnt = 0;
                    tmp_buf = mt_encode_u16_arr_to_utf8(args[0].v.l, idx, idx + cnt, &len);
                    txt = tmp_buf;
                } else {
                    const char *s = art_extract_charseq_text(vm, args[0].v.l, &tmp_buf);
                    if (s) {
                        size_t b0 = utf8_byte_off_for_u16(s, args[1].v.i > 0 ? args[1].v.i : 0);
                        size_t b1 = (args[2].v.i >= 0) ? utf8_byte_off_for_u16(s, args[2].v.i) : strlen(s);
                        if (b1 < b0) b1 = b0;
                        txt = s + b0;
                        len = b1 - b0;
                    }
                }
            }
            if (txt && len > 0 && vm->has_bridge && vm->bridge.canvas_draw_text && cnv) {
                art_paint_state_t pst;
                paint_extract_state(po, &pst);
                vm->bridge.canvas_draw_text(vm->bridge.user_data, cnv, txt, len, x, y, &pst);
            }
            free(tmp_buf);
            return 1;
        }
        if (strcmp(method_name, "drawTextRun") == 0 && arg_count >= 9) {
            const char *txt = NULL;
            char *tmp_buf = NULL;
            size_t len = 0;
            float x = args[5].v.f, y = args[6].v.f;
            art_object_t *po = args[8].v.l;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (args[0].v.l->kind == ART_OBJ_ARRAY) {
                    int32_t idx = args[1].v.i, cnt = args[2].v.i;
                    if (idx < 0) idx = 0;
                    if (cnt < 0) cnt = 0;
                    tmp_buf = mt_encode_u16_arr_to_utf8(args[0].v.l, idx, idx + cnt, &len);
                    txt = tmp_buf;
                } else {
                    const char *s = art_extract_charseq_text(vm, args[0].v.l, &tmp_buf);
                    if (s) {
                        int32_t st_i = args[1].v.i > 0 ? args[1].v.i : 0;
                        int32_t en_i = args[2].v.i >= st_i ? args[2].v.i : st_i;
                        size_t b0 = utf8_byte_off_for_u16(s, st_i);
                        size_t b1 = utf8_byte_off_for_u16(s, en_i);
                        if (b1 < b0) b1 = b0;
                        txt = s + b0;
                        len = b1 - b0;
                    }
                }
            }
            if (txt && len > 0 && vm->has_bridge && vm->bridge.canvas_draw_text && cnv) {
                art_paint_state_t pst;
                paint_extract_state(po, &pst);
                vm->bridge.canvas_draw_text(vm->bridge.user_data, cnv, txt, len, x, y, &pst);
            }
            free(tmp_buf);
            return 1;
        }
        if (strcmp(method_name, "drawBitmap") == 0 && arg_count >= 3) {
            /* Variant A: drawBitmap(int[] colors, int offset, int stride, int/float x, int/float y, int w, int h, boolean hasAlpha, Paint) */
            if (arg_count >= 8 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *arr = args[0].v.l;
                int off = args[1].v.i, stride = args[2].v.i;
                float dx = (args[3].kind == ART_VAL_FLOAT) ? args[3].v.f : (float)args[3].v.i;
                float dy = (args[4].kind == ART_VAL_FLOAT) ? args[4].v.f : (float)args[4].v.i;
                int w = args[5].v.i, h = args[6].v.i;
                int has_alpha = args[7].v.i;
                art_object_t *po = (arg_count >= 9) ? args[8].v.l : NULL;
                if (w > 0 && h > 0 && (int64_t)w * (int64_t)h <= ART_GFX_SCRATCH_MAX &&
                    vm->has_bridge && vm->bridge.bitmap_create && vm->bridge.bitmap_set_pixels &&
                    vm->bridge.canvas_draw_bitmap && cnv) {
                    void *tmp_bmp = vm->bridge.bitmap_create(vm->bridge.user_data, w, h, 0);
                    if (tmp_bmp) {
                        int32_t *px = (int32_t *)malloc((size_t)w * (size_t)h * sizeof(int32_t));
                        if (px) {
                            for (int row = 0; row < h; row++) {
                                int src_row = off + row * stride;
                                for (int col = 0; col < w; col++) {
                                    int idx = src_row + col;
                                    uint32_t c = (idx >= 0 && idx < arr->array_len)
                                                 ? (uint32_t)arr->array_data[idx].v.i : 0U;
                                    if (!has_alpha) c |= 0xFF000000U;
                                    px[row * w + col] = (int32_t)c;
                                }
                            }
                            vm->bridge.bitmap_set_pixels(vm->bridge.user_data, tmp_bmp, px, 0, w, 0, 0, w, h);
                            free(px);
                            art_paint_state_t pst;
                            paint_extract_state(po, &pst);
                            vm->bridge.canvas_draw_bitmap(vm->bridge.user_data, cnv, tmp_bmp,
                                                          0, 0, 0, 0, 0,
                                                          dx, dy, dx + (float)w, dy + (float)h, &pst);
                        }
                        if (vm->bridge.bitmap_recycle) vm->bridge.bitmap_recycle(vm->bridge.user_data, tmp_bmp);
                    }
                }
                return 1;
            }
            /* Variant B: drawBitmap(Bitmap, Matrix, Paint) */
            if (arg_count == 3 && args[0].v.l && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                void *bp = args[0].v.l->native_peer;
                if (bp && vm->has_bridge && vm->bridge.canvas_draw_bitmap && cnv) {
                    int bw = vm->bridge.bitmap_get_width ? vm->bridge.bitmap_get_width(vm->bridge.user_data, bp) : 1;
                    int bh = vm->bridge.bitmap_get_height ? vm->bridge.bitmap_get_height(vm->bridge.user_data, bp) : 1;
                    art_paint_state_t pst;
                    paint_extract_state(args[2].v.l, &pst);
                    if (vm->bridge.canvas_save) (void)vm->bridge.canvas_save(vm->bridge.user_data, cnv);
                    apply_matrix_to_canvas(vm, cnv, args[1].v.l);
                    vm->bridge.canvas_draw_bitmap(vm->bridge.user_data, cnv, bp,
                                                  0, 0, 0, 0, 0,
                                                  0.0f, 0.0f, (float)bw, (float)bh, &pst);
                    if (vm->bridge.canvas_restore) vm->bridge.canvas_restore(vm->bridge.user_data, cnv);
                }
                return 1;
            }
            /* Variant C: drawBitmap(Bitmap, float left, float top, Paint) */
            if (arg_count >= 4 && args[0].v.l && args[1].kind == ART_VAL_FLOAT) {
                void *bp = args[0].v.l->native_peer;
                if (bp && vm->has_bridge && vm->bridge.canvas_draw_bitmap && cnv) {
                    int bw = vm->bridge.bitmap_get_width ? vm->bridge.bitmap_get_width(vm->bridge.user_data, bp) : 1;
                    int bh = vm->bridge.bitmap_get_height ? vm->bridge.bitmap_get_height(vm->bridge.user_data, bp) : 1;
                    art_paint_state_t pst;
                    paint_extract_state(args[3].v.l, &pst);
                    float x = args[1].v.f, y = args[2].v.f;
                    vm->bridge.canvas_draw_bitmap(vm->bridge.user_data, cnv, bp,
                                                  0, 0, 0, 0, 0,
                                                  x, y, x + (float)bw, y + (float)bh, &pst);
                }
                return 1;
            }
            /* Variant D: drawBitmap(Bitmap, Rect src, Rect/RectF dst, Paint) */
            if (arg_count >= 4 && args[0].v.l) {
                void *bp = args[0].v.l->native_peer;
                if (bp && vm->has_bridge && vm->bridge.canvas_draw_bitmap && cnv) {
                    int has_src = 0, sl = 0, st = 0, sr = 0, sb = 0;
                    if (args[1].v.l) { has_src = 1; rect_get_i(args[1].v.l, &sl, &st, &sr, &sb); }
                    float dl = 0, dt = 0, dr = 0, db = 0;
                    if (args[2].v.l) rectf_get_f(args[2].v.l, &dl, &dt, &dr, &db);
                    art_paint_state_t pst;
                    paint_extract_state(args[3].v.l, &pst);
                    vm->bridge.canvas_draw_bitmap(vm->bridge.user_data, cnv, bp,
                                                  has_src, sl, st, sr, sb,
                                                  dl, dt, dr, db, &pst);
                }
                return 1;
            }
        }
    }

    /* === 5. android.graphics.Matrix === */
    if (strcmp(class_desc, "Landroid/graphics/Matrix;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_matrix_peer_t *mp = matrix_peer_ensure(this_obj);
            if (arg_count >= 1 && args[0].v.l && mp) {
                art_matrix_peer_t *sp = matrix_peer_ensure(args[0].v.l);
                if (sp) memcpy(mp->m, sp->m, sizeof(mp->m));
            }
            return 1;
        }
        art_matrix_peer_t *mp = matrix_peer_ensure(this_obj);
        if (!mp) return 1;
        if (strcmp(method_name, "reset") == 0) {
            memset(mp->m, 0, sizeof(mp->m));
            mp->m[0] = 1.0f; mp->m[4] = 1.0f; mp->m[8] = 1.0f;
            return 1;
        }
        if (strcmp(method_name, "isIdentity") == 0) {
            int id = (mp->m[0] == 1.0f && mp->m[1] == 0.0f && mp->m[2] == 0.0f &&
                      mp->m[3] == 0.0f && mp->m[4] == 1.0f && mp->m[5] == 0.0f);
            if (out_ret) *out_ret = art_val_int(id);
            return 1;
        }
        if (strcmp(method_name, "set") == 0 && arg_count >= 1) {
            if (args[0].v.l) {
                art_matrix_peer_t *sp = matrix_peer_ensure(args[0].v.l);
                if (sp) memcpy(mp->m, sp->m, sizeof(mp->m));
            } else {
                memset(mp->m, 0, sizeof(mp->m));
                mp->m[0] = 1.0f; mp->m[4] = 1.0f; mp->m[8] = 1.0f;
            }
            return 1;
        }
        if (strcmp(method_name, "setTranslate") == 0 && arg_count >= 2) {
            memset(mp->m, 0, sizeof(mp->m));
            mp->m[0] = 1.0f; mp->m[4] = 1.0f; mp->m[8] = 1.0f;
            mp->m[2] = args[0].v.f; mp->m[5] = args[1].v.f;
            return 1;
        }
        if (strcmp(method_name, "postTranslate") == 0 && arg_count >= 2) {
            mp->m[2] += args[0].v.f; mp->m[5] += args[1].v.f;
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if ((strcmp(method_name, "postScale") == 0 || strcmp(method_name, "preScale") == 0) && arg_count >= 2) {
            float sx = args[0].v.f, sy = args[1].v.f;
            float px = (arg_count >= 4) ? args[2].v.f : 0.0f;
            float py = (arg_count >= 4) ? args[3].v.f : 0.0f;
            float s[9] = { sx, 0.0f, px - px * sx, 0.0f, sy, py - py * sy, 0.0f, 0.0f, 1.0f };
            if (strcmp(method_name, "postScale") == 0) matrix_mul(mp->m, s, mp->m);
            else matrix_mul(mp->m, mp->m, s);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if ((strcmp(method_name, "postRotate") == 0 || strcmp(method_name, "preRotate") == 0) && arg_count >= 1) {
            float rad = args[0].v.f * (float)(M_PI / 180.0);
            float c = cosf(rad), sn = sinf(rad);
            float px = (arg_count >= 3) ? args[1].v.f : 0.0f;
            float py = (arg_count >= 3) ? args[2].v.f : 0.0f;
            float r[9] = { c, -sn, px - c * px + sn * py, sn, c, py - sn * px - c * py, 0.0f, 0.0f, 1.0f };
            if (strcmp(method_name, "postRotate") == 0) matrix_mul(mp->m, r, mp->m);
            else matrix_mul(mp->m, mp->m, r);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "setRectToRect") == 0 && arg_count >= 2 && args[0].v.l && args[1].v.l) {
            float sl, st, sr, sb, dl, dt, dr, db;
            rectf_get_f(args[0].v.l, &sl, &st, &sr, &sb);
            rectf_get_f(args[1].v.l, &dl, &dt, &dr, &db);
            float sw = sr - sl, sh = sb - st, dw = dr - dl, dh = db - dt;
            if (sw > 0.0f && sh > 0.0f) {
                float sx = dw / sw, sy = dh / sh;
                memset(mp->m, 0, sizeof(mp->m));
                mp->m[0] = sx; mp->m[4] = sy; mp->m[8] = 1.0f;
                mp->m[2] = dl - sl * sx; mp->m[5] = dt - st * sy;
                if (out_ret) *out_ret = art_val_int(1);
            } else {
                if (out_ret) *out_ret = art_val_int(0);
            }
            return 1;
        }
        if (strcmp(method_name, "mapRect") == 0 && arg_count >= 1 && args[0].v.l) {
            art_object_t *dst = args[0].v.l;
            art_object_t *src = (arg_count >= 2 && args[1].v.l) ? args[1].v.l : dst;
            float l, t, r, b;
            rectf_get_f(src, &l, &t, &r, &b);
            float nl = mp->m[0] * l + mp->m[2];
            float nt = mp->m[4] * t + mp->m[5];
            float nr = mp->m[0] * r + mp->m[2];
            float nb = mp->m[4] * b + mp->m[5];
            art_obj_set_field(dst, "left", art_val_float(nl < nr ? nl : nr));
            art_obj_set_field(dst, "top", art_val_float(nt < nb ? nt : nb));
            art_obj_set_field(dst, "right", art_val_float(nl > nr ? nl : nr));
            art_obj_set_field(dst, "bottom", art_val_float(nt > nb ? nt : nb));
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
    }

    /* === 6. android.graphics.Path === */
    if (strcmp(class_desc, "Landroid/graphics/Path;") == 0) {
        art_path_peer_t *pp = path_peer_ensure(this_obj);
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "reset") == 0 || strcmp(method_name, "rewind") == 0) {
            if (pp) pp->count = 0;
            return 1;
        }
        if (strcmp(method_name, "moveTo") == 0 && arg_count >= 2 && pp) {
            art_path_cmd_t c = { ART_PATH_OP_MOVE_TO, args[0].v.f, args[1].v.f, 0, 0, 0, 0 };
            path_push_cmd(pp, c);
            return 1;
        }
        if (strcmp(method_name, "lineTo") == 0 && arg_count >= 2 && pp) {
            art_path_cmd_t c = { ART_PATH_OP_LINE_TO, args[0].v.f, args[1].v.f, 0, 0, 0, 0 };
            path_push_cmd(pp, c);
            return 1;
        }
        if (strcmp(method_name, "quadTo") == 0 && arg_count >= 4 && pp) {
            art_path_cmd_t c = { ART_PATH_OP_QUAD_TO, args[0].v.f, args[1].v.f, args[2].v.f, args[3].v.f, 0, 0 };
            path_push_cmd(pp, c);
            return 1;
        }
        if (strcmp(method_name, "cubicTo") == 0 && arg_count >= 6 && pp) {
            art_path_cmd_t c = { ART_PATH_OP_CUBIC_TO, args[0].v.f, args[1].v.f, args[2].v.f, args[3].v.f, args[4].v.f, args[5].v.f };
            path_push_cmd(pp, c);
            return 1;
        }
        if (strcmp(method_name, "close") == 0 && pp) {
            art_path_cmd_t c = { ART_PATH_OP_CLOSE, 0, 0, 0, 0, 0, 0 };
            path_push_cmd(pp, c);
            return 1;
        }
    }

    /* === 7. Rect, RectF, BitmapDrawable === */
    if (strcmp(class_desc, "Landroid/graphics/Rect;") == 0) {
        if ((strcmp(method_name, "<init>") == 0 || strcmp(method_name, "set") == 0) && this_obj) {
            if (arg_count == 4) {
                art_obj_set_field(this_obj, "left", args[0]);
                art_obj_set_field(this_obj, "top", args[1]);
                art_obj_set_field(this_obj, "right", args[2]);
                art_obj_set_field(this_obj, "bottom", args[3]);
            } else if (arg_count == 1 && args[0].v.l) {
                int l, t, r, b;
                rect_get_i(args[0].v.l, &l, &t, &r, &b);
                art_obj_set_field(this_obj, "left", art_val_int(l));
                art_obj_set_field(this_obj, "top", art_val_int(t));
                art_obj_set_field(this_obj, "right", art_val_int(r));
                art_obj_set_field(this_obj, "bottom", art_val_int(b));
            }
            return 1;
        }
        if (strcmp(method_name, "width") == 0 && this_obj) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_int(r - l);
            return 1;
        }
        if (strcmp(method_name, "height") == 0 && this_obj) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_int(b - t);
            return 1;
        }
        if (strcmp(method_name, "isEmpty") == 0 && this_obj) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_int((l >= r || t >= b) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setEmpty") == 0 && this_obj) {
            art_obj_set_field(this_obj, "left", art_val_int(0));
            art_obj_set_field(this_obj, "top", art_val_int(0));
            art_obj_set_field(this_obj, "right", art_val_int(0));
            art_obj_set_field(this_obj, "bottom", art_val_int(0));
            return 1;
        }
        if (strcmp(method_name, "offset") == 0 && this_obj && arg_count >= 2) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            art_obj_set_field(this_obj, "left", art_val_int(l + args[0].v.i));
            art_obj_set_field(this_obj, "top", art_val_int(t + args[1].v.i));
            art_obj_set_field(this_obj, "right", art_val_int(r + args[0].v.i));
            art_obj_set_field(this_obj, "bottom", art_val_int(b + args[1].v.i));
            return 1;
        }
        if (strcmp(method_name, "offsetTo") == 0 && this_obj && arg_count >= 2) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            int w = r - l, h = b - t;
            art_obj_set_field(this_obj, "left", art_val_int(args[0].v.i));
            art_obj_set_field(this_obj, "top", art_val_int(args[1].v.i));
            art_obj_set_field(this_obj, "right", art_val_int(args[0].v.i + w));
            art_obj_set_field(this_obj, "bottom", art_val_int(args[1].v.i + h));
            return 1;
        }
        if (strcmp(method_name, "inset") == 0 && this_obj && arg_count >= 2) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            art_obj_set_field(this_obj, "left", art_val_int(l + args[0].v.i));
            art_obj_set_field(this_obj, "top", art_val_int(t + args[1].v.i));
            art_obj_set_field(this_obj, "right", art_val_int(r - args[0].v.i));
            art_obj_set_field(this_obj, "bottom", art_val_int(b - args[1].v.i));
            return 1;
        }
        if (strcmp(method_name, "centerX") == 0 && this_obj) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_int((l + r) >> 1);
            return 1;
        }
        if (strcmp(method_name, "centerY") == 0 && this_obj) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_int((t + b) >> 1);
            return 1;
        }
        if (strcmp(method_name, "exactCenterX") == 0 && this_obj) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_float(0.5f * (float)(l + r));
            return 1;
        }
        if (strcmp(method_name, "exactCenterY") == 0 && this_obj) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_float(0.5f * (float)(t + b));
            return 1;
        }
        if (strcmp(method_name, "intersect") == 0 && this_obj && arg_count >= 1) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            int l2 = 0, t2 = 0, r2 = 0, b2 = 0;
            if (arg_count >= 4) { l2 = args[0].v.i; t2 = args[1].v.i; r2 = args[2].v.i; b2 = args[3].v.i; }
            else if (args[0].v.l) rect_get_i(args[0].v.l, &l2, &t2, &r2, &b2);
            int ok = (l < r2 && l2 < r && t < b2 && t2 < b);
            if (ok) {
                art_obj_set_field(this_obj, "left", art_val_int(l > l2 ? l : l2));
                art_obj_set_field(this_obj, "top", art_val_int(t > t2 ? t : t2));
                art_obj_set_field(this_obj, "right", art_val_int(r < r2 ? r : r2));
                art_obj_set_field(this_obj, "bottom", art_val_int(b < b2 ? b : b2));
            }
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "intersects") == 0) {
            int l = 0, t = 0, r = 0, b = 0, l2 = 0, t2 = 0, r2 = 0, b2 = 0;
            if (this_obj && arg_count >= 4) {
                rect_get_i(this_obj, &l, &t, &r, &b);
                l2 = args[0].v.i; t2 = args[1].v.i; r2 = args[2].v.i; b2 = args[3].v.i;
            } else if (arg_count >= 2 && args[0].v.l && args[1].v.l) {
                rect_get_i(args[0].v.l, &l, &t, &r, &b);
                rect_get_i(args[1].v.l, &l2, &t2, &r2, &b2);
            }
            if (out_ret) *out_ret = art_val_int((l < r2 && l2 < r && t < b2 && t2 < b) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "union") == 0 && this_obj && arg_count >= 1) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            int l2 = 0, t2 = 0, r2 = 0, b2 = 0;
            if (arg_count >= 4) { l2 = args[0].v.i; t2 = args[1].v.i; r2 = args[2].v.i; b2 = args[3].v.i; }
            else if (arg_count >= 2 && args[0].kind == ART_VAL_INT) { l2 = r2 = args[0].v.i; t2 = b2 = args[1].v.i; }
            else if (args[0].v.l) rect_get_i(args[0].v.l, &l2, &t2, &r2, &b2);
            if (l >= r || t >= b) { l = l2; t = t2; r = r2; b = b2; }
            else if (l2 < r2 && t2 < b2) {
                if (l2 < l) l = l2;
                if (t2 < t) t = t2;
                if (r2 > r) r = r2;
                if (b2 > b) b = b2;
            }
            art_obj_set_field(this_obj, "left", art_val_int(l));
            art_obj_set_field(this_obj, "top", art_val_int(t));
            art_obj_set_field(this_obj, "right", art_val_int(r));
            art_obj_set_field(this_obj, "bottom", art_val_int(b));
            return 1;
        }
        if (strcmp(method_name, "contains") == 0 && this_obj && arg_count >= 1) {
            int l, t, r, b; rect_get_i(this_obj, &l, &t, &r, &b);
            int ok = 0;
            if (arg_count >= 4) {
                ok = (l < r && t < b && l <= args[0].v.i && t <= args[1].v.i && r >= args[2].v.i && b >= args[3].v.i);
            } else if (arg_count >= 2) {
                ok = (l < r && t < b && args[0].v.i >= l && args[0].v.i < r && args[1].v.i >= t && args[1].v.i < b);
            } else if (args[0].v.l) {
                int l2, t2, r2, b2; rect_get_i(args[0].v.l, &l2, &t2, &r2, &b2);
                ok = (l < r && t < b && l <= l2 && t <= t2 && r >= r2 && b >= b2);
            }
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && this_obj && arg_count >= 1) {
            int eq = 0;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                strcmp(args[0].v.l->class_desc, "Landroid/graphics/Rect;") == 0) {
                int l1, t1, r1, b1, l2, t2, r2, b2;
                rect_get_i(this_obj, &l1, &t1, &r1, &b1);
                rect_get_i(args[0].v.l, &l2, &t2, &r2, &b2);
                eq = (l1 == l2 && t1 == t2 && r1 == r2 && b1 == b2);
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/graphics/RectF;") == 0) {
        if ((strcmp(method_name, "<init>") == 0 || strcmp(method_name, "set") == 0) && this_obj) {
            if (arg_count == 4) {
                art_obj_set_field(this_obj, "left", args[0]);
                art_obj_set_field(this_obj, "top", args[1]);
                art_obj_set_field(this_obj, "right", args[2]);
                art_obj_set_field(this_obj, "bottom", args[3]);
            } else if (arg_count == 1 && args[0].v.l) {
                float l, t, r, b;
                rectf_get_f(args[0].v.l, &l, &t, &r, &b);
                art_obj_set_field(this_obj, "left", art_val_float(l));
                art_obj_set_field(this_obj, "top", art_val_float(t));
                art_obj_set_field(this_obj, "right", art_val_float(r));
                art_obj_set_field(this_obj, "bottom", art_val_float(b));
            }
            return 1;
        }
        if (strcmp(method_name, "width") == 0 && this_obj) {
            float l, t, r, b; rectf_get_f(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_float(r - l);
            return 1;
        }
        if (strcmp(method_name, "height") == 0 && this_obj) {
            float l, t, r, b; rectf_get_f(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_float(b - t);
            return 1;
        }
        if (strcmp(method_name, "isEmpty") == 0 && this_obj) {
            float l, t, r, b; rectf_get_f(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_int((l >= r || t >= b) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setEmpty") == 0 && this_obj) {
            art_obj_set_field(this_obj, "left", art_val_float(0.0f));
            art_obj_set_field(this_obj, "top", art_val_float(0.0f));
            art_obj_set_field(this_obj, "right", art_val_float(0.0f));
            art_obj_set_field(this_obj, "bottom", art_val_float(0.0f));
            return 1;
        }
        if (strcmp(method_name, "offset") == 0 && this_obj && arg_count >= 2) {
            float l, t, r, b; rectf_get_f(this_obj, &l, &t, &r, &b);
            art_obj_set_field(this_obj, "left", art_val_float(l + args[0].v.f));
            art_obj_set_field(this_obj, "top", art_val_float(t + args[1].v.f));
            art_obj_set_field(this_obj, "right", art_val_float(r + args[0].v.f));
            art_obj_set_field(this_obj, "bottom", art_val_float(b + args[1].v.f));
            return 1;
        }
        if (strcmp(method_name, "inset") == 0 && this_obj && arg_count >= 2) {
            float l, t, r, b; rectf_get_f(this_obj, &l, &t, &r, &b);
            art_obj_set_field(this_obj, "left", art_val_float(l + args[0].v.f));
            art_obj_set_field(this_obj, "top", art_val_float(t + args[1].v.f));
            art_obj_set_field(this_obj, "right", art_val_float(r - args[0].v.f));
            art_obj_set_field(this_obj, "bottom", art_val_float(b - args[1].v.f));
            return 1;
        }
        if (strcmp(method_name, "centerX") == 0 && this_obj) {
            float l, t, r, b; rectf_get_f(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_float(0.5f * (l + r));
            return 1;
        }
        if (strcmp(method_name, "centerY") == 0 && this_obj) {
            float l, t, r, b; rectf_get_f(this_obj, &l, &t, &r, &b);
            if (out_ret) *out_ret = art_val_float(0.5f * (t + b));
            return 1;
        }
    }

    if (strncmp(class_desc, "Landroid/graphics/drawable/", 27) == 0) {
        if (art_graphics_invoke_drawable(vm, class_desc, method_name, method_sig,
                                         this_obj, args, arg_count, out_ret)) {
            return 1;
        }
    }

    /* === 8. MotionEvent & KeyEvent === */
    if (strcmp(class_desc, "Landroid/view/MotionEvent;") == 0) {
        if (strcmp(method_name, "getAction") == 0 || strcmp(method_name, "getActionMasked") == 0) {
            art_value_t v = art_val_int(0);
            if (this_obj) art_obj_get_field(this_obj, "__action", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setAction") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__action", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getX") == 0 || strcmp(method_name, "getRawX") == 0) {
            art_value_t v = art_val_float(0.0f);
            if (this_obj) art_obj_get_field(this_obj, "__x", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getY") == 0 || strcmp(method_name, "getRawY") == 0) {
            art_value_t v = art_val_float(0.0f);
            if (this_obj) art_obj_get_field(this_obj, "__y", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getEventTime") == 0 || strcmp(method_name, "getDownTime") == 0) {
            art_value_t v = art_val_long(art_vm_now_ms());
            if (this_obj) art_obj_get_field(this_obj, "__time", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getPointerCount") == 0) { if (out_ret) *out_ret = art_val_int(1); return 1; }
        if (strcmp(method_name, "getPointerId") == 0) { if (out_ret) *out_ret = art_val_int(0); return 1; }
        if (strcmp(method_name, "recycle") == 0) return 1;
    }

    if (strcmp(class_desc, "Landroid/view/KeyEvent;") == 0) {
        if (strcmp(method_name, "getAction") == 0) {
            art_value_t v = art_val_int(0);
            if (this_obj) art_obj_get_field(this_obj, "__action", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getKeyCode") == 0) {
            art_value_t v = art_val_int(0);
            if (this_obj) art_obj_get_field(this_obj, "__keyCode", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getRepeatCount") == 0) {
            art_value_t v = art_val_int(0);
            if (this_obj) art_obj_get_field(this_obj, "__repeatCount", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getUnicodeChar") == 0) {
            art_value_t v = art_val_int(0);
            if (this_obj) art_obj_get_field(this_obj, "__unicodeChar", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
    }

    /* === 9. Resources raw/drawable/identifier backed directly by owned APK === */
    if (strcmp(class_desc, "Landroid/content/res/Resources;") == 0) {
        if (strcmp(method_name, "openRawResource") == 0 && arg_count >= 1) {
            uint32_t res_id = (uint32_t)args[0].v.i;
            uint8_t *buf = NULL;
            size_t sz = 0;
            const char *entry = NULL;
            if (vm->owned_apk && vm->owned_res) {
                entry = apk_resources_get_string(vm->owned_res, res_id);
                if (entry && *entry) {
                    (void)apk_read_entry(vm->owned_apk, entry, &buf, &sz);
                }
            }
            if (getenv("ART_TRACE_EXC")) {
                fprintf(stderr, "[ART_RES] openRawResource(0x%08x -> %s, sz=%zu)\n", res_id, entry ? entry : "NULL", sz);
            }
            art_object_t *is = art_vm_new_byte_array_input_stream(vm, buf, sz);
            free(buf);
            if (out_ret) *out_ret = art_val_obj(is);
            return 1;
        }
        if (strcmp(method_name, "openRawResourceFd") == 0 && arg_count >= 1) {
            uint32_t res_id = (uint32_t)args[0].v.i;
            uint8_t *buf = NULL;
            size_t sz = 0;
            const char *entry = NULL;
            if (vm->owned_apk && vm->owned_res) {
                entry = apk_resources_get_string(vm->owned_res, res_id);
                if (entry && *entry) {
                    (void)apk_read_entry(vm->owned_apk, entry, &buf, &sz);
                }
            }
            free(buf);
            art_object_t *afd = art_vm_new_object(vm, "Landroid/content/res/AssetFileDescriptor;");
            if (afd) {
                art_obj_set_field(afd, "__resId", art_val_int((int32_t)res_id));
                art_obj_set_field(afd, "__len", art_val_long((int64_t)sz));
                art_obj_set_field(afd, "__startOffset", art_val_long(0LL));
            }
            if (out_ret) *out_ret = art_val_obj(afd);
            return 1;
        }
        if (strcmp(method_name, "getIdentifier") == 0 && arg_count >= 2) {
            const char *name = art_obj_get_string(args[0].v.l);
            const char *type = art_obj_get_string(args[1].v.l);
            uint32_t rid = 0;
            if (vm->owned_res && name && type) {
                (void)apk_resources_find_id(vm->owned_res, type, name, &rid);
            }
            if (out_ret) *out_ret = art_val_int((int32_t)rid);
            return 1;
        }
        if (strcmp(method_name, "getDrawable") == 0 && arg_count >= 1) {
            uint32_t res_id = (uint32_t)args[0].v.i;
            void *bp = NULL;
            if (vm->has_bridge && vm->bridge.bitmap_decode_resource) {
                bp = vm->bridge.bitmap_decode_resource(vm->bridge.user_data, (int32_t)res_id, 1);
            }
            if (!bp && vm->owned_apk && vm->owned_res && vm->has_bridge && vm->bridge.bitmap_decode_bytes) {
                const char *ep = apk_resources_get_string(vm->owned_res, res_id);
                if (ep && *ep) {
                    uint8_t *raw = NULL;
                    size_t rsz = 0;
                    if (apk_read_entry(vm->owned_apk, ep, &raw, &rsz) == 0 && raw) {
                        bp = vm->bridge.bitmap_decode_bytes(vm->bridge.user_data, raw, rsz, 1);
                        free(raw);
                    }
                }
            }
            art_object_t *dr = art_vm_new_object(vm, "Landroid/graphics/drawable/BitmapDrawable;");
            if (bp) art_obj_set_field(dr, "__bitmap", art_val_obj(wrap_bitmap_peer(vm, bp, 0, 0)));
            if (out_ret) *out_ret = art_val_obj(dr);
            return 1;
        }
        if (strcmp(method_name, "updateConfiguration") == 0) return 1;
    }

    if (strcmp(class_desc, "Landroid/content/res/AssetFileDescriptor;") == 0) {
        if ((strcmp(method_name, "getLength") == 0 || strcmp(method_name, "getDeclaredLength") == 0) && this_obj) {
            art_value_t lv = art_val_long(0LL);
            art_obj_get_field(this_obj, "__len", &lv);
            if (out_ret) *out_ret = lv;
            return 1;
        }
        if (strcmp(method_name, "getStartOffset") == 0 && this_obj) {
            art_value_t sv = art_val_long(0LL);
            art_obj_get_field(this_obj, "__startOffset", &sv);
            if (out_ret) *out_ret = sv;
            return 1;
        }
        if (strcmp(method_name, "createInputStream") == 0 && this_obj) {
            art_value_t rv = art_val_int(0);
            art_obj_get_field(this_obj, "__resId", &rv);
            uint8_t *buf = NULL;
            size_t sz = 0;
            if (vm->owned_apk && vm->owned_res && rv.v.i != 0) {
                const char *entry = apk_resources_get_string(vm->owned_res, (uint32_t)rv.v.i);
                if (entry && *entry) {
                    (void)apk_read_entry(vm->owned_apk, entry, &buf, &sz);
                }
            }
            art_object_t *is = art_vm_new_byte_array_input_stream(vm, buf, sz);
            free(buf);
            if (out_ret) *out_ret = art_val_obj(is);
            return 1;
        }
        if (strcmp(method_name, "getFileDescriptor") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/io/FileDescriptor;"));
            return 1;
        }
        if (strcmp(method_name, "close") == 0) return 1;
    }

    if (strcmp(class_desc, "Landroid/graphics/Bitmap$Config;") == 0) {
        if (strcmp(method_name, "values") == 0) {
            static const char *const k_cfgs[] = {
                "ALPHA_8", "RGB_565", "ARGB_4444", "ARGB_8888", "RGBA_F16", "HARDWARE"
            };
            art_object_t *arr = art_vm_new_array(vm, "[Landroid/graphics/Bitmap$Config;", 6);
            for (int i = 0; i < 6; i++) {
                art_array_set(arr, i, art_val_obj(make_enum_singleton(vm, class_desc, k_cfgs[i], i)));
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "valueOf") == 0 && arg_count >= 1 && args[0].v.l) {
            const char *nm = art_obj_get_string(args[0].v.l);
            art_value_t ev = art_val_obj(NULL);
            if (nm && art_graphics_get_static_field(vm, class_desc, nm, &ev)) {
                if (out_ret) *out_ret = ev;
                return 1;
            }
            if (out_ret) *out_ret = art_val_obj(make_enum_singleton(vm, class_desc, "ARGB_8888", 3));
            return 1;
        }
    }

    /* === 10. View$MeasureSpec === */
    if (strcmp(class_desc, "Landroid/view/View$MeasureSpec;") == 0) {
        if (strcmp(method_name, "getSize") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(args[0].v.i & 0x3FFFFFFF);
            return 1;
        }
        if (strcmp(method_name, "getMode") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(args[0].v.i & (int32_t)0xC0000000U);
            return 1;
        }
        if (strcmp(method_name, "makeMeasureSpec") == 0 && arg_count >= 2) {
            if (out_ret) *out_ret = art_val_int((args[0].v.i & 0x3FFFFFFF) | (args[1].v.i & (int32_t)0xC0000000U));
            return 1;
        }
    }

    return 0;
}
