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
                strcmp(v->v.l->class_desc, "Ljava/lang/Short;") == 0 ||
                strcmp(v->v.l->class_desc, "Ljava/lang/Byte;") == 0 ||
                strcmp(v->v.l->class_desc, "Ljava/lang/Character;") == 0 ||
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

    if (strcmp(field_name, "TYPE") == 0) {
        const char *prim = NULL;
        if (strcmp(class_desc, "Ljava/lang/Boolean;") == 0) prim = "Z";
        else if (strcmp(class_desc, "Ljava/lang/Byte;") == 0) prim = "B";
        else if (strcmp(class_desc, "Ljava/lang/Short;") == 0) prim = "S";
        else if (strcmp(class_desc, "Ljava/lang/Character;") == 0) prim = "C";
        else if (strcmp(class_desc, "Ljava/lang/Integer;") == 0) prim = "I";
        else if (strcmp(class_desc, "Ljava/lang/Long;") == 0) prim = "J";
        else if (strcmp(class_desc, "Ljava/lang/Float;") == 0) prim = "F";
        else if (strcmp(class_desc, "Ljava/lang/Double;") == 0) prim = "D";
        if (prim) {
            art_object_t *co = art_vm_new_object(vm, "Ljava/lang/Class;");
            if (co) {
                co->kind = ART_OBJ_CLASS;
                art_obj_set_field(co, "name", art_val_obj(art_vm_new_string(vm, prim)));
            }
            *out = art_val_obj(co);
            return 1;
        }
    }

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
    } else if (strcmp(class_desc, "Landroid/view/Gravity;") == 0) {
        if (strcmp(field_name, "CENTER") == 0) { *out = art_val_int(17); return 1; }
        if (strcmp(field_name, "CENTER_HORIZONTAL") == 0) { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "CENTER_VERTICAL") == 0) { *out = art_val_int(16); return 1; }
        if (strcmp(field_name, "LEFT") == 0 || strcmp(field_name, "START") == 0) { *out = art_val_int(3); return 1; }
        if (strcmp(field_name, "RIGHT") == 0 || strcmp(field_name, "END") == 0) { *out = art_val_int(5); return 1; }
        if (strcmp(field_name, "TOP") == 0) { *out = art_val_int(48); return 1; }
        if (strcmp(field_name, "BOTTOM") == 0) { *out = art_val_int(80); return 1; }
    } else if (strcmp(class_desc, "Landroid/view/ViewGroup$LayoutParams;") == 0 ||
               strcmp(class_desc, "Landroid/widget/LinearLayout$LayoutParams;") == 0) {
        if (strcmp(field_name, "MATCH_PARENT") == 0 || strcmp(field_name, "FILL_PARENT") == 0) { *out = art_val_int(-1); return 1; }
        if (strcmp(field_name, "WRAP_CONTENT") == 0) { *out = art_val_int(-2); return 1; }
    } else if (strcmp(class_desc, "Landroid/util/TypedValue;") == 0) {
        if (strcmp(field_name, "COMPLEX_UNIT_PX") == 0) { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "COMPLEX_UNIT_DIP") == 0) { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "COMPLEX_UNIT_SP") == 0) { *out = art_val_int(2); return 1; }
    } else if (strcmp(class_desc, "Ljava/lang/Double;") == 0) {
        if (strcmp(field_name, "NaN") == 0) { *out = art_val_double(0.0 / 0.0); return 1; }
        if (strcmp(field_name, "POSITIVE_INFINITY") == 0) { *out = art_val_double(1.0 / 0.0); return 1; }
    } else if (strcmp(class_desc, "Ljava/util/concurrent/TimeUnit;") == 0) {
        art_object_t *tu = art_vm_new_object(vm, "Ljava/util/concurrent/TimeUnit;");
        int64_t mult = 1000LL;
        if (strcmp(field_name, "MILLISECONDS") == 0) mult = 1LL;
        else if (strcmp(field_name, "SECONDS") == 0) mult = 1000LL;
        else if (strcmp(field_name, "MINUTES") == 0) mult = 60000LL;
        else if (strcmp(field_name, "HOURS") == 0) mult = 3600000LL;
        else if (strcmp(field_name, "DAYS") == 0) mult = 86400000LL;
        art_obj_set_field(tu, "__msMult", art_val_long(mult));
        *out = art_val_obj(tu);
        return 1;
    } else if (strcmp(class_desc, "Ljava/lang/Boolean;") == 0) {
        if (strcmp(field_name, "TRUE") == 0) {
            art_object_t *b = art_vm_new_object(vm, "Ljava/lang/Boolean;");
            art_obj_set_field(b, "value", art_val_int(1));
            *out = art_val_obj(b);
            return 1;
        }
        if (strcmp(field_name, "FALSE") == 0) {
            art_object_t *b = art_vm_new_object(vm, "Ljava/lang/Boolean;");
            art_obj_set_field(b, "value", art_val_int(0));
            *out = art_val_obj(b);
            return 1;
        }
    } else if (strcmp(field_name, "TYPE") == 0) {
        const char *prim = NULL;
        if (strcmp(class_desc, "Ljava/lang/Boolean;") == 0) prim = "Z";
        else if (strcmp(class_desc, "Ljava/lang/Byte;") == 0) prim = "B";
        else if (strcmp(class_desc, "Ljava/lang/Short;") == 0) prim = "S";
        else if (strcmp(class_desc, "Ljava/lang/Character;") == 0) prim = "C";
        else if (strcmp(class_desc, "Ljava/lang/Integer;") == 0) prim = "I";
        else if (strcmp(class_desc, "Ljava/lang/Long;") == 0) prim = "J";
        else if (strcmp(class_desc, "Ljava/lang/Float;") == 0) prim = "F";
        else if (strcmp(class_desc, "Ljava/lang/Double;") == 0) prim = "D";
        if (prim) {
            art_object_t *co = art_vm_new_object(vm, "Ljava/lang/Class;");
            if (co) {
                co->kind = ART_OBJ_CLASS;
                art_obj_set_field(co, "name", art_val_obj(art_vm_new_string(vm, prim)));
            }
            *out = art_val_obj(co);
            return 1;
        }
    }
    return 0;
}

static double val_to_double(const art_value_t *v) {
    if (!v) return 0.0;
    if (v->kind == ART_VAL_DOUBLE) return v->v.d;
    if (v->kind == ART_VAL_FLOAT) return (double)v->v.f;
    if (v->kind == ART_VAL_LONG) return (double)v->v.j;
    if (v->kind == ART_VAL_INT) return (double)v->v.i;
    if (v->kind == ART_VAL_OBJECT && v->v.l) {
        art_value_t fv;
        if (art_obj_get_field(v->v.l, "value", &fv) == 0) {
            return val_to_double(&fv);
        }
    }
    return 0.0;
}

static int64_t val_to_long(const art_value_t *v) {
    if (!v) return 0;
    if (v->kind == ART_VAL_LONG) return v->v.j;
    if (v->kind == ART_VAL_INT) return (int64_t)v->v.i;
    if (v->kind == ART_VAL_DOUBLE) return (int64_t)v->v.d;
    if (v->kind == ART_VAL_FLOAT) return (int64_t)v->v.f;
    if (v->kind == ART_VAL_OBJECT && v->v.l) {
        art_value_t fv;
        if (art_obj_get_field(v->v.l, "value", &fv) == 0) {
            return val_to_long(&fv);
        }
    }
    return 0;
}

static void java_format_string(art_vm_t *vm, const char *fmt, art_object_t *args_arr,
                               char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    if (!fmt) { out[0] = '\0'; return; }
    size_t pos = 0;
    int32_t seq_idx = 0;
    const char *p = fmt;
    while (*p && pos + 1 < out_sz) {
        if (*p != '%') {
            out[pos++] = *p++;
            continue;
        }
        p++;
        if (*p == '%') {
            out[pos++] = '%';
            p++;
            continue;
        }
        /* Optional positional index e.g. 1$ */
        int32_t arg_idx = -1;
        const char *q = p;
        if (isdigit((unsigned char)*q)) {
            int32_t num = 0;
            while (isdigit((unsigned char)*q)) {
                num = num * 10 + (*q - '0');
                q++;
            }
            if (*q == '$' && num > 0) {
                arg_idx = num - 1;
                p = q + 1;
            }
        }
        /* Flags, width, precision */
        char cfmt[32];
        size_t cf = 0;
        cfmt[cf++] = '%';
        while (*p && strchr("-+ 0#,", *p) != NULL && cf + 4 < sizeof(cfmt)) {
            if (*p != ',') cfmt[cf++] = *p;
            p++;
        }
        while (*p && isdigit((unsigned char)*p) && cf + 4 < sizeof(cfmt)) {
            cfmt[cf++] = *p++;
        }
        if (*p == '.' && cf + 4 < sizeof(cfmt)) {
            cfmt[cf++] = *p++;
            while (*p && isdigit((unsigned char)*p) && cf + 4 < sizeof(cfmt)) {
                cfmt[cf++] = *p++;
            }
        }
        char spec = *p ? *p++ : 's';
        if (arg_idx < 0) arg_idx = seq_idx++;

        art_value_t av = art_val_obj(NULL);
        int has_arg = 0;
        if (args_arr && args_arr->kind == ART_OBJ_ARRAY &&
            arg_idx >= 0 && arg_idx < args_arr->array_len) {
            av = args_arr->array_data[arg_idx];
            has_arg = 1;
        }

        char piece[256];
        piece[0] = '\0';
        if (spec == 's' || spec == 'S') {
            char tmp[128];
            const char *s = has_arg ? val_to_cstr(vm, &av, tmp, sizeof(tmp)) : "null";
            snprintf(piece, sizeof(piece), "%s", s ? s : "null");
        } else if (spec == 'd' || spec == 'i') {
            cfmt[cf++] = 'l'; cfmt[cf++] = 'l'; cfmt[cf++] = 'd'; cfmt[cf] = '\0';
            snprintf(piece, sizeof(piece), cfmt, (long long)val_to_long(&av));
        } else if (spec == 'x' || spec == 'X') {
            cfmt[cf++] = 'l'; cfmt[cf++] = 'l'; cfmt[cf++] = spec; cfmt[cf] = '\0';
            snprintf(piece, sizeof(piece), cfmt, (unsigned long long)val_to_long(&av));
        } else if (spec == 'f' || spec == 'e' || spec == 'E' || spec == 'g' || spec == 'G') {
            cfmt[cf++] = spec; cfmt[cf] = '\0';
            snprintf(piece, sizeof(piece), cfmt, val_to_double(&av));
        } else if (spec == 'c' || spec == 'C') {
            snprintf(piece, sizeof(piece), "%c", (char)(val_to_long(&av) & 0x7F));
        } else if (spec == 'b' || spec == 'B') {
            int bv = (av.kind == ART_VAL_OBJECT && av.v.l) ? (val_to_long(&av) != 0) : (av.v.i != 0);
            snprintf(piece, sizeof(piece), "%s", bv ? "true" : "false");
        } else {
            snprintf(piece, sizeof(piece), "%%%c", spec);
        }
        size_t plen = strlen(piece);
        if (pos + plen >= out_sz) plen = out_sz - 1 - pos;
        memcpy(out + pos, piece, plen);
        pos += plen;
    }
    out[pos] = '\0';
}

static int parse_strict_double(const char *s, double *out_val) {
    if (!s) return -1;
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) return -1;
    char *end = NULL;
    double d = strtod(s, &end);
    if (end == s) return -1;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '\0') return -1;
    if (out_val) *out_val = d;
    return 0;
}

static int parse_strict_long(const char *s, int base, long long *out_val) {
    if (!s) return -1;
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) return -1;
    char *end = NULL;
    long long v = strtoll(s, &end, base);
    if (end == s) return -1;
    while (*end && isspace((unsigned char)*end)) end++;
    if (*end != '\0') return -1;
    if (out_val) *out_val = v;
    return 0;
}

static art_object_t *headless_find_view_by_id(art_object_t *root, int32_t id) {
    if (!root || id == 0) return NULL;
    art_value_t iv = art_val_int(0);
    if (art_obj_get_field(root, "__id", &iv) == 0 && iv.v.i == id) {
        return root;
    }
    for (size_t i = 0; i < root->map_count; i++) {
        if (root->map_vals[i].kind == ART_VAL_OBJECT && root->map_vals[i].v.l) {
            art_object_t *f = headless_find_view_by_id(root->map_vals[i].v.l, id);
            if (f) return f;
        }
    }
    return NULL;
}

