#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "art_internal.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* --- Helpers for StringBuilder & Map/List backing --- */

static void sb_append_cstr(art_object_t *sb, const char *s) {
    if (!sb) return;
    if (!s) s = "null";
    size_t slen = strlen(s);
    if (sb->str_len + slen + 1 > sb->str_cap) {
        size_t ncap = (sb->str_cap ? sb->str_cap * 2 : 64);
        while (ncap < sb->str_len + slen + 1) ncap *= 2;
        char *nb = (char *)realloc(sb->str_buf, ncap);
        if (!nb) return;
        sb->str_buf = nb;
        sb->str_cap = ncap;
    }
    memcpy(sb->str_buf + sb->str_len, s, slen);
    sb->str_len += slen;
    sb->str_buf[sb->str_len] = '\0';
}

static const char *val_to_cstr(art_vm_t *vm, const art_value_t *v, char *tmp, size_t tmp_sz) {
    if (!v) return "null";
    switch (v->kind) {
        case ART_VAL_INT:
            snprintf(tmp, tmp_sz, "%d", v->v.i);
            return tmp;
        case ART_VAL_LONG:
            snprintf(tmp, tmp_sz, "%lld", (long long)v->v.j);
            return tmp;
        case ART_VAL_FLOAT:
            snprintf(tmp, tmp_sz, "%g", (double)v->v.f);
            return tmp;
        case ART_VAL_DOUBLE:
            snprintf(tmp, tmp_sz, "%g", v->v.d);
            return tmp;
        case ART_VAL_OBJECT: {
            if (!v->v.l) return "null";
            const char *s = art_obj_get_string(v->v.l);
            if (s) return s;
            /* Try calling toString() if it's a boxed primitive or user class */
            if (strcmp(v->v.l->class_desc, "Ljava/lang/Integer;") == 0 ||
                strcmp(v->v.l->class_desc, "Ljava/lang/Boolean;") == 0 ||
                strcmp(v->v.l->class_desc, "Ljava/lang/Long;") == 0 ||
                strcmp(v->v.l->class_desc, "Ljava/lang/Float;") == 0 ||
                strcmp(v->v.l->class_desc, "Ljava/lang/Double;") == 0) {
                art_value_t fv;
                if (art_obj_get_field(v->v.l, "value", &fv) == 0) {
                    if (strcmp(v->v.l->class_desc, "Ljava/lang/Boolean;") == 0) {
                        return fv.v.i ? "true" : "false";
                    }
                    return val_to_cstr(vm, &fv, tmp, tmp_sz);
                }
            }
            snprintf(tmp, tmp_sz, "%.96s@%p", v->v.l->class_desc, (void *)v->v.l);
            return tmp;
        }
        default:
            return "";
    }
}

static int obj_map_put(art_object_t *obj, const char *key, art_value_t val) {
    if (!obj || !key) return -1;
    for (size_t i = 0; i < obj->map_count; i++) {
        if (obj->map_keys[i] && strcmp(obj->map_keys[i], key) == 0) {
            obj->map_vals[i] = val;
            return 0;
        }
    }
    if (obj->map_count >= obj->map_cap) {
        size_t ncap = obj->map_cap ? obj->map_cap * 2 : 16;
        char **nk = (char **)realloc(obj->map_keys, ncap * sizeof(char *));
        art_value_t *nv = (art_value_t *)realloc(obj->map_vals, ncap * sizeof(art_value_t));
        if (!nk || !nv) {
            if (nk) obj->map_keys = nk;
            if (nv) obj->map_vals = nv;
            return -1;
        }
        obj->map_keys = nk;
        obj->map_vals = nv;
        obj->map_cap = ncap;
    }
    size_t klen = strlen(key);
    char *kdup = (char *)malloc(klen + 1);
    if (!kdup) return -1;
    memcpy(kdup, key, klen + 1);
    obj->map_keys[obj->map_count] = kdup;
    obj->map_vals[obj->map_count] = val;
    obj->map_count++;
    return 0;
}

static int obj_map_get(const art_object_t *obj, const char *key, art_value_t *out) {
    if (!obj || !key) return -1;
    for (size_t i = 0; i < obj->map_count; i++) {
        if (obj->map_keys[i] && strcmp(obj->map_keys[i], key) == 0) {
            if (out) *out = obj->map_vals[i];
            return 0;
        }
    }
    return -1;
}

static int obj_list_add(art_object_t *obj, art_value_t val) {
    if (!obj) return -1;
    if (obj->map_count >= obj->map_cap) {
        size_t ncap = obj->map_cap ? obj->map_cap * 2 : 16;
        char **nk = (char **)realloc(obj->map_keys, ncap * sizeof(char *));
        art_value_t *nv = (art_value_t *)realloc(obj->map_vals, ncap * sizeof(art_value_t));
        if (!nk || !nv) {
            if (nk) obj->map_keys = nk;
            if (nv) obj->map_vals = nv;
            return -1;
        }
        obj->map_keys = nk;
        obj->map_vals = nv;
        obj->map_cap = ncap;
    }
    obj->map_keys[obj->map_count] = NULL;
    obj->map_vals[obj->map_count] = val;
    obj->map_count++;
    return 0;
}

/* --- Initialization --- */

