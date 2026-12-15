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

static art_object_t *make_enum_singleton(art_vm_t *vm, const char *cls, const char *name, int ordinal) {
    art_object_t *e = art_vm_new_object(vm, cls);
    if (e) {
        art_obj_set_field(e, "__name", art_val_obj(art_vm_new_string(vm, name)));
        art_obj_set_field(e, "__ordinal", art_val_int(ordinal));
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
        if (strcmp(field_name, "ARGB_8888") == 0) ord = 0;
        else if (strcmp(field_name, "RGB_565") == 0) ord = 1;
        else if (strcmp(field_name, "ALPHA_8") == 0) ord = 2;
        else if (strcmp(field_name, "ARGB_4444") == 0) ord = 3;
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
    if (strcmp(class_desc, "Landroid/view/SurfaceHolder;") == 0) {
        if (strcmp(field_name, "SURFACE_TYPE_NORMAL") == 0)       { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "SURFACE_TYPE_PUSH_BUFFERS") == 0) { *out = art_val_int(3); return 1; }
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
                txt = art_obj_get_string(args[0].v.l);
                if (txt) len = strlen(txt);
                x = args[1].v.f; y = args[2].v.f; po = args[3].v.l;
            } else if (arg_count >= 6) {
                x = args[3].v.f; y = args[4].v.f; po = args[5].v.l;
                if (args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                    int idx = args[1].v.i, cnt = args[2].v.i;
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
                        size_t si = args[1].v.i > 0 ? (size_t)args[1].v.i : 0;
                        size_t ei = args[2].v.i >= 0 ? (size_t)args[2].v.i : slen;
                        if (si > slen) si = slen;
                        if (ei > slen) ei = slen;
                        if (ei < si) ei = si;
                        txt = s + si;
                        len = ei - si;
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
    }

    if (strcmp(class_desc, "Landroid/graphics/drawable/BitmapDrawable;") == 0 ||
        strcmp(class_desc, "Landroid/graphics/drawable/Drawable;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count == 1) art_obj_set_field(this_obj, "__bitmap", args[0]);
            else if (arg_count >= 2) art_obj_set_field(this_obj, "__bitmap", args[1]);
            return 1;
        }
        if (strcmp(method_name, "getBitmap") == 0 && this_obj) {
            art_value_t bv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__bitmap", &bv);
            if (out_ret) *out_ret = bv;
            return 1;
        }
        if ((strcmp(method_name, "getIntrinsicWidth") == 0 || strcmp(method_name, "getIntrinsicHeight") == 0) && this_obj) {
            art_value_t bv = art_val_obj(NULL);
            int dim = 48;
            if (art_obj_get_field(this_obj, "__bitmap", &bv) == 0 && bv.v.l) {
                art_value_t dv = art_val_int(48);
                art_obj_get_field(bv.v.l, strcmp(method_name, "getIntrinsicWidth") == 0 ? "__width" : "__height", &dv);
                dim = dv.v.i;
            }
            if (out_ret) *out_ret = art_val_int(dim);
            return 1;
        }
        if (strcmp(method_name, "setBounds") == 0 && this_obj) {
            art_object_t *rc = art_vm_new_object(vm, "Landroid/graphics/Rect;");
            if (arg_count >= 4) {
                art_obj_set_field(rc, "left", args[0]);
                art_obj_set_field(rc, "top", args[1]);
                art_obj_set_field(rc, "right", args[2]);
                art_obj_set_field(rc, "bottom", args[3]);
            } else if (arg_count >= 1 && args[0].v.l) {
                rc = args[0].v.l;
            }
            art_obj_set_field(this_obj, "__bounds", art_val_obj(rc));
            return 1;
        }
        if (strcmp(method_name, "getBounds") == 0 && this_obj) {
            art_value_t rv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__bounds", &rv) != 0 || !rv.v.l) {
                rv = art_val_obj(art_vm_new_object(vm, "Landroid/graphics/Rect;"));
            }
            if (out_ret) *out_ret = rv;
            return 1;
        }
        if (strcmp(method_name, "draw") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_value_t bv = art_val_obj(NULL), rcv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__bitmap", &bv) == 0 && bv.v.l && bv.v.l->native_peer &&
                args[0].v.l->native_peer && vm->has_bridge && vm->bridge.canvas_draw_bitmap) {
                float dl = 0, dt = 0, dr = 48, db = 48;
                if (art_obj_get_field(this_obj, "__bounds", &rcv) == 0 && rcv.v.l) {
                    rectf_get_f(rcv.v.l, &dl, &dt, &dr, &db);
                }
                art_paint_state_t pst;
                paint_extract_state(NULL, &pst);
                vm->bridge.canvas_draw_bitmap(vm->bridge.user_data, args[0].v.l->native_peer,
                                              bv.v.l->native_peer, 0, 0, 0, 0, 0,
                                              dl, dt, dr, db, &pst);
            }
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