static const char *view_short_type(const char *class_desc) {
    if (strcmp(class_desc, "Landroid/widget/LinearLayout;") == 0 ||
        strcmp(class_desc, "Landroid/widget/RadioGroup;") == 0 ||
        strcmp(class_desc, "Lcom/google/android/material/textfield/TextInputLayout;") == 0) return "LinearLayout";
    if (strcmp(class_desc, "Landroid/widget/TableLayout;") == 0) return "TableLayout";
    if (strcmp(class_desc, "Landroid/widget/TableRow;") == 0) return "TableRow";
    if (strcmp(class_desc, "Landroid/widget/RelativeLayout;") == 0 ||
        strcmp(class_desc, "Landroidx/constraintlayout/widget/ConstraintLayout;") == 0 ||
        strcmp(class_desc, "Landroid/support/constraint/ConstraintLayout;") == 0 ||
        strcmp(class_desc, "Landroidx/coordinatorlayout/widget/CoordinatorLayout;") == 0) return "RelativeLayout";
    if (strcmp(class_desc, "Landroid/widget/GridLayout;") == 0) return "GridLayout";
    if (strcmp(class_desc, "Landroid/widget/FrameLayout;") == 0) return "FrameLayout";
    if (strcmp(class_desc, "Landroid/widget/ScrollView;") == 0 ||
        strcmp(class_desc, "Landroidx/core/widget/NestedScrollView;") == 0) return "ScrollView";
    if (strcmp(class_desc, "Landroid/widget/RadioButton;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/widget/AppCompatRadioButton;") == 0) return "RadioButton";
    if (strcmp(class_desc, "Landroid/widget/CheckBox;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/widget/AppCompatCheckBox;") == 0) return "CheckBox";
    if (strcmp(class_desc, "Landroid/widget/Switch;") == 0 ||
        strcmp(class_desc, "Landroid/widget/ToggleButton;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/widget/SwitchCompat;") == 0) return "Switch";
    if (strcmp(class_desc, "Landroid/widget/CompoundButton;") == 0) return "CheckBox";
    if (strcmp(class_desc, "Landroid/widget/EditText;") == 0 ||
        strcmp(class_desc, "Landroid/widget/AutoCompleteTextView;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/widget/AppCompatEditText;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/widget/AppCompatAutoCompleteTextView;") == 0 ||
        strcmp(class_desc, "Lcom/google/android/material/textfield/TextInputEditText;") == 0) return "EditText";
    if (strcmp(class_desc, "Landroid/widget/Button;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/widget/AppCompatButton;") == 0 ||
        strcmp(class_desc, "Landroid/support/v7/widget/AppCompatButton;") == 0 ||
        strcmp(class_desc, "Lcom/google/android/material/button/MaterialButton;") == 0) return "Button";
    if (strcmp(class_desc, "Landroid/widget/TextView;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/widget/AppCompatTextView;") == 0 ||
        strcmp(class_desc, "Landroid/support/v7/widget/AppCompatTextView;") == 0) return "TextView";
    if (strcmp(class_desc, "Landroid/widget/ImageView;") == 0 ||
        strcmp(class_desc, "Landroid/widget/ImageButton;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/widget/AppCompatImageView;") == 0) return "ImageView";
    if (strcmp(class_desc, "Landroid/widget/ProgressBar;") == 0) return "ProgressBar";
    if (strcmp(class_desc, "Landroid/widget/Space;") == 0) return "Space";
    if (strcmp(class_desc, "Landroid/webkit/WebView;") == 0) return "WebView";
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
        strcmp(class_desc, "Landroid/app/ListActivity;") == 0 ||
        strcmp(class_desc, "Landroid/app/Application;") == 0 ||
        strcmp(class_desc, "Landroid/content/Context;") == 0 ||
        strcmp(class_desc, "Landroid/content/ContextWrapper;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/app/AppCompatActivity;") == 0 ||
        strcmp(class_desc, "Landroid/support/v7/app/AppCompatActivity;") == 0 ||
        strcmp(class_desc, "Landroidx/fragment/app/FragmentActivity;") == 0 ||
        strcmp(class_desc, "Landroid/support/v4/app/FragmentActivity;") == 0 ||
        strcmp(class_desc, "Landroidx/activity/ComponentActivity;") == 0 ||
        strcmp(class_desc, "Landroidx/core/app/ComponentActivity;") == 0) return 1;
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

    /* 2. java.lang.String / CharSequence / Editable */
    if (strcmp(class_desc, "Ljava/lang/String;") == 0 ||
        strcmp(class_desc, "Ljava/lang/CharSequence;") == 0 ||
        strcmp(class_desc, "Landroid/text/Editable;") == 0 ||
        strcmp(class_desc, "Landroid/text/Spanned;") == 0 ||
        strcmp(class_desc, "Landroid/text/Spannable;") == 0) {
        if (strcmp(method_name, "<init>") == 0) {
            if (this_obj) {
                this_obj->kind = ART_OBJ_STRING;
                if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                    art_object_t *a0 = args[0].v.l;
                    if (a0->kind == ART_OBJ_ARRAY) {
                        int off = 0;
                        int cnt = a0->array_len;
                        if (arg_count >= 3 && args[1].kind == ART_VAL_INT && args[2].kind == ART_VAL_INT) {
                            off = args[1].v.i;
                            cnt = args[2].v.i;
                        }
                        if (off < 0) off = 0;
                        if (cnt < 0) cnt = 0;
                        if (off + cnt > a0->array_len) cnt = a0->array_len - off;
                        free(this_obj->str_buf);
                        if (a0->elem_desc[0] == 'C') {
                            /* char[] -> UTF-8 */
                            size_t cap = (size_t)cnt * 3 + 1;
                            this_obj->str_buf = (char *)malloc(cap);
                            size_t pos = 0;
                            if (this_obj->str_buf) {
                                for (int i = 0; i < cnt; i++) {
                                    uint32_t cp = (uint32_t)(a0->array_data[off + i].v.i & 0xFFFF);
                                    if (cp < 0x80U) {
                                        this_obj->str_buf[pos++] = (char)cp;
                                    } else if (cp < 0x800U) {
                                        this_obj->str_buf[pos++] = (char)(0xC0U | (cp >> 6));
                                        this_obj->str_buf[pos++] = (char)(0x80U | (cp & 0x3FU));
                                    } else {
                                        this_obj->str_buf[pos++] = (char)(0xE0U | (cp >> 12));
                                        this_obj->str_buf[pos++] = (char)(0x80U | ((cp >> 6) & 0x3FU));
                                        this_obj->str_buf[pos++] = (char)(0x80U | (cp & 0x3FU));
                                    }
                                }
                                this_obj->str_buf[pos] = '\0';
                                this_obj->str_len = pos;
                                this_obj->str_cap = cap;
                            }
                        } else {
                            /* byte[] -> UTF-8 */
                            this_obj->str_buf = (char *)malloc((size_t)cnt + 1);
                            if (this_obj->str_buf) {
                                for (int i = 0; i < cnt; i++) {
                                    this_obj->str_buf[i] = (char)(a0->array_data[off + i].v.i & 0xFF);
                                }
                                this_obj->str_buf[cnt] = '\0';
                                this_obj->str_len = (size_t)cnt;
                                this_obj->str_cap = (size_t)cnt + 1;
                            }
                        }
                    } else {
                        const char *s = art_obj_get_string(a0);
                        if (s) {
                            free(this_obj->str_buf);
                            size_t l = strlen(s);
                            this_obj->str_buf = (char *)malloc(l + 1);
                            if (this_obj->str_buf) {
                                memcpy(this_obj->str_buf, s, l + 1);
                                this_obj->str_len = l;
                                this_obj->str_cap = l + 1;
                            }
                        }
                    }
                } else if (!this_obj->str_buf) {
                    this_obj->str_buf = (char *)calloc(1, 1);
                    this_obj->str_len = 0;
                    this_obj->str_cap = 1;
                }
            }
            return 1;
        }
        if (strcmp(method_name, "format") == 0 && arg_count >= 2) {
            int fmt_i = (arg_count >= 3 && method_sig && strstr(method_sig, "Locale;")) ? 1 : 0;
            const char *fmt = (args[fmt_i].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[fmt_i].v.l) : "";
            art_object_t *aarr = (args[fmt_i + 1].kind == ART_VAL_OBJECT) ? args[fmt_i + 1].v.l : NULL;
            char fbuf[1024];
            java_format_string(vm, fmt, aarr, fbuf, sizeof(fbuf));
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, fbuf));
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
        if (strcmp(method_name, "equalsIgnoreCase") == 0 && arg_count >= 1) {
            const char *other = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            int eq = 0;
            if (other) {
                size_t l1 = strlen(s), l2 = strlen(other);
                if (l1 == l2) {
                    eq = 1;
                    for (size_t i = 0; i < l1; i++) {
                        if (tolower((unsigned char)s[i]) != tolower((unsigned char)other[i])) { eq = 0; break; }
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
        if (strcmp(method_name, "compareTo") == 0 && arg_count >= 1) {
            const char *other = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : "";
            if (out_ret) *out_ret = art_val_int(strcmp(s, other ? other : ""));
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
            size_t slen = strlen(s);
            int32_t from = (arg_count >= 2) ? args[1].v.i : 0;
            if (from < 0) from = 0;
            int32_t idx = -1;
            if ((size_t)from <= slen) {
                if (args[0].kind == ART_VAL_OBJECT) {
                    const char *sub = art_obj_get_string(args[0].v.l);
                    if (sub) {
                        const char *f = strstr(s + from, sub);
                        if (f) idx = (int32_t)(f - s);
                    }
                } else {
                    const char *f = strchr(s + from, (char)(args[0].v.i & 0xFF));
                    if (f) idx = (int32_t)(f - s);
                }
            }
            if (out_ret) *out_ret = art_val_int(idx);
            return 1;
        }
        if (strcmp(method_name, "lastIndexOf") == 0 && arg_count >= 1) {
            int32_t idx = -1;
            if (args[0].kind == ART_VAL_OBJECT) {
                const char *sub = art_obj_get_string(args[0].v.l);
                if (sub && *sub) {
                    const char *p = s, *found = NULL;
                    while ((p = strstr(p, sub)) != NULL) { found = p; p++; }
                    if (found) idx = (int32_t)(found - s);
                }
            } else {
                const char *f = strrchr(s, (char)(args[0].v.i & 0xFF));
                if (f) idx = (int32_t)(f - s);
            }
            if (out_ret) *out_ret = art_val_int(idx);
            return 1;
        }
        if ((strcmp(method_name, "substring") == 0 || strcmp(method_name, "subSequence") == 0) && arg_count >= 1) {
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
        if ((strcmp(method_name, "replace") == 0 || strcmp(method_name, "replaceAll") == 0 ||
             strcmp(method_name, "replaceFirst") == 0) && arg_count >= 2) {
            if (args[0].kind != ART_VAL_OBJECT && args[1].kind != ART_VAL_OBJECT) {
                /* replace(char oldChar, char newChar) */
                char oc = (char)(args[0].v.i & 0xFF);
                char nc = (char)(args[1].v.i & 0xFF);
                size_t len = strlen(s);
                char *cp = (char *)malloc(len + 1);
                if (cp) {
                    for (size_t i = 0; i < len; i++) cp[i] = (s[i] == oc) ? nc : s[i];
                    cp[len] = '\0';
                }
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, cp ? cp : ""));
                free(cp);
            } else {
                const char *from = art_obj_get_string(args[0].v.l);
                const char *to = art_obj_get_string(args[1].v.l);
                if (!from || !*from) {
                    if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, s));
                } else {
                    if (!to) to = "";
                    size_t flen = strlen(from), tlen = strlen(to);
                    size_t cap = strlen(s) * 2 + tlen + 32;
                    char *buf = (char *)malloc(cap);
                    size_t out_n = 0;
                    const char *cur = s;
                    int once = (strcmp(method_name, "replaceFirst") == 0);
                    while (buf && *cur) {
                        const char *hit = strstr(cur, from);
                        if (!hit) {
                            size_t rem = strlen(cur);
                            if (out_n + rem + 1 > cap) { cap = (out_n + rem + 1) * 2; buf = (char *)realloc(buf, cap); }
                            if (buf) { memcpy(buf + out_n, cur, rem); out_n += rem; }
                            break;
                        }
                        size_t pre = (size_t)(hit - cur);
                        if (out_n + pre + tlen + 1 > cap) { cap = (out_n + pre + tlen + 1) * 2; buf = (char *)realloc(buf, cap); }
                        if (buf) {
                            memcpy(buf + out_n, cur, pre); out_n += pre;
                            memcpy(buf + out_n, to, tlen); out_n += tlen;
                        }
                        cur = hit + flen;
                        if (once) {
                            size_t rem = strlen(cur);
                            if (out_n + rem + 1 > cap) { cap = (out_n + rem + 1) * 2; buf = (char *)realloc(buf, cap); }
                            if (buf) { memcpy(buf + out_n, cur, rem); out_n += rem; }
                            break;
                        }
                    }
                    if (buf) buf[out_n] = '\0';
                    if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, buf ? buf : s));
                    free(buf);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "split") == 0 && arg_count >= 1) {
            const char *delim = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : "";
            if (!delim || !*delim) {
                art_object_t *arr = art_vm_new_array(vm, "Ljava/lang/String;", 1);
                art_array_set(arr, 0, art_val_obj(art_vm_new_string(vm, s)));
                if (out_ret) *out_ret = art_val_obj(arr);
                return 1;
            }
            /* Unescape common single-char regex escapes like "\\." or "\\," */
            char dsingle[2] = {0, 0};
            if (delim[0] == '\\' && delim[1] != '\0' && delim[2] == '\0') {
                dsingle[0] = delim[1];
                delim = dsingle;
            }
            size_t dlen = strlen(delim);
            int32_t cnt = 1;
            const char *p = s;
            while ((p = strstr(p, delim)) != NULL) { cnt++; p += dlen; }
            art_object_t *arr = art_vm_new_array(vm, "Ljava/lang/String;", cnt);
            p = s;
            for (int32_t i = 0; i < cnt; i++) {
                const char *hit = strstr(p, delim);
                size_t seg = hit ? (size_t)(hit - p) : strlen(p);
                char *part = (char *)malloc(seg + 1);
                if (part) { memcpy(part, p, seg); part[seg] = '\0'; }
                art_array_set(arr, i, art_val_obj(art_vm_new_string(vm, part ? part : "")));
                free(part);
                if (hit) p = hit + dlen;
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "toCharArray") == 0) {
            size_t len = strlen(s);
            art_object_t *arr = art_vm_new_array(vm, "C", (int32_t)len);
            for (size_t i = 0; i < len; i++) art_array_set(arr, (int32_t)i, art_val_int((unsigned char)s[i]));
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "getBytes") == 0) {
            size_t len = strlen(s);
            art_object_t *arr = art_vm_new_array(vm, "B", (int32_t)len);
            for (size_t i = 0; i < len; i++) art_array_set(arr, (int32_t)i, art_val_int((int8_t)s[i]));
            if (out_ret) *out_ret = art_val_obj(arr);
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

    /* 2b. java.lang.Character */
    if (strcmp(class_desc, "Ljava/lang/Character;") == 0) {
        int ch = (arg_count >= 1) ? (args[0].v.i & 0xFF) : 0;
        if (strcmp(method_name, "isDigit") == 0) { if (out_ret) *out_ret = art_val_int(isdigit(ch) ? 1 : 0); return 1; }
        if (strcmp(method_name, "isLetter") == 0) { if (out_ret) *out_ret = art_val_int(isalpha(ch) ? 1 : 0); return 1; }
        if (strcmp(method_name, "isLetterOrDigit") == 0) { if (out_ret) *out_ret = art_val_int(isalnum(ch) ? 1 : 0); return 1; }
        if (strcmp(method_name, "isWhitespace") == 0) { if (out_ret) *out_ret = art_val_int(isspace(ch) ? 1 : 0); return 1; }
        if (strcmp(method_name, "toLowerCase") == 0) { if (out_ret) *out_ret = art_val_int(tolower(ch)); return 1; }
        if (strcmp(method_name, "toUpperCase") == 0) { if (out_ret) *out_ret = art_val_int(toupper(ch)); return 1; }
        if (strcmp(method_name, "getType") == 0) {
            int t = isdigit(ch) ? 9 : (isupper(ch) ? 1 : (islower(ch) ? 2 : (isspace(ch) ? 12 : 24)));
            if (out_ret) *out_ret = art_val_int(t);
            return 1;
        }
        if (strcmp(method_name, "valueOf") == 0) {
            art_object_t *o = art_vm_new_object(vm, "Ljava/lang/Character;");
            art_obj_set_field(o, "value", art_val_int(ch));
            if (out_ret) *out_ret = art_val_obj(o);
            return 1;
        }
        if (strcmp(method_name, "charValue") == 0 && this_obj) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(this_obj, "value", &fv);
            if (out_ret) *out_ret = fv;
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
        if (strcmp(method_name, "getProperty") == 0 && arg_count >= 1) {
            const char *k = art_obj_get_string(args[0].v.l);
            const char *def = (arg_count >= 2 && args[1].v.l) ? art_obj_get_string(args[1].v.l) : NULL;
            const char *val = def;
            if (k && strcmp(k, "os.name") == 0) val = "Linux";
            else if (k && strcmp(k, "os.arch") == 0) val = apk_host_abi();
            else if (k && strcmp(k, "java.vm.name") == 0) val = "Dalvik";
            else if (k && strcmp(k, "java.vm.version") == 0) val = "2.1.0";
            else if (k && strcmp(k, "file.separator") == 0) val = "/";
            else if (k && strcmp(k, "line.separator") == 0) val = "\n";
            if (out_ret) *out_ret = art_val_obj(val ? art_vm_new_string(vm, val) : NULL);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/lang/Runtime;") == 0) {
        if (strcmp(method_name, "getRuntime") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/lang/Runtime;"));
            return 1;
        }
        if (strcmp(method_name, "maxMemory") == 0) { if (out_ret) *out_ret = art_val_long(268435456LL); return 1; }
        if (strcmp(method_name, "totalMemory") == 0) { if (out_ret) *out_ret = art_val_long(67108864LL); return 1; }
        if (strcmp(method_name, "freeMemory") == 0) { if (out_ret) *out_ret = art_val_long(33554432LL); return 1; }
        if (strcmp(method_name, "availableProcessors") == 0) { if (out_ret) *out_ret = art_val_int(4); return 1; }
    }

    if (strcmp(class_desc, "Landroid/text/TextUtils;") == 0) {
        if (strcmp(method_name, "isEmpty") == 0 && arg_count >= 1) {
            const char *s = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            if (out_ret) *out_ret = art_val_int((!s || s[0] == '\0') ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && arg_count >= 2) {
            const char *a = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            const char *b = (args[1].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[1].v.l) : NULL;
            int eq = (a == b) || (a && b && strcmp(a, b) == 0);
            if (out_ret) *out_ret = art_val_int(eq ? 1 : 0);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/UUID;") == 0) {
        if (strcmp(method_name, "randomUUID") == 0) {
            art_object_t *u = art_vm_new_object(vm, "Ljava/util/UUID;");
            snprintf(tmp, sizeof(tmp), "bb10-%04x-%04x-%04x-000000000025",
                     (unsigned)(rand() & 0xFFFF), (unsigned)(rand() & 0xFFFF), (unsigned)(rand() & 0xFFFF));
            art_obj_set_field(u, "__text", art_val_obj(art_vm_new_string(vm, tmp)));
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/StrictMode;") == 0) {
        if (strcmp(method_name, "allowThreadDiskReads") == 0 ||
            strcmp(method_name, "allowThreadDiskWrites") == 0 ||
            strcmp(method_name, "getThreadPolicy") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/os/StrictMode$ThreadPolicy;"));
            return 1;
        }
        return 1;
    }

    /* 4. java.lang.Math */
    if (strcmp(class_desc, "Ljava/lang/Math;") == 0) {
        if (strcmp(method_name, "random") == 0) {
            if (out_ret) *out_ret = art_val_double((double)rand() / ((double)RAND_MAX + 1.0));
            return 1;
        }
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
        if (strcmp(method_name, "round") == 0 && arg_count >= 1) {
            if (args[0].kind == ART_VAL_FLOAT || (method_sig && strncmp(method_sig, "(F)", 3) == 0)) {
                if (out_ret) *out_ret = art_val_int((int32_t)floorf(args[0].v.f + 0.5f));
            } else {
                if (out_ret) *out_ret = art_val_long((int64_t)floor(args[0].v.d + 0.5));
            }
            return 1;
        }
        if (strcmp(method_name, "floor") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_double(floor(args[0].v.d));
            return 1;
        }
        if (strcmp(method_name, "ceil") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_double(ceil(args[0].v.d));
            return 1;
        }
        if (strcmp(method_name, "log") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_double(log(args[0].v.d));
            return 1;
        }
        if (strcmp(method_name, "log10") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_double(log10(args[0].v.d));
            return 1;
        }
        if (strcmp(method_name, "exp") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_double(exp(args[0].v.d));
            return 1;
        }
        if (strcmp(method_name, "tan") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_double(tan(args[0].v.d));
            return 1;
        }
    }

    /* 5. Boxed primitives: Integer, Long, Float, Double, Boolean */
    if (strcmp(class_desc, "Ljava/lang/Integer;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            int32_t iv = 0;
            if (args[0].kind == ART_VAL_OBJECT) {
                long long parsed = 0;
                if (parse_strict_long(art_obj_get_string(args[0].v.l), 10, &parsed) == 0) iv = (int32_t)parsed;
            } else {
                iv = args[0].v.i;
            }
            art_obj_set_field(this_obj, "value", art_val_int(iv));
            return 1;
        }
        if (strcmp(method_name, "valueOf") == 0 && arg_count >= 1) {
            int32_t iv = 0;
            if (args[0].kind == ART_VAL_OBJECT) {
                long long parsed = 0;
                if (parse_strict_long(art_obj_get_string(args[0].v.l), 10, &parsed) != 0) {
                    art_vm_throw(vm, "Ljava/lang/NumberFormatException;", "invalid int");
                    return 1;
                }
                iv = (int32_t)parsed;
            } else {
                iv = args[0].v.i;
            }
            art_object_t *o = art_vm_new_object(vm, "Ljava/lang/Integer;");
            art_obj_set_field(o, "value", art_val_int(iv));
            if (out_ret) *out_ret = art_val_obj(o);
            return 1;
        }
        if (strcmp(method_name, "parseInt") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            int base = (arg_count >= 2) ? args[1].v.i : 10;
            long long parsed = 0;
            if (parse_strict_long(s, base, &parsed) != 0) {
                art_vm_throw(vm, "Ljava/lang/NumberFormatException;", s ? s : "null");
                return 1;
            }
            if (out_ret) *out_ret = art_val_int((int32_t)parsed);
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
        if ((strcmp(method_name, "intValue") == 0 || strcmp(method_name, "shortValue") == 0 ||
             strcmp(method_name, "byteValue") == 0 || strcmp(method_name, "longValue") == 0 ||
             strcmp(method_name, "floatValue") == 0 || strcmp(method_name, "doubleValue") == 0) && this_obj) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(this_obj, "value", &fv);
            if (out_ret) {
                if (strcmp(method_name, "shortValue") == 0) *out_ret = art_val_int((int16_t)fv.v.i);
                else if (strcmp(method_name, "byteValue") == 0) *out_ret = art_val_int((int8_t)fv.v.i);
                else if (strcmp(method_name, "longValue") == 0) *out_ret = art_val_long((int64_t)fv.v.i);
                else if (strcmp(method_name, "floatValue") == 0) *out_ret = art_val_float((float)fv.v.i);
                else if (strcmp(method_name, "doubleValue") == 0) *out_ret = art_val_double((double)fv.v.i);
                else *out_ret = art_val_int(fv.v.i);
            }
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/lang/Long;") == 0 ||
        strcmp(class_desc, "Ljava/lang/Float;") == 0 ||
        strcmp(class_desc, "Ljava/lang/Double;") == 0 ||
        strcmp(class_desc, "Ljava/lang/Boolean;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_value_t box_val = args[0];
            if (args[0].kind == ART_VAL_OBJECT) {
                const char *s = art_obj_get_string(args[0].v.l);
                if (strcmp(class_desc, "Ljava/lang/Double;") == 0) {
                    double dv = 0.0; (void)parse_strict_double(s, &dv); box_val = art_val_double(dv);
                } else if (strcmp(class_desc, "Ljava/lang/Float;") == 0) {
                    double dv = 0.0; (void)parse_strict_double(s, &dv); box_val = art_val_float((float)dv);
                } else if (strcmp(class_desc, "Ljava/lang/Long;") == 0) {
                    long long lv = 0; (void)parse_strict_long(s, 10, &lv); box_val = art_val_long((int64_t)lv);
                } else if (strcmp(class_desc, "Ljava/lang/Boolean;") == 0) {
                    box_val = art_val_int((s && (strcmp(s, "true") == 0 || strcmp(s, "TRUE") == 0)) ? 1 : 0);
                }
            }
            art_obj_set_field(this_obj, "value", box_val);
            return 1;
        }
        if (strcmp(method_name, "valueOf") == 0 && arg_count >= 1) {
            art_value_t box_val = args[0];
            if (args[0].kind == ART_VAL_OBJECT) {
                const char *sv = art_obj_get_string(args[0].v.l);
                if (strcmp(class_desc, "Ljava/lang/Double;") == 0) {
                    double d = 0.0;
                    if (parse_strict_double(sv, &d) != 0) {
                        art_vm_throw(vm, "Ljava/lang/NumberFormatException;", sv ? sv : "null");
                        return 1;
                    }
                    box_val = art_val_double(d);
                } else if (strcmp(class_desc, "Ljava/lang/Float;") == 0) {
                    double d = 0.0;
                    if (parse_strict_double(sv, &d) != 0) {
                        art_vm_throw(vm, "Ljava/lang/NumberFormatException;", sv ? sv : "null");
                        return 1;
                    }
                    box_val = art_val_float((float)d);
                } else if (strcmp(class_desc, "Ljava/lang/Long;") == 0) {
                    long long lv = 0;
                    if (parse_strict_long(sv, 10, &lv) != 0) {
                        art_vm_throw(vm, "Ljava/lang/NumberFormatException;", sv ? sv : "null");
                        return 1;
                    }
                    box_val = art_val_long((int64_t)lv);
                } else if (strcmp(class_desc, "Ljava/lang/Boolean;") == 0) {
                    int bv = (sv && (strcmp(sv, "true") == 0 || strcmp(sv, "TRUE") == 0)) ? 1 : 0;
                    box_val = art_val_int(bv);
                }
            }
            art_object_t *o = art_vm_new_object(vm, class_desc);
            art_obj_set_field(o, "value", box_val);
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
        if (strcmp(method_name, "isNaN") == 0) {
            double d = (arg_count >= 1) ? val_to_double(&args[0]) : (this_obj ? val_to_double(&(art_value_t){.kind=ART_VAL_OBJECT,.v.l=this_obj}) : 0.0);
            if (out_ret) *out_ret = art_val_int(isnan(d) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isInfinite") == 0) {
            double d = (arg_count >= 1) ? val_to_double(&args[0]) : 0.0;
            if (out_ret) *out_ret = art_val_int(isinf(d) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "parseLong") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            long long lv = 0;
            if (parse_strict_long(s, (arg_count >= 2) ? args[1].v.i : 10, &lv) != 0) {
                art_vm_throw(vm, "Ljava/lang/NumberFormatException;", s ? s : "null");
                return 1;
            }
            if (out_ret) *out_ret = art_val_long((int64_t)lv);
            return 1;
        }
        if (strcmp(method_name, "parseFloat") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            double d = 0.0;
            if (parse_strict_double(s, &d) != 0) {
                art_vm_throw(vm, "Ljava/lang/NumberFormatException;", s ? s : "null");
                return 1;
            }
            if (out_ret) *out_ret = art_val_float((float)d);
            return 1;
        }
        if (strcmp(method_name, "parseDouble") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            double d = 0.0;
            if (parse_strict_double(s, &d) != 0) {
                art_vm_throw(vm, "Ljava/lang/NumberFormatException;", s ? s : "null");
                return 1;
            }
            if (out_ret) *out_ret = art_val_double(d);
            return 1;
        }
        if (strcmp(method_name, "parseBoolean") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            int bv = (s && (strcmp(s, "true") == 0 || strcmp(s, "TRUE") == 0)) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(bv);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0 && arg_count >= 1) {
            const char *sv = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sv));
            return 1;
        }
    }

    /* 6. java.util.ArrayList / LinkedList / List / HashSet / Set / Collections / Arrays */
    if (strcmp(class_desc, "Ljava/util/ArrayList;") == 0 ||
        strcmp(class_desc, "Ljava/util/LinkedList;") == 0 ||
        strcmp(class_desc, "Ljava/util/Vector;") == 0 ||
        strcmp(class_desc, "Ljava/util/Stack;") == 0 ||
        strcmp(class_desc, "Ljava/util/ArrayDeque;") == 0 ||
        strcmp(class_desc, "Ljava/util/HashSet;") == 0 ||
        strcmp(class_desc, "Ljava/util/LinkedHashSet;") == 0 ||
        strcmp(class_desc, "Ljava/util/TreeSet;") == 0 ||
        strcmp(class_desc, "Ljava/util/Set;") == 0 ||
        strcmp(class_desc, "Ljava/util/Collection;") == 0 ||
        strcmp(class_desc, "Ljava/util/List;") == 0 ||
        (this_obj && (art_obj_is_instance_of(vm, this_obj, "Ljava/util/ArrayList;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/HashSet;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/LinkedList;")))) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if ((strcmp(method_name, "add") == 0 || strcmp(method_name, "addLast") == 0 ||
             strcmp(method_name, "offer") == 0 || strcmp(method_name, "push") == 0) &&
            this_obj && arg_count >= 1) {
            obj_list_add(this_obj, args[arg_count - 1]);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "addAll") == 0 && this_obj && arg_count >= 1) {
            art_object_t *other = args[arg_count - 1].v.l;
            if (other) {
                for (size_t i = 0; i < other->map_count; i++) obj_list_add(this_obj, other->map_vals[i]);
            }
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
        if ((strcmp(method_name, "getFirst") == 0 || strcmp(method_name, "peek") == 0) && this_obj) {
            if (out_ret) *out_ret = (this_obj->map_count > 0) ? this_obj->map_vals[0] : art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "getLast") == 0 && this_obj) {
            if (out_ret) *out_ret = (this_obj->map_count > 0) ? this_obj->map_vals[this_obj->map_count - 1] : art_val_obj(NULL);
            return 1;
        }
        if ((strcmp(method_name, "poll") == 0 || strcmp(method_name, "removeFirst") == 0) && this_obj) {
            art_value_t first = art_val_obj(NULL);
            if (this_obj->map_count > 0) {
                first = this_obj->map_vals[0];
                for (size_t i = 1; i < this_obj->map_count; i++) {
                    this_obj->map_vals[i - 1] = this_obj->map_vals[i];
                }
                this_obj->map_count--;
            }
            if (out_ret) *out_ret = first;
            return 1;
        }
        if (strcmp(method_name, "contains") == 0 && this_obj && arg_count >= 1) {
            const char *needle = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            int found = 0;
            for (size_t i = 0; i < this_obj->map_count; i++) {
                char b2[128];
                if ((args[0].kind == ART_VAL_OBJECT && this_obj->map_vals[i].kind == ART_VAL_OBJECT &&
                     this_obj->map_vals[i].v.l == args[0].v.l) ||
                    strcmp(val_to_cstr(vm, &this_obj->map_vals[i], b2, sizeof(b2)), needle) == 0) {
                    found = 1;
                    break;
                }
            }
            if (out_ret) *out_ret = art_val_int(found);
            return 1;
        }
        if (strcmp(method_name, "remove") == 0 && this_obj && arg_count >= 1) {
            if (args[0].kind == ART_VAL_INT && args[0].v.i >= 0 && (size_t)args[0].v.i < this_obj->map_count) {
                art_value_t removed = this_obj->map_vals[args[0].v.i];
                for (size_t i = (size_t)args[0].v.i + 1; i < this_obj->map_count; i++) {
                    this_obj->map_vals[i - 1] = this_obj->map_vals[i];
                }
                this_obj->map_count--;
                if (out_ret) *out_ret = removed;
                return 1;
            }
            if (out_ret) *out_ret = art_val_int(0);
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
        if (strcmp(method_name, "iterator") == 0 && this_obj) {
            art_object_t *it = art_vm_new_object(vm, "Ljava/util/Iterator;");
            art_obj_set_field(it, "__list", art_val_obj(this_obj));
            art_obj_set_field(it, "__pos", art_val_int(0));
            if (out_ret) *out_ret = art_val_obj(it);
            return 1;
        }
        if (strcmp(method_name, "toArray") == 0 && this_obj) {
            art_object_t *arr = art_vm_new_array(vm, "Ljava/lang/Object;", (int32_t)this_obj->map_count);
            for (size_t i = 0; i < this_obj->map_count; i++) {
                art_array_set(arr, (int32_t)i, this_obj->map_vals[i]);
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/Iterator;") == 0) {
        art_value_t lv = art_val_obj(NULL), pv = art_val_int(0);
        if (this_obj) {
            art_obj_get_field(this_obj, "__list", &lv);
            art_obj_get_field(this_obj, "__pos", &pv);
        }
        if (strcmp(method_name, "hasNext") == 0) {
            int hn = (lv.v.l && pv.v.i >= 0 && (size_t)pv.v.i < lv.v.l->map_count) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(hn);
            return 1;
        }
        if (strcmp(method_name, "next") == 0) {
            art_value_t v = art_val_obj(NULL);
            if (lv.v.l && pv.v.i >= 0 && (size_t)pv.v.i < lv.v.l->map_count) {
                v = lv.v.l->map_vals[pv.v.i];
                art_obj_set_field(this_obj, "__pos", art_val_int(pv.v.i + 1));
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "remove") == 0) return 1;
    }

    if (strcmp(class_desc, "Ljava/util/Arrays;") == 0) {
        if (strcmp(method_name, "asList") == 0 && arg_count >= 1) {
            art_object_t *list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            art_object_t *arr = args[0].v.l;
            if (arr && arr->kind == ART_OBJ_ARRAY) {
                for (int32_t i = 0; i < arr->array_len; i++) obj_list_add(list, arr->array_data[i]);
            }
            if (out_ret) *out_ret = art_val_obj(list);
            return 1;
        }
        if ((strcmp(method_name, "copyOf") == 0 || strcmp(method_name, "copyOfRange") == 0) && arg_count >= 2) {
            art_object_t *src = args[0].v.l;
            int32_t from = (strcmp(method_name, "copyOfRange") == 0 && arg_count >= 3) ? args[1].v.i : 0;
            int32_t to = (strcmp(method_name, "copyOfRange") == 0 && arg_count >= 3) ? args[2].v.i : args[1].v.i;
            int32_t nlen = (to > from) ? (to - from) : 0;
            art_object_t *dst = art_vm_new_array(vm, (src && src->elem_desc[0]) ? src->elem_desc : "Ljava/lang/Object;", nlen);
            if (src && src->kind == ART_OBJ_ARRAY && dst) {
                for (int32_t i = 0; i < nlen && (from + i) < src->array_len; i++) {
                    if (from + i >= 0) dst->array_data[i] = src->array_data[from + i];
                }
            }
            if (out_ret) *out_ret = art_val_obj(dst);
            return 1;
        }
        if (strcmp(method_name, "fill") == 0 && arg_count >= 2 && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
            art_object_t *arr = args[0].v.l;
            int32_t from = (arg_count >= 4) ? args[1].v.i : 0;
            int32_t to = (arg_count >= 4) ? args[2].v.i : arr->array_len;
            if (from < 0) from = 0;
            if (to > arr->array_len) to = arr->array_len;
            art_value_t fv = args[arg_count - 1];
            for (int32_t i = from; i < to; i++) arr->array_data[i] = fv;
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && arg_count >= 2) {
            art_object_t *a = args[0].v.l, *b = args[1].v.l;
            int eq = (a == b);
            if (!eq && a && b && a->kind == ART_OBJ_ARRAY && b->kind == ART_OBJ_ARRAY && a->array_len == b->array_len) {
                eq = 1;
                for (int32_t i = 0; i < a->array_len; i++) {
                    if (a->array_data[i].v.j != b->array_data[i].v.j) { eq = 0; break; }
                }
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
        if (strcmp(method_name, "hashCode") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "[]"));
            return 1;
        }
        if (strcmp(method_name, "sort") == 0) return 1;
    }

    if (strcmp(class_desc, "Ljava/util/Collections;") == 0) {
        if (strcmp(method_name, "emptyList") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
        if (strcmp(method_name, "emptyMap") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/HashMap;"));
            return 1;
        }
        if (strcmp(method_name, "emptySet") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/HashSet;"));
            return 1;
        }
        if ((strcmp(method_name, "singletonList") == 0 || strcmp(method_name, "singleton") == 0) && arg_count >= 1) {
            art_object_t *c = art_vm_new_object(vm, strcmp(method_name, "singleton") == 0 ? "Ljava/util/HashSet;" : "Ljava/util/ArrayList;");
            obj_list_add(c, args[0]);
            if (out_ret) *out_ret = art_val_obj(c);
            return 1;
        }
        if ((strncmp(method_name, "unmodifiable", 12) == 0 ||
             strncmp(method_name, "synchronized", 12) == 0) && arg_count >= 1) {
            if (out_ret) *out_ret = args[0];
            return 1;
        }
        if (strcmp(method_name, "sort") == 0 || strcmp(method_name, "reverse") == 0) return 1;
        if (strcmp(method_name, "newSetFromMap") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/HashSet;"));
            return 1;
        }
    }

    /* 7. java.util.HashMap / LinkedHashMap / TreeMap / Hashtable / SparseArray */
    if (strcmp(class_desc, "Ljava/util/HashMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/LinkedHashMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/TreeMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/Hashtable;") == 0 ||
        strcmp(class_desc, "Ljava/util/Map;") == 0 ||
        strcmp(class_desc, "Landroid/util/SparseArray;") == 0 ||
        strcmp(class_desc, "Landroid/util/SparseIntArray;") == 0 ||
        strcmp(class_desc, "Landroid/util/SparseBooleanArray;") == 0 ||
        (this_obj && (art_obj_is_instance_of(vm, this_obj, "Ljava/util/HashMap;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/LinkedHashMap;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/TreeMap;")))) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "put") == 0 && this_obj && arg_count >= 2) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t prev = art_val_obj(NULL);
            obj_map_get(this_obj, k, &prev);
            obj_map_put(this_obj, k, args[1]);
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if (strcmp(method_name, "putIfAbsent") == 0 && this_obj && arg_count >= 2) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t prev = art_val_obj(NULL);
            if (obj_map_get(this_obj, k, &prev) == 0 && prev.v.l != NULL) {
                if (out_ret) *out_ret = prev;
            } else {
                obj_map_put(this_obj, k, args[1]);
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && this_obj && arg_count >= 1) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t val = (arg_count >= 2) ? args[1] : art_val_obj(NULL);
            obj_map_get(this_obj, k, &val);
            if (out_ret) *out_ret = val;
            return 1;
        }
        if ((strcmp(method_name, "remove") == 0 || strcmp(method_name, "delete") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t prev = art_val_obj(NULL);
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (this_obj->map_keys[i] && strcmp(this_obj->map_keys[i], k) == 0) {
                    prev = this_obj->map_vals[i];
                    free(this_obj->map_keys[i]);
                    for (size_t j = i + 1; j < this_obj->map_count; j++) {
                        this_obj->map_keys[j - 1] = this_obj->map_keys[j];
                        this_obj->map_vals[j - 1] = this_obj->map_vals[j];
                    }
                    this_obj->map_count--;
                    break;
                }
            }
            if (out_ret) *out_ret = prev;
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
        if (strcmp(method_name, "isEmpty") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int(this_obj->map_count == 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "clear") == 0 && this_obj) {
            for (size_t i = 0; i < this_obj->map_count; i++) free(this_obj->map_keys[i]);
            this_obj->map_count = 0;
            return 1;
        }
        if (strcmp(method_name, "putAll") == 0 && this_obj && arg_count >= 1 && args[0].v.l) {
            art_object_t *other = args[0].v.l;
            for (size_t i = 0; i < other->map_count; i++) {
                if (other->map_keys[i]) obj_map_put(this_obj, other->map_keys[i], other->map_vals[i]);
            }
            return 1;
        }
        if (strcmp(method_name, "values") == 0 && this_obj) {
            art_object_t *list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            for (size_t i = 0; i < this_obj->map_count; i++) obj_list_add(list, this_obj->map_vals[i]);
            if (out_ret) *out_ret = art_val_obj(list);
            return 1;
        }
        if (strcmp(method_name, "keySet") == 0 && this_obj) {
            art_object_t *set = art_vm_new_object(vm, "Ljava/util/HashSet;");
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (this_obj->map_keys[i]) obj_list_add(set, art_val_obj(art_vm_new_string(vm, this_obj->map_keys[i])));
            }
            if (out_ret) *out_ret = art_val_obj(set);
            return 1;
        }
        if (strcmp(method_name, "entrySet") == 0 && this_obj) {
            art_object_t *set = art_vm_new_object(vm, "Ljava/util/HashSet;");
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (this_obj->map_keys[i]) {
                    art_object_t *ent = art_vm_new_object(vm, "Ljava/util/Map$Entry;");
                    art_obj_set_field(ent, "__key", art_val_obj(art_vm_new_string(vm, this_obj->map_keys[i])));
                    art_obj_set_field(ent, "__val", this_obj->map_vals[i]);
                    obj_list_add(set, art_val_obj(ent));
                }
            }
            if (out_ret) *out_ret = art_val_obj(set);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/Map$Entry;") == 0) {
        if (strcmp(method_name, "getKey") == 0 && this_obj) {
            art_value_t kv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__key", &kv);
            if (out_ret) *out_ret = kv;
            return 1;
        }
        if (strcmp(method_name, "getValue") == 0 && this_obj) {
            art_value_t vv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__val", &vv);
            if (out_ret) *out_ret = vv;
            return 1;
        }
    }

    /* 7b. NumberFormat / DecimalFormat / Pattern / Matcher */
    if (strcmp(class_desc, "Ljava/text/NumberFormat;") == 0 ||
        strcmp(class_desc, "Ljava/text/DecimalFormat;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "getInstance") == 0 || strcmp(method_name, "getNumberInstance") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/text/DecimalFormat;"));
            return 1;
        }
        if (strcmp(method_name, "format") == 0 && arg_count >= 1) {
            snprintf(tmp, sizeof(tmp), "%.2f", val_to_double(&args[0]));
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            return 1;
        }
        if (strcmp(method_name, "setMaximumFractionDigits") == 0 ||
            strcmp(method_name, "setMinimumFractionDigits") == 0) return 1;
    }

    if (strcmp(class_desc, "Ljava/util/regex/Pattern;") == 0) {
        if (strcmp(method_name, "compile") == 0 && arg_count >= 1) {
            art_object_t *p = art_vm_new_object(vm, "Ljava/util/regex/Pattern;");
            art_obj_set_field(p, "__pat", args[0]);
            if (out_ret) *out_ret = art_val_obj(p);
            return 1;
        }
        if (strcmp(method_name, "matcher") == 0 && this_obj && arg_count >= 1) {
            art_object_t *m = art_vm_new_object(vm, "Ljava/util/regex/Matcher;");
            art_value_t pv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__pat", &pv);
            art_obj_set_field(m, "__pat", pv);
            art_obj_set_field(m, "__input", args[0]);
            if (out_ret) *out_ret = art_val_obj(m);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/regex/Matcher;") == 0) {
        art_value_t pv = art_val_obj(NULL), iv = art_val_obj(NULL);
        if (this_obj) {
            art_obj_get_field(this_obj, "__pat", &pv);
            art_obj_get_field(this_obj, "__input", &iv);
        }
        const char *pat = art_obj_get_string(pv.v.l);
        const char *inp = art_obj_get_string(iv.v.l);
        if (strcmp(method_name, "matches") == 0) {
            int ok = (pat && inp && strcmp(pat, inp) == 0) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "find") == 0) {
            int ok = (pat && inp && strstr(inp, pat) != NULL) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "group") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, inp ? inp : ""));
            return 1;
        }
        if (strcmp(method_name, "replaceAll") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, inp ? inp : ""));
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
        if (strcmp(method_name, "setClass") == 0 && this_obj && arg_count >= 2) {
            if (args[1].v.l) {
                art_value_t nv = art_val_obj(NULL);
                if (art_obj_get_field(args[1].v.l, "name", &nv) == 0 && nv.v.l) {
                    art_obj_set_field(this_obj, "__targetClass", nv);
                }
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "setAction") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__action", args[0]);
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "addCategory") == 0 || strcmp(method_name, "setFlags") == 0 ||
            strcmp(method_name, "addFlags") == 0 || strcmp(method_name, "setPackage") == 0 ||
            strcmp(method_name, "setClassName") == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getAction") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__action", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getScheme") == 0 || strcmp(method_name, "getDataString") == 0 ||
            strcmp(method_name, "getData") == 0 || strcmp(method_name, "getType") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "hasExtra") == 0 && this_obj && arg_count >= 1) {
            const char *k = art_obj_get_string(args[0].v.l);
            if (out_ret) *out_ret = art_val_int((k && obj_map_get(this_obj, k, NULL) == 0) ? 1 : 0);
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
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__ctx", args[0]);
            }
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
        if (strcmp(method_name, "getVisibility") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__visibility", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setEnabled") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__enabled", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_enabled) {
                vm->bridge.view_set_enabled(vm->bridge.user_data, this_obj->native_peer, args[0].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "isEnabled") == 0 && this_obj) {
            art_value_t v = art_val_int(1);
            art_obj_get_field(this_obj, "__enabled", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setTag") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__tag", args[arg_count - 1]);
            return 1;
        }
        if (strcmp(method_name, "getTag") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__tag", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setOnLongClickListener") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__onLongClickListener", args[0]);
            return 1;
        }
        if (strcmp(method_name, "setChecked") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__checked", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_checked) {
                vm->bridge.view_set_checked(vm->bridge.user_data, this_obj->native_peer, args[0].v.i);
            }
            return 1;
        }
        if (strcmp(method_name, "isChecked") == 0 && this_obj) {
            int chk = 0;
            if (vm->has_bridge && vm->bridge.view_get_checked && this_obj->native_peer) {
                chk = vm->bridge.view_get_checked(vm->bridge.user_data, this_obj->native_peer);
            } else {
                art_value_t cv = art_val_int(0);
                art_obj_get_field(this_obj, "__checked", &cv);
                chk = cv.v.i;
            }
            if (out_ret) *out_ret = art_val_int(chk ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "toggle") == 0 && this_obj) {
            int chk = 0;
            if (vm->has_bridge && vm->bridge.view_get_checked && this_obj->native_peer) {
                chk = !vm->bridge.view_get_checked(vm->bridge.user_data, this_obj->native_peer);
                if (vm->bridge.view_set_checked) {
                    vm->bridge.view_set_checked(vm->bridge.user_data, this_obj->native_peer, chk);
                }
            }
            art_obj_set_field(this_obj, "__checked", art_val_int(chk));
            return 1;
        }
        if (strcmp(method_name, "setOnCheckedChangeListener") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__onCheckedChangeListener", args[0]);
            return 1;
        }
        if (strcmp(method_name, "addTextChangedListener") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__textWatcher", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_text_watcher) {
                vm->bridge.view_set_text_watcher(vm->bridge.user_data, this_obj->native_peer, args[0].v.l);
            }
            return 1;
        }
        if (strcmp(method_name, "removeTextChangedListener") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__textWatcher", art_val_obj(NULL));
            if (vm->has_bridge && vm->bridge.view_set_text_watcher) {
                vm->bridge.view_set_text_watcher(vm->bridge.user_data, this_obj->native_peer, NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "findViewById") == 0 && this_obj && arg_count >= 1) {
            art_object_t *found = NULL;
            if (vm->has_bridge && vm->bridge.view_find_by_id && vm->bridge.view_get_java_obj) {
                void *peer = vm->bridge.view_find_by_id(vm->bridge.user_data, this_obj->native_peer, args[0].v.i);
                if (peer) found = vm->bridge.view_get_java_obj(vm->bridge.user_data, peer);
            }
            if (!found) found = headless_find_view_by_id(this_obj, args[0].v.i);
            if (out_ret) *out_ret = art_val_obj(found);
            return 1;
        }
        if (strcmp(method_name, "requestFocus") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "invalidate") == 0 || strcmp(method_name, "postInvalidate") == 0) {
            if (this_obj && vm->has_bridge && vm->bridge.view_invalidate && this_obj->native_peer) {
                vm->bridge.view_invalidate(vm->bridge.user_data, this_obj->native_peer);
            }
            return 1;
        }
        if (strcmp(method_name, "getWidth") == 0 || strcmp(method_name, "getMeasuredWidth") == 0) {
            int w = 0, h = 0;
            if (this_obj && vm->has_bridge && vm->bridge.view_get_size && this_obj->native_peer) {
                vm->bridge.view_get_size(vm->bridge.user_data, this_obj->native_peer, &w, &h);
            }
            if (w <= 0 && this_obj) {
                art_value_t wv = art_val_int(0);
                if (art_obj_get_field(this_obj, "__width", &wv) == 0) w = wv.v.i;
            }
            if (w <= 0) {
                int dw = 1440, dh = 1248; float dens = 2.0f;
                if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                    vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
                }
                w = dw;
            }
            if (out_ret) *out_ret = art_val_int(w);
            return 1;
        }
        if (strcmp(method_name, "getHeight") == 0 || strcmp(method_name, "getMeasuredHeight") == 0) {
            int w = 0, h = 0;
            if (this_obj && vm->has_bridge && vm->bridge.view_get_size && this_obj->native_peer) {
                vm->bridge.view_get_size(vm->bridge.user_data, this_obj->native_peer, &w, &h);
            }
            if (h <= 0 && this_obj) {
                art_value_t hv = art_val_int(0);
                if (art_obj_get_field(this_obj, "__height", &hv) == 0) h = hv.v.i;
            }
            if (h <= 0) {
                int dw = 1440, dh = 1248; float dens = 2.0f;
                if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                    vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
                }
                h = dh;
            }
            if (out_ret) *out_ret = art_val_int(h);
            return 1;
        }
        if (strcmp(method_name, "setOnTouchListener") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__onTouchListener", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_on_touch_listener) {
                vm->bridge.view_set_on_touch_listener(vm->bridge.user_data, this_obj->native_peer,
                                                      args[0].v.l, this_obj);
            }
            return 1;
        }
        if (strcmp(method_name, "setOnKeyListener") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__onKeyListener", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_on_key_listener) {
                vm->bridge.view_set_on_key_listener(vm->bridge.user_data, this_obj->native_peer,
                                                    args[0].v.l, this_obj);
            }
            return 1;
        }
        if (strcmp(method_name, "setImageBitmap") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__imageBitmap", args[0]);
            if (vm->has_bridge && vm->bridge.view_set_image_bitmap) {
                vm->bridge.view_set_image_bitmap(vm->bridge.user_data, this_obj->native_peer,
                                                 args[0].v.l ? args[0].v.l->native_peer : NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "getLocationOnScreen") == 0 && arg_count >= 1 && args[0].v.l &&
            args[0].v.l->kind == ART_OBJ_ARRAY && args[0].v.l->array_len >= 2) {
            args[0].v.l->array_data[0] = art_val_int(0);
            args[0].v.l->array_data[1] = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getWindowVisibleDisplayFrame") == 0 && arg_count >= 1 && args[0].v.l) {
            int dw = 1440, dh = 1248; float dens = 2.0f;
            if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
            }
            art_obj_set_field(args[0].v.l, "left", art_val_int(0));
            art_obj_set_field(args[0].v.l, "top", art_val_int(0));
            art_obj_set_field(args[0].v.l, "right", art_val_int(dw));
            art_obj_set_field(args[0].v.l, "bottom", art_val_int(dh));
            return 1;
        }
        if (strcmp(method_name, "getWindowToken") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/os/Binder;"));
            return 1;
        }
        if (strcmp(method_name, "dispatchTouchEvent") == 0 || strcmp(method_name, "onTouchEvent") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "setMinLines") == 0 || strcmp(method_name, "setMaxLines") == 0 ||
            strcmp(method_name, "setSingleLine") == 0 || strcmp(method_name, "setFilters") == 0 ||
            strcmp(method_name, "setInputType") == 0 || strcmp(method_name, "setImeOptions") == 0 ||
            strcmp(method_name, "setSelection") == 0 || strcmp(method_name, "setTransformationMethod") == 0 ||
            strcmp(method_name, "setOnFocusChangeListener") == 0 ||
            strcmp(method_name, "setOnEditorActionListener") == 0 ||
            strcmp(method_name, "setHintTextColor") == 0 || strcmp(method_name, "setTypeface") == 0 ||
            strcmp(method_name, "setMaxEms") == 0 || strcmp(method_name, "setEllipsize") == 0 ||
            strcmp(method_name, "setAdapter") == 0 || strcmp(method_name, "setOnItemClickListener") == 0 ||
            strcmp(method_name, "onMeasure") == 0 || strcmp(method_name, "onLayout") == 0 ||
            strcmp(method_name, "onDraw") == 0 || strcmp(method_name, "setMeasuredDimension") == 0 ||
            strcmp(method_name, "clearFocus") == 0 ||
            strcmp(method_name, "requestLayout") == 0 ||
            strcmp(method_name, "setGravity") == 0 ||
            strcmp(method_name, "setClickable") == 0 ||
            strcmp(method_name, "setFocusable") == 0 ||
            strcmp(method_name, "setFocusableInTouchMode") == 0 ||
            strcmp(method_name, "setContentDescription") == 0 ||
            strcmp(method_name, "setImageResource") == 0 ||
            strcmp(method_name, "setImageDrawable") == 0 ||
            strcmp(method_name, "setBackgroundResource") == 0 ||
            strcmp(method_name, "setBackgroundDrawable") == 0 ||
            strcmp(method_name, "setError") == 0 ||
            strcmp(method_name, "setWillNotDraw") == 0 ||
            strcmp(method_name, "setZOrderOnTop") == 0 ||
            strcmp(method_name, "setZOrderMediaOverlay") == 0 ||
            strcmp(method_name, "bringToFront") == 0) {
            return 1;
        }
        if (strcmp(method_name, "setLayoutParams") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__layoutParams", args[0]);
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                vm->has_bridge && vm->bridge.view_set_weight) {
                art_value_t wv = art_val_float(0.0f);
                if (art_obj_get_field(args[0].v.l, "weight", &wv) == 0 && wv.v.f > 0.0f) {
                    vm->bridge.view_set_weight(vm->bridge.user_data, this_obj->native_peer, wv.v.f);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "getLayoutParams") == 0 && this_obj) {
            art_value_t lp = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__layoutParams", &lp) != 0 || !lp.v.l) {
                lp = art_val_obj(art_vm_new_object(vm, "Landroid/view/ViewGroup$LayoutParams;"));
            }
            if (out_ret) *out_ret = lp;
            return 1;
        }
        if (strcmp(method_name, "getResources") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/content/res/Resources;"));
            return 1;
        }
        if (strcmp(method_name, "getContext") == 0) {
            art_value_t cv = art_val_obj(NULL);
            if (this_obj && art_obj_get_field(this_obj, "__ctx", &cv) == 0 && cv.v.l) {
                if (out_ret) *out_ret = cv;
                return 1;
            }
            art_object_t *ctx = vm->main_activity_obj ? vm->main_activity_obj
                              : (vm->application_obj ? vm->application_obj
                                 : art_vm_new_object(vm, "Landroid/content/Context;"));
            if (out_ret) *out_ret = art_val_obj(ctx);
            return 1;
        }
        if (strcmp(method_name, "getHolder") == 0 && this_obj) {
            art_value_t hv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__holder", &hv) != 0 || !hv.v.l) {
                art_object_t *h = art_vm_new_object(vm, "Landroid/view/SurfaceHolder;");
                art_obj_set_field(h, "__view", art_val_obj(this_obj));
                hv = art_val_obj(h);
                art_obj_set_field(this_obj, "__holder", hv);
            }
            if (out_ret) *out_ret = hv;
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
            const char *txt = NULL;
            if (args[0].kind == ART_VAL_OBJECT) {
                txt = art_obj_get_string(args[0].v.l);
            } else if (vm->has_bridge && vm->bridge.res_get_string) {
                txt = vm->bridge.res_get_string(vm->bridge.user_data, args[0].v.i);
            }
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
            const char *h = NULL;
            if (args[0].kind == ART_VAL_OBJECT) {
                h = art_obj_get_string(args[0].v.l);
            } else if (vm->has_bridge && vm->bridge.res_get_string) {
                h = vm->bridge.res_get_string(vm->bridge.user_data, args[0].v.i);
            }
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
            if (args[0].kind == ART_VAL_INT || (method_sig && strncmp(method_sig, "(I)", 3) == 0)) {
                /* Binary AXML LayoutInflater path: setContentView(R.layout.*) */
                art_object_t *root_obj = NULL;
                if (vm->has_bridge && vm->bridge.layout_inflate) {
                    root_obj = vm->bridge.layout_inflate(vm->bridge.user_data, vm, this_obj, args[0].v.i);
                }
                if (root_obj) {
                    vm->compat.created_views++;
                    art_obj_set_field(this_obj, "__contentView", art_val_obj(root_obj));
                    if (vm->has_bridge && vm->bridge.activity_set_content_view && root_obj->native_peer) {
                        vm->bridge.activity_set_content_view(vm->bridge.user_data, this_obj, root_obj->native_peer);
                    }
                }
            } else {
                art_obj_set_field(this_obj, "__contentView", args[0]);
                if (vm->has_bridge && vm->bridge.activity_set_content_view && args[0].v.l) {
                    vm->bridge.activity_set_content_view(vm->bridge.user_data, this_obj, args[0].v.l->native_peer);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "findViewById") == 0 && this_obj && arg_count >= 1) {
            art_object_t *found = NULL;
            if (vm->has_bridge && vm->bridge.view_find_by_id && vm->bridge.view_get_java_obj) {
                void *peer = vm->bridge.view_find_by_id(vm->bridge.user_data, NULL, args[0].v.i);
                if (peer) found = vm->bridge.view_get_java_obj(vm->bridge.user_data, peer);
            }
            if (!found) {
                art_value_t cv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__contentView", &cv) == 0 && cv.v.l) {
                    found = headless_find_view_by_id(cv.v.l, args[0].v.i);
                }
            }
            if (out_ret) *out_ret = art_val_obj(found);
            return 1;
        }
        if ((strcmp(method_name, "getString") == 0 || strcmp(method_name, "getText") == 0) && arg_count >= 1) {
            const char *res_str = NULL;
            if (vm->has_bridge && vm->bridge.res_get_string) {
                res_str = vm->bridge.res_get_string(vm->bridge.user_data, args[0].v.i);
            }
            if (!res_str) res_str = "";
            if (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                char fbuf[1024];
                java_format_string(vm, res_str, args[1].v.l, fbuf, sizeof(fbuf));
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, fbuf));
            } else {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, res_str));
            }
            return 1;
        }
        if (strcmp(method_name, "getResources") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/content/res/Resources;"));
            return 1;
        }
        if (strcmp(method_name, "getLayoutInflater") == 0) {
            art_object_t *inf = art_vm_new_object(vm, "Landroid/view/LayoutInflater;");
            art_obj_set_field(inf, "__ctx", art_val_obj(this_obj));
            if (out_ret) *out_ret = art_val_obj(inf);
            return 1;
        }
        if (strcmp(method_name, "getIntent") == 0 && this_obj) {
            art_value_t iv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__intent", &iv) != 0 || !iv.v.l) {
                iv = art_val_obj(art_vm_new_object(vm, "Landroid/content/Intent;"));
                art_obj_set_field(this_obj, "__intent", iv);
            }
            if (out_ret) *out_ret = iv;
            return 1;
        }
        if (strcmp(method_name, "setIntent") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__intent", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getWindow") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/view/Window;"));
            return 1;
        }
        if (strcmp(method_name, "getWindowManager") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/view/WindowManager;"));
            return 1;
        }
        if (strcmp(method_name, "getMenuInflater") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/view/MenuInflater;"));
            return 1;
        }
        if (strcmp(method_name, "getSupportActionBar") == 0 || strcmp(method_name, "getActionBar") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/app/ActionBar;"));
            return 1;
        }
        if (strcmp(method_name, "getSystemService") == 0 && arg_count >= 1) {
            const char *sname = art_obj_get_string(args[0].v.l);
            const char *cls = "Ljava/lang/Object;";
            if (sname && strcmp(sname, "layout_inflater") == 0) cls = "Landroid/view/LayoutInflater;";
            else if (sname && strcmp(sname, "window") == 0) cls = "Landroid/view/WindowManager;";
            else if (sname && strcmp(sname, "display") == 0) cls = "Landroid/hardware/display/DisplayManager;";
            else if (sname && strcmp(sname, "input_method") == 0) cls = "Landroid/view/inputmethod/InputMethodManager;";
            else if (sname && strcmp(sname, "connectivity") == 0) cls = "Landroid/net/ConnectivityManager;";
            else if (sname && strcmp(sname, "audio") == 0) cls = "Landroid/media/AudioManager;";
            else if (sname && strcmp(sname, "power") == 0) cls = "Landroid/os/PowerManager;";
            else if (sname && strcmp(sname, "activity") == 0) cls = "Landroid/app/ActivityManager;";
            else if (sname && strcmp(sname, "phone") == 0) cls = "Landroid/telephony/TelephonyManager;";
            else if (sname && strcmp(sname, "alarm") == 0) cls = "Landroid/app/AlarmManager;";
            else if (sname && strcmp(sname, "notification") == 0) cls = "Landroid/app/NotificationManager;";
            else if (sname && strcmp(sname, "location") == 0) cls = "Landroid/location/LocationManager;";
            else if (sname && strcmp(sname, "wifi") == 0) cls = "Landroid/net/wifi/WifiManager;";
            else if (sname && strcmp(sname, "sensor") == 0) cls = "Landroid/hardware/SensorManager;";
            else if (sname && strcmp(sname, "clipboard") == 0) cls = "Landroid/content/ClipboardManager;";
            else if (sname && strcmp(sname, "vibrator") == 0) cls = "Landroid/os/Vibrator;";
            art_object_t *svc = art_vm_new_object(vm, cls);
            art_obj_set_field(svc, "__ctx", art_val_obj(this_obj));
            if (out_ret) *out_ret = art_val_obj(svc);
            return 1;
        }
        if (strcmp(method_name, "getPackageManager") == 0) {
            art_object_t *pm = art_vm_new_object(vm, "Landroid/content/pm/PackageManager;");
            if (out_ret) *out_ret = art_val_obj(pm);
            return 1;
        }
        if (strcmp(method_name, "getApplicationInfo") == 0) {
            art_object_t *ai = art_vm_new_object(vm, "Landroid/content/pm/ApplicationInfo;");
            const char *dir = (vm->has_bridge && vm->bridge.context_get_files_dir)
                              ? vm->bridge.context_get_files_dir(vm->bridge.user_data) : "data/files";
            art_obj_set_field(ai, "dataDir", art_val_obj(art_vm_new_string(vm, dir ? dir : "data/files")));
            art_obj_set_field(ai, "sourceDir", art_val_obj(art_vm_new_string(vm, "app.apk")));
            art_obj_set_field(ai, "nativeLibraryDir", art_val_obj(art_vm_new_string(vm, vm->native_lib_dir)));
            if (out_ret) *out_ret = art_val_obj(ai);
            return 1;
        }
        if (strcmp(method_name, "openFileInput") == 0 && arg_count >= 1) {
            const char *dir = (vm->has_bridge && vm->bridge.context_get_files_dir)
                              ? vm->bridge.context_get_files_dir(vm->bridge.user_data) : "data/files";
            const char *fn = art_obj_get_string(args[0].v.l);
            char pbuf[512];
            snprintf(pbuf, sizeof(pbuf), "%.250s/%.200s", dir ? dir : "data/files", fn ? fn : "");
            art_object_t *fis = art_vm_new_object(vm, "Ljava/io/FileInputStream;");
            art_value_t fa = art_val_obj(art_vm_new_string(vm, pbuf));
            art_value_t dummy = art_val_void();
            (void)art_vm_invoke_resolved(vm, "Ljava/io/FileInputStream;", "<init>", "(Ljava/lang/String;)V",
                                         fis, &fa, 1, 0, &dummy);
            if (out_ret) *out_ret = art_val_obj(fis);
            return 1;
        }
        if (strcmp(method_name, "openFileOutput") == 0 && arg_count >= 1) {
            const char *dir = (vm->has_bridge && vm->bridge.context_get_files_dir)
                              ? vm->bridge.context_get_files_dir(vm->bridge.user_data) : "data/files";
            const char *fn = art_obj_get_string(args[0].v.l);
            char pbuf[512];
            snprintf(pbuf, sizeof(pbuf), "%.250s/%.200s", dir ? dir : "data/files", fn ? fn : "");
            art_object_t *fos = art_vm_new_object(vm, "Ljava/io/FileOutputStream;");
            art_value_t fa = art_val_obj(art_vm_new_string(vm, pbuf));
            art_value_t dummy = art_val_void();
            (void)art_vm_invoke_resolved(vm, "Ljava/io/FileOutputStream;", "<init>", "(Ljava/lang/String;)V",
                                         fos, &fa, 1, 0, &dummy);
            if (out_ret) *out_ret = art_val_obj(fos);
            return 1;
        }
        if (strcmp(method_name, "registerReceiver") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "unregisterReceiver") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getAssets") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/content/res/AssetManager;"));
            return 1;
        }
        if (strcmp(method_name, "getContentResolver") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/content/ContentResolver;"));
            return 1;
        }
        if (strcmp(method_name, "checkCallingOrSelfPermission") == 0 ||
            strcmp(method_name, "checkPermission") == 0 ||
            strcmp(method_name, "checkSelfPermission") == 0) {
            if (out_ret) *out_ret = art_val_int(0); /* PERMISSION_GRANTED */
            return 1;
        }
        if (strcmp(method_name, "runOnUiThread") == 0 && arg_count >= 1 && args[0].v.l) {
            art_value_t r = art_val_void();
            (void)art_vm_call_method(vm, args[0].v.l, "run", "()V", NULL, 0, &r);
            return 1;
        }
        if (strcmp(method_name, "getMainLooper") == 0) {
            if (!vm->main_looper_obj) vm->main_looper_obj = art_vm_new_object(vm, "Landroid/os/Looper;");
            if (out_ret) *out_ret = art_val_obj(vm->main_looper_obj);
            return 1;
        }
        if (strcmp(method_name, "setTitle") == 0 && this_obj && arg_count >= 1) {
            const char *t = NULL;
            if (args[0].kind == ART_VAL_OBJECT) {
                t = art_obj_get_string(args[0].v.l);
            } else if (vm->has_bridge && vm->bridge.res_get_string) {
                t = vm->bridge.res_get_string(vm->bridge.user_data, args[0].v.i);
            }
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
        if (strcmp(method_name, "startService") == 0 || strcmp(method_name, "stopService") == 0) {
            if (out_ret) *out_ret = (strcmp(method_name, "stopService") == 0) ? art_val_int(1) : art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "sendBroadcast") == 0 || strcmp(method_name, "unbindService") == 0) {
            return 1;
        }
        if (strcmp(method_name, "bindService") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getDatabasePath") == 0 && arg_count >= 1) {
            const char *dir = (vm->has_bridge && vm->bridge.context_get_files_dir)
                              ? vm->bridge.context_get_files_dir(vm->bridge.user_data) : "data/files";
            const char *dn = art_obj_get_string(args[0].v.l);
            char pbuf[512];
            snprintf(pbuf, sizeof(pbuf), "%.250s/%.200s", dir ? dir : "data/files", dn ? dn : "app.db");
            art_object_t *f = art_vm_new_object(vm, "Ljava/io/File;");
            art_obj_set_field(f, "path", art_val_obj(art_vm_new_string(vm, pbuf)));
            if (out_ret) *out_ret = art_val_obj(f);
            return 1;
        }
        if (strcmp(method_name, "getFilesDir") == 0 || strcmp(method_name, "getCacheDir") == 0 ||
            strcmp(method_name, "getExternalCacheDir") == 0 || strcmp(method_name, "getExternalFilesDir") == 0 ||
            strcmp(method_name, "getDir") == 0) {
            const char *dir = (vm->has_bridge && vm->bridge.context_get_files_dir)
                              ? vm->bridge.context_get_files_dir(vm->bridge.user_data)
                              : "data/files";
            art_object_t *f = art_vm_new_object(vm, "Ljava/io/File;");
            art_obj_set_field(f, "path", art_val_obj(art_vm_new_string(vm, dir ? dir : "data/files")));
            if (out_ret) *out_ret = art_val_obj(f);
            return 1;
        }
    }

    /* 12a. Resources, LayoutInflater, PreferenceManager, Window/Display, Handler, Dialog, Uri */
    if (strcmp(class_desc, "Landroid/content/res/Resources;") == 0) {
        if ((strcmp(method_name, "getString") == 0 || strcmp(method_name, "getText") == 0) && arg_count >= 1) {
            const char *res_str = (vm->has_bridge && vm->bridge.res_get_string)
                                  ? vm->bridge.res_get_string(vm->bridge.user_data, args[0].v.i) : NULL;
            if (!res_str) res_str = "";
            if (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                char fbuf[1024];
                java_format_string(vm, res_str, args[1].v.l, fbuf, sizeof(fbuf));
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, fbuf));
            } else {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, res_str));
            }
            return 1;
        }
        if (strcmp(method_name, "getColor") == 0 && arg_count >= 1) {
            uint32_t col = 0xFF0092CCU;
            if (vm->has_bridge && vm->bridge.res_get_color) {
                (void)vm->bridge.res_get_color(vm->bridge.user_data, args[0].v.i, &col);
            }
            if (out_ret) *out_ret = art_val_int((int32_t)col);
            return 1;
        }
        if ((strcmp(method_name, "getDimension") == 0 ||
             strcmp(method_name, "getDimensionPixelSize") == 0 ||
             strcmp(method_name, "getDimensionPixelOffset") == 0) && arg_count >= 1) {
            float dim = (vm->has_bridge && vm->bridge.res_get_dimension)
                        ? vm->bridge.res_get_dimension(vm->bridge.user_data, args[0].v.i) : 16.0f;
            if (strcmp(method_name, "getDimension") == 0) {
                if (out_ret) *out_ret = art_val_float(dim);
            } else {
                if (out_ret) *out_ret = art_val_int((int32_t)dim);
            }
            return 1;
        }
        if (strcmp(method_name, "getDisplayMetrics") == 0) {
            int dw = 1440, dh = 1440;
            float dens = 2.0f;
            if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
            }
            art_object_t *dm = art_vm_new_object(vm, "Landroid/util/DisplayMetrics;");
            art_obj_set_field(dm, "widthPixels", art_val_int(dw));
            art_obj_set_field(dm, "heightPixels", art_val_int(dh));
            art_obj_set_field(dm, "density", art_val_float(dens));
            art_obj_set_field(dm, "scaledDensity", art_val_float(dens));
            art_obj_set_field(dm, "densityDpi", art_val_int((int32_t)(dens * 160.0f)));
            if (out_ret) *out_ret = art_val_obj(dm);
            return 1;
        }
        if (strcmp(method_name, "getConfiguration") == 0) {
            art_object_t *cfg = art_vm_new_object(vm, "Landroid/content/res/Configuration;");
            art_obj_set_field(cfg, "orientation", art_val_int(1));
            if (out_ret) *out_ret = art_val_obj(cfg);
            return 1;
        }
        if (strcmp(method_name, "getIdentifier") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "openRawResource") == 0) {
            art_object_t *is = art_vm_new_object(vm, "Ljava/io/ByteArrayInputStream;");
            if (out_ret) *out_ret = art_val_obj(is);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/io/InputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/ByteArrayInputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/FileInputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/BufferedInputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/DataInputStream;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "available") == 0) { if (out_ret) *out_ret = art_val_int(0); return 1; }
        if (strcmp(method_name, "read") == 0) { if (out_ret) *out_ret = art_val_int(-1); return 1; }
        if (strcmp(method_name, "readBoolean") == 0 || strcmp(method_name, "readInt") == 0 ||
            strcmp(method_name, "readShort") == 0 || strcmp(method_name, "readByte") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "readLong") == 0) { if (out_ret) *out_ret = art_val_long(0); return 1; }
        if (strcmp(method_name, "readFloat") == 0) { if (out_ret) *out_ret = art_val_float(0.0f); return 1; }
        if (strcmp(method_name, "readDouble") == 0) { if (out_ret) *out_ret = art_val_double(0.0); return 1; }
        if (strcmp(method_name, "close") == 0) return 1;
    }
    if (strcmp(class_desc, "Ljava/io/OutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/FileOutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/ByteArrayOutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/BufferedOutputStream;") == 0 ||
        strcmp(class_desc, "Ljava/io/DataOutputStream;") == 0) {
        if (strcmp(method_name, "<init>") == 0 || strcmp(method_name, "write") == 0 ||
            strcmp(method_name, "writeInt") == 0 || strcmp(method_name, "writeLong") == 0 ||
            strcmp(method_name, "writeShort") == 0 || strcmp(method_name, "writeByte") == 0 ||
            strcmp(method_name, "writeBoolean") == 0 || strcmp(method_name, "writeUTF") == 0 ||
            strcmp(method_name, "flush") == 0 || strcmp(method_name, "close") == 0) {
            return 1;
        }
        if (strcmp(method_name, "toByteArray") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "B", 0));
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/view/LayoutInflater;") == 0) {
        if (strcmp(method_name, "from") == 0 && arg_count >= 1) {
            art_object_t *inf = art_vm_new_object(vm, "Landroid/view/LayoutInflater;");
            art_obj_set_field(inf, "__ctx", args[0]);
            if (out_ret) *out_ret = art_val_obj(inf);
            return 1;
        }
        if (strcmp(method_name, "inflate") == 0 && arg_count >= 1) {
            art_value_t cv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__ctx", &cv);
            art_object_t *root_obj = NULL;
            if (vm->has_bridge && vm->bridge.layout_inflate) {
                root_obj = vm->bridge.layout_inflate(vm->bridge.user_data, vm, cv.v.l, args[0].v.i);
            }
            if (root_obj) {
                vm->compat.created_views++;
                int attach = (arg_count >= 3) ? (args[2].v.i != 0) : (arg_count >= 2 && args[1].v.l != NULL);
                if (attach && arg_count >= 2 && args[1].v.l &&
                    vm->has_bridge && vm->bridge.view_add_child) {
                    vm->bridge.view_add_child(vm->bridge.user_data, args[1].v.l->native_peer, root_obj->native_peer);
                }
            }
            if (out_ret) *out_ret = art_val_obj(root_obj);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/preference/PreferenceManager;") == 0 ||
        strcmp(class_desc, "Landroidx/preference/PreferenceManager;") == 0) {
        if (strcmp(method_name, "getDefaultSharedPreferences") == 0) {
            art_object_t *sp = art_vm_new_object(vm, "Landroid/content/SharedPreferences;");
            art_obj_set_field(sp, "__prefsName", art_val_obj(art_vm_new_string(vm, "default_prefs")));
            if (out_ret) *out_ret = art_val_obj(sp);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/net/Uri;") == 0) {
        if (strcmp(method_name, "parse") == 0 && arg_count >= 1) {
            art_object_t *u = art_vm_new_object(vm, "Landroid/net/Uri;");
            art_obj_set_field(u, "__text", args[0]);
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/app/AlertDialog$Builder;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/app/AlertDialog$Builder;") == 0 ||
        strcmp(class_desc, "Landroid/support/v7/app/AlertDialog$Builder;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "setTitle") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__title", args[0]);
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "setMessage") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__message", args[0]);
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "setPositiveButton") == 0 ||
            strcmp(method_name, "setNegativeButton") == 0 ||
            strcmp(method_name, "setNeutralButton") == 0 ||
            strcmp(method_name, "setCancelable") == 0 ||
            strcmp(method_name, "setView") == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "create") == 0 || strcmp(method_name, "show") == 0) {
            art_object_t *dlg = art_vm_new_object(vm, "Landroid/app/AlertDialog;");
            if (strcmp(method_name, "show") == 0 && this_obj && vm->has_bridge && vm->bridge.toast_show) {
                art_value_t mv = art_val_obj(NULL);
                art_obj_get_field(this_obj, "__message", &mv);
                const char *ms = art_obj_get_string(mv.v.l);
                if (ms && *ms) vm->bridge.toast_show(vm->bridge.user_data, ms, 1);
            }
            if (out_ret) *out_ret = art_val_obj(dlg);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/app/AlertDialog;") == 0 ||
        strcmp(class_desc, "Landroid/app/Dialog;") == 0 ||
        strcmp(class_desc, "Landroid/app/ActionBar;") == 0 ||
        strcmp(class_desc, "Landroid/view/Window;") == 0 ||
        strcmp(class_desc, "Landroid/view/MenuInflater;") == 0 ||
        strcmp(class_desc, "Landroid/view/Menu;") == 0) {
        if (strcmp(method_name, "isShowing") == 0) { if (out_ret) *out_ret = art_val_int(0); return 1; }
        if (strcmp(method_name, "getDecorView") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/view/View;"));
            return 1;
        }
        return 1;
    }

    if (strcmp(class_desc, "Landroid/view/Choreographer;") == 0) {
        if (strcmp(method_name, "getInstance") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/view/Choreographer;"));
            return 1;
        }
        if (strcmp(method_name, "postFrameCallback") == 0 ||
            strcmp(method_name, "postFrameCallbackDelayed") == 0 ||
            strcmp(method_name, "removeFrameCallback") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/SurfaceHolder;") == 0) {
        if (strcmp(method_name, "addCallback") == 0 || strcmp(method_name, "removeCallback") == 0 ||
            strcmp(method_name, "setFormat") == 0 || strcmp(method_name, "setType") == 0 ||
            strcmp(method_name, "setFixedSize") == 0 || strcmp(method_name, "unlockCanvasAndPost") == 0) {
            return 1;
        }
        if (strcmp(method_name, "lockCanvas") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/graphics/Canvas;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/WindowManager;") == 0) {
        if (strcmp(method_name, "getDefaultDisplay") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/view/Display;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/hardware/display/DisplayManager;") == 0) {
        if (strcmp(method_name, "getDisplay") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/view/Display;"));
            return 1;
        }
        if (strcmp(method_name, "getDisplays") == 0) {
            art_object_t *arr = art_vm_new_array(vm, "Landroid/view/Display;", 1);
            art_array_set(arr, 0, art_val_obj(art_vm_new_object(vm, "Landroid/view/Display;")));
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/content/pm/PackageManager;") == 0) {
        if (strcmp(method_name, "getPackageInfo") == 0) {
            art_object_t *pi = art_vm_new_object(vm, "Landroid/content/pm/PackageInfo;");
            const char *pkg = (arg_count >= 1 && args[0].v.l) ? art_obj_get_string(args[0].v.l) : "";
            art_obj_set_field(pi, "packageName", art_val_obj(art_vm_new_string(vm, pkg ? pkg : "")));
            art_obj_set_field(pi, "versionName", art_val_obj(art_vm_new_string(vm, "1.0")));
            art_obj_set_field(pi, "versionCode", art_val_int(1));
            if (out_ret) *out_ret = art_val_obj(pi);
            return 1;
        }
        if (strcmp(method_name, "getApplicationInfo") == 0) {
            art_object_t *ai = art_vm_new_object(vm, "Landroid/content/pm/ApplicationInfo;");
            art_obj_set_field(ai, "dataDir", art_val_obj(art_vm_new_string(vm, "data/files")));
            if (out_ret) *out_ret = art_val_obj(ai);
            return 1;
        }
        if (strcmp(method_name, "hasSystemFeature") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "queryIntentActivities") == 0 ||
            strcmp(method_name, "queryIntentServices") == 0 ||
            strcmp(method_name, "queryBroadcastReceivers") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/Trace;") == 0) {
        if (strcmp(method_name, "isTagEnabled") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        return 1;
    }
    if (strcmp(class_desc, "Landroid/app/ActivityManager;") == 0) {
        if (strcmp(method_name, "getMemoryClass") == 0 || strcmp(method_name, "getLargeMemoryClass") == 0) {
            if (out_ret) *out_ret = art_val_int(192);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/Environment;") == 0) {
        if (strcmp(method_name, "getExternalStorageState") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "mounted"));
            return 1;
        }
        if (strcmp(method_name, "isExternalStorageRemovable") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getExternalStorageDirectory") == 0) {
            art_object_t *f = art_vm_new_object(vm, "Ljava/io/File;");
            art_obj_set_field(f, "path", art_val_obj(art_vm_new_string(vm, "data/files")));
            if (out_ret) *out_ret = art_val_obj(f);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/graphics/Paint;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "setTextSize") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__textSize", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getTextSize") == 0 && this_obj) {
            art_value_t tv = art_val_float(16.0f);
            art_obj_get_field(this_obj, "__textSize", &tv);
            if (out_ret) *out_ret = tv;
            return 1;
        }
        if (strcmp(method_name, "setTypeface") == 0) {
            if (out_ret) *out_ret = (arg_count >= 1) ? args[0] : art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "measureText") == 0 && arg_count >= 1) {
            const char *s = art_obj_get_string(args[0].v.l);
            if (out_ret) *out_ret = art_val_float(s ? (float)strlen(s) * 10.0f : 0.0f);
            return 1;
        }
        if (strcmp(method_name, "setColor") == 0 || strcmp(method_name, "setStrokeWidth") == 0 ||
            strcmp(method_name, "setStyle") == 0 || strcmp(method_name, "setAntiAlias") == 0 ||
            strcmp(method_name, "setAlpha") == 0 || strcmp(method_name, "setFlags") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/app/ActivityThread;") == 0) {
        if (strcmp(method_name, "currentActivityThread") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/app/ActivityThread;"));
            return 1;
        }
        if (strcmp(method_name, "currentApplication") == 0) {
            if (out_ret) *out_ret = art_val_obj(vm->application_obj);
            return 1;
        }
        if (strcmp(method_name, "currentProcessName") == 0 ||
            strcmp(method_name, "currentPackageName") == 0 ||
            strcmp(method_name, "getProcessName") == 0) {
            const char *pkg = (vm->has_bridge && vm->bridge.context_get_package_name)
                              ? vm->bridge.context_get_package_name(vm->bridge.user_data)
                              : "com.bb10.android7";
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, pkg ? pkg : ""));
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/Random;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "nextInt") == 0) {
            int32_t bound = (arg_count >= 1 && args[0].v.i > 0) ? args[0].v.i : INT32_MAX;
            if (out_ret) *out_ret = art_val_int((int32_t)(rand() % bound));
            return 1;
        }
        if (strcmp(method_name, "nextLong") == 0) {
            if (out_ret) *out_ret = art_val_long((int64_t)rand());
            return 1;
        }
        if (strcmp(method_name, "nextBoolean") == 0) {
            if (out_ret) *out_ret = art_val_int(rand() & 1);
            return 1;
        }
        if (strcmp(method_name, "nextFloat") == 0) {
            if (out_ret) *out_ret = art_val_float((float)rand() / (float)RAND_MAX);
            return 1;
        }
        if (strcmp(method_name, "nextDouble") == 0) {
            if (out_ret) *out_ret = art_val_double((double)rand() / (double)RAND_MAX);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/concurrent/locks/ReentrantReadWriteLock;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/locks/ReentrantLock;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "readLock") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/locks/ReentrantReadWriteLock$ReadLock;"));
            return 1;
        }
        if (strcmp(method_name, "writeLock") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/locks/ReentrantReadWriteLock$WriteLock;"));
            return 1;
        }
        if (strcmp(method_name, "lock") == 0 || strcmp(method_name, "unlock") == 0) return 1;
        if (strcmp(method_name, "tryLock") == 0) { if (out_ret) *out_ret = art_val_int(1); return 1; }
    }
    if (strcmp(class_desc, "Ljava/util/concurrent/locks/ReentrantReadWriteLock$ReadLock;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/locks/ReentrantReadWriteLock$WriteLock;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/locks/Lock;") == 0) {
        if (strcmp(method_name, "lock") == 0 || strcmp(method_name, "unlock") == 0) return 1;
        if (strcmp(method_name, "tryLock") == 0) { if (out_ret) *out_ret = art_val_int(1); return 1; }
    }
    if (strcmp(class_desc, "Ljava/util/concurrent/TimeUnit;") == 0) {
        if (strcmp(method_name, "toMillis") == 0 && arg_count >= 1) {
            int64_t mult = 1000LL;
            art_value_t mv = art_val_long(1000LL);
            if (this_obj && art_obj_get_field(this_obj, "__msMult", &mv) == 0) mult = mv.v.j;
            if (out_ret) *out_ret = art_val_long(args[0].v.j * mult);
            return 1;
        }
        if (strcmp(method_name, "toSeconds") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_long(args[0].v.j);
            return 1;
        }
        if (strcmp(method_name, "toNanos") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_long(args[0].v.j * 1000000LL);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/Display;") == 0) {
        int dw = 1440, dh = 1440;
        float dens = 2.0f;
        if (vm->has_bridge && vm->bridge.activity_get_display_size) {
            vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
        }
        if ((strcmp(method_name, "getSize") == 0 || strcmp(method_name, "getRealSize") == 0) &&
            arg_count >= 1 && args[0].v.l) {
            art_obj_set_field(args[0].v.l, "x", art_val_int(dw));
            art_obj_set_field(args[0].v.l, "y", art_val_int(dh));
            return 1;
        }
        if ((strcmp(method_name, "getMetrics") == 0 || strcmp(method_name, "getRealMetrics") == 0) &&
            arg_count >= 1 && args[0].v.l) {
            art_obj_set_field(args[0].v.l, "widthPixels", art_val_int(dw));
            art_obj_set_field(args[0].v.l, "heightPixels", art_val_int(dh));
            art_obj_set_field(args[0].v.l, "density", art_val_float(dens));
            art_obj_set_field(args[0].v.l, "scaledDensity", art_val_float(dens));
            art_obj_set_field(args[0].v.l, "densityDpi", art_val_int((int32_t)(dens * 160.0f)));
            return 1;
        }
        if (strcmp(method_name, "getWidth") == 0) { if (out_ret) *out_ret = art_val_int(dw); return 1; }
        if (strcmp(method_name, "getHeight") == 0) { if (out_ret) *out_ret = art_val_int(dh); return 1; }
        if (strcmp(method_name, "getRefreshRate") == 0) { if (out_ret) *out_ret = art_val_float(60.0f); return 1; }
    }
    if (strcmp(class_desc, "Landroid/content/IntentFilter;") == 0) {
        return 1;
    }

    if (strcmp(class_desc, "Landroid/graphics/Point;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_obj_set_field(this_obj, "x", art_val_int(arg_count >= 1 ? args[0].v.i : 0));
            art_obj_set_field(this_obj, "y", art_val_int(arg_count >= 2 ? args[1].v.i : 0));
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/view/ViewGroup$LayoutParams;") == 0 ||
        strcmp(class_desc, "Landroid/widget/LinearLayout$LayoutParams;") == 0 ||
        strcmp(class_desc, "Landroid/widget/FrameLayout$LayoutParams;") == 0 ||
        strcmp(class_desc, "Landroid/widget/RelativeLayout$LayoutParams;") == 0 ||
        strcmp(class_desc, "Landroid/widget/TableRow$LayoutParams;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "width", args[0]);
            if (arg_count >= 2) art_obj_set_field(this_obj, "height", args[1]);
            if (arg_count >= 3) art_obj_set_field(this_obj, "weight", args[2]);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/util/TypedValue;") == 0) {
        if (strcmp(method_name, "applyDimension") == 0 && arg_count >= 2) {
            float val = args[1].v.f;
            float dens = 2.0f;
            if (arg_count >= 3 && args[2].v.l) {
                art_value_t dv = art_val_float(2.0f);
                if (art_obj_get_field(args[2].v.l, "density", &dv) == 0 && dv.v.f > 0.0f) dens = dv.v.f;
            }
            if (args[0].v.i == 1 || args[0].v.i == 2) val *= dens;
            if (out_ret) *out_ret = art_val_float(val);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/Handler;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if ((strcmp(method_name, "post") == 0 || strcmp(method_name, "postDelayed") == 0) &&
            arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "removeCallbacks") == 0 ||
            strcmp(method_name, "removeCallbacksAndMessages") == 0 ||
            strcmp(method_name, "sendEmptyMessage") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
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
        if (strcmp(method_name, "<init>") == 0 || strcmp(method_name, "start") == 0 ||
            strcmp(method_name, "setPriority") == 0 || strcmp(method_name, "setName") == 0 ||
            strcmp(method_name, "setDaemon") == 0 || strcmp(method_name, "interrupt") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/io/File;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            char pbuf[256] = "data/files";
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
        if (strcmp(method_name, "exists") == 0 || strcmp(method_name, "isFile") == 0 ||
            strcmp(method_name, "isDirectory") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "mkdir") == 0 || strcmp(method_name, "mkdirs") == 0 ||
            strcmp(method_name, "createNewFile") == 0 || strcmp(method_name, "delete") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "length") == 0) { if (out_ret) *out_ret = art_val_long(0); return 1; }
        if (strcmp(method_name, "listFiles") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "Ljava/io/File;", 0));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/nio/charset/Charset;") == 0) {
        if (strcmp(method_name, "forName") == 0 || strcmp(method_name, "defaultCharset") == 0) {
            art_object_t *cs = art_vm_new_object(vm, "Ljava/nio/charset/Charset;");
            art_obj_set_field(cs, "__name", (arg_count >= 1 && args[0].v.l) ? args[0] : art_val_obj(art_vm_new_string(vm, "UTF-8")));
            if (out_ret) *out_ret = art_val_obj(cs);
            return 1;
        }
        if (strcmp(method_name, "name") == 0 || strcmp(method_name, "displayName") == 0) {
            art_value_t nv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__name", &nv);
            if (out_ret) *out_ret = nv.v.l ? nv : art_val_obj(art_vm_new_string(vm, "UTF-8"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/lang/Byte;") == 0 || strcmp(class_desc, "Ljava/lang/Short;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "value", args[0]);
            return 1;
        }
        if (strcmp(method_name, "valueOf") == 0 && arg_count >= 1) {
            art_object_t *o = art_vm_new_object(vm, class_desc);
            art_obj_set_field(o, "value", args[0]);
            if (out_ret) *out_ret = art_val_obj(o);
            return 1;
        }
        if ((strcmp(method_name, "toString") == 0) && arg_count >= 1) {
            snprintf(tmp, sizeof(tmp), "%d", args[0].v.i);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            return 1;
        }
        if ((strcmp(method_name, "byteValue") == 0 || strcmp(method_name, "shortValue") == 0) && this_obj) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(this_obj, "value", &fv);
            if (out_ret) *out_ret = fv;
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/net/ConnectivityManager;") == 0) {
        if (strcmp(method_name, "getNetworkInfo") == 0 || strcmp(method_name, "getActiveNetworkInfo") == 0) {
            art_object_t *ni = art_vm_new_object(vm, "Landroid/net/NetworkInfo;");
            if (out_ret) *out_ret = art_val_obj(ni);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/net/NetworkInfo;") == 0) {
        if (strcmp(method_name, "isConnected") == 0 || strcmp(method_name, "isConnectedOrConnecting") == 0 ||
            strcmp(method_name, "isAvailable") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getType") == 0) { if (out_ret) *out_ret = art_val_int(1); return 1; }
        if (strcmp(method_name, "getTypeName") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "WIFI"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/telephony/TelephonyManager;") == 0 ||
        strcmp(class_desc, "Landroid/location/LocationManager;") == 0 ||
        strcmp(class_desc, "Landroid/net/wifi/WifiManager;") == 0) {
        if (strcmp(method_name, "listen") == 0 || strcmp(method_name, "removeUpdates") == 0) return 1;
        if (strcmp(method_name, "getNetworkType") == 0 || strcmp(method_name, "getPhoneType") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getNetworkOperator") == 0 || strcmp(method_name, "getSimOperator") == 0 ||
            strcmp(method_name, "getNetworkOperatorName") == 0 || strcmp(method_name, "getSimOperatorName") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "310260"));
            return 1;
        }
        if (strcmp(method_name, "getNetworkCountryIso") == 0 || strcmp(method_name, "getSimCountryIso") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "us"));
            return 1;
        }
        if (strcmp(method_name, "getDeviceId") == 0 || strcmp(method_name, "getSubscriberId") == 0 ||
            strcmp(method_name, "getLine1Number") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "358240051111110"));
            return 1;
        }
        if (strcmp(method_name, "getSimState") == 0) { if (out_ret) *out_ret = art_val_int(5); return 1; }
        if (strcmp(method_name, "getAllProviders") == 0 || strcmp(method_name, "getProviders") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
        if (strcmp(method_name, "isProviderEnabled") == 0) { if (out_ret) *out_ret = art_val_int(0); return 1; }
        if (strcmp(method_name, "getLastKnownLocation") == 0) { if (out_ret) *out_ret = art_val_obj(NULL); return 1; }
    }

    if (strcmp(class_desc, "Landroid/content/ComponentName;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            const char *pkg = (vm->has_bridge && vm->bridge.context_get_package_name)
                              ? vm->bridge.context_get_package_name(vm->bridge.user_data) : "com.bb10.android7";
            if (args[0].v.l && art_obj_get_string(args[0].v.l)) pkg = art_obj_get_string(args[0].v.l);
            const char *cls = "";
            if (args[1].v.l) {
                cls = art_obj_get_string(args[1].v.l);
                if (!cls) {
                    art_value_t nv = art_val_obj(NULL);
                    if (art_obj_get_field(args[1].v.l, "name", &nv) == 0 && nv.v.l) {
                        cls = art_obj_get_string(nv.v.l);
                    }
                }
            }
            art_obj_set_field(this_obj, "__pkg", art_val_obj(art_vm_new_string(vm, pkg ? pkg : "")));
            art_obj_set_field(this_obj, "__cls", art_val_obj(art_vm_new_string(vm, cls ? cls : "")));
            return 1;
        }
        if (strcmp(method_name, "getPackageName") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__pkg", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, "com.bb10.android7"));
            return 1;
        }
        if (strcmp(method_name, "getShortClassName") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__cls", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
        if (strcmp(method_name, "getClassName") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__cls", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
    }

    if (strcmp(class_desc, "Lorg/json/JSONObject;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "put") == 0 && this_obj && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            if (k) obj_map_put(this_obj, k, args[1]);
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "getInt") == 0 || strcmp(method_name, "optInt") == 0 ||
             strcmp(method_name, "getBoolean") == 0 || strcmp(method_name, "optBoolean") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = art_obj_get_string(args[0].v.l);
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_int(0);
            if (k) obj_map_get(this_obj, k, &v);
            if (out_ret) *out_ret = art_val_int((int32_t)val_to_long(&v));
            return 1;
        }
        if ((strcmp(method_name, "getLong") == 0 || strcmp(method_name, "optLong") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = art_obj_get_string(args[0].v.l);
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_long(0);
            if (k) obj_map_get(this_obj, k, &v);
            if (out_ret) *out_ret = art_val_long(val_to_long(&v));
            return 1;
        }
        if ((strcmp(method_name, "getString") == 0 || strcmp(method_name, "optString") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = art_obj_get_string(args[0].v.l);
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_obj(art_vm_new_string(vm, ""));
            if (k) obj_map_get(this_obj, k, &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "has") == 0 && this_obj && arg_count >= 1) {
            const char *k = art_obj_get_string(args[0].v.l);
            if (out_ret) *out_ret = art_val_int((k && obj_map_get(this_obj, k, NULL) == 0) ? 1 : 0);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/lang/Enum;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Ljava/lang/Enum;"))) {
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
        if ((strcmp(method_name, "incrementAndGet") == 0 || strcmp(method_name, "getAndIncrement") == 0 ||
             strcmp(method_name, "decrementAndGet") == 0 || strcmp(method_name, "getAndDecrement") == 0 ||
             strcmp(method_name, "addAndGet") == 0 || strcmp(method_name, "getAndAdd") == 0) && this_obj) {
            int is_long = (strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicLong;") == 0);
            art_value_t cur = is_long ? art_val_long(0) : art_val_int(0);
            art_obj_get_field(this_obj, "value", &cur);
            int64_t delta = (arg_count >= 1) ? val_to_long(&args[0])
                          : ((method_name[0] == 'd' || strstr(method_name, "Decrement")) ? -1LL : 1LL);
            int is_post = (strncmp(method_name, "getAnd", 6) == 0);
            if (is_long) {
                int64_t oldv = cur.v.j;
                int64_t newv = oldv + delta;
                art_obj_set_field(this_obj, "value", art_val_long(newv));
                if (out_ret) *out_ret = art_val_long(is_post ? oldv : newv);
            } else {
                int32_t oldv = cur.v.i;
                int32_t newv = oldv + (int32_t)delta;
                art_obj_set_field(this_obj, "value", art_val_int(newv));
                if (out_ret) *out_ret = art_val_int(is_post ? oldv : newv);
            }
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicReferenceFieldUpdater;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicIntegerFieldUpdater;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicLongFieldUpdater;") == 0) {
        if (strcmp(method_name, "newUpdater") == 0 && arg_count >= 2) {
            art_object_t *u = art_vm_new_object(vm, class_desc);
            art_obj_set_field(u, "__fieldName", args[arg_count - 1]);
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
        art_value_t fnv = art_val_obj(NULL);
        if (this_obj) art_obj_get_field(this_obj, "__fieldName", &fnv);
        const char *fname = art_obj_get_string(fnv.v.l);
        if (strcmp(method_name, "get") == 0 && arg_count >= 1 && args[0].v.l && fname) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(args[0].v.l, fname, &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if ((strcmp(method_name, "set") == 0 || strcmp(method_name, "lazySet") == 0) &&
            arg_count >= 2 && args[0].v.l && fname) {
            art_obj_set_field(args[0].v.l, fname, args[1]);
            return 1;
        }
        if (strcmp(method_name, "compareAndSet") == 0 && arg_count >= 3 && args[0].v.l && fname) {
            art_value_t cur = (args[1].kind == ART_VAL_OBJECT) ? art_val_obj(NULL) : art_val_int(0);
            art_obj_get_field(args[0].v.l, fname, &cur);
            int eq = (args[1].kind == ART_VAL_OBJECT) ? (cur.v.l == args[1].v.l)
                   : (args[1].kind == ART_VAL_LONG)   ? (cur.v.j == args[1].v.j)
                   : (cur.v.i == args[1].v.i);
            if (eq) art_obj_set_field(args[0].v.l, fname, args[2]);
            if (out_ret) *out_ret = art_val_int(eq ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "getAndSet") == 0 && arg_count >= 2 && args[0].v.l && fname) {
            art_value_t prev = art_val_obj(NULL);
            art_obj_get_field(args[0].v.l, fname, &prev);
            art_obj_set_field(args[0].v.l, fname, args[1]);
            if (out_ret) *out_ret = prev;
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/Executors;") == 0) {
        if (strcmp(method_name, "newFixedThreadPool") == 0 ||
            strcmp(method_name, "newSingleThreadExecutor") == 0 ||
            strcmp(method_name, "newCachedThreadPool") == 0 ||
            strcmp(method_name, "newScheduledThreadPool") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/ExecutorService;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/concurrent/ExecutorService;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/Executor;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ThreadPoolExecutor;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ScheduledThreadPoolExecutor;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "execute") == 0 || strcmp(method_name, "submit") == 0) {
            if (out_ret && strcmp(method_name, "submit") == 0) {
                *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/Future;"));
            }
            return 1;
        }
        if (strcmp(method_name, "shutdown") == 0 || strcmp(method_name, "shutdownNow") == 0) return 1;
        if (strcmp(method_name, "isShutdown") == 0 || strcmp(method_name, "isTerminated") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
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
        if (strcmp(method_name, "putIfAbsent") == 0 && this_obj && arg_count >= 2) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t prev = art_val_obj(NULL);
            if (obj_map_get(this_obj, k, &prev) == 0 && prev.v.l != NULL) {
                if (out_ret) *out_ret = prev;
            } else {
                obj_map_put(this_obj, k, args[1]);
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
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
        if ((strcmp(method_name, "getName") == 0 || strcmp(method_name, "getCanonicalName") == 0 ||
             strcmp(method_name, "getSimpleName") == 0) && this_obj) {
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
            const char *res_name = dotted;
            if (strcmp(method_name, "getSimpleName") == 0) {
                const char *dot = strrchr(dotted, '.');
                if (dot) res_name = dot + 1;
                const char *dol = strrchr(res_name, '$');
                if (dol) res_name = dol + 1;
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, res_name));
            return 1;
        }
        if ((strcmp(method_name, "getMethod") == 0 || strcmp(method_name, "getDeclaredMethod") == 0) &&
            this_obj && arg_count >= 1) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            art_object_t *m = art_vm_new_object(vm, "Ljava/lang/reflect/Method;");
            art_obj_set_field(m, "__class", nv);
            art_obj_set_field(m, "__name", args[0]);
            if (out_ret) *out_ret = art_val_obj(m);
            return 1;
        }
        if ((strcmp(method_name, "getField") == 0 || strcmp(method_name, "getDeclaredField") == 0) &&
            this_obj && arg_count >= 1) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            art_object_t *f = art_vm_new_object(vm, "Ljava/lang/reflect/Field;");
            art_obj_set_field(f, "__class", nv);
            art_obj_set_field(f, "__name", args[0]);
            if (out_ret) *out_ret = art_val_obj(f);
            return 1;
        }
        if (strcmp(method_name, "isInstance") == 0 && this_obj && arg_count >= 1) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            const char *cname = nv.v.l ? art_obj_get_string(nv.v.l) : NULL;
            int ok = (args[0].v.l && cname) ? art_obj_is_instance_of(vm, args[0].v.l, cname) : 0;
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "getMethods") == 0 || strcmp(method_name, "getDeclaredMethods") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "Ljava/lang/reflect/Method;", 0));
            return 1;
        }
        if (strcmp(method_name, "getFields") == 0 || strcmp(method_name, "getDeclaredFields") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "Ljava/lang/reflect/Field;", 0));
            return 1;
        }
        if (strcmp(method_name, "getClassLoader") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/lang/ClassLoader;"));
            return 1;
        }
        if (strcmp(method_name, "getPackage") == 0 && this_obj) {
            art_object_t *po = art_vm_new_object(vm, "Ljava/lang/Package;");
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            const char *raw = nv.v.l ? art_obj_get_string(nv.v.l) : "";
            char pkg[192] = "";
            if (raw && raw[0] == 'L') {
                const char *sl = strrchr(raw, '/');
                if (sl && sl > raw + 1) {
                    size_t n = (size_t)(sl - (raw + 1));
                    if (n >= sizeof(pkg)) n = sizeof(pkg) - 1;
                    for (size_t i = 0; i < n; i++) pkg[i] = (raw[1 + i] == '/') ? '.' : raw[1 + i];
                    pkg[n] = '\0';
                }
            }
            art_obj_set_field(po, "__name", art_val_obj(art_vm_new_string(vm, pkg)));
            if (out_ret) *out_ret = art_val_obj(po);
            return 1;
        }
        if (strcmp(method_name, "isAssignableFrom") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "isInterface") == 0 || strcmp(method_name, "isPrimitive") == 0 ||
            strcmp(method_name, "isArray") == 0 || strcmp(method_name, "desiredAssertionStatus") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "newInstance") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            const char *cname = art_obj_get_string(nv.v.l);
            art_object_t *inst = art_vm_new_object(vm, cname ? cname : "Ljava/lang/Object;");
            art_value_t r = art_val_void();
            if (inst) (void)art_vm_call_method(vm, inst, "<init>", "()V", NULL, 0, &r);
            if (out_ret) *out_ret = art_val_obj(inst);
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

    if (strcmp(class_desc, "Ljava/lang/reflect/Method;") == 0) {
        if (strcmp(method_name, "setAccessible") == 0) return 1;
        if (strcmp(method_name, "getName") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__name", &nv);
            if (out_ret) *out_ret = nv;
            return 1;
        }
        if (strcmp(method_name, "invoke") == 0 && this_obj && arg_count >= 1) {
            art_value_t cv = art_val_obj(NULL), nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__class", &cv);
            art_obj_get_field(this_obj, "__name", &nv);
            const char *mname = art_obj_get_string(nv.v.l);
            const char *cname = art_obj_get_string(cv.v.l);
            art_object_t *recv = args[0].v.l;
            art_object_t *aarr = (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            art_value_t iargs[16];
            int iargc = 0;
            if (aarr && aarr->kind == ART_OBJ_ARRAY) {
                iargc = aarr->array_len < 16 ? aarr->array_len : 16;
                for (int i = 0; i < iargc; i++) iargs[i] = aarr->array_data[i];
            }
            art_value_t ret = art_val_obj(NULL);
            if (mname) {
                if (recv) {
                    (void)art_vm_call_method(vm, recv, mname, NULL, iargs, iargc, &ret);
                } else if (cname) {
                    (void)art_vm_call_static(vm, cname, mname, NULL, iargs, iargc, &ret);
                }
            }
            if (out_ret) *out_ret = ret;
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/lang/reflect/Field;") == 0) {
        if (strcmp(method_name, "setAccessible") == 0) return 1;
        if (strcmp(method_name, "getName") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__name", &nv);
            if (out_ret) *out_ret = nv;
            return 1;
        }
        if (strcmp(method_name, "getType") == 0) {
            art_object_t *co = art_vm_new_object(vm, "Ljava/lang/Class;");
            if (co) {
                co->kind = ART_OBJ_CLASS;
                art_obj_set_field(co, "name", art_val_obj(art_vm_new_string(vm, "Ljava/lang/Object;")));
            }
            if (out_ret) *out_ret = art_val_obj(co);
            return 1;
        }
        art_value_t cv = art_val_obj(NULL), nv = art_val_obj(NULL);
        if (this_obj) {
            art_obj_get_field(this_obj, "__class", &cv);
            art_obj_get_field(this_obj, "__name", &nv);
        }
        const char *fname = art_obj_get_string(nv.v.l);
        const char *cname = art_obj_get_string(cv.v.l);
        if ((strcmp(method_name, "get") == 0 || strcmp(method_name, "getInt") == 0 ||
             strcmp(method_name, "getLong") == 0 || strcmp(method_name, "getBoolean") == 0) &&
            arg_count >= 1 && fname) {
            art_value_t v = (strcmp(method_name, "get") == 0) ? art_val_obj(NULL)
                          : (strcmp(method_name, "getLong") == 0 ? art_val_long(0) : art_val_int(0));
            if (args[0].v.l) art_obj_get_field(args[0].v.l, fname, &v);
            else if (cname) art_vm_get_static_field(vm, cname, fname, &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if ((strcmp(method_name, "set") == 0 || strcmp(method_name, "setInt") == 0 ||
             strcmp(method_name, "setLong") == 0 || strcmp(method_name, "setBoolean") == 0) &&
            arg_count >= 2 && fname) {
            if (args[0].v.l) art_obj_set_field(args[0].v.l, fname, args[1]);
            else if (cname) art_vm_set_static_field(vm, cname, fname, args[1]);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/lang/reflect/Array;") == 0) {
        if (strcmp(method_name, "newInstance") == 0 && arg_count >= 2) {
            const char *comp = "Ljava/lang/Object;";
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t nv = art_val_obj(NULL);
                if (art_obj_get_field(args[0].v.l, "name", &nv) == 0 && nv.v.l) {
                    const char *cn = art_obj_get_string(nv.v.l);
                    if (cn && *cn) comp = cn;
                }
            }
            int32_t d0 = 0, d1 = -1;
            if (args[1].kind == ART_VAL_OBJECT && args[1].v.l && args[1].v.l->kind == ART_OBJ_ARRAY) {
                if (args[1].v.l->array_len >= 1) d0 = args[1].v.l->array_data[0].v.i;
                if (args[1].v.l->array_len >= 2) d1 = args[1].v.l->array_data[1].v.i;
            } else {
                d0 = args[1].v.i;
            }
            if (d0 < 0) d0 = 0;
            char outer_elem[192];
            if (d1 >= 0) snprintf(outer_elem, sizeof(outer_elem), "[[%s", comp);
            else snprintf(outer_elem, sizeof(outer_elem), "[%s", comp);
            art_object_t *arr = art_vm_new_array(vm, outer_elem, d0);
            if (arr && d1 >= 0) {
                char inner_desc[192];
                snprintf(inner_desc, sizeof(inner_desc), "[%s", comp);
                for (int32_t i = 0; i < d0; i++) {
                    art_array_set(arr, i, art_val_obj(art_vm_new_array(vm, inner_desc, d1)));
                }
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/lang/Package;") == 0) {
        if (strcmp(method_name, "getName") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__name", &nv);
            if (out_ret) *out_ret = nv.v.l ? nv : art_val_obj(art_vm_new_string(vm, ""));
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
            } else if (k) {
                char pkey[192];
                snprintf(pkey, sizeof(pkey), "__sp_%.80s_%.80s", pname, k);
                art_value_t sv = art_val_obj(NULL);
                if (art_vm_get_static_field(vm, "Landroid/content/SharedPreferences;", pkey, &sv) == 0 && sv.v.l) {
                    res = art_obj_get_string(sv.v.l);
                }
            }
            if (out_ret) *out_ret = res ? art_val_obj(art_vm_new_string(vm, res)) : art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "putString") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            const char *v = art_obj_get_string(args[1].v.l);
            if (vm->has_bridge && vm->bridge.prefs_put_string && k) {
                vm->bridge.prefs_put_string(vm->bridge.user_data, pname, k, v ? v : "");
            } else if (k) {
                char pkey[192];
                snprintf(pkey, sizeof(pkey), "__sp_%.80s_%.80s", pname, k);
                art_vm_set_static_field(vm, "Landroid/content/SharedPreferences;", pkey,
                                        v ? art_val_obj(art_vm_new_string(vm, v)) : art_val_obj(NULL));
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getInt") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            int32_t res = args[1].v.i;
            if (vm->has_bridge && vm->bridge.prefs_get_int && k) {
                res = vm->bridge.prefs_get_int(vm->bridge.user_data, pname, k, res);
            } else if (k) {
                char pkey[192];
                snprintf(pkey, sizeof(pkey), "__sp_%.80s_%.80s", pname, k);
                art_value_t sv = art_val_int(res);
                if (art_vm_get_static_field(vm, "Landroid/content/SharedPreferences;", pkey, &sv) == 0) {
                    res = sv.v.i;
                }
            }
            if (out_ret) *out_ret = art_val_int(res);
            return 1;
        }
        if (strcmp(method_name, "putInt") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            if (vm->has_bridge && vm->bridge.prefs_put_int && k) {
                vm->bridge.prefs_put_int(vm->bridge.user_data, pname, k, args[1].v.i);
            } else if (k) {
                char pkey[192];
                snprintf(pkey, sizeof(pkey), "__sp_%.80s_%.80s", pname, k);
                art_vm_set_static_field(vm, "Landroid/content/SharedPreferences;", pkey, args[1]);
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getBoolean") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            int32_t res = args[1].v.i ? 1 : 0;
            if (vm->has_bridge && vm->bridge.prefs_get_int && k) {
                res = vm->bridge.prefs_get_int(vm->bridge.user_data, pname, k, res);
            } else if (k) {
                char pkey[192];
                snprintf(pkey, sizeof(pkey), "__sp_%.80s_%.80s", pname, k);
                art_value_t sv = art_val_int(res);
                if (art_vm_get_static_field(vm, "Landroid/content/SharedPreferences;", pkey, &sv) == 0) {
                    res = sv.v.i;
                }
            }
            if (out_ret) *out_ret = art_val_int(res ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "putBoolean") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            if (vm->has_bridge && vm->bridge.prefs_put_int && k) {
                vm->bridge.prefs_put_int(vm->bridge.user_data, pname, k, args[1].v.i ? 1 : 0);
            } else if (k) {
                char pkey[192];
                snprintf(pkey, sizeof(pkey), "__sp_%.80s_%.80s", pname, k);
                art_vm_set_static_field(vm, "Landroid/content/SharedPreferences;", pkey, art_val_int(args[1].v.i ? 1 : 0));
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getFloat") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            float res = args[1].v.f;
            if (vm->has_bridge && vm->bridge.prefs_get_string && k) {
                const char *sv = vm->bridge.prefs_get_string(vm->bridge.user_data, pname, k, "");
                double d = 0.0;
                if (sv && parse_strict_double(sv, &d) == 0) res = (float)d;
            }
            if (out_ret) *out_ret = art_val_float(res);
            return 1;
        }
        if (strcmp(method_name, "putFloat") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            if (vm->has_bridge && vm->bridge.prefs_put_string && k) {
                snprintf(tmp, sizeof(tmp), "%g", (double)args[1].v.f);
                vm->bridge.prefs_put_string(vm->bridge.user_data, pname, k, tmp);
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getLong") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            int64_t res = args[1].v.j;
            if (vm->has_bridge && vm->bridge.prefs_get_string && k) {
                const char *sv = vm->bridge.prefs_get_string(vm->bridge.user_data, pname, k, "");
                long long lv = 0;
                if (sv && parse_strict_long(sv, 10, &lv) == 0) res = (int64_t)lv;
            }
            if (out_ret) *out_ret = art_val_long(res);
            return 1;
        }
        if (strcmp(method_name, "putLong") == 0 && arg_count >= 2) {
            const char *k = art_obj_get_string(args[0].v.l);
            if (vm->has_bridge && vm->bridge.prefs_put_string && k) {
                snprintf(tmp, sizeof(tmp), "%lld", (long long)args[1].v.j);
                vm->bridge.prefs_put_string(vm->bridge.user_data, pname, k, tmp);
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "contains") == 0 && arg_count >= 1) {
            const char *k = art_obj_get_string(args[0].v.l);
            int has = 0;
            if (vm->has_bridge && vm->bridge.prefs_get_string && k) {
                const char *sv = vm->bridge.prefs_get_string(vm->bridge.user_data, pname, k, "__MISSING__");
                has = (sv && strcmp(sv, "__MISSING__") != 0) ? 1 : 0;
            }
            if (out_ret) *out_ret = art_val_int(has);
            return 1;
        }
        if (strcmp(method_name, "getAll") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/HashMap;"));
            return 1;
        }
        if (strcmp(method_name, "remove") == 0 || strcmp(method_name, "clear") == 0) {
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

    if (strcmp(class_desc, "Ljava/util/TimeZone;") == 0) {
        if (strcmp(method_name, "getDefault") == 0 || strcmp(method_name, "getTimeZone") == 0) {
            art_object_t *tz = art_vm_new_object(vm, class_desc);
            art_obj_set_field(tz, "__id", (arg_count >= 1 && args[0].v.l) ? args[0] : art_val_obj(art_vm_new_string(vm, "UTC")));
            if (out_ret) *out_ret = art_val_obj(tz);
            return 1;
        }
        if (strcmp(method_name, "getID") == 0) {
            art_value_t v = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__id", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, "UTC"));
            return 1;
        }
        if (strcmp(method_name, "getRawOffset") == 0 || strcmp(method_name, "getOffset") == 0 ||
            strcmp(method_name, "getDSTSavings") == 0 || strcmp(method_name, "inDaylightTime") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/inputmethod/InputMethodManager;") == 0) {
        if (strcmp(method_name, "hideSoftInputFromWindow") == 0 || strcmp(method_name, "showSoftInput") == 0 ||
            strcmp(method_name, "isActive") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "toggleSoftInput") == 0 || strcmp(method_name, "restartInput") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/OrientationEventListener;") == 0) {
        if (strcmp(method_name, "<init>") == 0 || strcmp(method_name, "enable") == 0 ||
            strcmp(method_name, "disable") == 0 || strcmp(method_name, "onOrientationChanged") == 0) {
            return 1;
        }
        if (strcmp(method_name, "canDetectOrientation") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/ScaleGestureDetector;") == 0 ||
        strcmp(class_desc, "Landroid/view/GestureDetector;") == 0) {
        if (strcmp(method_name, "<init>") == 0 || strcmp(method_name, "setQuickScaleEnabled") == 0 ||
            strcmp(method_name, "setIsLongpressEnabled") == 0 || strcmp(method_name, "setOnDoubleTapListener") == 0) {
            return 1;
        }
        if (strcmp(method_name, "onTouchEvent") == 0 || strcmp(method_name, "isInProgress") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getScaleFactor") == 0) { if (out_ret) *out_ret = art_val_float(1.0f); return 1; }
        if (strcmp(method_name, "getFocusX") == 0 || strcmp(method_name, "getFocusY") == 0) {
            if (out_ret) *out_ret = art_val_float(0.0f);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/webkit/WebView;") == 0) {
        if (strcmp(method_name, "getSettings") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/webkit/WebSettings;"));
            return 1;
        }
        if (strcmp(method_name, "setWebViewClient") == 0 || strcmp(method_name, "setWebChromeClient") == 0 ||
            strcmp(method_name, "loadUrl") == 0 || strcmp(method_name, "stopLoading") == 0 ||
            strcmp(method_name, "destroy") == 0 || strcmp(method_name, "clearCache") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/webkit/WebSettings;") == 0) {
        if (strcmp(method_name, "getUserAgentString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "Mozilla/5.0 (Linux; Android 7.1.2; BlackBerry Passport)"));
            return 1;
        }
        return 1;
    }
    if (strcmp(class_desc, "Landroid/content/pm/PackageManager;") == 0) {
        if (strcmp(method_name, "setComponentEnabledSetting") == 0) return 1;
        if (strcmp(method_name, "getComponentEnabledSetting") == 0) { if (out_ret) *out_ret = art_val_int(0); return 1; }
        if (strcmp(method_name, "getInstallerPackageName") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "com.android.vending"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/WindowManager$LayoutParams;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "copyFrom") == 0) { if (out_ret) *out_ret = art_val_int(0); return 1; }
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
    if (strcmp(method_name, "getCause") == 0 && this_obj) {
        art_value_t cv = art_val_obj(NULL);
        art_obj_get_field(this_obj, "__cause", &cv);
        if (out_ret) *out_ret = cv;
        return 1;
    }
    if (strcmp(method_name, "printStackTrace") == 0 || strcmp(method_name, "fillInStackTrace") == 0) {
        if (out_ret) *out_ret = art_val_obj(this_obj);
        return 1;
    }
    if (strcmp(method_name, "getStackTrace") == 0 && this_obj) {
        if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "Ljava/lang/StackTraceElement;", 0));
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
    if (strcmp(method_name, "clone") == 0 && this_obj) {
        if (this_obj->kind == ART_OBJ_ARRAY) {
            art_object_t *cp = art_vm_new_array(vm, this_obj->class_desc, this_obj->array_len);
            if (cp && this_obj->array_len > 0) {
                memcpy(cp->array_data, this_obj->array_data,
                       (size_t)this_obj->array_len * sizeof(art_value_t));
            }
            if (out_ret) *out_ret = art_val_obj(cp);
            return 1;
        }
        if (out_ret) *out_ret = art_val_obj(this_obj);
        return 1;
    }
    if (strcmp(method_name, "notify") == 0 || strcmp(method_name, "notifyAll") == 0 ||
        strcmp(method_name, "wait") == 0) {
        return 1;
    }

    return 0;
}