void art_libcore_init(art_vm_t *vm) {
    if (!vm) return;
    /* Pre-seed Android 7.1.2 (API 25) Build$VERSION constants */
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "SDK_INT", art_val_int(25));
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "PREVIEW_SDK_INT", art_val_int(0));
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "RELEASE",
                            art_val_obj(art_vm_new_string(vm, "7.1.2")));
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "CODENAME",
                            art_val_obj(art_vm_new_string(vm, "REL")));
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "INCREMENTAL",
                            art_val_obj(art_vm_new_string(vm, "bb10.api25.1")));

    art_vm_set_static_field(vm, "Landroid/os/Build;", "MANUFACTURER",
                            art_val_obj(art_vm_new_string(vm, "BlackBerry")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "BRAND",
                            art_val_obj(art_vm_new_string(vm, "BlackBerry")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "MODEL",
                            art_val_obj(art_vm_new_string(vm, "Passport (BB10)")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "DEVICE",
                            art_val_obj(art_vm_new_string(vm, "passport")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "CPU_ABI",
                            art_val_obj(art_vm_new_string(vm, apk_host_abi())));
}

int art_libcore_get_static_field(art_vm_t *vm, const char *class_desc,
                                 const char *field_name, art_value_t *out) {
    if (!class_desc || !field_name || !out) return 0;

    if (strcmp(class_desc, "Landroid/os/Build$VERSION;") == 0) {
        if (strcmp(field_name, "SDK_INT") == 0) { *out = art_val_int(25); return 1; }
        if (strcmp(field_name, "RELEASE") == 0) { *out = art_val_obj(art_vm_new_string(vm, "7.1.2")); return 1; }
        if (strcmp(field_name, "CODENAME") == 0) { *out = art_val_obj(art_vm_new_string(vm, "REL")); return 1; }
    } else if (strcmp(class_desc, "Landroid/widget/LinearLayout;") == 0) {
        if (strcmp(field_name, "HORIZONTAL") == 0) { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "VERTICAL") == 0) { *out = art_val_int(1); return 1; }
    } else if (strcmp(class_desc, "Landroid/view/View;") == 0) {
        if (strcmp(field_name, "VISIBLE") == 0) { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "INVISIBLE") == 0) { *out = art_val_int(4); return 1; }
        if (strcmp(field_name, "GONE") == 0) { *out = art_val_int(8); return 1; }
    } else if (strcmp(class_desc, "Landroid/widget/Toast;") == 0) {
        if (strcmp(field_name, "LENGTH_SHORT") == 0) { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "LENGTH_LONG") == 0) { *out = art_val_int(1); return 1; }
    } else if (strcmp(class_desc, "Landroid/graphics/Color;") == 0) {
        if (strcmp(field_name, "BLACK") == 0) { *out = art_val_int((int32_t)0xFF000000U); return 1; }
        if (strcmp(field_name, "WHITE") == 0) { *out = art_val_int((int32_t)0xFFFFFFFFU); return 1; }
        if (strcmp(field_name, "RED") == 0)   { *out = art_val_int((int32_t)0xFFFF0000U); return 1; }
        if (strcmp(field_name, "GREEN") == 0) { *out = art_val_int((int32_t)0xFF00FF00U); return 1; }
        if (strcmp(field_name, "BLUE") == 0)  { *out = art_val_int((int32_t)0xFF0000FFU); return 1; }
        if (strcmp(field_name, "GRAY") == 0)  { *out = art_val_int((int32_t)0xFF888888U); return 1; }
        if (strcmp(field_name, "DKGRAY") == 0){ *out = art_val_int((int32_t)0xFF444444U); return 1; }
        if (strcmp(field_name, "LTGRAY") == 0){ *out = art_val_int((int32_t)0xFFCCCCCCU); return 1; }
        if (strcmp(field_name, "CYAN") == 0)  { *out = art_val_int((int32_t)0xFF00FFFFU); return 1; }
        if (strcmp(field_name, "YELLOW") == 0){ *out = art_val_int((int32_t)0xFFFFFF00U); return 1; }
        if (strcmp(field_name, "TRANSPARENT") == 0) { *out = art_val_int(0); return 1; }
    } else if (strcmp(class_desc, "Ljava/lang/Integer;") == 0) {
        if (strcmp(field_name, "MAX_VALUE") == 0) { *out = art_val_int(INT32_MAX); return 1; }
        if (strcmp(field_name, "MIN_VALUE") == 0) { *out = art_val_int(INT32_MIN); return 1; }
    }
    return 0;
}

static const char *view_short_type(const char *class_desc) {
    if (strcmp(class_desc, "Landroid/widget/LinearLayout;") == 0) return "LinearLayout";
    if (strcmp(class_desc, "Landroid/widget/FrameLayout;") == 0) return "FrameLayout";
    if (strcmp(class_desc, "Landroid/widget/ScrollView;") == 0) return "ScrollView";
    if (strcmp(class_desc, "Landroid/widget/TextView;") == 0) return "TextView";
    if (strcmp(class_desc, "Landroid/widget/Button;") == 0) return "Button";
    if (strcmp(class_desc, "Landroid/widget/EditText;") == 0) return "EditText";
    if (strcmp(class_desc, "Landroid/view/SurfaceView;") == 0) return "SurfaceView";
    if (strcmp(class_desc, "Landroid/view/View;") == 0 ||
        strcmp(class_desc, "Landroid/view/ViewGroup;") == 0) return "View";
    return NULL;
}

static int is_view_class(art_vm_t *vm, const char *class_desc, art_object_t *this_obj) {
    if (view_short_type(class_desc) != NULL) return 1;
    if (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/view/View;")) return 1;
    return 0;
}

static int is_activity_or_context(art_vm_t *vm, const char *class_desc, art_object_t *this_obj) {
    if (strcmp(class_desc, "Landroid/app/Activity;") == 0 ||
        strcmp(class_desc, "Landroid/content/Context;") == 0 ||
        strcmp(class_desc, "Landroid/content/ContextWrapper;") == 0) return 1;
    if (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/content/Context;")) return 1;
    return 0;
}

/* --- Main Libcore & Framework Dispatch --- */

int art_libcore_invoke(art_vm_t *vm,
                       const char *class_desc,
                       const char *method_name,
                       const char *method_sig,
                       art_object_t *this_obj,
                       const art_value_t *args,
                       int arg_count,
                       art_value_t *out_ret) {
    char tmp[128];

    /* 1. java.lang.StringBuilder / StringBuffer */
    if (strcmp(class_desc, "Ljava/lang/StringBuilder;") == 0 ||
        strcmp(class_desc, "Ljava/lang/StringBuffer;") == 0) {
        if (strcmp(method_name, "<init>") == 0) {
            if (this_obj && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                sb_append_cstr(this_obj, art_obj_get_string(args[0].v.l));
            }
            return 1;
        }
        if (strcmp(method_name, "append") == 0 && this_obj && arg_count >= 1) {
            if (method_sig && strncmp(method_sig, "(Z)", 3) == 0) {
                sb_append_cstr(this_obj, args[0].v.i ? "true" : "false");
            } else if (method_sig && strncmp(method_sig, "(C)", 3) == 0) {
                char cbuf[2] = { (char)(args[0].v.i & 0x7F), '\0' };
                sb_append_cstr(this_obj, cbuf);
            } else {
                sb_append_cstr(this_obj, val_to_cstr(vm, &args[0], tmp, sizeof(tmp)));
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, this_obj->str_buf ? this_obj->str_buf : ""));
            return 1;
        }
        if (strcmp(method_name, "length") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int((int32_t)this_obj->str_len);
            return 1;
        }
        if (strcmp(method_name, "setLength") == 0 && this_obj && arg_count >= 1) {
            int32_t nl = args[0].v.i;
            if (nl >= 0 && (size_t)nl <= this_obj->str_len && this_obj->str_buf) {
                this_obj->str_len = (size_t)nl;
                this_obj->str_buf[nl] = '\0';
            }
            return 1;
        }
    }

    /* 2. java.lang.String */
    if (strcmp(class_desc, "Ljava/lang/String;") == 0 ||
        strcmp(class_desc, "Ljava/lang/CharSequence;") == 0) {
        if (strcmp(method_name, "<init>") == 0) {
            if (this_obj && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                const char *s = art_obj_get_string(args[0].v.l);
                if (s) {
                    free(this_obj->str_buf);
                    size_t l = strlen(s);
                    this_obj->str_buf = (char *)malloc(l + 1);
                    if (this_obj->str_buf) { memcpy(this_obj->str_buf, s, l + 1); this_obj->str_len = l; }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "valueOf") == 0 && arg_count >= 1) {
            const char *s;
            if (method_sig && strncmp(method_sig, "(Z)", 3) == 0) s = args[0].v.i ? "true" : "false";
            else if (method_sig && strncmp(method_sig, "(C)", 3) == 0) {
                tmp[0] = (char)(args[0].v.i & 0x7F); tmp[1] = '\0'; s = tmp;
            } else {
                s = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, s));
            return 1;
        }
        const char *s = art_obj_get_string(this_obj);
        if (!s) s = "";
        if (strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj ? this_obj : art_vm_new_string(vm, ""));
            return 1;
        }
        if (strcmp(method_name, "length") == 0) {
            if (out_ret) *out_ret = art_val_int((int32_t)strlen(s));
            return 1;
        }
        if (strcmp(method_name, "isEmpty") == 0) {
            if (out_ret) *out_ret = art_val_int(s[0] == '\0' ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "charAt") == 0 && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            size_t len = strlen(s);
            if (out_ret) *out_ret = art_val_int((idx >= 0 && (size_t)idx < len) ? (unsigned char)s[idx] : 0);
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && arg_count >= 1) {
            const char *other = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            if (out_ret) *out_ret = art_val_int((other && strcmp(s, other) == 0) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "contains") == 0 && arg_count >= 1) {
            const char *sub = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            if (out_ret) *out_ret = art_val_int((sub && strstr(s, sub) != NULL) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "startsWith") == 0 && arg_count >= 1) {
            const char *pre = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            if (out_ret) *out_ret = art_val_int((pre && strncmp(s, pre, strlen(pre)) == 0) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "endsWith") == 0 && arg_count >= 1) {
            const char *suf = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            int ok = 0;
            if (suf) {
                size_t sl = strlen(s), fl = strlen(suf);
                if (fl <= sl && strcmp(s + sl - fl, suf) == 0) ok = 1;
            }
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "indexOf") == 0 && arg_count >= 1) {
            const char *sub = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            int32_t idx = -1;
            if (sub) {
                const char *f = strstr(s, sub);
                if (f) idx = (int32_t)(f - s);
            }
            if (out_ret) *out_ret = art_val_int(idx);
            return 1;
        }
        if (strcmp(method_name, "substring") == 0 && arg_count >= 1) {
            size_t len = strlen(s);
            int32_t b = args[0].v.i;
            int32_t e = (arg_count >= 2) ? args[1].v.i : (int32_t)len;
            if (b < 0) b = 0;
            if ((size_t)b > len) b = (int32_t)len;
            if (e < b) e = b;
            if ((size_t)e > len) e = (int32_t)len;
            size_t n = (size_t)(e - b);
            char *sub = (char *)malloc(n + 1);
            if (sub) { memcpy(sub, s + b, n); sub[n] = '\0'; }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sub ? sub : ""));
            free(sub);
            return 1;
        }
        if (strcmp(method_name, "concat") == 0 && arg_count >= 1) {
            const char *o = art_obj_get_string(args[0].v.l);
            if (!o) o = "";
            size_t l1 = strlen(s), l2 = strlen(o);
            char *cat = (char *)malloc(l1 + l2 + 1);
            if (cat) { memcpy(cat, s, l1); memcpy(cat + l1, o, l2 + 1); }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, cat ? cat : ""));
            free(cat);
            return 1;
        }
        if (strcmp(method_name, "trim") == 0) {
            while (*s && isspace((unsigned char)*s)) s++;
            size_t len = strlen(s);
            while (len > 0 && isspace((unsigned char)s[len - 1])) len--;
            char *tr = (char *)malloc(len + 1);
            if (tr) { memcpy(tr, s, len); tr[len] = '\0'; }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tr ? tr : ""));
            free(tr);
            return 1;
        }
        if (strcmp(method_name, "toUpperCase") == 0 || strcmp(method_name, "toLowerCase") == 0) {
            int up = (method_name[2] == 'U');
            size_t len = strlen(s);
            char *cp = (char *)malloc(len + 1);
            if (cp) {
                for (size_t i = 0; i < len; i++) {
                    cp[i] = (char)(up ? toupper((unsigned char)s[i]) : tolower((unsigned char)s[i]));
                }
                cp[len] = '\0';
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, cp ? cp : ""));
            free(cp);
            return 1;
        }
    }

    /* 3. java.lang.System */
    if (strcmp(class_desc, "Ljava/lang/System;") == 0) {
        if (strcmp(method_name, "loadLibrary") == 0 && arg_count >= 1) {
            const char *lib = art_obj_get_string(args[0].v.l);
            if (art_vm_load_native_library(vm, lib ? lib : "") != 0) {
                art_vm_throw(vm, "Ljava/lang/UnsatisfiedLinkError;", lib ? lib : "null");
            }
            return 1;
        }
        if (strcmp(method_name, "currentTimeMillis") == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            int64_t ms = (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
            if (out_ret) *out_ret = art_val_long(ms);
            return 1;
        }
        if (strcmp(method_name, "nanoTime") == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            int64_t ns = (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
            if (out_ret) *out_ret = art_val_long(ns);
            return 1;
        }
        if (strcmp(method_name, "arraycopy") == 0 && arg_count >= 5) {
            art_object_t *src = args[0].v.l;
            int32_t spos = args[1].v.i;
            art_object_t *dst = args[2].v.l;
            int32_t dpos = args[3].v.i;
            int32_t len = args[4].v.i;
            if (src && dst && src->kind == ART_OBJ_ARRAY && dst->kind == ART_OBJ_ARRAY &&
                spos >= 0 && dpos >= 0 && len >= 0 &&
                spos + len <= src->array_len && dpos + len <= dst->array_len) {
                memmove(&dst->array_data[dpos], &src->array_data[spos], (size_t)len * sizeof(art_value_t));
            }
            return 1;
        }
    }

    /* 4. java.lang.Math */
    if (strcmp(class_desc, "Ljava/lang/Math;") == 0) {
        if (strcmp(method_name, "abs") == 0 && arg_count >= 1) {
            if (args[0].kind == ART_VAL_INT) { if (out_ret) *out_ret = art_val_int(args[0].v.i < 0 ? -args[0].v.i : args[0].v.i); }
            else if (args[0].kind == ART_VAL_LONG) { if (out_ret) *out_ret = art_val_long(args[0].v.j < 0 ? -args[0].v.j : args[0].v.j); }
            else if (args[0].kind == ART_VAL_FLOAT) { if (out_ret) *out_ret = art_val_float(fabsf(args[0].v.f)); }
            else if (args[0].kind == ART_VAL_DOUBLE) { if (out_ret) *out_ret = art_val_double(fabs(args[0].v.d)); }
            return 1;
        }
        if ((strcmp(method_name, "min") == 0 || strcmp(method_name, "max") == 0) && arg_count >= 2) {
            int is_max = (method_name[1] == 'a');
            if (args[0].kind == ART_VAL_INT) {
                int32_t a = args[0].v.i, b = args[1].v.i;
                if (out_ret) *out_ret = art_val_int(is_max ? (a > b ? a : b) : (a < b ? a : b));
            } else if (args[0].kind == ART_VAL_LONG) {
                int64_t a = args[0].v.j, b = args[1].v.j;
                if (out_ret) *out_ret = art_val_long(is_max ? (a > b ? a : b) : (a < b ? a : b));
            } else if (args[0].kind == ART_VAL_DOUBLE) {
                double a = args[0].v.d, b = args[1].v.d;
                if (out_ret) *out_ret = art_val_double(is_max ? (a > b ? a : b) : (a < b ? a : b));
            }
            return 1;
        }
        if (strcmp(method_name, "sqrt") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_double(sqrt(args[0].v.d));
            return 1;
        }
        if (strcmp(method_name, "sin") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_double(sin(args[0].v.d));
            return 1;
        }
        if (strcmp(method_name, "cos") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_double(cos(args[0].v.d));
            return 1;
        }
        if (strcmp(method_name, "pow") == 0 && arg_count >= 2) {
            if (out_ret) *out_ret = art_val_double(pow(args[0].v.d, args[1].v.d));
            return 1;
        }
    }

    /* 5. Boxed primitives: Integer, Long, Float, Double, Boolean */
    if (strcmp(class_desc, "Ljava/lang/Integer;") == 0) {
        if (strcmp(method_name, "valueOf") == 0 && arg_count >= 1) {
            art_object_t *o = art_vm_new_object(vm, "Ljava/lang/Integer;");
            int32_t iv = (args[0].kind == ART_VAL_OBJECT)
                         ? (int32_t)strtol(art_obj_get_string(args[0].v.l) ? art_obj_get_string(args[0].v.l) : "0", NULL, 10)
                         : args[0].v.i;
            art_obj_set_field(o, "value", art_val_int(iv));
            if (out_ret) *out_ret = art_val_obj(o);
            return 1;
        }
        if (strcmp(method_name, "parseInt") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            int base = (arg_count >= 2) ? args[1].v.i : 10;
            if (out_ret) *out_ret = art_val_int((int32_t)strtol(s ? s : "0", NULL, base));
            return 1;
        }
        if (strcmp(method_name, "toString") == 0) {
            int32_t iv = 0;
            if (arg_count >= 1) iv = args[0].v.i;
            else if (this_obj) { art_value_t fv; if (art_obj_get_field(this_obj, "value", &fv) == 0) iv = fv.v.i; }
            snprintf(tmp, sizeof(tmp), "%d", iv);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            return 1;
        }
        if (strcmp(method_name, "intValue") == 0 && this_obj) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(this_obj, "value", &fv);
            if (out_ret) *out_ret = art_val_int(fv.v.i);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/lang/Long;") == 0 ||
        strcmp(class_desc, "Ljava/lang/Float;") == 0 ||
        strcmp(class_desc, "Ljava/lang/Double;") == 0 ||
        strcmp(class_desc, "Ljava/lang/Boolean;") == 0) {
        if (strcmp(method_name, "valueOf") == 0 && arg_count >= 1) {
            art_object_t *o = art_vm_new_object(vm, class_desc);
            art_obj_set_field(o, "value", args[0]);
            if (out_ret) *out_ret = art_val_obj(o);
            return 1;
        }
        if ((strcmp(method_name, "longValue") == 0 ||
             strcmp(method_name, "floatValue") == 0 ||
             strcmp(method_name, "doubleValue") == 0 ||
             strcmp(method_name, "booleanValue") == 0) && this_obj) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(this_obj, "value", &fv);
            if (out_ret) *out_ret = fv;
            return 1;
        }
        if (strcmp(method_name, "parseLong") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            if (out_ret) *out_ret = art_val_long((int64_t)strtoll(s ? s : "0", NULL, 10));
            return 1;
        }
        if (strcmp(method_name, "parseFloat") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            if (out_ret) *out_ret = art_val_float((float)strtod(s ? s : "0", NULL));
            return 1;
        }
        if (strcmp(method_name, "parseDouble") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            if (out_ret) *out_ret = art_val_double(strtod(s ? s : "0", NULL));
            return 1;
        }
    }

    /* 6. java.util.ArrayList */
    if (strcmp(class_desc, "Ljava/util/ArrayList;") == 0 ||
        strcmp(class_desc, "Ljava/util/List;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "add") == 0 && this_obj && arg_count >= 1) {
            obj_list_add(this_obj, args[arg_count - 1]);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            if (idx >= 0 && (size_t)idx < this_obj->map_count) {
                if (out_ret) *out_ret = this_obj->map_vals[idx];
            } else {
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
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

    /* 7. java.util.HashMap */
    if (strcmp(class_desc, "Ljava/util/HashMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/Map;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "put") == 0 && this_obj && arg_count >= 2) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t prev = art_val_obj(NULL);
            obj_map_get(this_obj, k, &prev);
            obj_map_put(this_obj, k, args[1]);
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && this_obj && arg_count >= 1) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t val = art_val_obj(NULL);
            obj_map_get(this_obj, k, &val);
            if (out_ret) *out_ret = val;
            return 1;
        }
        if (strcmp(method_name, "containsKey") == 0 && this_obj && arg_count >= 1) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            if (out_ret) *out_ret = art_val_int(obj_map_get(this_obj, k, NULL) == 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "size") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int((int32_t)this_obj->map_count);
            return 1;
        }
        if (strcmp(method_name, "clear") == 0 && this_obj) {
            for (size_t i = 0; i < this_obj->map_count; i++) free(this_obj->map_keys[i]);
            this_obj->map_count = 0;
            return 1;
        }
    }

    /* 8. android.util.Log */
    if (strcmp(class_desc, "Landroid/util/Log;") == 0) {
        int prio = 4;
        if (strcmp(method_name, "v") == 0) prio = 2;
        else if (strcmp(method_name, "d") == 0) prio = 3;
        else if (strcmp(method_name, "i") == 0) prio = 4;
        else if (strcmp(method_name, "w") == 0) prio = 5;
        else if (strcmp(method_name, "e") == 0) prio = 6;
        const char *tag = (arg_count >= 1) ? art_obj_get_string(args[0].v.l) : "ART";
        const char *msg = (arg_count >= 2) ? art_obj_get_string(args[1].v.l) : "";
        if (!tag) tag = "ART";
        if (!msg) msg = "";
        if (vm->has_bridge && vm->bridge.log_print) {
            vm->bridge.log_print(vm->bridge.user_data, prio, tag, msg);
        } else {
            fprintf(stderr, "[ART/Log/%d/%s] %s\n", prio, tag, msg);
        }
        if (out_ret) *out_ret = art_val_int((int32_t)strlen(msg));
        return 1;
    }

    /* 9. android.os.Bundle & android.content.Intent */
    if (strcmp(class_desc, "Landroid/os/Bundle;") == 0 ||
        strcmp(class_desc, "Landroid/content/Intent;") == 0) {
        if (strcmp(method_name, "<init>") == 0) {
            if (this_obj && arg_count == 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__action", args[0]);
            } else if (this_obj && arg_count == 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                art_value_t cname = art_val_obj(NULL);
                art_obj_get_field(args[1].v.l, "name", &cname);
                art_obj_set_field(this_obj, "__targetClass", cname);
            }
            return 1;
        }
        if (strcmp(method_name, "setAction") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__action", args[0]);
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getAction") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__action", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if ((strcmp(method_name, "putString") == 0 || strcmp(method_name, "putInt") == 0 ||
             strcmp(method_name, "putBoolean") == 0 || strcmp(method_name, "putExtra") == 0) &&
            this_obj && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            if (k) obj_map_put(this_obj, k, args[1]);
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "getString") == 0 || strcmp(method_name, "getStringExtra") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = art_obj_get_string(args[0].v.l);
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_obj(NULL);
            if (k) obj_map_get(this_obj, k, &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if ((strcmp(method_name, "getInt") == 0 || strcmp(method_name, "getIntExtra") == 0 ||
             strcmp(method_name, "getBoolean") == 0 || strcmp(method_name, "getBooleanExtra") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = art_obj_get_string(args[0].v.l);
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_int(0);
            if (k) obj_map_get(this_obj, k, &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
    }

    /* 10. android.graphics.Color */
    if (strcmp(class_desc, "Landroid/graphics/Color;") == 0) {
        if (strcmp(method_name, "rgb") == 0 && arg_count >= 3) {
            uint32_t c = 0xFF000000U |
                         ((uint32_t)(args[0].v.i & 0xFF) << 16) |
                         ((uint32_t)(args[1].v.i & 0xFF) << 8) |
                         (uint32_t)(args[2].v.i & 0xFF);
            if (out_ret) *out_ret = art_val_int((int32_t)c);
            return 1;
        }
        if (strcmp(method_name, "argb") == 0 && arg_count >= 4) {
            uint32_t c = ((uint32_t)(args[0].v.i & 0xFF) << 24) |
                         ((uint32_t)(args[1].v.i & 0xFF) << 16) |
                         ((uint32_t)(args[2].v.i & 0xFF) << 8) |
                         (uint32_t)(args[3].v.i & 0xFF);
            if (out_ret) *out_ret = art_val_int((int32_t)c);
            return 1;
        }
        if (strcmp(method_name, "parseColor") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            uint32_t c = 0xFF000000U;
            if (s && s[0] == '#') {
                unsigned long v = strtoul(s + 1, NULL, 16);
                c = (strlen(s + 1) <= 6) ? (0xFF000000U | (uint32_t)v) : (uint32_t)v;
            }
            if (out_ret) *out_ret = art_val_int((int32_t)c);
            return 1;
        }
    }

    /* 11. Android Views & Widgets (bridge + headless state mirror) */
    if (is_view_class(vm, class_desc, this_obj)) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            const char *vt = view_short_type(this_obj->class_desc);
            if (!vt) vt = view_short_type(class_desc);
            if (!vt) vt = "View";
            if (!this_obj->native_peer && vm->has_bridge && vm->bridge.view_create) {
                this_obj->native_peer = vm->bridge.view_create(vm->bridge.user_data, vt, this_obj);
                if (this_obj->native_peer) {
                    vm->compat.created_views++;
                }
            }
            return 1;
        }
        if (strcmp(method_name, "addView") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            obj_list_add(this_obj, args[0]);
            if (vm->has_bridge && vm->bridge.view_add_child) {
                vm->bridge.view_add_child(vm->bridge.user_data, this_obj->native_peer, args[0].v.l->native_peer);
            }
            return 1;
        }
        if (strcmp(method_name, "removeAllViews") == 0 && this_obj) {
            this_obj->map_count = 0;
            if (vm->has_bridge && vm->bridge.view_remove_all) {
                vm->bridge.view_remove_all(vm->bridge.user_data, this_obj->native_peer);
            }
            return 1;
        }
        if (strcmp(method_name, "setOrientation") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__orientation", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_orientation) {
                vm->bridge.view_set_orientation(vm->bridge.user_data, this_obj->native_peer, args[0].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "setPadding") == 0 && this_obj && arg_count >= 4) {
            if (vm->has_bridge && vm->bridge.view_set_padding) {
                vm->bridge.view_set_padding(vm->bridge.user_data, this_obj->native_peer,
                                            args[0].v.i, args[1].v.i, args[2].v.i, args[3].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "setBackgroundColor") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__bgColor", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_background_color) {
                vm->bridge.view_set_background_color(vm->bridge.user_data, this_obj->native_peer, (uint32_t)args[0].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "setVisibility") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__visibility", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_visibility) {
                vm->bridge.view_set_visibility(vm->bridge.user_data, this_obj->native_peer, args[0].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "setId") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__id", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_id) {
                vm->bridge.view_set_id(vm->bridge.user_data, this_obj->native_peer, args[0].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "getId") == 0 && this_obj) {
            art_value_t v = art_val_int(-1);
            art_obj_get_field(this_obj, "__id", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setOnClickListener") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__onClickListener", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_on_click_listener) {
                vm->bridge.view_set_on_click_listener(vm->bridge.user_data, this_obj->native_peer,
                                                      args[0].v.l, this_obj);
            }
            return 1;
        }
        if (strcmp(method_name, "performClick") == 0 && this_obj) {
            art_value_t lv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__onClickListener", &lv) == 0 && lv.v.l) {
                art_vm_invoke_click_listener(vm, lv.v.l, this_obj);
                if (out_ret) *out_ret = art_val_int(1);
            } else {
                if (out_ret) *out_ret = art_val_int(0);
            }
            return 1;
        }
        if (strcmp(method_name, "setText") == 0 && this_obj && arg_count >= 1) {
            const char *txt = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : "";
            if (!txt) txt = "";
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, txt)));
            if (vm->has_bridge && vm->bridge.text_set_text) {
                vm->bridge.text_set_text(vm->bridge.user_data, this_obj->native_peer, txt);
            }
            return 1;
        }
        if (strcmp(method_name, "getText") == 0 && this_obj) {
            const char *txt = NULL;
            if (vm->has_bridge && vm->bridge.text_get_text && this_obj->native_peer) {
                txt = vm->bridge.text_get_text(vm->bridge.user_data, this_obj->native_peer);
            }
            if (!txt) {
                art_value_t tv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__text", &tv) == 0 && tv.v.l) {
                    txt = art_obj_get_string(tv.v.l);
                }
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, txt ? txt : ""));
            return 1;
        }
        if (strcmp(method_name, "setHint") == 0 && this_obj && arg_count >= 1) {
            const char *h = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : "";
            if (!h) h = "";
            art_obj_set_field(this_obj, "__hint", art_val_obj(art_vm_new_string(vm, h)));
            if (vm->has_bridge && vm->bridge.text_set_hint) {
                vm->bridge.text_set_hint(vm->bridge.user_data, this_obj->native_peer, h);
            }
            return 1;
        }
        if (strcmp(method_name, "setTextSize") == 0 && this_obj && arg_count >= 1) {
            float sp = (arg_count >= 2) ? args[1].v.f : args[0].v.f;
            if (vm->has_bridge && vm->bridge.text_set_text_size) {
                vm->bridge.text_set_text_size(vm->bridge.user_data, this_obj->native_peer, sp);
            }
            return 1;
        }
        if (strcmp(method_name, "setTextColor") == 0 && this_obj && arg_count >= 1) {
            if (vm->has_bridge && vm->bridge.text_set_text_color) {
                vm->bridge.text_set_text_color(vm->bridge.user_data, this_obj->native_peer, (uint32_t)args[0].v.i);
            }
            return 1;
        }
    }

    /* 12. android.app.Activity & android.content.Context */
    if (is_activity_or_context(vm, class_desc, this_obj)) {
        if (strcmp(method_name, "setContentView") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__contentView", args[0]);
            if (vm->has_bridge && vm->bridge.activity_set_content_view && args[0].v.l) {
                vm->bridge.activity_set_content_view(vm->bridge.user_data, this_obj, args[0].v.l->native_peer);
            }
            return 1;
        }
        if (strcmp(method_name, "setTitle") == 0 && this_obj && arg_count >= 1) {
            const char *t = art_obj_get_string(args[0].v.l);
            if (!t) t = "";
            art_obj_set_field(this_obj, "__title", art_val_obj(art_vm_new_string(vm, t)));
            if (vm->has_bridge && vm->bridge.activity_set_title) {
                vm->bridge.activity_set_title(vm->bridge.user_data, this_obj, t);
            }
            return 1;
        }
        if (strcmp(method_name, "finish") == 0 && this_obj) {
            if (vm->has_bridge && vm->bridge.activity_finish) {
                vm->bridge.activity_finish(vm->bridge.user_data, this_obj);
            }
            return 1;
        }
        if (strcmp(method_name, "startActivity") == 0 && arg_count >= 1 && args[0].v.l) {
            if (vm->has_bridge && vm->bridge.activity_start_activity) {
                art_value_t tc = art_val_obj(NULL), act = art_val_obj(NULL);
                art_obj_get_field(args[0].v.l, "__targetClass", &tc);
                art_obj_get_field(args[0].v.l, "__action", &act);
                vm->bridge.activity_start_activity(vm->bridge.user_data,
                                                   art_obj_get_string(tc.v.l),
                                                   art_obj_get_string(act.v.l));
            }
            return 1;
        }
        if (strcmp(method_name, "getPackageName") == 0) {
            const char *pkg = (vm->has_bridge && vm->bridge.context_get_package_name)
                              ? vm->bridge.context_get_package_name(vm->bridge.user_data)
                              : "com.bb10.android7";
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, pkg ? pkg : ""));
            return 1;
        }
        if (strcmp(method_name, "getSharedPreferences") == 0 && arg_count >= 1) {
            art_object_t *sp = art_vm_new_object(vm, "Landroid/content/SharedPreferences;");
            art_obj_set_field(sp, "__prefsName", args[0]);
            if (out_ret) *out_ret = art_val_obj(sp);
            return 1;
        }
        if (strcmp(method_name, "getApplication") == 0 ||
            strcmp(method_name, "getApplicationContext") == 0) {
            art_object_t *app = vm->application_obj ? vm->application_obj : this_obj;
            if (out_ret) *out_ret = art_val_obj(app);
            return 1;
        }
        if (strcmp(method_name, "getBaseContext") == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getFilesDir") == 0) {
            const char *dir = (vm->has_bridge && vm->bridge.context_get_files_dir)
                              ? vm->bridge.context_get_files_dir(vm->bridge.user_data)
                              : "data/files";
            art_object_t *f = art_vm_new_object(vm, "Ljava/io/File;");
            art_obj_set_field(f, "path", art_val_obj(art_vm_new_string(vm, dir ? dir : "data/files")));
            if (out_ret) *out_ret = art_val_obj(f);
            return 1;
        }
    }

    /* 12b. Real-world Android OS & Java concurrency/reflection basics */
    if (strcmp(class_desc, "Landroid/os/SystemClock;") == 0) {
        struct timespec ts;
        int64_t ms = 0;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
            ms = (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
        }
        if (strcmp(method_name, "uptimeMillis") == 0 ||
            strcmp(method_name, "elapsedRealtime") == 0) {
            if (out_ret) *out_ret = art_val_long(ms);
            return 1;
        }
        if (strcmp(method_name, "elapsedRealtimeNanos") == 0) {
            if (out_ret) *out_ret = art_val_long(ms * 1000000LL);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/Process;") == 0) {
        if (strcmp(method_name, "myPid") == 0 || strcmp(method_name, "myTid") == 0) {
            if (out_ret) *out_ret = art_val_int(1000);
            return 1;
        }
        if (strcmp(method_name, "myUid") == 0) {
            if (out_ret) *out_ret = art_val_int(10000);
            return 1;
        }
        if (strcmp(method_name, "getStartUptimeMillis") == 0 ||
            strcmp(method_name, "getStartElapsedRealtime") == 0) {
            if (out_ret) *out_ret = art_val_long(1000LL);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/Looper;") == 0) {
        if (strcmp(method_name, "getMainLooper") == 0 || strcmp(method_name, "myLooper") == 0) {
            if (!vm->main_looper_obj) {
                vm->main_looper_obj = art_vm_new_object(vm, "Landroid/os/Looper;");
            }
            if (out_ret) *out_ret = art_val_obj(vm->main_looper_obj);
            return 1;
        }
        if (strcmp(method_name, "getThread") == 0) {
            if (!vm->main_thread_obj) {
                vm->main_thread_obj = art_vm_new_object(vm, "Ljava/lang/Thread;");
                art_obj_set_field(vm->main_thread_obj, "name", art_val_obj(art_vm_new_string(vm, "main")));
            }
            if (out_ret) *out_ret = art_val_obj(vm->main_thread_obj);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/lang/Thread;") == 0) {
        if (strcmp(method_name, "currentThread") == 0) {
            if (!vm->main_thread_obj) {
                vm->main_thread_obj = art_vm_new_object(vm, "Ljava/lang/Thread;");
                art_obj_set_field(vm->main_thread_obj, "name", art_val_obj(art_vm_new_string(vm, "main")));
            }
            if (out_ret) *out_ret = art_val_obj(vm->main_thread_obj);
            return 1;
        }
        if (strcmp(method_name, "getName") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            if (out_ret) *out_ret = nv.v.l ? nv : art_val_obj(art_vm_new_string(vm, "main"));
            return 1;
        }
        if (strcmp(method_name, "getId") == 0) {
            if (out_ret) *out_ret = art_val_long(1LL);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/lang/Enum;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "__enumName", args[0]);
            art_obj_set_field(this_obj, "__enumOrdinal", args[1]);
            return 1;
        }
        if (strcmp(method_name, "name") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__enumName", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "ordinal") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__enumOrdinal", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/lang/ref/WeakReference;") == 0 ||
        strcmp(class_desc, "Ljava/lang/ref/SoftReference;") == 0 ||
        strcmp(class_desc, "Ljava/lang/ref/Reference;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__referent", args[0]);
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__referent", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "clear") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__referent", art_val_obj(NULL));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicReference;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicBoolean;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicInteger;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicLong;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "value", args[0]);
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && this_obj) {
            art_value_t v = (strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicReference;") == 0)
                            ? art_val_obj(NULL)
                            : (strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicLong;") == 0
                               ? art_val_long(0) : art_val_int(0));
            art_obj_get_field(this_obj, "value", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if ((strcmp(method_name, "set") == 0 || strcmp(method_name, "lazySet") == 0) &&
            this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "value", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getAndSet") == 0 && this_obj && arg_count >= 1) {
            art_value_t prev = art_val_obj(NULL);
            art_obj_get_field(this_obj, "value", &prev);
            art_obj_set_field(this_obj, "value", args[0]);
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if (strcmp(method_name, "compareAndSet") == 0 && this_obj && arg_count >= 2) {
            art_value_t cur = (args[0].kind == ART_VAL_OBJECT) ? art_val_obj(NULL) : art_val_int(0);
            art_obj_get_field(this_obj, "value", &cur);
            int eq = (args[0].kind == ART_VAL_OBJECT) ? (cur.v.l == args[0].v.l)
                   : (args[0].kind == ART_VAL_LONG)   ? (cur.v.j == args[0].v.j)
                   : (cur.v.i == args[0].v.i);
            if (eq) art_obj_set_field(this_obj, "value", args[1]);
            if (out_ret) *out_ret = art_val_int(eq ? 1 : 0);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/ConcurrentLinkedQueue;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/CopyOnWriteArrayList;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/CopyOnWriteArraySet;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if ((strcmp(method_name, "add") == 0 || strcmp(method_name, "offer") == 0) &&
            this_obj && arg_count >= 1) {
            obj_list_add(this_obj, args[0]);
            if (out_ret) *out_ret = art_val_int(1);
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
    }

    if (strcmp(class_desc, "Ljava/util/WeakHashMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ConcurrentHashMap;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "put") == 0 && this_obj && arg_count >= 2) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t prev = art_val_obj(NULL);
            obj_map_get(this_obj, k, &prev);
            obj_map_put(this_obj, k, args[1]);
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && this_obj && arg_count >= 1) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t v = art_val_obj(NULL);
            obj_map_get(this_obj, k, &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "size") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int((int32_t)this_obj->map_count);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/lang/Class;") == 0) {
        if (strcmp(method_name, "getName") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            const char *raw = nv.v.l ? art_obj_get_string(nv.v.l) : "java.lang.Object";
            char dotted[192];
            size_t len = raw ? strlen(raw) : 0;
            size_t pos = 0;
            if (raw && len >= 2 && raw[0] == 'L' && raw[len - 1] == ';') {
                for (size_t i = 1; i + 1 < len && pos + 1 < sizeof(dotted); i++) {
                    dotted[pos++] = (raw[i] == '/') ? '.' : raw[i];
                }
                dotted[pos] = '\0';
            } else {
                snprintf(dotted, sizeof(dotted), "%s", raw ? raw : "java.lang.Object");
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, dotted));
            return 1;
        }
        if (strcmp(method_name, "forName") == 0 && arg_count >= 1) {
            const char *cname = art_obj_get_string(args[0].v.l);
            if (cname && art_vm_has_class(vm, cname)) {
                char norm[192];
                art_normalize_class_desc(cname, norm, sizeof(norm));
                art_object_t *co = art_vm_new_object(vm, "Ljava/lang/Class;");
                if (co) {
                    co->kind = ART_OBJ_CLASS;
                    art_obj_set_field(co, "name", art_val_obj(art_vm_new_string(vm, norm)));
                }
                if (out_ret) *out_ret = art_val_obj(co);
            } else {
                art_compat_record_missing_class(vm, cname ? cname : "(null)");
                art_vm_throw(vm, "Ljava/lang/ClassNotFoundException;", cname ? cname : "");
            }
            return 1;
        }
    }

    /* 13. android.widget.Toast */
    if (strcmp(class_desc, "Landroid/widget/Toast;") == 0) {
        if (strcmp(method_name, "makeText") == 0 && arg_count >= 3) {
            art_object_t *t = art_vm_new_object(vm, "Landroid/widget/Toast;");
            art_obj_set_field(t, "__text", args[1]);
            art_obj_set_field(t, "__duration", args[2]);
            if (out_ret) *out_ret = art_val_obj(t);
            return 1;
        }
        if (strcmp(method_name, "show") == 0 && this_obj) {
            art_value_t tv = art_val_obj(NULL), dv = art_val_int(0);
            art_obj_get_field(this_obj, "__text", &tv);
            art_obj_get_field(this_obj, "__duration", &dv);
            const char *txt = art_obj_get_string(tv.v.l);
            if (vm->has_bridge && vm->bridge.toast_show) {
                vm->bridge.toast_show(vm->bridge.user_data, txt ? txt : "", dv.v.i);
            }
            return 1;
        }
    }

    /* 14. android.content.SharedPreferences & Editor */
    if (strcmp(class_desc, "Landroid/content/SharedPreferences;") == 0 ||
        strcmp(class_desc, "Landroid/content/SharedPreferences$Editor;") == 0) {
        art_value_t pnv = art_val_obj(NULL);
        if (this_obj) art_obj_get_field(this_obj, "__prefsName", &pnv);
        const char *pname = art_obj_get_string(pnv.v.l);
        if (!pname) pname = "default";

        if (strcmp(method_name, "edit") == 0 && this_obj) {
            art_object_t *ed = art_vm_new_object(vm, "Landroid/content/SharedPreferences$Editor;");
            art_obj_set_field(ed, "__prefsName", art_val_obj(art_vm_new_string(vm, pname)));
            if (out_ret) *out_ret = art_val_obj(ed);
            return 1;
        }
        if (strcmp(method_name, "getString") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            const char *d = art_obj_get_string(args[1].v.l);
            const char *res = d;
            if (vm->has_bridge && vm->bridge.prefs_get_string && k) {
                res = vm->bridge.prefs_get_string(vm->bridge.user_data, pname, k, d ? d : "");
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, res ? res : ""));
            return 1;
        }
        if (strcmp(method_name, "putString") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            const char *v = art_obj_get_string(args[1].v.l);
            if (vm->has_bridge && vm->bridge.prefs_put_string && k) {
                vm->bridge.prefs_put_string(vm->bridge.user_data, pname, k, v ? v : "");
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getInt") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            int32_t res = args[1].v.i;
            if (vm->has_bridge && vm->bridge.prefs_get_int && k) {
                res = vm->bridge.prefs_get_int(vm->bridge.user_data, pname, k, res);
            }
            if (out_ret) *out_ret = art_val_int(res);
            return 1;
        }
        if (strcmp(method_name, "putInt") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            if (vm->has_bridge && vm->bridge.prefs_put_int && k) {
                vm->bridge.prefs_put_int(vm->bridge.user_data, pname, k, args[1].v.i);
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "apply") == 0 || strcmp(method_name, "commit") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
    }

    /* 15. M5 Bridges: AudioTrack, HttpURLConnection, GoogleApiAvailability */
    if (strcmp(class_desc, "Landroid/media/AudioTrack;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int rate = (arg_count >= 2) ? args[1].v.i : 44100;
            if (vm->has_bridge && vm->bridge.audio_open) {
                this_obj->native_peer = vm->bridge.audio_open(vm->bridge.user_data, rate, 2, 16);
            }
            return 1;
        }
        if (strcmp(method_name, "play") == 0 || strcmp(method_name, "stop") == 0) return 1;
        if (strcmp(method_name, "release") == 0 && this_obj) {
            if (vm->has_bridge && vm->bridge.audio_close && this_obj->native_peer) {
                vm->bridge.audio_close(vm->bridge.user_data, this_obj->native_peer);
                this_obj->native_peer = NULL;
            }
            return 1;
        }
        if (strcmp(method_name, "write") == 0 && this_obj && arg_count >= 3) {
            int32_t sz = args[2].v.i;
            if (out_ret) *out_ret = art_val_int(sz);
            return 1;
        }
    }

    if (strcmp(class_desc, "Lcom/google/android/gms/common/GoogleApiAvailability;") == 0) {
        if (strcmp(method_name, "getInstance") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, class_desc));
            return 1;
        }
        if (strcmp(method_name, "isGooglePlayServicesAvailable") == 0) {
            int st = (vm->has_bridge && vm->bridge.gms_is_available)
                     ? vm->bridge.gms_is_available(vm->bridge.user_data) : 0;
            if (out_ret) *out_ret = art_val_int(st);
            return 1;
        }
    }

    /* 16. java.lang.Object & Throwable defaults */
    if (strcmp(method_name, "toString") == 0 && this_obj) {
        const char *s = art_obj_get_string(this_obj);
        if (s) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, s));
        } else {
            snprintf(tmp, sizeof(tmp), "%.96s@%p", this_obj->class_desc, (void *)this_obj);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
        }
        return 1;
    }
    if (strcmp(method_name, "getMessage") == 0 && this_obj) {
        art_value_t mv = art_val_obj(NULL);
        art_obj_get_field(this_obj, "detailMessage", &mv);
        if (out_ret) *out_ret = mv;
        return 1;
    }
    if (strcmp(method_name, "equals") == 0 && this_obj && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int(this_obj == args[0].v.l ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "hashCode") == 0 && this_obj) {
        if (out_ret) *out_ret = art_val_int((int32_t)((uintptr_t)this_obj & 0x7FFFFFFFU));
        return 1;
    }
    if (strcmp(method_name, "getClass") == 0 && this_obj) {
        art_object_t *co = art_vm_new_object(vm, "Ljava/lang/Class;");
        if (co) {
            co->kind = ART_OBJ_CLASS;
            art_obj_set_field(co, "name", art_val_obj(art_vm_new_string(vm, this_obj->class_desc)));
        }
        if (out_ret) *out_ret = art_val_obj(co);
        return 1;
    }

    return 0;
}
