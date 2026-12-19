#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "art_internal.h"

#include <ctype.h>
#include <math.h>
#include <openssl/bn.h>
#include <openssl/opensslv.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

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
                    if (strcmp(v->v.l->class_desc, "Ljava/lang/Character;") == 0) {
                        uint16_t ch = (uint16_t)fv.v.i;
                        if (tmp && tmp_sz >= 4) {
                            if (ch < 0x80) {
                                tmp[0] = (char)ch;
                                tmp[1] = '\0';
                            } else if (ch < 0x800) {
                                tmp[0] = (char)(0xC0 | (ch >> 6));
                                tmp[1] = (char)(0x80 | (ch & 0x3F));
                                tmp[2] = '\0';
                            } else {
                                tmp[0] = (char)(0xE0 | (ch >> 12));
                                tmp[1] = (char)(0x80 | ((ch >> 6) & 0x3F));
                                tmp[2] = (char)(0x80 | (ch & 0x3F));
                                tmp[3] = '\0';
                            }
                            return tmp;
                        }
                        return "";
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

static int obj_map_put_kv(art_object_t *obj, const char *key, art_value_t key_val, art_value_t val) {
    if (!obj || !key) return -1;
    for (size_t i = 0; i < obj->map_count; i++) {
        if (obj->map_keys[i] && strcmp(obj->map_keys[i], key) == 0) {
            obj->map_vals[i] = val;
            if (obj->map_key_objs && key_val.kind != ART_VAL_VOID) {
                obj->map_key_objs[i] = key_val;
            }
            return 0;
        }
    }
    if (obj->map_count >= obj->map_cap) {
        size_t old_cap = obj->map_cap;
        size_t ncap = old_cap ? old_cap * 2 : 16;
        char **nk = (char **)realloc(obj->map_keys, ncap * sizeof(char *));
        art_value_t *nv = (art_value_t *)realloc(obj->map_vals, ncap * sizeof(art_value_t));
        art_value_t *nko = (art_value_t *)realloc(obj->map_key_objs, ncap * sizeof(art_value_t));
        if (nk) obj->map_keys = nk;
        if (nv) obj->map_vals = nv;
        if (nko) {
            for (size_t z = old_cap; z < ncap; z++) nko[z] = art_val_void();
            obj->map_key_objs = nko;
        }
        if (!nk || !nv || !nko) return -1;
        obj->map_cap = ncap;
    } else if (!obj->map_key_objs) {
        obj->map_key_objs = (art_value_t *)calloc(obj->map_cap, sizeof(art_value_t));
        if (!obj->map_key_objs) return -1;
        for (size_t z = 0; z < obj->map_cap; z++) obj->map_key_objs[z] = art_val_void();
    }
    size_t klen = strlen(key);
    char *kdup = (char *)malloc(klen + 1);
    if (!kdup) return -1;
    memcpy(kdup, key, klen + 1);
    obj->map_keys[obj->map_count] = kdup;
    obj->map_key_objs[obj->map_count] = key_val;
    obj->map_vals[obj->map_count] = val;
    obj->map_count++;
    return 0;
}

static int obj_map_put(art_object_t *obj, const char *key, art_value_t val) {
    return obj_map_put_kv(obj, key, art_val_void(), val);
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

static void desc_to_dotted_name(const char *raw, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    if (!raw || !*raw) {
        out[0] = '\0';
        return;
    }
    size_t len = strlen(raw);
    if (len >= 2 && raw[0] == 'L' && raw[len - 1] == ';') {
        size_t pos = 0;
        for (size_t i = 1; i + 1 < len && pos + 1 < out_sz; i++) {
            out[pos++] = (raw[i] == '/') ? '.' : raw[i];
        }
        out[pos] = '\0';
    } else {
        snprintf(out, out_sz, "%s", raw);
    }
}

static const char *vm_default_package_name(art_vm_t *vm) {
    if (vm && vm->has_bridge && vm->bridge.context_get_package_name) {
        const char *p = vm->bridge.context_get_package_name(vm->bridge.user_data);
        if (p && *p) return p;
    }
    if (vm && vm->compat.package_name[0]) return vm->compat.package_name;
    return "com.bb10.android7";
}

static __attribute__((noinline)) art_object_t *make_component_name(art_vm_t *vm, const char *pkg, const char *cls) {
    art_object_t *cn = art_vm_new_object(vm, "Landroid/content/ComponentName;");
    if (!cn) return NULL;
    char dotted[256];
    desc_to_dotted_name(cls ? cls : "", dotted, sizeof(dotted));
    art_obj_set_field(cn, "__pkg", art_val_obj(art_vm_new_string(vm, pkg ? pkg : "")));
    art_obj_set_field(cn, "__cls", art_val_obj(art_vm_new_string(vm, dotted)));
    return cn;
}

static __attribute__((noinline)) art_object_t *make_typed_array(art_vm_t *vm, const art_value_t *args, int arg_count) {
    art_object_t *ta = art_vm_new_object(vm, "Landroid/content/res/TypedArray;");
    if (!ta) return NULL;
    int32_t len = 0;
    for (int i = 0; i < arg_count && i < 2; i++) {
        if (args[i].kind == ART_VAL_OBJECT && args[i].v.l &&
            args[i].v.l->kind == ART_OBJ_ARRAY) {
            len = args[i].v.l->array_len;
            break;
        }
    }
    art_obj_set_field(ta, "__len", art_val_int(len));
    return ta;
}

static int64_t timeunit_ns_scale(const art_object_t *tu) {
    if (!tu) return 1000000LL;
    art_value_t nv = art_val_long(0);
    if (art_obj_get_field(tu, "__nsScale", &nv) == 0 && nv.v.j > 0) {
        return nv.v.j;
    }
    art_value_t mv = art_val_long(0);
    if (art_obj_get_field(tu, "__msMult", &mv) == 0 && mv.v.j > 0) {
        return mv.v.j * 1000000LL;
    }
    return 1000000000LL;
}

static int64_t timeunit_convert_ns(int64_t duration, int64_t src_ns, int64_t dst_ns) {
    if (src_ns <= 0 || dst_ns <= 0 || src_ns == dst_ns) return duration;
    if (src_ns > dst_ns) {
        int64_t ratio = src_ns / dst_ns;
        if (duration > INT64_MAX / ratio) return INT64_MAX;
        if (duration < INT64_MIN / ratio) return INT64_MIN;
        return duration * ratio;
    }
    int64_t ratio = dst_ns / src_ns;
    return duration / ratio;
}

static int sparse_longkey_find(const art_object_t *obj, int64_t key, size_t *out_pos) {
    size_t lo = 0;
    size_t hi = (obj && obj->map_key_objs) ? obj->map_count : 0;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        int64_t mk = obj->map_key_objs[mid].v.j;
        if (mk < key) lo = mid + 1;
        else if (mk > key) hi = mid;
        else {
            if (out_pos) *out_pos = mid;
            return 1;
        }
    }
    if (out_pos) *out_pos = lo;
    return 0;
}

static void sparse_longkey_put(art_object_t *obj, int64_t key, art_value_t val) {
    if (!obj) return;
    size_t pos = 0;
    if (sparse_longkey_find(obj, key, &pos)) {
        obj->map_vals[pos] = val;
        return;
    }
    if (obj->map_count >= obj->map_cap || !obj->map_key_objs || !obj->map_vals) {
        size_t old_cap = obj->map_cap;
        size_t ncap = old_cap ? old_cap * 2 : 16;
        art_value_t *nko = (art_value_t *)realloc(obj->map_key_objs, ncap * sizeof(art_value_t));
        art_value_t *nv = (art_value_t *)realloc(obj->map_vals, ncap * sizeof(art_value_t));
        if (nko) obj->map_key_objs = nko;
        if (nv) obj->map_vals = nv;
        if (!nko || !nv) return;
        obj->map_cap = ncap;
    }
    if (pos < obj->map_count) {
        memmove(&obj->map_key_objs[pos + 1], &obj->map_key_objs[pos],
                (obj->map_count - pos) * sizeof(art_value_t));
        memmove(&obj->map_vals[pos + 1], &obj->map_vals[pos],
                (obj->map_count - pos) * sizeof(art_value_t));
    }
    obj->map_key_objs[pos] = art_val_long(key);
    obj->map_vals[pos] = val;
    obj->map_count++;
}

static int sparse_long_find(const art_object_t *obj, int32_t key, size_t *out_pos) {
    size_t lo = 0;
    size_t hi = (obj && obj->map_key_objs) ? obj->map_count : 0;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        int32_t mk = obj->map_key_objs[mid].v.i;
        if (mk < key) lo = mid + 1;
        else if (mk > key) hi = mid;
        else {
            if (out_pos) *out_pos = mid;
            return 1;
        }
    }
    if (out_pos) *out_pos = lo;
    return 0;
}

static void sparse_intkey_put(art_object_t *obj, int32_t key, art_value_t val) {
    if (!obj) return;
    size_t pos = 0;
    if (sparse_long_find(obj, key, &pos)) {
        obj->map_vals[pos] = val;
        return;
    }
    if (obj->map_count >= obj->map_cap || !obj->map_key_objs || !obj->map_vals) {
        size_t old_cap = obj->map_cap;
        size_t ncap = old_cap ? old_cap * 2 : 16;
        art_value_t *nko = (art_value_t *)realloc(obj->map_key_objs, ncap * sizeof(art_value_t));
        art_value_t *nv = (art_value_t *)realloc(obj->map_vals, ncap * sizeof(art_value_t));
        if (nko) obj->map_key_objs = nko;
        if (nv) obj->map_vals = nv;
        if (!nko || !nv) return;
        obj->map_cap = ncap;
    }
    if (pos < obj->map_count) {
        memmove(&obj->map_key_objs[pos + 1], &obj->map_key_objs[pos],
                (obj->map_count - pos) * sizeof(art_value_t));
        memmove(&obj->map_vals[pos + 1], &obj->map_vals[pos],
                (obj->map_count - pos) * sizeof(art_value_t));
    }
    obj->map_key_objs[pos] = art_val_int(key);
    obj->map_vals[pos] = val;
    obj->map_count++;
}

static int val_as_number_double(const art_value_t *v, double *out) {
    if (!v || !out) return 0;
    if (v->kind == ART_VAL_INT) { *out = (double)v->v.i; return 1; }
    if (v->kind == ART_VAL_LONG) { *out = (double)v->v.j; return 1; }
    if (v->kind == ART_VAL_FLOAT) { *out = (double)v->v.f; return 1; }
    if (v->kind == ART_VAL_DOUBLE) { *out = v->v.d; return 1; }
    if (v->kind == ART_VAL_OBJECT && v->v.l) {
        const char *cd = v->v.l->class_desc;
        if (strcmp(cd, "Ljava/lang/Integer;") == 0 ||
            strcmp(cd, "Ljava/lang/Long;") == 0 ||
            strcmp(cd, "Ljava/lang/Short;") == 0 ||
            strcmp(cd, "Ljava/lang/Byte;") == 0 ||
            strcmp(cd, "Ljava/lang/Float;") == 0 ||
            strcmp(cd, "Ljava/lang/Double;") == 0) {
            art_value_t fv;
            if (art_obj_get_field(v->v.l, "value", &fv) == 0) {
                return val_as_number_double(&fv, out);
            }
        }
    }
    return 0;
}

static int map_compare_keys(const art_value_t *ka, const char *sa,
                            const art_value_t *kb, const char *sb) {
    double da = 0.0, db = 0.0;
    if (val_as_number_double(ka, &da) && val_as_number_double(kb, &db)) {
        if (da < db) return -1;
        if (da > db) return 1;
        return 0;
    }
    if (!sa) sa = "";
    if (!sb) sb = "";
    return strcmp(sa, sb);
}

static art_object_t *map_make_entry(art_vm_t *vm, const art_object_t *map, size_t idx) {
    if (!vm || !map || idx >= map->map_count) return NULL;
    art_object_t *ent = art_vm_new_object(vm, "Ljava/util/Map$Entry;");
    if (!ent) return NULL;
    art_value_t kv = (map->map_key_objs && map->map_key_objs[idx].kind != ART_VAL_VOID)
                     ? map->map_key_objs[idx]
                     : art_val_obj(art_vm_new_string(vm, map->map_keys[idx] ? map->map_keys[idx] : ""));
    art_obj_set_field(ent, "__key", kv);
    art_obj_set_field(ent, "__val", map->map_vals[idx]);
    return ent;
}

static art_object_t *bitset_get_words(art_vm_t *vm, art_object_t *bs, int32_t min_words) {
    if (!bs) return NULL;
    art_value_t wv = art_val_obj(NULL);
    art_object_t *arr = NULL;
    if (art_obj_get_field(bs, "__words", &wv) == 0 && wv.kind == ART_VAL_OBJECT &&
        wv.v.l && wv.v.l->kind == ART_OBJ_ARRAY) {
        arr = wv.v.l;
    }
    if (min_words <= 0) return arr;
    if (arr && arr->array_len >= min_words) return arr;
    int32_t nlen = arr ? arr->array_len : 1;
    if (nlen < 1) nlen = 1;
    while (nlen < min_words) {
        if (nlen > 16384) { nlen = min_words; break; }
        nlen *= 2;
    }
    art_object_t *narr = art_vm_new_array(vm, "[J", nlen);
    if (!narr) return arr;
    if (arr && arr->array_len > 0) {
        memcpy(narr->array_data, arr->array_data,
               (size_t)arr->array_len * sizeof(art_value_t));
    }
    art_obj_set_field(bs, "__words", art_val_obj(narr));
    return narr;
}

static void uuid_format_bits(uint64_t msb, uint64_t lsb, char *out, size_t out_sz) {
    snprintf(out, out_sz, "%08x-%04x-%04x-%04x-%012llx",
             (unsigned)((msb >> 32) & 0xFFFFFFFFULL),
             (unsigned)((msb >> 16) & 0xFFFFULL),
             (unsigned)(msb & 0xFFFFULL),
             (unsigned)((lsb >> 48) & 0xFFFFULL),
             (unsigned long long)(lsb & 0xFFFFFFFFFFFFULL));
}

/* Translate Java regex to portable POSIX ERE (compatible with Linux glibc & QNX).
 * Maps Java capture group indices 1..*out_java_groups to POSIX group indices in group_map[]. */
static void java_regex_to_posix_ere(const char *src,
                                    int java_flags,
                                    int anchor_mode, /* 0=none, 1=^...$, 2=^... */
                                    char *dst,
                                    size_t dst_sz,
                                    int *out_cflags,
                                    int *group_map,
                                    int max_groups,
                                    int *out_java_groups) {
    int cflags = REG_EXTENDED;
    if (java_flags & 2) cflags |= REG_ICASE;
    if (java_flags & 8) cflags |= REG_NEWLINE;
    int literal = (java_flags & 16) != 0;

    size_t p = 0;
    int posix_grp = 0;
    int java_grp = 0;
    if (group_map && max_groups > 0) group_map[0] = 0;

    if (anchor_mode == 1 || anchor_mode == 2) {
        if (p + 2 < dst_sz) {
            dst[p++] = '^';
            dst[p++] = '(';
            posix_grp++;
        }
    }

    int in_bracket = 0;
    size_t bracket_start = 0;
    int in_quote = literal ? 1 : 0;
    size_t slen = src ? strlen(src) : 0;

    for (size_t i = 0; i < slen && p + 20 < dst_sz; i++) {
        char c = src[i];
        if (in_quote) {
            if (!literal && c == '\\' && i + 1 < slen && src[i + 1] == 'E') {
                in_quote = 0;
                i++;
                continue;
            }
            if (strchr(".^$*+?()[]{}\\|", c) != NULL) {
                dst[p++] = '\\';
            }
            dst[p++] = c;
            continue;
        }
        if (in_bracket) {
            int is_first_in_bracket = (i == bracket_start + 1) ||
                                      (i == bracket_start + 2 && src[bracket_start + 1] == '^');
            if (c == ']' && !is_first_in_bracket) {
                in_bracket = 0;
                dst[p++] = c;
                continue;
            }
            if (c == '\\' && i + 1 < slen) {
                char nc = src[i + 1];
                const char *rep = NULL;
                if (nc == 'd') rep = "0-9";
                else if (nc == 'w') rep = "A-Za-z0-9_";
                else if (nc == 's') rep = "[:space:]";
                else if (nc == 't') rep = "\t";
                else if (nc == 'n') rep = "\n";
                else if (nc == 'r') rep = "\r";
                if (rep) {
                    size_t rl = strlen(rep);
                    if (p + rl + 4 < dst_sz) {
                        memcpy(dst + p, rep, rl);
                        p += rl;
                    }
                    i++;
                    continue;
                }
                /* Inside POSIX [...], backslash is literal; drop backslash before escaped punctuation */
                dst[p++] = nc;
                i++;
                continue;
            }
            dst[p++] = c;
            continue;
        }

        if (c == '\\' && i + 1 < slen) {
            char nc = src[i + 1];
            if (nc == 'Q') {
                in_quote = 1;
                i++;
                continue;
            }
            if (nc == 'E') {
                i++;
                continue;
            }
            const char *rep = NULL;
            if (nc == 'd') rep = "[0-9]";
            else if (nc == 'D') rep = "[^0-9]";
            else if (nc == 'w') rep = "[A-Za-z0-9_]";
            else if (nc == 'W') rep = "[^A-Za-z0-9_]";
            else if (nc == 's') rep = "[[:space:]]";
            else if (nc == 'S') rep = "[^[:space:]]";
            else if (nc == 't') rep = "\t";
            else if (nc == 'n') rep = "\n";
            else if (nc == 'r') rep = "\r";
            else if (nc == 'A') rep = "^";
            else if (nc == 'Z' || nc == 'z') rep = "$";
            else if (nc == 'b' || nc == 'B') rep = "";
            if (rep) {
                size_t rl = strlen(rep);
                if (p + rl + 4 < dst_sz) {
                    memcpy(dst + p, rep, rl);
                    p += rl;
                }
                i++;
                continue;
            }
            dst[p++] = '\\';
            dst[p++] = nc;
            i++;
            continue;
        }

        if (c == '[') {
            in_bracket = 1;
            bracket_start = i;
            dst[p++] = c;
            continue;
        }

        if (c == '(') {
            if (i + 1 < slen && src[i + 1] == '?') {
                /* Handle inline flags (?i), (?m), (?s), (?u) or non-capturing (?:...) */
                if (i + 2 < slen && src[i + 2] == ':') {
                    posix_grp++;
                    dst[p++] = '(';
                    i += 2;
                    continue;
                }
                /* Check for standalone inline flags (?imsx...) */
                size_t j = i + 2;
                int has_flag = 0;
                int add_icase = 0, add_mline = 0;
                while (j < slen && (src[j] == 'i' || src[j] == 'm' || src[j] == 's' ||
                                    src[j] == 'u' || src[j] == 'd' || src[j] == 'x' || src[j] == '-')) {
                    if (src[j] == 'i') add_icase = 1;
                    if (src[j] == 'm') add_mline = 1;
                    has_flag = 1;
                    j++;
                }
                if (has_flag && j < slen && src[j] == ')') {
                    if (add_icase) cflags |= REG_ICASE;
                    if (add_mline) cflags |= REG_NEWLINE;
                    i = j;
                    continue;
                }
                if (has_flag && j < slen && src[j] == ':') {
                    if (add_icase) cflags |= REG_ICASE;
                    if (add_mline) cflags |= REG_NEWLINE;
                    posix_grp++;
                    dst[p++] = '(';
                    i = j;
                    continue;
                }
            }
            posix_grp++;
            java_grp++;
            if (group_map && java_grp < max_groups) {
                group_map[java_grp] = posix_grp;
            }
            dst[p++] = '(';
            continue;
        }

        /* Strip reluctant/possessive suffixes (*?, +?, ??, *+, ++, ?+, {m,n}?) */
        if ((c == '*' || c == '+' || c == '?' || c == '}') &&
            i + 1 < slen && (src[i + 1] == '?' || src[i + 1] == '+')) {
            dst[p++] = c;
            i++;
            continue;
        }

        dst[p++] = c;
    }

    if (anchor_mode == 1) {
        if (p + 2 < dst_sz) {
            dst[p++] = ')';
            dst[p++] = '$';
        }
    } else if (anchor_mode == 2) {
        if (p + 1 < dst_sz) {
            dst[p++] = ')';
        }
    }
    dst[p] = '\0';
    if (out_cflags) *out_cflags = cflags;
    if (out_java_groups) *out_java_groups = java_grp;
}

static __attribute__((noinline)) int matcher_exec_regex(art_vm_t *vm, art_object_t *m, int mode, int32_t search_start) {
    if (!vm || !m) return 0;
    art_value_t pv = art_val_obj(NULL), iv = art_val_obj(NULL), fv = art_val_int(0);
    art_value_t rsv = art_val_int(0), rev = art_val_int(-1);
    art_obj_get_field(m, "__pat", &pv);
    art_obj_get_field(m, "__input", &iv);
    art_obj_get_field(m, "__flags", &fv);
    art_obj_get_field(m, "__regionStart", &rsv);
    art_obj_get_field(m, "__regionEnd", &rev);

    const char *pat = pv.v.l ? art_obj_get_string(pv.v.l) : NULL;
    const char *inp = iv.v.l ? art_obj_get_string(iv.v.l) : NULL;
    if (!pat || !inp) {
        art_obj_set_field(m, "__matched", art_val_int(0));
        art_obj_set_field(m, "__matchStart", art_val_int(-1));
        art_obj_set_field(m, "__matchEnd", art_val_int(-1));
        return 0;
    }

    int32_t inp_len = (int32_t)strlen(inp);
    int32_t rstart = rsv.v.i;
    if (rstart < 0) rstart = 0;
    if (rstart > inp_len) rstart = inp_len;
    int32_t rend = (rev.v.i < 0 || rev.v.i > inp_len) ? inp_len : rev.v.i;
    if (rend < rstart) rend = rstart;

    int32_t start = (mode == 0) ? search_start : rstart;
    if (start < rstart) start = rstart;
    if (start > rend) {
        art_obj_set_field(m, "__matched", art_val_int(0));
        art_obj_set_field(m, "__matchStart", art_val_int(-1));
        art_obj_set_field(m, "__matchEnd", art_val_int(-1));
        art_obj_set_field(m, "__pos", art_val_int(rend + 1));
        return 0;
    }

    char ere[2048];
    int cflags = REG_EXTENDED;
    int group_map[32];
    int java_groups = 0;
    java_regex_to_posix_ere(pat, fv.v.i, mode, ere, sizeof(ere),
                            &cflags, group_map, 32, &java_groups);

    regex_t re;
    if (regcomp(&re, ere, cflags) != 0) {
        art_obj_set_field(m, "__matched", art_val_int(0));
        art_obj_set_field(m, "__matchStart", art_val_int(-1));
        art_obj_set_field(m, "__matchEnd", art_val_int(-1));
        art_obj_set_field(m, "__pos", art_val_int(rend + 1));
        return 0;
    }

    size_t sub_len = (size_t)(rend - start);
    char *sub = (char *)malloc(sub_len + 1);
    if (!sub) {
        regfree(&re);
        return 0;
    }
    if (sub_len > 0) memcpy(sub, inp + start, sub_len);
    sub[sub_len] = '\0';

    regmatch_t pmatch[32];
    size_t nmatch = re.re_nsub + 1;
    if (nmatch > 32) nmatch = 32;
    int eflags = (start > rstart) ? REG_NOTBOL : 0;
    int rc = regexec(&re, sub, nmatch, pmatch, eflags);
    free(sub);
    regfree(&re);

    if (rc != 0 || pmatch[0].rm_so < 0 || pmatch[0].rm_eo < pmatch[0].rm_so) {
        art_obj_set_field(m, "__matched", art_val_int(0));
        art_obj_set_field(m, "__matchStart", art_val_int(-1));
        art_obj_set_field(m, "__matchEnd", art_val_int(-1));
        art_obj_set_field(m, "__pos", art_val_int(rend + 1));
        art_obj_set_field(m, "__groupCount", art_val_int(java_groups));
        return 0;
    }

    int32_t abs_s = start + (int32_t)pmatch[0].rm_so;
    int32_t abs_e = start + (int32_t)pmatch[0].rm_eo;
    int32_t next_pos = (abs_e > abs_s) ? abs_e : (abs_e + 1);

    art_obj_set_field(m, "__matched", art_val_int(1));
    art_obj_set_field(m, "__matchStart", art_val_int(abs_s));
    art_obj_set_field(m, "__matchEnd", art_val_int(abs_e));
    art_obj_set_field(m, "__pos", art_val_int(next_pos));
    art_obj_set_field(m, "__groupCount", art_val_int(java_groups));

    int32_t gcnt = (java_groups < 31) ? java_groups : 31;
    art_object_t *gs = art_vm_new_array(vm, "[I", gcnt + 1);
    art_object_t *ge = art_vm_new_array(vm, "[I", gcnt + 1);
    if (gs && ge) {
        gs->array_data[0] = art_val_int(abs_s);
        ge->array_data[0] = art_val_int(abs_e);
        for (int32_t g = 1; g <= gcnt; g++) {
            int pidx = group_map[g];
            if (pidx > 0 && (size_t)pidx < nmatch && pmatch[pidx].rm_so >= 0) {
                gs->array_data[g] = art_val_int(start + (int32_t)pmatch[pidx].rm_so);
                ge->array_data[g] = art_val_int(start + (int32_t)pmatch[pidx].rm_eo);
            } else {
                gs->array_data[g] = art_val_int(-1);
                ge->array_data[g] = art_val_int(-1);
            }
        }
        art_obj_set_field(m, "__gStarts", art_val_obj(gs));
        art_obj_set_field(m, "__gEnds", art_val_obj(ge));
    }
    return 1;
}

static void sb_append_slice(art_object_t *sb, const char *s, size_t len) {
    if (!sb || !s || len == 0) return;
    if (sb->str_len + len + 1 > sb->str_cap) {
        size_t ncap = sb->str_cap ? sb->str_cap * 2 : 64;
        while (ncap < sb->str_len + len + 1) ncap *= 2;
        char *nb = (char *)realloc(sb->str_buf, ncap);
        if (!nb) return;
        sb->str_buf = nb;
        sb->str_cap = ncap;
    }
    memcpy(sb->str_buf + sb->str_len, s, len);
    sb->str_len += len;
    sb->str_buf[sb->str_len] = '\0';
}

static void matcher_append_expanded_rep(art_object_t *sb,
                                        art_object_t *m,
                                        const char *inp,
                                        const char *rep) {
    if (!sb || !rep) return;
    art_value_t gsv = art_val_obj(NULL), gev = art_val_obj(NULL);
    art_obj_get_field(m, "__gStarts", &gsv);
    art_obj_get_field(m, "__gEnds", &gev);
    art_object_t *gs = (gsv.kind == ART_VAL_OBJECT) ? gsv.v.l : NULL;
    art_object_t *ge = (gev.kind == ART_VAL_OBJECT) ? gev.v.l : NULL;
    size_t inp_len = inp ? strlen(inp) : 0;

    for (size_t i = 0; rep[i]; i++) {
        if (rep[i] == '\\' && rep[i + 1]) {
            sb_append_slice(sb, &rep[i + 1], 1);
            i++;
        } else if (rep[i] == '$' && rep[i + 1] >= '0' && rep[i + 1] <= '9') {
            int g = rep[i + 1] - '0';
            i++;
            if (gs && ge && g < gs->array_len && g < ge->array_len) {
                int32_t s0 = gs->array_data[g].v.i;
                int32_t e0 = ge->array_data[g].v.i;
                if (inp && s0 >= 0 && e0 >= s0 && (size_t)e0 <= inp_len) {
                    sb_append_slice(sb, inp + s0, (size_t)(e0 - s0));
                }
            }
        } else {
            sb_append_slice(sb, &rep[i], 1);
        }
    }
}

static art_object_t *parcel_ensure_buf(art_vm_t *vm, art_object_t *p, int32_t needed) {
    if (!p) return NULL;
    art_value_t bv = art_val_obj(NULL);
    art_object_t *arr = NULL;
    if (art_obj_get_field(p, "__buf", &bv) == 0 && bv.kind == ART_VAL_OBJECT &&
        bv.v.l && bv.v.l->kind == ART_OBJ_ARRAY) {
        arr = bv.v.l;
    }
    if (needed <= 0) return arr;
    if (arr && arr->array_len >= needed) return arr;
    int32_t nlen = arr ? arr->array_len : 64;
    if (nlen < 64) nlen = 64;
    while (nlen < needed) {
        if (nlen > 1048576) { nlen = needed; break; }
        nlen *= 2;
    }
    art_object_t *narr = art_vm_new_array(vm, "[B", nlen);
    if (!narr) return arr;
    if (arr && arr->array_len > 0) {
        memcpy(narr->array_data, arr->array_data,
               (size_t)arr->array_len * sizeof(art_value_t));
    }
    art_obj_set_field(p, "__buf", art_val_obj(narr));
    return narr;
}

static void parcel_write_bytes(art_vm_t *vm, art_object_t *p, const uint8_t *src, int32_t len) {
    if (!p || !src || len <= 0) return;
    art_value_t pv = art_val_int(0), sv = art_val_int(0);
    art_obj_get_field(p, "__pos", &pv);
    art_obj_get_field(p, "__size", &sv);
    int32_t pos = pv.v.i < 0 ? 0 : pv.v.i;
    art_object_t *arr = parcel_ensure_buf(vm, p, pos + len);
    if (!arr || pos + len > arr->array_len) return;
    for (int32_t i = 0; i < len; i++) {
        arr->array_data[pos + i] = art_val_int((int8_t)src[i]);
    }
    pos += len;
    art_obj_set_field(p, "__pos", art_val_int(pos));
    if (pos > sv.v.i) art_obj_set_field(p, "__size", art_val_int(pos));
}

static int parcel_read_bytes(art_object_t *p, uint8_t *dst, int32_t len) {
    if (!p || !dst || len <= 0) return 0;
    art_value_t bv = art_val_obj(NULL), pv = art_val_int(0), sv = art_val_int(0);
    art_obj_get_field(p, "__buf", &bv);
    art_obj_get_field(p, "__pos", &pv);
    art_obj_get_field(p, "__size", &sv);
    art_object_t *arr = (bv.kind == ART_VAL_OBJECT) ? bv.v.l : NULL;
    int32_t pos = pv.v.i < 0 ? 0 : pv.v.i;
    if (!arr || arr->kind != ART_OBJ_ARRAY || pos + len > sv.v.i || pos + len > arr->array_len) {
        memset(dst, 0, (size_t)len);
        return 0;
    }
    for (int32_t i = 0; i < len; i++) {
        dst[i] = (uint8_t)(arr->array_data[pos + i].v.i & 0xFF);
    }
    art_obj_set_field(p, "__pos", art_val_int(pos + len));
    return 1;
}

static int64_t cal_days_from_civil(int64_t y, int64_t m, int64_t d) {
    /* Howard Hinnant's portable civil-to-days algorithm (UTC, days since 1970-01-01) */
    y -= (m <= 2) ? 1 : 0;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int64_t cal_fields_to_millis(int year, int mon0, int day, int hour, int min, int sec, int ms) {
    /* Normalize month overflow/underflow into year */
    int64_t total_m = (int64_t)year * 12 + (int64_t)mon0;
    int64_t ny = total_m >= 0 ? (total_m / 12) : ((total_m - 11) / 12);
    int64_t nm0 = total_m - ny * 12;
    int64_t days = cal_days_from_civil(ny, nm0 + 1, 1) + (int64_t)(day - 1);
    int64_t secs = days * 86400LL + (int64_t)hour * 3600LL + (int64_t)min * 60LL + (int64_t)sec;
    return secs * 1000LL + (int64_t)ms;
}

static void cal_millis_to_tm(int64_t millis, struct tm *out_tm, int32_t *out_ms) {
    int64_t secs = millis / 1000LL;
    int64_t rem = millis % 1000LL;
    if (rem < 0) { rem += 1000LL; secs -= 1LL; }
    time_t tt = (time_t)secs;
    memset(out_tm, 0, sizeof(*out_tm));
    gmtime_r(&tt, out_tm);
    if (out_ms) *out_ms = (int32_t)rem;
}

static int32_t java_string_hash(const char *s) {
    if (!s) return 0;
    uint32_t h = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp;
        if (p[0] < 0x80U) {
            cp = p[0];
            p += 1;
        } else if ((p[0] & 0xE0U) == 0xC0U && (p[1] & 0xC0U) == 0x80U) {
            cp = ((uint32_t)(p[0] & 0x1FU) << 6) | (uint32_t)(p[1] & 0x3FU);
            p += 2;
        } else if ((p[0] & 0xF0U) == 0xE0U && (p[1] & 0xC0U) == 0x80U && (p[2] & 0xC0U) == 0x80U) {
            cp = ((uint32_t)(p[0] & 0x0FU) << 12) | ((uint32_t)(p[1] & 0x3FU) << 6) |
                 (uint32_t)(p[2] & 0x3FU);
            p += 3;
        } else if ((p[0] & 0xF8U) == 0xF0U && (p[1] & 0xC0U) == 0x80U &&
                   (p[2] & 0xC0U) == 0x80U && (p[3] & 0xC0U) == 0x80U) {
            cp = ((uint32_t)(p[0] & 0x07U) << 18) | ((uint32_t)(p[1] & 0x3FU) << 12) |
                 ((uint32_t)(p[2] & 0x3FU) << 6) | (uint32_t)(p[3] & 0x3FU);
            p += 4;
        } else {
            cp = p[0];
            p += 1;
        }
        if (cp <= 0xFFFFU) {
            h = h * 31U + cp;
        } else {
            cp -= 0x10000U;
            h = h * 31U + (0xD800U + (cp >> 10));
            h = h * 31U + (0xDC00U + (cp & 0x3FFU));
        }
    }
    return (int32_t)h;
}

static const char *const k_json_token_names[] = {
    "BEGIN_ARRAY", "END_ARRAY", "BEGIN_OBJECT", "END_OBJECT", "NAME",
    "STRING", "NUMBER", "BOOLEAN", "NULL", "END_DOCUMENT"
};

/* --- Initialization --- */

void art_libcore_init(art_vm_t *vm) {
    if (!vm) return;
    vm->boot_loader = art_vm_new_object(vm, "Ljava/lang/BootClassLoader;");
    vm->system_loader = art_vm_new_object(vm, "Ldalvik/system/PathClassLoader;");
    vm->app_loader = art_vm_new_object(vm, "Ldalvik/system/PathClassLoader;");
    art_obj_set_field(vm->system_loader, "parent", art_val_obj(vm->boot_loader));
    art_obj_set_field(vm->app_loader, "parent", art_val_obj(vm->system_loader));
    art_object_t *paths = art_vm_new_object(vm, "Ldalvik/system/DexPathList;");
    art_obj_set_field(paths, "dexElements", art_val_obj(art_vm_new_array(vm, "Ldalvik/system/DexPathList$Element;", 0)));
    art_obj_set_field(vm->app_loader, "pathList", art_val_obj(paths));
    art_vm_set_static_field(vm, "Ljava/util/Collections;", "EMPTY_SET",
                            art_val_obj(art_vm_new_object(vm, "Ljava/util/Collections$EmptySet;")));
    art_vm_set_static_field(vm, "Ljava/util/Collections;", "EMPTY_LIST",
                            art_val_obj(art_vm_new_object(vm, "Ljava/util/Collections$EmptyList;")));
    /* Pre-seed Android 11 (API 30) Build$VERSION constants */
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "SDK_INT", art_val_int(30));
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "PREVIEW_SDK_INT", art_val_int(0));
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "RELEASE",
                            art_val_obj(art_vm_new_string(vm, "11")));
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "CODENAME",
                            art_val_obj(art_vm_new_string(vm, "REL")));
    art_vm_set_static_field(vm, "Landroid/os/Build$VERSION;", "INCREMENTAL",
                            art_val_obj(art_vm_new_string(vm, "4123456")));

    art_vm_set_static_field(vm, "Landroid/os/Build;", "MANUFACTURER",
                            art_val_obj(art_vm_new_string(vm, "BlackBerry")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "BRAND",
                            art_val_obj(art_vm_new_string(vm, "BlackBerry")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "MODEL",
                            art_val_obj(art_vm_new_string(vm, "Passport (BB10)")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "DEVICE",
                            art_val_obj(art_vm_new_string(vm, "passport")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "PRODUCT",
                            art_val_obj(art_vm_new_string(vm, "passport")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "BOARD",
                            art_val_obj(art_vm_new_string(vm, "passport")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "HARDWARE",
                            art_val_obj(art_vm_new_string(vm, "qnx")));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "FINGERPRINT",
                            art_val_obj(art_vm_new_string(
                                vm, "BlackBerry/passport/passport:11/RP1A.200720.012/4123456:user/release-keys")));
    const char *abi32 = (strcmp(apk_host_abi(), "x86_64") == 0) ? "x86" : apk_host_abi();
    art_vm_set_static_field(vm, "Landroid/os/Build;", "CPU_ABI",
                            art_val_obj(art_vm_new_string(vm, abi32)));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "CPU_ABI2",
                            art_val_obj(art_vm_new_string(vm, "")));
    art_object_t *abis = art_vm_new_array(vm, "[Ljava/lang/String;", 1);
    if (abis) art_array_set(abis, 0, art_val_obj(art_vm_new_string(vm, abi32)));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "SUPPORTED_ABIS", art_val_obj(abis));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "SUPPORTED_32_BIT_ABIS", art_val_obj(abis));
    art_vm_set_static_field(vm, "Landroid/os/Build;", "SUPPORTED_64_BIT_ABIS",
                            art_val_obj(art_vm_new_array(vm, "[Ljava/lang/String;", 0)));
    art_vm_set_static_field(vm, "Ljava/io/File;", "separatorChar", art_val_int('/'));
    art_vm_set_static_field(vm, "Ljava/io/File;", "separator",
                            art_val_obj(art_vm_new_string(vm, "/")));
    art_vm_set_static_field(vm, "Ljava/io/File;", "pathSeparatorChar", art_val_int(':'));
    art_vm_set_static_field(vm, "Ljava/io/File;", "pathSeparator",
                            art_val_obj(art_vm_new_string(vm, ":")));
    art_object_t *bo_be = art_vm_new_object(vm, "Ljava/nio/ByteOrder;");
    if (bo_be) art_obj_set_field(bo_be, "__le", art_val_int(0));
    art_object_t *bo_le = art_vm_new_object(vm, "Ljava/nio/ByteOrder;");
    if (bo_le) art_obj_set_field(bo_le, "__le", art_val_int(1));
    art_vm_set_static_field(vm, "Ljava/nio/ByteOrder;", "BIG_ENDIAN", art_val_obj(bo_be));
    art_vm_set_static_field(vm, "Ljava/nio/ByteOrder;", "LITTLE_ENDIAN", art_val_obj(bo_le));

    for (size_t i = 0; i < sizeof(k_json_token_names) / sizeof(k_json_token_names[0]); i++) {
        art_object_t *tok = art_vm_new_object(vm, "Landroid/util/JsonToken;");
        if (tok) {
            art_obj_set_field(tok, "__enumName",
                              art_val_obj(art_vm_new_string(vm, k_json_token_names[i])));
            art_obj_set_field(tok, "__enumOrdinal", art_val_int((int32_t)i));
            art_vm_set_static_field(vm, "Landroid/util/JsonToken;", k_json_token_names[i],
                                    art_val_obj(tok));
        }
    }
    static const char *const k_thread_states[] = {
        "NEW", "RUNNABLE", "BLOCKED", "WAITING", "TIMED_WAITING", "TERMINATED"
    };
    for (size_t i = 0; i < sizeof(k_thread_states) / sizeof(k_thread_states[0]); i++) {
        art_object_t *st = art_vm_new_object(vm, "Ljava/lang/Thread$State;");
        if (st) {
            art_obj_set_field(st, "__enumName",
                              art_val_obj(art_vm_new_string(vm, k_thread_states[i])));
            art_obj_set_field(st, "__enumOrdinal", art_val_int((int32_t)i));
            art_vm_set_static_field(vm, "Ljava/lang/Thread$State;", k_thread_states[i],
                                    art_val_obj(st));
        }
    }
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
        if (strcmp(field_name, "SDK_INT") == 0) { *out = art_val_int(30); return 1; }
        if (strcmp(field_name, "RELEASE") == 0) { *out = art_val_obj(art_vm_new_string(vm, "11")); return 1; }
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
    } else if (strcmp(class_desc, "Landroid/graphics/Typeface;") == 0) {
        if (strcmp(field_name, "DEFAULT") == 0 || strcmp(field_name, "DEFAULT_BOLD") == 0 ||
            strcmp(field_name, "SANS_SERIF") == 0 || strcmp(field_name, "SERIF") == 0 ||
            strcmp(field_name, "MONOSPACE") == 0) {
            art_object_t *tf = art_vm_new_object(vm, "Landroid/graphics/Typeface;");
            if (tf) art_obj_set_field(tf, "__style", art_val_int(strcmp(field_name, "DEFAULT_BOLD") == 0 ? 1 : 0));
            *out = art_val_obj(tf);
            return 1;
        }
        if (strcmp(field_name, "NORMAL") == 0) { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "BOLD") == 0) { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "ITALIC") == 0) { *out = art_val_int(2); return 1; }
        if (strcmp(field_name, "BOLD_ITALIC") == 0) { *out = art_val_int(3); return 1; }
    } else if (strcmp(class_desc, "Ljava/util/Locale;") == 0) {
        static const struct { const char *name; const char *lang; const char *ctry; } k_locales[] = {
            { "US", "en", "US" },
            { "ENGLISH", "en", "" },
            { "ROOT", "", "" },
            { "UK", "en", "GB" },
            { "CANADA", "en", "CA" },
            { "CANADA_FRENCH", "fr", "CA" },
            { "FRANCE", "fr", "FR" },
            { "FRENCH", "fr", "" },
            { "GERMANY", "de", "DE" },
            { "GERMAN", "de", "" },
            { "ITALY", "it", "IT" },
            { "ITALIAN", "it", "" },
            { "JAPAN", "ja", "JP" },
            { "JAPANESE", "ja", "" },
            { "KOREA", "ko", "KR" },
            { "KOREAN", "ko", "" },
            { "CHINA", "zh", "CN" },
            { "PRC", "zh", "CN" },
            { "SIMPLIFIED_CHINESE", "zh", "CN" },
            { "TAIWAN", "zh", "TW" },
            { "TRADITIONAL_CHINESE", "zh", "TW" },
            { "CHINESE", "zh", "" }
        };
        for (size_t i = 0; i < sizeof(k_locales) / sizeof(k_locales[0]); i++) {
            if (strcmp(field_name, k_locales[i].name) == 0) {
                art_object_t *loc = art_vm_new_object(vm, "Ljava/util/Locale;");
                if (loc) {
                    art_obj_set_field(loc, "language", art_val_obj(art_vm_new_string(vm, k_locales[i].lang)));
                    art_obj_set_field(loc, "country", art_val_obj(art_vm_new_string(vm, k_locales[i].ctry)));
                    art_vm_set_static_field(vm, "Ljava/util/Locale;", field_name, art_val_obj(loc));
                }
                *out = art_val_obj(loc);
                return 1;
            }
        }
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
    } else if (strcmp(class_desc, "Landroid/view/View$MeasureSpec;") == 0) {
        if (strcmp(field_name, "UNSPECIFIED") == 0) { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "EXACTLY") == 0) { *out = art_val_int(0x40000000); return 1; }
        if (strcmp(field_name, "AT_MOST") == 0) { *out = art_val_int((int32_t)0x80000000U); return 1; }
    } else if (strcmp(class_desc, "Landroid/util/TypedValue;") == 0) {
        if (strcmp(field_name, "COMPLEX_UNIT_PX") == 0) { *out = art_val_int(0); return 1; }
        if (strcmp(field_name, "COMPLEX_UNIT_DIP") == 0) { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "COMPLEX_UNIT_SP") == 0) { *out = art_val_int(2); return 1; }
    } else if (strcmp(class_desc, "Ljava/lang/Double;") == 0) {
        if (strcmp(field_name, "NaN") == 0) { *out = art_val_double(0.0 / 0.0); return 1; }
        if (strcmp(field_name, "POSITIVE_INFINITY") == 0) { *out = art_val_double(1.0 / 0.0); return 1; }
    } else if (strcmp(class_desc, "Ljava/util/concurrent/TimeUnit;") == 0) {
        int64_t ns_scale = 0;
        int64_t ms_mult = 0;
        if (strcmp(field_name, "NANOSECONDS") == 0) { ns_scale = 1LL; ms_mult = 0LL; }
        else if (strcmp(field_name, "MICROSECONDS") == 0) { ns_scale = 1000LL; ms_mult = 0LL; }
        else if (strcmp(field_name, "MILLISECONDS") == 0) { ns_scale = 1000000LL; ms_mult = 1LL; }
        else if (strcmp(field_name, "SECONDS") == 0) { ns_scale = 1000000000LL; ms_mult = 1000LL; }
        else if (strcmp(field_name, "MINUTES") == 0) { ns_scale = 60000000000LL; ms_mult = 60000LL; }
        else if (strcmp(field_name, "HOURS") == 0) { ns_scale = 3600000000000LL; ms_mult = 3600000LL; }
        else if (strcmp(field_name, "DAYS") == 0) { ns_scale = 86400000000000LL; ms_mult = 86400000LL; }
        if (ns_scale > 0) {
            art_object_t *tu = art_vm_new_object(vm, "Ljava/util/concurrent/TimeUnit;");
            art_obj_set_field(tu, "__nsScale", art_val_long(ns_scale));
            art_obj_set_field(tu, "__msMult", art_val_long(ms_mult));
            *out = art_val_obj(tu);
            return 1;
        }
    } else if (strcmp(class_desc, "Landroid/system/OsConstants;") == 0) {
        if (strcmp(field_name, "_SC_CLK_TCK") == 0) { *out = art_val_int(6); return 1; }
        if (strcmp(field_name, "_SC_PAGESIZE") == 0 ||
            strcmp(field_name, "_SC_PAGE_SIZE") == 0) { *out = art_val_int(39); return 1; }
        if (strcmp(field_name, "_SC_NPROCESSORS_CONF") == 0) { *out = art_val_int(96); return 1; }
        if (strcmp(field_name, "_SC_NPROCESSORS_ONLN") == 0) { *out = art_val_int(97); return 1; }
        static const struct { const char *name; int32_t val; } k_os_consts[] = {
            { "O_RDONLY", 0 }, { "O_WRONLY", 1 }, { "O_RDWR", 2 },
            { "O_CREAT", 0100 }, { "O_EXCL", 0200 }, { "O_NOCTTY", 0400 },
            { "O_TRUNC", 01000 }, { "O_APPEND", 02000 }, { "O_NONBLOCK", 04000 },
            { "O_SYNC", 04010000 }, { "O_DIRECTORY", 0200000 }, { "O_NOFOLLOW", 0400000 },
            { "O_CLOEXEC", 02000000 },
            { "SEEK_SET", 0 }, { "SEEK_CUR", 1 }, { "SEEK_END", 2 },
            { "F_OK", 0 }, { "X_OK", 1 }, { "W_OK", 2 }, { "R_OK", 4 },
            { "STDIN_FILENO", 0 }, { "STDOUT_FILENO", 1 }, { "STDERR_FILENO", 2 },
            { "S_IFMT", 0170000 }, { "S_IFSOCK", 0140000 }, { "S_IFLNK", 0120000 },
            { "S_IFREG", 0100000 }, { "S_IFBLK", 0060000 }, { "S_IFDIR", 0040000 },
            { "S_IFCHR", 0020000 }, { "S_IFIFO", 0010000 },
            { "S_ISUID", 04000 }, { "S_ISGID", 02000 }, { "S_ISVTX", 01000 },
            { "S_IRWXU", 0700 }, { "S_IRUSR", 0400 }, { "S_IWUSR", 0200 }, { "S_IXUSR", 0100 },
            { "S_IRWXG", 0070 }, { "S_IRGRP", 0040 }, { "S_IWGRP", 0020 }, { "S_IXGRP", 0010 },
            { "S_IRWXO", 0007 }, { "S_IROTH", 0004 }, { "S_IWOTH", 0002 }, { "S_IXOTH", 0001 },
            { "EPERM", 1 }, { "ENOENT", 2 }, { "ESRCH", 3 }, { "EINTR", 4 },
            { "EIO", 5 }, { "ENXIO", 6 }, { "E2BIG", 7 }, { "ENOEXEC", 8 },
            { "EBADF", 9 }, { "ECHILD", 10 }, { "EAGAIN", 11 }, { "EWOULDBLOCK", 11 },
            { "ENOMEM", 12 }, { "EACCES", 13 }, { "EFAULT", 14 }, { "EBUSY", 16 },
            { "EEXIST", 17 }, { "EXDEV", 18 }, { "ENODEV", 19 }, { "ENOTDIR", 20 },
            { "EISDIR", 21 }, { "EINVAL", 22 }, { "ENFILE", 23 }, { "EMFILE", 24 },
            { "ENOTTY", 25 }, { "EFBIG", 27 }, { "ENOSPC", 28 }, { "ESPIPE", 29 },
            { "EROFS", 30 }, { "EMLINK", 31 }, { "EPIPE", 32 }, { "ERANGE", 34 },
            { "ENAMETOOLONG", 36 }, { "ENOSYS", 38 }, { "ENOTEMPTY", 39 }, { "ELOOP", 40 },
            { "ECONNRESET", 104 }, { "ETIMEDOUT", 110 }, { "ECONNREFUSED", 111 },
            { "AF_UNSPEC", 0 }, { "AF_UNIX", 1 }, { "AF_INET", 2 }, { "AF_INET6", 10 },
            { "SOCK_STREAM", 1 }, { "SOCK_DGRAM", 2 }, { "SOCK_RAW", 3 },
            { "SOL_SOCKET", 1 }, { "SO_REUSEADDR", 2 }, { "SO_ERROR", 4 },
            { "SO_KEEPALIVE", 9 }, { "SO_RCVTIMEO", 20 }, { "SO_SNDTIMEO", 21 },
            { "IPPROTO_TCP", 6 }, { "IPPROTO_UDP", 17 }, { "TCP_NODELAY", 1 },
            { "PROT_NONE", 0 }, { "PROT_READ", 1 }, { "PROT_WRITE", 2 }, { "PROT_EXEC", 4 },
            { "MAP_SHARED", 1 }, { "MAP_PRIVATE", 2 }, { "MAP_FIXED", 0x10 }, { "MAP_ANONYMOUS", 0x20 },
            { "POLLIN", 1 }, { "POLLOUT", 4 }, { "POLLERR", 8 }, { "POLLHUP", 16 }, { "POLLNVAL", 32 }
        };
        for (size_t i = 0; i < sizeof(k_os_consts) / sizeof(k_os_consts[0]); i++) {
            if (strcmp(field_name, k_os_consts[i].name) == 0) {
                *out = art_val_int(k_os_consts[i].val);
                return 1;
            }
        }
    } else if (strcmp(class_desc, "Ljava/util/regex/Pattern;") == 0) {
        if (strcmp(field_name, "UNIX_LINES") == 0) { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "CASE_INSENSITIVE") == 0) { *out = art_val_int(2); return 1; }
        if (strcmp(field_name, "COMMENTS") == 0) { *out = art_val_int(4); return 1; }
        if (strcmp(field_name, "MULTILINE") == 0) { *out = art_val_int(8); return 1; }
        if (strcmp(field_name, "LITERAL") == 0) { *out = art_val_int(16); return 1; }
        if (strcmp(field_name, "DOTALL") == 0) { *out = art_val_int(32); return 1; }
        if (strcmp(field_name, "UNICODE_CASE") == 0) { *out = art_val_int(64); return 1; }
        if (strcmp(field_name, "CANON_EQ") == 0) { *out = art_val_int(128); return 1; }
        if (strcmp(field_name, "UNICODE_CHARACTER_CLASS") == 0) { *out = art_val_int(256); return 1; }
    } else if (strcmp(class_desc, "Ljava/util/Calendar;") == 0 ||
               strcmp(class_desc, "Ljava/util/GregorianCalendar;") == 0) {
        if (strcmp(field_name, "YEAR") == 0) { *out = art_val_int(1); return 1; }
        if (strcmp(field_name, "MONTH") == 0) { *out = art_val_int(2); return 1; }
        if (strcmp(field_name, "WEEK_OF_YEAR") == 0) { *out = art_val_int(3); return 1; }
        if (strcmp(field_name, "WEEK_OF_MONTH") == 0) { *out = art_val_int(4); return 1; }
        if (strcmp(field_name, "DATE") == 0 || strcmp(field_name, "DAY_OF_MONTH") == 0) { *out = art_val_int(5); return 1; }
        if (strcmp(field_name, "DAY_OF_YEAR") == 0) { *out = art_val_int(6); return 1; }
        if (strcmp(field_name, "DAY_OF_WEEK") == 0) { *out = art_val_int(7); return 1; }
        if (strcmp(field_name, "AM_PM") == 0) { *out = art_val_int(9); return 1; }
        if (strcmp(field_name, "HOUR") == 0) { *out = art_val_int(10); return 1; }
        if (strcmp(field_name, "HOUR_OF_DAY") == 0) { *out = art_val_int(11); return 1; }
        if (strcmp(field_name, "MINUTE") == 0) { *out = art_val_int(12); return 1; }
        if (strcmp(field_name, "SECOND") == 0) { *out = art_val_int(13); return 1; }
        if (strcmp(field_name, "MILLISECOND") == 0) { *out = art_val_int(14); return 1; }
        if (strcmp(field_name, "ZONE_OFFSET") == 0) { *out = art_val_int(15); return 1; }
        if (strcmp(field_name, "DST_OFFSET") == 0) { *out = art_val_int(16); return 1; }
    } else if (strcmp(class_desc, "Ljava/net/Proxy$Type;") == 0 ||
               strcmp(class_desc, "Ljava/net/Proxy;") == 0) {
        if ((strcmp(class_desc, "Ljava/net/Proxy$Type;") == 0 &&
             (strcmp(field_name, "DIRECT") == 0 || strcmp(field_name, "HTTP") == 0 ||
              strcmp(field_name, "SOCKS") == 0)) ||
            (strcmp(class_desc, "Ljava/net/Proxy;") == 0 && strcmp(field_name, "NO_PROXY") == 0)) {
            static const char *const k_pt[3] = { "DIRECT", "HTTP", "SOCKS" };
            art_object_t *direct_obj = NULL;
            art_object_t *wanted = NULL;
            for (int i = 0; i < 3; i++) {
                art_object_t *pt = art_vm_new_object(vm, "Ljava/net/Proxy$Type;");
                if (pt) {
                    art_obj_set_field(pt, "__enumName", art_val_obj(art_vm_new_string(vm, k_pt[i])));
                    art_obj_set_field(pt, "__enumOrdinal", art_val_int(i));
                    art_vm_set_static_field(vm, "Ljava/net/Proxy$Type;", k_pt[i], art_val_obj(pt));
                    if (i == 0) direct_obj = pt;
                    if (strcmp(class_desc, "Ljava/net/Proxy$Type;") == 0 &&
                        strcmp(field_name, k_pt[i]) == 0) wanted = pt;
                }
            }
            art_object_t *pr = art_vm_new_object(vm, "Ljava/net/Proxy;");
            if (pr) {
                art_obj_set_field(pr, "__type", art_val_obj(direct_obj));
                art_obj_set_field(pr, "__addr", art_val_obj(NULL));
                art_vm_set_static_field(vm, "Ljava/net/Proxy;", "NO_PROXY", art_val_obj(pr));
                if (strcmp(class_desc, "Ljava/net/Proxy;") == 0) wanted = pr;
            }
            art_vm_set_static_field(vm, "Ljava/net/Proxy;", "__seeded", art_val_int(1));
            *out = art_val_obj(wanted);
            return 1;
        }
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
    } else if (strcmp(class_desc, "Lsun/misc/Unsafe;") == 0 &&
               (strcmp(field_name, "theUnsafe") == 0 || strcmp(field_name, "THE_ONE") == 0)) {
        art_value_t sv = art_val_obj(NULL);
        if (art_vm_get_static_field(vm, "Lsun/misc/Unsafe;", "__singleton", &sv) != 0 || !sv.v.l) {
            art_object_t *u = art_vm_new_object(vm, "Lsun/misc/Unsafe;");
            sv = art_val_obj(u);
            art_vm_set_static_field(vm, "Lsun/misc/Unsafe;", "__singleton", sv);
        }
        *out = sv;
        return 1;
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

static art_object_t *make_default_layout_params(art_vm_t *vm, const art_object_t *parent) {
    const char *lp_cls = "Landroid/view/ViewGroup$MarginLayoutParams;";
    if (parent) {
        if (art_obj_is_instance_of(vm, parent, "Landroid/widget/FrameLayout;")) {
            lp_cls = "Landroid/widget/FrameLayout$LayoutParams;";
        } else if (art_obj_is_instance_of(vm, parent, "Landroid/widget/LinearLayout;")) {
            lp_cls = "Landroid/widget/LinearLayout$LayoutParams;";
        } else if (art_obj_is_instance_of(vm, parent, "Landroid/widget/RelativeLayout;")) {
            lp_cls = "Landroid/widget/RelativeLayout$LayoutParams;";
        }
    }
    art_object_t *lp = art_vm_new_object(vm, lp_cls);
    if (lp) {
        art_obj_set_field(lp, "width", art_val_int(-2));
        art_obj_set_field(lp, "height", art_val_int(-2));
    }
    return lp;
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

static __attribute__((noinline)) int load_native_lib_with_fallback(art_vm_t *vm, const char *name_or_path) {
    if (!vm || !name_or_path || !*name_or_path) return -1;
    if (art_vm_load_native_library(vm, name_or_path) == 0) return 0;
    if (!vm->native_lib_dir[0]) return -1;
    char alt[768];
    const char *slash = strrchr(name_or_path, '/');
    if (slash && slash[1]) {
        const char *base = slash + 1;
        snprintf(alt, sizeof(alt), "%.511s/%.240s", vm->native_lib_dir, base);
        if (strcmp(alt, name_or_path) != 0 && art_vm_load_native_library(vm, alt) == 0) return 0;
        snprintf(alt, sizeof(alt), "%.511s/superpack_so/%.220s", vm->native_lib_dir, base);
        if (strcmp(alt, name_or_path) != 0 && art_vm_load_native_library(vm, alt) == 0) return 0;
    } else {
        snprintf(alt, sizeof(alt), "%.511s/superpack_so/lib%.200s.so", vm->native_lib_dir, name_or_path);
        if (art_vm_load_native_library(vm, alt) == 0) return 0;
        snprintf(alt, sizeof(alt), "%.511s/%.240s", vm->native_lib_dir, name_or_path);
        if (art_vm_load_native_library(vm, alt) == 0) return 0;
    }
    return -1;
}

static void sync_view_layout_params_to_native(art_vm_t *vm, art_object_t *view, art_object_t *lp) {
    if (!vm || !view || !lp || !view->native_peer || !vm->has_bridge) return;
    if (vm->bridge.view_set_weight) {
        art_value_t wv = art_val_float(0.0f);
        if (art_obj_get_field(lp, "weight", &wv) == 0 && wv.v.f > 0.0f) {
            vm->bridge.view_set_weight(vm->bridge.user_data, view->native_peer, wv.v.f);
        } else {
            art_value_t hv = art_val_int(0), pv = art_val_obj(NULL);
            if (art_obj_get_field(lp, "height", &hv) == 0 && hv.v.i == -1 &&
                art_obj_get_field(view, "__parent", &pv) == 0 &&
                pv.kind == ART_VAL_OBJECT && pv.v.l &&
                art_obj_is_instance_of(vm, pv.v.l, "Landroid/widget/LinearLayout;")) {
                art_value_t ori = art_val_int(1);
                (void)art_obj_get_field(pv.v.l, "__orientation", &ori);
                if (ori.v.i != 0) {
                    vm->bridge.view_set_weight(vm->bridge.user_data, view->native_peer, 1.0f);
                }
            }
        }
    }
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
    if (strcmp(class_desc, "Landroid/view/ViewGroup;") == 0) return "FrameLayout";
    if (strcmp(class_desc, "Landroid/view/View;") == 0) return "View";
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
        strcmp(class_desc, "Landroid/app/Service;") == 0 ||
        strcmp(class_desc, "Landroid/content/Context;") == 0 ||
        strcmp(class_desc, "Landroid/content/ContextWrapper;") == 0 ||
        strcmp(class_desc, "Landroid/view/ContextThemeWrapper;") == 0 ||
        strcmp(class_desc, "Landroidx/appcompat/app/AppCompatActivity;") == 0 ||
        strcmp(class_desc, "Landroid/support/v7/app/AppCompatActivity;") == 0 ||
        strcmp(class_desc, "Landroidx/fragment/app/FragmentActivity;") == 0 ||
        strcmp(class_desc, "Landroid/support/v4/app/FragmentActivity;") == 0 ||
        strcmp(class_desc, "Landroidx/activity/ComponentActivity;") == 0 ||
        strcmp(class_desc, "Landroidx/core/app/ComponentActivity;") == 0) return 1;
    if (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/content/Context;")) return 1;
    return 0;
}

static art_object_t *make_default_locale(art_vm_t *vm) {
    art_object_t *loc = NULL;
    if (art_vm_find_boot_class_def(vm, "Ljava/util/Locale;") != NULL) {
        art_value_t lv = art_val_obj(NULL);
        if (art_vm_call_static(vm, "Ljava/util/Locale;", "getDefault",
                               "()Ljava/util/Locale;", NULL, 0, &lv) == 0 && lv.v.l) {
            loc = lv.v.l;
        }
        art_vm_clear_exception(vm);
    }
    if (!loc) {
        loc = art_vm_new_object(vm, "Ljava/util/Locale;");
        if (loc) {
            art_obj_set_field(loc, "language", art_val_obj(art_vm_new_string(vm, "en")));
            art_obj_set_field(loc, "country", art_val_obj(art_vm_new_string(vm, "US")));
        }
    }
    return loc;
}

static art_object_t *make_default_locale_list(art_vm_t *vm, art_object_t **out_locale) {
    art_object_t *loc = make_default_locale(vm);
    if (out_locale) *out_locale = loc;
    art_object_t *ll = art_vm_new_object(vm, "Landroid/os/LocaleList;");
    if (ll) {
        art_obj_set_field(ll, "__locale", art_val_obj(loc));
        art_obj_set_field(ll, "__empty", art_val_int(0));
    }
    return ll;
}

static __attribute__((noinline)) art_object_t *make_application_info(art_vm_t *vm) {
    art_object_t *ai = art_vm_new_object(vm, "Landroid/content/pm/ApplicationInfo;");
    if (!ai) return NULL;
    const char *pkg = vm->compat.package_name[0] ? vm->compat.package_name : "com.bb10.android7";
    const char *dir = (vm->has_bridge && vm->bridge.context_get_files_dir)
                      ? vm->bridge.context_get_files_dir(vm->bridge.user_data) : "data/files";
    const char *nlib = vm->native_lib_dir[0] ? vm->native_lib_dir : "data/native_cache";
    const char *apk_path = (vm->owned_apk && apk_get_path(vm->owned_apk))
                           ? apk_get_path(vm->owned_apk) : "app.apk";
    int32_t target_sdk = vm->compat.target_sdk_version ? vm->compat.target_sdk_version : 25;
    art_obj_set_field(ai, "packageName", art_val_obj(art_vm_new_string(vm, pkg)));
    art_obj_set_field(ai, "dataDir", art_val_obj(art_vm_new_string(vm, dir ? dir : "data/files")));
    art_obj_set_field(ai, "nativeLibraryDir", art_val_obj(art_vm_new_string(vm, nlib)));
    art_obj_set_field(ai, "sourceDir", art_val_obj(art_vm_new_string(vm, apk_path)));
    art_obj_set_field(ai, "publicSourceDir", art_val_obj(art_vm_new_string(vm, apk_path)));
    art_obj_set_field(ai, "flags", art_val_int(0));
    art_obj_set_field(ai, "targetSdkVersion", art_val_int(target_sdk));
    art_object_t *meta = art_vm_new_object(vm, "Landroid/os/Bundle;");
    if (meta) {
        obj_map_put(meta, "com.google.android.gms.version", art_val_int(12451000));
        art_obj_set_field(ai, "metaData", art_val_obj(meta));
    }
    return ai;
}

/* --- RFC-8259 org.json.JSONObject / org.json.JSONArray Parser & Serializer --- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} json_sb_t;

static void json_sb_append_n(json_sb_t *sb, const char *s, size_t n) {
    if (!sb || !s || n == 0) return;
    if (sb->len + n + 1 > sb->cap) {
        size_t ncap = sb->cap ? sb->cap * 2 : 256;
        while (ncap < sb->len + n + 1) ncap *= 2;
        char *nd = (char *)realloc(sb->data, ncap);
        if (!nd) return;
        sb->data = nd;
        sb->cap = ncap;
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void json_sb_append_ch(json_sb_t *sb, char c) {
    json_sb_append_n(sb, &c, 1);
}

static void json_sb_append_cstr(json_sb_t *sb, const char *s) {
    if (s) json_sb_append_n(sb, s, strlen(s));
}

static void json_sb_append_escaped_str(json_sb_t *sb, const char *s) {
    json_sb_append_ch(sb, '"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            if (c == '"') json_sb_append_n(sb, "\\\"", 2);
            else if (c == '\\') json_sb_append_n(sb, "\\\\", 2);
            else if (c == '\b') json_sb_append_n(sb, "\\b", 2);
            else if (c == '\f') json_sb_append_n(sb, "\\f", 2);
            else if (c == '\n') json_sb_append_n(sb, "\\n", 2);
            else if (c == '\r') json_sb_append_n(sb, "\\r", 2);
            else if (c == '\t') json_sb_append_n(sb, "\\t", 2);
            else if (c < 0x20) {
                char u[8];
                snprintf(u, sizeof(u), "\\u%04x", (unsigned int)c);
                json_sb_append_n(sb, u, 6);
            } else {
                json_sb_append_ch(sb, (char)c);
            }
        }
    }
    json_sb_append_ch(sb, '"');
}

static art_value_t json_box_val(art_vm_t *vm, art_value_t v, char type_ch) {
    if (type_ch == 'Z') {
        art_object_t *b = art_vm_new_object(vm, "Ljava/lang/Boolean;");
        if (b) art_obj_set_field(b, "value", art_val_int(v.v.i ? 1 : 0));
        return art_val_obj(b);
    }
    if (type_ch == 'I' || (type_ch == 0 && v.kind == ART_VAL_INT)) {
        art_object_t *o = art_vm_new_object(vm, "Ljava/lang/Integer;");
        if (o) art_obj_set_field(o, "value", art_val_int(v.v.i));
        return art_val_obj(o);
    }
    if (type_ch == 'J' || (type_ch == 0 && v.kind == ART_VAL_LONG)) {
        art_object_t *o = art_vm_new_object(vm, "Ljava/lang/Long;");
        if (o) art_obj_set_field(o, "value", art_val_long(v.v.j));
        return art_val_obj(o);
    }
    if (type_ch == 'D' || (type_ch == 0 && (v.kind == ART_VAL_DOUBLE || v.kind == ART_VAL_FLOAT))) {
        art_object_t *o = art_vm_new_object(vm, "Ljava/lang/Double;");
        double dv = (v.kind == ART_VAL_FLOAT) ? (double)v.v.f : v.v.d;
        if (o) art_obj_set_field(o, "value", art_val_double(dv));
        return art_val_obj(o);
    }
    return v;
}

static void json_skip_ws(const char **pp) {
    const char *p = *pp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    *pp = p;
}

static int json_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static __attribute__((noinline)) char *json_parse_cstr(const char **pp) {
    const char *p = *pp;
    if (*p != '"') return NULL;
    p++;
    json_sb_t sb = { NULL, 0, 0 };
    json_sb_append_n(&sb, "", 0);
    if (!sb.data) {
        sb.data = (char *)calloc(1, 32);
        if (!sb.data) return NULL;
        sb.cap = 32;
    }
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            if (!*p) { free(sb.data); return NULL; }
            switch (*p) {
                case '"':  json_sb_append_ch(&sb, '"'); break;
                case '\\': json_sb_append_ch(&sb, '\\'); break;
                case '/':  json_sb_append_ch(&sb, '/'); break;
                case 'b':  json_sb_append_ch(&sb, '\b'); break;
                case 'f':  json_sb_append_ch(&sb, '\f'); break;
                case 'n':  json_sb_append_ch(&sb, '\n'); break;
                case 'r':  json_sb_append_ch(&sb, '\r'); break;
                case 't':  json_sb_append_ch(&sb, '\t'); break;
                case 'u': {
                    int h0 = p[1] ? json_hex_digit(p[1]) : -1;
                    int h1 = (h0 >= 0 && p[2]) ? json_hex_digit(p[2]) : -1;
                    int h2 = (h1 >= 0 && p[3]) ? json_hex_digit(p[3]) : -1;
                    int h3 = (h2 >= 0 && p[4]) ? json_hex_digit(p[4]) : -1;
                    if (h3 < 0) { free(sb.data); return NULL; }
                    unsigned int cp = (unsigned int)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                    p += 4;
                    if (cp < 0x80) {
                        json_sb_append_ch(&sb, (char)cp);
                    } else if (cp < 0x800) {
                        char u8[2] = { (char)(0xC0 | (cp >> 6)), (char)(0x80 | (cp & 0x3F)) };
                        json_sb_append_n(&sb, u8, 2);
                    } else {
                        char u8[3] = {
                            (char)(0xE0 | (cp >> 12)),
                            (char)(0x80 | ((cp >> 6) & 0x3F)),
                            (char)(0x80 | (cp & 0x3F))
                        };
                        json_sb_append_n(&sb, u8, 3);
                    }
                    break;
                }
                default:
                    json_sb_append_ch(&sb, *p);
                    break;
            }
            p++;
        } else {
            json_sb_append_ch(&sb, *p++);
        }
    }
    if (*p != '"') {
        free(sb.data);
        return NULL;
    }
    *pp = p + 1;
    return sb.data;
}

static int json_parse_value(art_vm_t *vm, const char **pp, art_value_t *out, int depth);

static __attribute__((noinline)) int json_parse_object_into(art_vm_t *vm, art_object_t *obj,
                                                            const char **pp, int depth) {
    if (!obj || depth > 32) return -1;
    json_skip_ws(pp);
    if (**pp != '{') return -1;
    (*pp)++;
    json_skip_ws(pp);
    if (**pp == '}') {
        (*pp)++;
        return 0;
    }
    for (;;) {
        json_skip_ws(pp);
        char *key = json_parse_cstr(pp);
        if (!key) return -1;
        json_skip_ws(pp);
        if (**pp != ':') {
            free(key);
            return -1;
        }
        (*pp)++;
        art_value_t val = art_val_obj(NULL);
        if (json_parse_value(vm, pp, &val, depth + 1) != 0) {
            free(key);
            return -1;
        }
        obj_map_put(obj, key, val);
        free(key);
        json_skip_ws(pp);
        if (**pp == ',') {
            (*pp)++;
            continue;
        }
        if (**pp == '}') {
            (*pp)++;
            return 0;
        }
        return -1;
    }
}

static __attribute__((noinline)) int json_parse_array_into(art_vm_t *vm, art_object_t *arr,
                                                           const char **pp, int depth) {
    if (!arr || depth > 32) return -1;
    json_skip_ws(pp);
    if (**pp != '[') return -1;
    (*pp)++;
    json_skip_ws(pp);
    if (**pp == ']') {
        (*pp)++;
        return 0;
    }
    for (;;) {
        art_value_t val = art_val_obj(NULL);
        if (json_parse_value(vm, pp, &val, depth + 1) != 0) return -1;
        obj_list_add(arr, val);
        json_skip_ws(pp);
        if (**pp == ',') {
            (*pp)++;
            continue;
        }
        if (**pp == ']') {
            (*pp)++;
            return 0;
        }
        return -1;
    }
}

static __attribute__((noinline)) int json_parse_value(art_vm_t *vm, const char **pp,
                                                      art_value_t *out, int depth) {
    if (depth > 32) return -1;
    json_skip_ws(pp);
    const char *p = *pp;
    if (!*p) return -1;
    if (*p == '"') {
        char *s = json_parse_cstr(pp);
        if (!s) return -1;
        *out = art_val_obj(art_vm_new_string(vm, s));
        free(s);
        return 0;
    }
    if (*p == '{') {
        art_object_t *o = art_vm_new_object(vm, "Lorg/json/JSONObject;");
        if (!o || json_parse_object_into(vm, o, pp, depth + 1) != 0) return -1;
        *out = art_val_obj(o);
        return 0;
    }
    if (*p == '[') {
        art_object_t *a = art_vm_new_object(vm, "Lorg/json/JSONArray;");
        if (!a || json_parse_array_into(vm, a, pp, depth + 1) != 0) return -1;
        *out = art_val_obj(a);
        return 0;
    }
    if (strncmp(p, "true", 4) == 0 && !isalnum((unsigned char)p[4]) && p[4] != '_') {
        *pp = p + 4;
        *out = json_box_val(vm, art_val_int(1), 'Z');
        return 0;
    }
    if (strncmp(p, "false", 5) == 0 && !isalnum((unsigned char)p[5]) && p[5] != '_') {
        *pp = p + 5;
        *out = json_box_val(vm, art_val_int(0), 'Z');
        return 0;
    }
    if (strncmp(p, "null", 4) == 0 && !isalnum((unsigned char)p[4]) && p[4] != '_') {
        *pp = p + 4;
        *out = art_val_obj(NULL);
        return 0;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        const char *q = p;
        if (*q == '-') q++;
        if (!(*q >= '0' && *q <= '9')) return -1;
        while (*q >= '0' && *q <= '9') q++;
        int is_float = 0;
        if (*q == '.') {
            is_float = 1;
            q++;
            if (!(*q >= '0' && *q <= '9')) return -1;
            while (*q >= '0' && *q <= '9') q++;
        }
        if (*q == 'e' || *q == 'E') {
            is_float = 1;
            q++;
            if (*q == '+' || *q == '-') q++;
            if (!(*q >= '0' && *q <= '9')) return -1;
            while (*q >= '0' && *q <= '9') q++;
        }
        char *end = NULL;
        if (is_float) {
            double dv = strtod(p, &end);
            if (end != q) return -1;
            *out = json_box_val(vm, art_val_double(dv), 'D');
        } else {
            long long lv = strtoll(p, &end, 10);
            if (end != q) return -1;
            if (lv >= -2147483648LL && lv <= 2147483647LL) {
                *out = json_box_val(vm, art_val_int((int32_t)lv), 'I');
            } else {
                *out = json_box_val(vm, art_val_long((int64_t)lv), 'J');
            }
        }
        *pp = q;
        return 0;
    }
    return -1;
}

static void json_serialize_val(json_sb_t *sb, const art_value_t *v, int depth);

static __attribute__((noinline)) void json_serialize_object(json_sb_t *sb,
                                                            const art_object_t *obj, int depth) {
    json_sb_append_ch(sb, '{');
    if (obj && depth <= 32) {
        int first = 1;
        for (size_t i = 0; i < obj->map_count; i++) {
            if (!obj->map_keys || !obj->map_keys[i]) continue;
            if (!first) json_sb_append_ch(sb, ',');
            first = 0;
            json_sb_append_escaped_str(sb, obj->map_keys[i]);
            json_sb_append_ch(sb, ':');
            json_serialize_val(sb, &obj->map_vals[i], depth + 1);
        }
    }
    json_sb_append_ch(sb, '}');
}

static __attribute__((noinline)) void json_serialize_array(json_sb_t *sb,
                                                           const art_object_t *arr, int depth) {
    json_sb_append_ch(sb, '[');
    if (arr && depth <= 32) {
        for (size_t i = 0; i < arr->map_count; i++) {
            if (i > 0) json_sb_append_ch(sb, ',');
            json_serialize_val(sb, &arr->map_vals[i], depth + 1);
        }
    }
    json_sb_append_ch(sb, ']');
}

static __attribute__((noinline)) void json_serialize_val(json_sb_t *sb,
                                                         const art_value_t *v, int depth) {
    char num[64];
    if (!v || depth > 32) {
        json_sb_append_n(sb, "null", 4);
        return;
    }
    if (v->kind == ART_VAL_INT) {
        snprintf(num, sizeof(num), "%d", v->v.i);
        json_sb_append_cstr(sb, num);
        return;
    }
    if (v->kind == ART_VAL_LONG) {
        snprintf(num, sizeof(num), "%lld", (long long)v->v.j);
        json_sb_append_cstr(sb, num);
        return;
    }
    if (v->kind == ART_VAL_FLOAT) {
        snprintf(num, sizeof(num), "%g", (double)v->v.f);
        json_sb_append_cstr(sb, num);
        return;
    }
    if (v->kind == ART_VAL_DOUBLE) {
        snprintf(num, sizeof(num), "%.17g", v->v.d);
        json_sb_append_cstr(sb, num);
        return;
    }
    if (v->kind != ART_VAL_OBJECT || !v->v.l) {
        json_sb_append_n(sb, "null", 4);
        return;
    }
    art_object_t *o = v->v.l;
    if (o->kind == ART_OBJ_STRING) {
        json_sb_append_escaped_str(sb, o->str_buf ? o->str_buf : "");
        return;
    }
    if (strcmp(o->class_desc, "Lorg/json/JSONObject;") == 0) {
        json_serialize_object(sb, o, depth + 1);
        return;
    }
    if (strcmp(o->class_desc, "Lorg/json/JSONArray;") == 0) {
        json_serialize_array(sb, o, depth + 1);
        return;
    }
    if (strcmp(o->class_desc, "Ljava/lang/Boolean;") == 0) {
        art_value_t fv = art_val_int(0);
        art_obj_get_field(o, "value", &fv);
        json_sb_append_cstr(sb, fv.v.i ? "true" : "false");
        return;
    }
    if (strcmp(o->class_desc, "Ljava/lang/Integer;") == 0 ||
        strcmp(o->class_desc, "Ljava/lang/Short;") == 0 ||
        strcmp(o->class_desc, "Ljava/lang/Byte;") == 0) {
        art_value_t fv = art_val_int(0);
        art_obj_get_field(o, "value", &fv);
        snprintf(num, sizeof(num), "%d", fv.v.i);
        json_sb_append_cstr(sb, num);
        return;
    }
    if (strcmp(o->class_desc, "Ljava/lang/Long;") == 0) {
        art_value_t fv = art_val_long(0);
        art_obj_get_field(o, "value", &fv);
        snprintf(num, sizeof(num), "%lld", (long long)fv.v.j);
        json_sb_append_cstr(sb, num);
        return;
    }
    if (strcmp(o->class_desc, "Ljava/lang/Double;") == 0 ||
        strcmp(o->class_desc, "Ljava/lang/Float;") == 0) {
        art_value_t fv = art_val_double(0.0);
        art_obj_get_field(o, "value", &fv);
        double dv = (fv.kind == ART_VAL_FLOAT) ? (double)fv.v.f : fv.v.d;
        snprintf(num, sizeof(num), "%.17g", dv);
        json_sb_append_cstr(sb, num);
        return;
    }
    if (o->str_buf) {
        json_sb_append_escaped_str(sb, o->str_buf);
    } else {
        json_sb_append_escaped_str(sb, o->class_desc);
    }
}

static int json_val_to_bool(const art_value_t *v, int def) {
    if (!v) return def;
    if (v->kind == ART_VAL_INT) return v->v.i ? 1 : 0;
    if (v->kind == ART_VAL_LONG) return v->v.j ? 1 : 0;
    if (v->kind == ART_VAL_OBJECT && v->v.l) {
        if (strcmp(v->v.l->class_desc, "Ljava/lang/Boolean;") == 0) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(v->v.l, "value", &fv);
            return fv.v.i ? 1 : 0;
        }
        if (v->v.l->kind == ART_OBJ_STRING && v->v.l->str_buf) {
            if (strcmp(v->v.l->str_buf, "true") == 0 || strcmp(v->v.l->str_buf, "TRUE") == 0) return 1;
            if (strcmp(v->v.l->str_buf, "false") == 0 || strcmp(v->v.l->str_buf, "FALSE") == 0) return 0;
        }
    }
    return def;
}

static art_object_t *json_val_to_string_obj(art_vm_t *vm, const art_value_t *v) {
    if (!v) return art_vm_new_string(vm, "");
    if (v->kind == ART_VAL_OBJECT && v->v.l) {
        if (v->v.l->kind == ART_OBJ_STRING) return v->v.l;
        if (strcmp(v->v.l->class_desc, "Lorg/json/JSONObject;") == 0 ||
            strcmp(v->v.l->class_desc, "Lorg/json/JSONArray;") == 0) {
            json_sb_t sb = { NULL, 0, 0 };
            json_serialize_val(&sb, v, 0);
            art_object_t *s = art_vm_new_string(vm, sb.data ? sb.data : "");
            free(sb.data);
            return s;
        }
        if (strcmp(v->v.l->class_desc, "Ljava/lang/Boolean;") == 0) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(v->v.l, "value", &fv);
            return art_vm_new_string(vm, fv.v.i ? "true" : "false");
        }
    }
    char buf[64];
    const char *cs = val_to_cstr(vm, v, buf, sizeof(buf));
    return art_vm_new_string(vm, cs ? cs : "");
}

static char json_put_param_type(const char *method_sig, int param_idx) {
    if (!method_sig || method_sig[0] != '(') return 0;
    const char *p = method_sig + 1;
    int cur = 0;
    while (*p && *p != ')') {
        if (cur == param_idx) return *p;
        if (*p == 'L') {
            while (*p && *p != ';') p++;
            if (*p == ';') p++;
        } else if (*p == '[') {
            while (*p == '[') p++;
            if (*p == 'L') { while (*p && *p != ';') p++; if (*p == ';') p++; }
            else if (*p) p++;
        } else {
            p++;
        }
        cur++;
    }
    return 0;
}

static __attribute__((noinline)) int libcore_invoke_json(art_vm_t *vm,
                                                         const char *class_desc,
                                                         const char *method_name,
                                                         const char *method_sig,
                                                         art_object_t *this_obj,
                                                         const art_value_t *args,
                                                         int arg_count,
                                                         art_value_t *out_ret) {
    if (strcmp(class_desc, "Lorg/json/JSONObject;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT) {
                if (!args[0].v.l) {
                    if (method_sig && strncmp(method_sig, "(Ljava/lang/String;)", 20) == 0) {
                        art_vm_throw(vm, "Lorg/json/JSONException;", "Null JSONObject string");
                    }
                    return 1;
                }
                if (args[0].v.l->kind == ART_OBJ_STRING) {
                    const char *p = args[0].v.l->str_buf ? args[0].v.l->str_buf : "";
                    if (json_parse_object_into(vm, this_obj, &p, 0) != 0) {
                        art_vm_throw(vm, "Lorg/json/JSONException;", "Invalid JSONObject string");
                        return 1;
                    }
                    json_skip_ws(&p);
                    if (*p != '\0') {
                        art_vm_throw(vm, "Lorg/json/JSONException;", "Trailing data in JSONObject");
                        return 1;
                    }
                } else if (args[0].v.l->map_keys && args[0].v.l->map_count > 0) {
                    for (size_t i = 0; i < args[0].v.l->map_count; i++) {
                        if (args[0].v.l->map_keys[i]) {
                            obj_map_put(this_obj, args[0].v.l->map_keys[i], args[0].v.l->map_vals[i]);
                        }
                    }
                }
            }
            return 1;
        }
        if ((strcmp(method_name, "put") == 0 || strcmp(method_name, "putOpt") == 0) &&
            this_obj && arg_count >= 2) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            if (k) {
                char pt = json_put_param_type(method_sig, 1);
                if (pt == 'L' && args[1].kind == ART_VAL_OBJECT && !args[1].v.l) {
                    /* Android JSONObject.put(name, null) removes existing mapping */
                    if (strcmp(method_name, "put") == 0) {
                        for (size_t i = 0; i < this_obj->map_count; i++) {
                            if (this_obj->map_keys && this_obj->map_keys[i] &&
                                strcmp(this_obj->map_keys[i], k) == 0) {
                                free(this_obj->map_keys[i]);
                                for (size_t j = i + 1; j < this_obj->map_count; j++) {
                                    this_obj->map_keys[j - 1] = this_obj->map_keys[j];
                                    if (this_obj->map_key_objs) this_obj->map_key_objs[j - 1] = this_obj->map_key_objs[j];
                                    this_obj->map_vals[j - 1] = this_obj->map_vals[j];
                                }
                                this_obj->map_count--;
                                break;
                            }
                        }
                    }
                } else {
                    obj_map_put(this_obj, k, json_box_val(vm, args[1], pt));
                }
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "remove") == 0 && this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t prev = art_val_obj(NULL);
            if (k) {
                for (size_t i = 0; i < this_obj->map_count; i++) {
                    if (this_obj->map_keys && this_obj->map_keys[i] &&
                        strcmp(this_obj->map_keys[i], k) == 0) {
                        prev = this_obj->map_vals[i];
                        free(this_obj->map_keys[i]);
                        for (size_t j = i + 1; j < this_obj->map_count; j++) {
                            this_obj->map_keys[j - 1] = this_obj->map_keys[j];
                            if (this_obj->map_key_objs) this_obj->map_key_objs[j - 1] = this_obj->map_key_objs[j];
                            this_obj->map_vals[j - 1] = this_obj->map_vals[j];
                        }
                        this_obj->map_count--;
                        break;
                    }
                }
            }
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if ((strcmp(method_name, "get") == 0 || strcmp(method_name, "opt") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = art_val_obj(NULL);
            int found = (k && obj_map_get(this_obj, k, &v) == 0);
            if (!found && strcmp(method_name, "get") == 0) {
                art_vm_throw(vm, "Lorg/json/JSONException;", k ? k : "null");
                return 1;
            }
            if (out_ret) *out_ret = found ? json_box_val(vm, v, 0) : art_val_obj(NULL);
            return 1;
        }
        if ((strcmp(method_name, "getInt") == 0 || strcmp(method_name, "optInt") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_int(0);
            int found = (k && obj_map_get(this_obj, k, &v) == 0);
            if (!found && strcmp(method_name, "getInt") == 0) {
                art_vm_throw(vm, "Lorg/json/JSONException;", k ? k : "null");
                return 1;
            }
            if (out_ret) *out_ret = art_val_int((int32_t)val_to_long(&v));
            return 1;
        }
        if ((strcmp(method_name, "getLong") == 0 || strcmp(method_name, "optLong") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_long(0);
            int found = (k && obj_map_get(this_obj, k, &v) == 0);
            if (!found && strcmp(method_name, "getLong") == 0) {
                art_vm_throw(vm, "Lorg/json/JSONException;", k ? k : "null");
                return 1;
            }
            if (out_ret) *out_ret = art_val_long(val_to_long(&v));
            return 1;
        }
        if ((strcmp(method_name, "getDouble") == 0 || strcmp(method_name, "optDouble") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_double(0.0);
            int found = (k && obj_map_get(this_obj, k, &v) == 0);
            if (!found && strcmp(method_name, "getDouble") == 0) {
                art_vm_throw(vm, "Lorg/json/JSONException;", k ? k : "null");
                return 1;
            }
            if (out_ret) *out_ret = art_val_double(found ? val_to_double(&v)
                                                         : (arg_count >= 2 ? args[1].v.d : (double)NAN));
            return 1;
        }
        if ((strcmp(method_name, "getBoolean") == 0 || strcmp(method_name, "optBoolean") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            int def = (arg_count >= 2 && args[1].v.i) ? 1 : 0;
            art_value_t v = art_val_int(def);
            int found = (k && obj_map_get(this_obj, k, &v) == 0);
            if (!found && strcmp(method_name, "getBoolean") == 0) {
                art_vm_throw(vm, "Lorg/json/JSONException;", k ? k : "null");
                return 1;
            }
            if (out_ret) *out_ret = art_val_int(found ? json_val_to_bool(&v, def) : def);
            return 1;
        }
        if ((strcmp(method_name, "getString") == 0 || strcmp(method_name, "optString") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = art_val_obj(NULL);
            int found = (k && obj_map_get(this_obj, k, &v) == 0);
            if (!found) {
                if (strcmp(method_name, "getString") == 0) {
                    art_vm_throw(vm, "Lorg/json/JSONException;", k ? k : "null");
                    return 1;
                }
                if (out_ret) {
                    *out_ret = (arg_count >= 2) ? args[1] : art_val_obj(art_vm_new_string(vm, ""));
                }
                return 1;
            }
            if (out_ret) *out_ret = art_val_obj(json_val_to_string_obj(vm, &v));
            return 1;
        }
        if (strcmp(method_name, "has") == 0 && this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            if (out_ret) *out_ret = art_val_int((k && obj_map_get(this_obj, k, NULL) == 0) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isNull") == 0 && this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = art_val_obj(NULL);
            int is_null = (!k || obj_map_get(this_obj, k, &v) != 0 ||
                           (v.kind == ART_VAL_OBJECT && !v.v.l));
            if (out_ret) *out_ret = art_val_int(is_null ? 1 : 0);
            return 1;
        }
        if ((strcmp(method_name, "getJSONObject") == 0 || strcmp(method_name, "optJSONObject") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = art_val_obj(NULL);
            if (k && obj_map_get(this_obj, k, &v) == 0 && v.kind == ART_VAL_OBJECT && v.v.l &&
                strcmp(v.v.l->class_desc, "Lorg/json/JSONObject;") == 0) {
                if (out_ret) *out_ret = v;
            } else if (strcmp(method_name, "getJSONObject") == 0) {
                art_vm_throw(vm, "Lorg/json/JSONException;", k ? k : "null");
            } else {
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
            return 1;
        }
        if ((strcmp(method_name, "getJSONArray") == 0 || strcmp(method_name, "optJSONArray") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = art_val_obj(NULL);
            if (k && obj_map_get(this_obj, k, &v) == 0 && v.kind == ART_VAL_OBJECT && v.v.l &&
                strcmp(v.v.l->class_desc, "Lorg/json/JSONArray;") == 0) {
                if (out_ret) *out_ret = v;
            } else if (strcmp(method_name, "getJSONArray") == 0) {
                art_vm_throw(vm, "Lorg/json/JSONException;", k ? k : "null");
            } else {
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "keys") == 0 && this_obj) {
            art_object_t *key_list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            if (key_list && this_obj->map_keys) {
                for (size_t i = 0; i < this_obj->map_count; i++) {
                    if (this_obj->map_keys[i]) {
                        obj_list_add(key_list, art_val_obj(art_vm_new_string(vm, this_obj->map_keys[i])));
                    }
                }
            }
            art_object_t *it = art_vm_new_object(vm, "Ljava/util/Iterator;");
            if (it) {
                art_obj_set_field(it, "__list", art_val_obj(key_list));
                art_obj_set_field(it, "__pos", art_val_int(0));
            }
            if (out_ret) *out_ret = art_val_obj(it);
            return 1;
        }
        if (strcmp(method_name, "names") == 0 && this_obj) {
            if (this_obj->map_count == 0) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            art_object_t *ja = art_vm_new_object(vm, "Lorg/json/JSONArray;");
            if (ja && this_obj->map_keys) {
                for (size_t i = 0; i < this_obj->map_count; i++) {
                    if (this_obj->map_keys[i]) {
                        obj_list_add(ja, art_val_obj(art_vm_new_string(vm, this_obj->map_keys[i])));
                    }
                }
            }
            if (out_ret) *out_ret = art_val_obj(ja);
            return 1;
        }
        if (strcmp(method_name, "length") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int((int32_t)this_obj->map_count);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0 && this_obj) {
            json_sb_t sb = { NULL, 0, 0 };
            json_serialize_object(&sb, this_obj, 0);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sb.data ? sb.data : "{}"));
            free(sb.data);
            return 1;
        }
    }

    if (strcmp(class_desc, "Lorg/json/JSONArray;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT) {
                if (!args[0].v.l) {
                    if (method_sig && strncmp(method_sig, "(Ljava/lang/String;)", 20) == 0) {
                        art_vm_throw(vm, "Lorg/json/JSONException;", "Null JSONArray string");
                    }
                    return 1;
                }
                if (args[0].v.l->kind == ART_OBJ_STRING) {
                    const char *p = args[0].v.l->str_buf ? args[0].v.l->str_buf : "";
                    if (json_parse_array_into(vm, this_obj, &p, 0) != 0) {
                        art_vm_throw(vm, "Lorg/json/JSONException;", "Invalid JSONArray string");
                        return 1;
                    }
                    json_skip_ws(&p);
                    if (*p != '\0') {
                        art_vm_throw(vm, "Lorg/json/JSONException;", "Trailing data in JSONArray");
                        return 1;
                    }
                } else if (args[0].v.l->kind == ART_OBJ_ARRAY) {
                    for (int32_t i = 0; i < args[0].v.l->array_len; i++) {
                        obj_list_add(this_obj, json_box_val(vm, args[0].v.l->array_data[i], 0));
                    }
                } else if (args[0].v.l->map_vals && args[0].v.l->map_count > 0) {
                    for (size_t i = 0; i < args[0].v.l->map_count; i++) {
                        obj_list_add(this_obj, json_box_val(vm, args[0].v.l->map_vals[i], 0));
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "length") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int((int32_t)this_obj->map_count);
            return 1;
        }
        if (strcmp(method_name, "isNull") == 0 && this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            int is_null = (idx < 0 || (size_t)idx >= this_obj->map_count ||
                           (this_obj->map_vals[idx].kind == ART_VAL_OBJECT && !this_obj->map_vals[idx].v.l));
            if (out_ret) *out_ret = art_val_int(is_null ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "put") == 0 && this_obj && arg_count >= 1) {
            if (arg_count >= 2) {
                int32_t idx = args[0].v.i;
                if (idx < 0) {
                    art_vm_throw(vm, "Lorg/json/JSONException;", "Negative JSONArray index");
                    return 1;
                }
                while (this_obj->map_count <= (size_t)idx) {
                    obj_list_add(this_obj, art_val_obj(NULL));
                }
                char pt = json_put_param_type(method_sig, 1);
                this_obj->map_vals[idx] = json_box_val(vm, args[1], pt);
            } else {
                char pt = json_put_param_type(method_sig, 0);
                obj_list_add(this_obj, json_box_val(vm, args[0], pt));
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "remove") == 0 && this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            art_value_t prev = art_val_obj(NULL);
            if (idx >= 0 && (size_t)idx < this_obj->map_count) {
                prev = this_obj->map_vals[idx];
                for (size_t j = (size_t)idx + 1; j < this_obj->map_count; j++) {
                    this_obj->map_vals[j - 1] = this_obj->map_vals[j];
                    if (this_obj->map_keys) this_obj->map_keys[j - 1] = this_obj->map_keys[j];
                }
                this_obj->map_count--;
            }
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if ((strcmp(method_name, "get") == 0 || strcmp(method_name, "opt") == 0) &&
            this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            if (idx < 0 || (size_t)idx >= this_obj->map_count) {
                if (strcmp(method_name, "get") == 0) {
                    art_vm_throw(vm, "Lorg/json/JSONException;", "JSONArray index out of bounds");
                    return 1;
                }
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            if (out_ret) *out_ret = json_box_val(vm, this_obj->map_vals[idx], 0);
            return 1;
        }
        if ((strcmp(method_name, "getString") == 0 || strcmp(method_name, "optString") == 0) &&
            this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            if (idx < 0 || (size_t)idx >= this_obj->map_count) {
                if (strcmp(method_name, "getString") == 0) {
                    art_vm_throw(vm, "Lorg/json/JSONException;", "JSONArray index out of bounds");
                    return 1;
                }
                if (out_ret) {
                    *out_ret = (arg_count >= 2) ? args[1] : art_val_obj(art_vm_new_string(vm, ""));
                }
                return 1;
            }
            if (out_ret) *out_ret = art_val_obj(json_val_to_string_obj(vm, &this_obj->map_vals[idx]));
            return 1;
        }
        if ((strcmp(method_name, "getInt") == 0 || strcmp(method_name, "optInt") == 0) &&
            this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            if (idx < 0 || (size_t)idx >= this_obj->map_count) {
                if (strcmp(method_name, "getInt") == 0) {
                    art_vm_throw(vm, "Lorg/json/JSONException;", "JSONArray index out of bounds");
                    return 1;
                }
                if (out_ret) *out_ret = art_val_int(arg_count >= 2 ? args[1].v.i : 0);
                return 1;
            }
            if (out_ret) *out_ret = art_val_int((int32_t)val_to_long(&this_obj->map_vals[idx]));
            return 1;
        }
        if ((strcmp(method_name, "getLong") == 0 || strcmp(method_name, "optLong") == 0) &&
            this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            if (idx < 0 || (size_t)idx >= this_obj->map_count) {
                if (strcmp(method_name, "getLong") == 0) {
                    art_vm_throw(vm, "Lorg/json/JSONException;", "JSONArray index out of bounds");
                    return 1;
                }
                if (out_ret) *out_ret = art_val_long(arg_count >= 2 ? args[1].v.j : 0LL);
                return 1;
            }
            if (out_ret) *out_ret = art_val_long(val_to_long(&this_obj->map_vals[idx]));
            return 1;
        }
        if ((strcmp(method_name, "getDouble") == 0 || strcmp(method_name, "optDouble") == 0) &&
            this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            if (idx < 0 || (size_t)idx >= this_obj->map_count) {
                if (strcmp(method_name, "getDouble") == 0) {
                    art_vm_throw(vm, "Lorg/json/JSONException;", "JSONArray index out of bounds");
                    return 1;
                }
                if (out_ret) *out_ret = art_val_double(arg_count >= 2 ? args[1].v.d : (double)NAN);
                return 1;
            }
            if (out_ret) *out_ret = art_val_double(val_to_double(&this_obj->map_vals[idx]));
            return 1;
        }
        if ((strcmp(method_name, "getBoolean") == 0 || strcmp(method_name, "optBoolean") == 0) &&
            this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            int def = (arg_count >= 2 && args[1].v.i) ? 1 : 0;
            if (idx < 0 || (size_t)idx >= this_obj->map_count) {
                if (strcmp(method_name, "getBoolean") == 0) {
                    art_vm_throw(vm, "Lorg/json/JSONException;", "JSONArray index out of bounds");
                    return 1;
                }
                if (out_ret) *out_ret = art_val_int(def);
                return 1;
            }
            if (out_ret) *out_ret = art_val_int(json_val_to_bool(&this_obj->map_vals[idx], def));
            return 1;
        }
        if ((strcmp(method_name, "getJSONObject") == 0 || strcmp(method_name, "optJSONObject") == 0) &&
            this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            if (idx >= 0 && (size_t)idx < this_obj->map_count &&
                this_obj->map_vals[idx].kind == ART_VAL_OBJECT && this_obj->map_vals[idx].v.l &&
                strcmp(this_obj->map_vals[idx].v.l->class_desc, "Lorg/json/JSONObject;") == 0) {
                if (out_ret) *out_ret = this_obj->map_vals[idx];
            } else if (strcmp(method_name, "getJSONObject") == 0) {
                art_vm_throw(vm, "Lorg/json/JSONException;", "JSONArray element is not JSONObject");
            } else {
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
            return 1;
        }
        if ((strcmp(method_name, "getJSONArray") == 0 || strcmp(method_name, "optJSONArray") == 0) &&
            this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            if (idx >= 0 && (size_t)idx < this_obj->map_count &&
                this_obj->map_vals[idx].kind == ART_VAL_OBJECT && this_obj->map_vals[idx].v.l &&
                strcmp(this_obj->map_vals[idx].v.l->class_desc, "Lorg/json/JSONArray;") == 0) {
                if (out_ret) *out_ret = this_obj->map_vals[idx];
            } else if (strcmp(method_name, "getJSONArray") == 0) {
                art_vm_throw(vm, "Lorg/json/JSONException;", "JSONArray element is not JSONArray");
            } else {
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "toString") == 0 && this_obj) {
            json_sb_t sb = { NULL, 0, 0 };
            json_serialize_array(&sb, this_obj, 0);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sb.data ? sb.data : "[]"));
            free(sb.data);
            return 1;
        }
    }
    return 0;
}

/* --- sun.misc.Unsafe Field Offset Table & Atomic Field Intrinsics --- */

#define ART_MAX_UNSAFE_FIELDS 256
static char g_unsafe_field_names[ART_MAX_UNSAFE_FIELDS][96];
static size_t g_unsafe_field_count = 0;

static int64_t unsafe_register_field_name(const char *fname) {
    if (!fname || !*fname) return 0;
    for (size_t i = 0; i < g_unsafe_field_count; i++) {
        if (strcmp(g_unsafe_field_names[i], fname) == 0) {
            return (int64_t)(i + 1);
        }
    }
    if (g_unsafe_field_count >= ART_MAX_UNSAFE_FIELDS) return 0;
    snprintf(g_unsafe_field_names[g_unsafe_field_count],
             sizeof(g_unsafe_field_names[0]), "%s", fname);
    g_unsafe_field_count++;
    return (int64_t)g_unsafe_field_count;
}

static const char *unsafe_lookup_field_name(int64_t offset) {
    if (offset < 1 || (size_t)offset > g_unsafe_field_count) return NULL;
    return g_unsafe_field_names[(size_t)(offset - 1)];
}

static volatile uint64_t g_unpark_epoch = 0;

static void art_park_wait_ms(art_vm_t *vm, int64_t timeout_ms, int indefinite) {
    if (!vm || vm->shutting_down) return;
    int is_main = pthread_equal(pthread_self(), vm->threads[0].tid) ? 1 : 0;
    uint64_t start_ep = g_unpark_epoch;
    int64_t max_ms = indefinite ? (is_main ? 250 : 60000) : timeout_ms;
    if (max_ms <= 0) return;
    int64_t deadline = art_vm_now_ms() + max_ms;
    while (!vm->shutting_down && g_unpark_epoch == start_ep) {
        int64_t now = art_vm_now_ms();
        if (now >= deadline) break;
        int64_t step = deadline - now;
        if (step > 50) step = 50;
        art_vm_wait_cond(vm, step);
    }
}

static __attribute__((noinline)) int libcore_invoke_unsafe(art_vm_t *vm,
                                                           const char *class_desc,
                                                           const char *method_name,
                                                           const char *method_sig,
                                                           art_object_t *this_obj,
                                                           const art_value_t *args,
                                                           int arg_count,
                                                           art_value_t *out_ret) {
    (void)method_sig;
    (void)this_obj;
    if (strcmp(class_desc, "Ljava/util/concurrent/locks/LockSupport;") == 0) {
        if (strcmp(method_name, "unpark") == 0) {
            g_unpark_epoch++;
            art_vm_notify_cond(vm);
            return 1;
        }
        if (strcmp(method_name, "park") == 0) {
            art_park_wait_ms(vm, 0, 1);
            return 1;
        }
        if (strcmp(method_name, "parkNanos") == 0 && arg_count >= 1) {
            int64_t nanos = args[arg_count - 1].v.j;
            if (nanos > 0) {
                int64_t ms = (nanos + 999999LL) / 1000000LL;
                art_park_wait_ms(vm, ms, 0);
            }
            return 1;
        }
        if (strcmp(method_name, "parkUntil") == 0 && arg_count >= 1) {
            int64_t target_ms = args[arg_count - 1].v.j;
            struct timespec rts;
            int64_t wall_now = 0;
            if (clock_gettime(CLOCK_REALTIME, &rts) == 0) {
                wall_now = (int64_t)rts.tv_sec * 1000LL + (int64_t)(rts.tv_nsec / 1000000L);
            }
            if (target_ms > wall_now) {
                art_park_wait_ms(vm, target_ms - wall_now, 0);
            }
            return 1;
        }
        if (strcmp(method_name, "getBlocker") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        return 0;
    }
    if (strcmp(class_desc, "Lsun/misc/Unsafe;") != 0) return 0;

    if (strcmp(method_name, "getUnsafe") == 0) {
        art_value_t sv = art_val_obj(NULL);
        if (art_vm_get_static_field(vm, "Lsun/misc/Unsafe;", "__singleton", &sv) != 0 || !sv.v.l) {
            sv = art_val_obj(art_vm_new_object(vm, "Lsun/misc/Unsafe;"));
            art_vm_set_static_field(vm, "Lsun/misc/Unsafe;", "__singleton", sv);
        }
        if (out_ret) *out_ret = sv;
        return 1;
    }
    if (strcmp(method_name, "objectFieldOffset") == 0 && arg_count >= 1) {
        const char *fname = NULL;
        if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            art_value_t nv = art_val_obj(NULL);
            if (art_obj_get_field(args[0].v.l, "__name", &nv) == 0 && nv.v.l) {
                fname = art_obj_get_string(nv.v.l);
            }
        }
        if (out_ret) *out_ret = art_val_long(unsafe_register_field_name(fname));
        return 1;
    }
    if (strcmp(method_name, "arrayBaseOffset") == 0) {
        if (out_ret) *out_ret = art_val_int(0);
        return 1;
    }
    if (strcmp(method_name, "arrayIndexScale") == 0) {
        if (out_ret) *out_ret = art_val_int(1);
        return 1;
    }
    if (strcmp(method_name, "allocateInstance") == 0 && arg_count >= 1) {
        art_object_t *inst = NULL;
        if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            art_value_t nv = art_val_obj(NULL);
            if (art_obj_get_field(args[0].v.l, "name", &nv) == 0 && nv.v.l) {
                const char *cname = art_obj_get_string(nv.v.l);
                if (cname && *cname) {
                    char desc[256];
                    art_normalize_class_desc(cname, desc, sizeof(desc));
                    inst = art_vm_new_object(vm, desc);
                }
            }
        }
        if (out_ret) *out_ret = art_val_obj(inst);
        return 1;
    }
    if ((strcmp(method_name, "getObject") == 0 || strcmp(method_name, "getObjectVolatile") == 0) &&
        arg_count >= 2) {
        art_object_t *obj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        int64_t off = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
        art_value_t v = art_val_obj(NULL);
        if (obj) {
            if (obj->kind == ART_OBJ_ARRAY && off >= 0 && off < obj->array_len) {
                v = obj->array_data[off];
            } else {
                const char *fn = unsafe_lookup_field_name(off);
                if (fn) art_obj_get_field(obj, fn, &v);
            }
        }
        if (out_ret) *out_ret = (v.kind == ART_VAL_OBJECT) ? v : art_val_obj(NULL);
        return 1;
    }
    if ((strcmp(method_name, "putObject") == 0 || strcmp(method_name, "putObjectVolatile") == 0 ||
         strcmp(method_name, "putOrderedObject") == 0) && arg_count >= 3) {
        art_object_t *obj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        int64_t off = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
        if (obj) {
            if (obj->kind == ART_OBJ_ARRAY && off >= 0 && off < obj->array_len) {
                obj->array_data[off] = args[2];
            } else {
                const char *fn = unsafe_lookup_field_name(off);
                if (fn) art_obj_set_field(obj, fn, args[2]);
            }
        }
        return 1;
    }
    if ((strcmp(method_name, "getInt") == 0 || strcmp(method_name, "getIntVolatile") == 0 ||
         strcmp(method_name, "getBoolean") == 0 || strcmp(method_name, "getByte") == 0) &&
        arg_count >= 2) {
        art_object_t *obj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        int64_t off = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
        art_value_t v = art_val_int(0);
        if (obj) {
            if (obj->kind == ART_OBJ_ARRAY && off >= 0 && off < obj->array_len) {
                v = obj->array_data[off];
            } else {
                const char *fn = unsafe_lookup_field_name(off);
                if (fn) art_obj_get_field(obj, fn, &v);
            }
        }
        if (out_ret) *out_ret = art_val_int(v.v.i);
        return 1;
    }
    if ((strcmp(method_name, "putInt") == 0 || strcmp(method_name, "putIntVolatile") == 0 ||
         strcmp(method_name, "putOrderedInt") == 0 ||
         strcmp(method_name, "putBoolean") == 0 || strcmp(method_name, "putByte") == 0) &&
        arg_count >= 3) {
        art_object_t *obj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        int64_t off = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
        if (obj) {
            if (obj->kind == ART_OBJ_ARRAY && off >= 0 && off < obj->array_len) {
                obj->array_data[off] = art_val_int(args[2].v.i);
            } else {
                const char *fn = unsafe_lookup_field_name(off);
                if (fn) art_obj_set_field(obj, fn, art_val_int(args[2].v.i));
            }
        }
        return 1;
    }
    if ((strcmp(method_name, "getLong") == 0 || strcmp(method_name, "getLongVolatile") == 0) &&
        arg_count >= 2) {
        art_object_t *obj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        int64_t off = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
        art_value_t v = art_val_long(0);
        if (obj) {
            if (obj->kind == ART_OBJ_ARRAY && off >= 0 && off < obj->array_len) {
                v = obj->array_data[off];
            } else {
                const char *fn = unsafe_lookup_field_name(off);
                if (fn) art_obj_get_field(obj, fn, &v);
            }
        }
        if (out_ret) *out_ret = art_val_long(v.kind == ART_VAL_LONG ? v.v.j : (int64_t)v.v.i);
        return 1;
    }
    if ((strcmp(method_name, "putLong") == 0 || strcmp(method_name, "putLongVolatile") == 0 ||
         strcmp(method_name, "putOrderedLong") == 0) && arg_count >= 3) {
        art_object_t *obj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        int64_t off = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
        if (obj) {
            if (obj->kind == ART_OBJ_ARRAY && off >= 0 && off < obj->array_len) {
                obj->array_data[off] = art_val_long(args[2].v.j);
            } else {
                const char *fn = unsafe_lookup_field_name(off);
                if (fn) art_obj_set_field(obj, fn, art_val_long(args[2].v.j));
            }
        }
        return 1;
    }
    if ((strcmp(method_name, "compareAndSwapObject") == 0 ||
         strcmp(method_name, "compareAndSwapInt") == 0 ||
         strcmp(method_name, "compareAndSwapLong") == 0) && arg_count >= 4) {
        art_object_t *obj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        int64_t off = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
        int eq = 0;
        if (obj) {
            int is_obj = (strcmp(method_name, "compareAndSwapObject") == 0);
            int is_lng = (strcmp(method_name, "compareAndSwapLong") == 0);
            art_value_t cur = is_obj ? art_val_obj(NULL) : (is_lng ? art_val_long(0) : art_val_int(0));
            const char *fn = NULL;
            int is_arr = (obj->kind == ART_OBJ_ARRAY && off >= 0 && off < obj->array_len);
            if (is_arr) {
                cur = obj->array_data[off];
            } else {
                fn = unsafe_lookup_field_name(off);
                if (fn) art_obj_get_field(obj, fn, &cur);
            }
            if (is_obj) eq = (cur.v.l == args[2].v.l);
            else if (is_lng) eq = ((cur.kind == ART_VAL_LONG ? cur.v.j : (int64_t)cur.v.i) == args[2].v.j);
            else eq = (cur.v.i == args[2].v.i);
            if (eq) {
                if (is_arr) obj->array_data[off] = args[3];
                else if (fn) art_obj_set_field(obj, fn, args[3]);
            }
        }
        if (out_ret) *out_ret = art_val_int(eq ? 1 : 0);
        return 1;
    }
    if ((strcmp(method_name, "getAndSetObject") == 0 ||
         strcmp(method_name, "getAndSetInt") == 0 ||
         strcmp(method_name, "getAndSetLong") == 0) && arg_count >= 3) {
        art_object_t *obj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        int64_t off = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
        int is_obj = (strcmp(method_name, "getAndSetObject") == 0);
        int is_lng = (strcmp(method_name, "getAndSetLong") == 0);
        art_value_t prev = is_obj ? art_val_obj(NULL) : (is_lng ? art_val_long(0) : art_val_int(0));
        if (obj) {
            if (obj->kind == ART_OBJ_ARRAY && off >= 0 && off < obj->array_len) {
                prev = obj->array_data[off];
                obj->array_data[off] = args[2];
            } else {
                const char *fn = unsafe_lookup_field_name(off);
                if (fn) {
                    art_obj_get_field(obj, fn, &prev);
                    art_obj_set_field(obj, fn, args[2]);
                }
            }
        }
        if (out_ret) *out_ret = prev;
        return 1;
    }
    if ((strcmp(method_name, "getAndAddInt") == 0 || strcmp(method_name, "getAndAddLong") == 0) &&
        arg_count >= 3) {
        art_object_t *obj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
        int64_t off = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
        int is_lng = (strcmp(method_name, "getAndAddLong") == 0);
        const char *fn = obj ? unsafe_lookup_field_name(off) : NULL;
        if (is_lng) {
            art_value_t cur = art_val_long(0);
            if (obj && fn) art_obj_get_field(obj, fn, &cur);
            int64_t oldv = (cur.kind == ART_VAL_LONG) ? cur.v.j : (int64_t)cur.v.i;
            if (obj && fn) art_obj_set_field(obj, fn, art_val_long(oldv + args[2].v.j));
            if (out_ret) *out_ret = art_val_long(oldv);
        } else {
            art_value_t cur = art_val_int(0);
            if (obj && fn) art_obj_get_field(obj, fn, &cur);
            int32_t oldv = cur.v.i;
            if (obj && fn) art_obj_set_field(obj, fn, art_val_int(oldv + args[2].v.i));
            if (out_ret) *out_ret = art_val_int(oldv);
        }
        return 1;
    }
    if (strcmp(method_name, "park") == 0) {
        if (arg_count >= 2 && args[1].v.j > 0) {
            int64_t tms = 0;
            if (args[0].v.i) {
                struct timespec rts;
                int64_t wall_now = 0;
                if (clock_gettime(CLOCK_REALTIME, &rts) == 0) {
                    wall_now = (int64_t)rts.tv_sec * 1000LL + (int64_t)(rts.tv_nsec / 1000000L);
                }
                tms = args[1].v.j - wall_now;
            } else {
                tms = (args[1].v.j + 999999LL) / 1000000LL;
            }
            if (tms > 0) art_park_wait_ms(vm, tms, 0);
        } else {
            art_park_wait_ms(vm, 0, 1);
        }
        return 1;
    }
    if (strcmp(method_name, "unpark") == 0) {
        g_unpark_epoch++;
        art_vm_notify_cond(vm);
        return 1;
    }
    if (strcmp(method_name, "loadFence") == 0 || strcmp(method_name, "storeFence") == 0 ||
        strcmp(method_name, "fullFence") == 0) {
        return 1;
    }
    if (strcmp(class_desc, "Lcom/facebook/imagepipeline/memory/NativeMemoryChunk;") == 0) {
        if (strcmp(method_name, "nativeAllocate") == 0 && arg_count >= 1) {
            int32_t sz = args[0].v.i;
            void *ptr = (sz > 0) ? calloc(1, (size_t)sz) : malloc(1);
            if (!ptr) {
                art_vm_throw(vm, "Ljava/lang/OutOfMemoryError;", "NativeMemoryChunk");
                return 1;
            }
            if (out_ret) *out_ret = art_val_long((int64_t)(uintptr_t)ptr);
            return 1;
        }
        if (strcmp(method_name, "nativeFree") == 0 && arg_count >= 1) {
            free((void *)(uintptr_t)args[0].v.j);
            return 1;
        }
        if (strcmp(method_name, "nativeCopyFromByteArray") == 0 && arg_count >= 4) {
            uint8_t *dst = (uint8_t *)(uintptr_t)args[0].v.j;
            art_object_t *ba = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            int32_t off = args[2].v.i;
            int32_t cnt = args[3].v.i;
            if (dst && ba && ba->kind == ART_OBJ_ARRAY && off >= 0 && cnt > 0 && off + cnt <= ba->array_len) {
                for (int32_t i = 0; i < cnt; i++) {
                    dst[i] = (uint8_t)(ba->array_data[off + i].v.i & 0xFF);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "nativeCopyToByteArray") == 0 && arg_count >= 4) {
            const uint8_t *src = (const uint8_t *)(uintptr_t)args[0].v.j;
            art_object_t *ba = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            int32_t off = args[2].v.i;
            int32_t cnt = args[3].v.i;
            if (src && ba && ba->kind == ART_OBJ_ARRAY && off >= 0 && cnt > 0 && off + cnt <= ba->array_len) {
                for (int32_t i = 0; i < cnt; i++) {
                    ba->array_data[off + i] = art_val_int((int8_t)src[i]);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "nativeReadByte") == 0 && arg_count >= 1) {
            const int8_t *p = (const int8_t *)(uintptr_t)args[0].v.j;
            if (out_ret) *out_ret = art_val_int(p ? (int32_t)*p : 0);
            return 1;
        }
        if (strcmp(method_name, "nativeMemcpy") == 0 && arg_count >= 3) {
            void *dst = (void *)(uintptr_t)args[0].v.j;
            const void *src = (const void *)(uintptr_t)args[1].v.j;
            int32_t cnt = args[2].v.i;
            if (dst && src && cnt > 0) memcpy(dst, src, (size_t)cnt);
            return 1;
        }
    }
    return 0;
}

/* --- Main Libcore & Framework Dispatch (split into noinline sections for small QNX stack frames) --- */

static void utf8_encode_cp(int32_t cp, char out[5]);
static int32_t utf8_codepoint_at_u16(const char *s, size_t byte_len, int32_t target_u16);
static int32_t utf8_codepoint_before_u16(const char *s, size_t byte_len, int32_t target_u16);
static int32_t utf8_codepoint_count_u16(const char *s, size_t byte_len, int32_t begin_u16, int32_t end_u16);
static int32_t utf8_offset_by_codepoints_u16(const char *s, size_t byte_len,
                                           int32_t index, int32_t cp_offset, int *out_oob);

static __attribute__((noinline)) int libcore_invoke_character(art_vm_t *vm,
                                                              const char *method_name,
                                                              art_object_t *this_obj,
                                                              const art_value_t *args,
                                                              int arg_count,
                                                              art_value_t *out_ret) {
    int32_t cp = (arg_count >= 1) ? args[0].v.i : 0;
    int ch = (cp >= 0 && cp <= 0x7F) ? (int)cp : -1;

    if (strcmp(method_name, "charCount") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int(cp >= 0x10000 ? 2 : 1);
        return 1;
    }
    if (strcmp(method_name, "isHighSurrogate") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int((cp >= 0xD800 && cp <= 0xDBFF) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isLowSurrogate") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int((cp >= 0xDC00 && cp <= 0xDFFF) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isSurrogate") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int((cp >= 0xD800 && cp <= 0xDFFF) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isSurrogatePair") == 0 && arg_count >= 2) {
        int32_t hi = args[0].v.i, lo = args[1].v.i;
        int ok = (hi >= 0xD800 && hi <= 0xDBFF && lo >= 0xDC00 && lo <= 0xDFFF) ? 1 : 0;
        if (out_ret) *out_ret = art_val_int(ok);
        return 1;
    }
    if (strcmp(method_name, "toCodePoint") == 0 && arg_count >= 2) {
        int32_t hi = args[0].v.i, lo = args[1].v.i;
        int32_t res = ((hi - 0xD800) << 10) + (lo - 0xDC00) + 0x10000;
        if (out_ret) *out_ret = art_val_int(res);
        return 1;
    }
    if (strcmp(method_name, "highSurrogate") == 0 && arg_count >= 1) {
        int32_t res = (cp >= 0x10000) ? (((cp - 0x10000) >> 10) + 0xD800) : 0;
        if (out_ret) *out_ret = art_val_int(res);
        return 1;
    }
    if (strcmp(method_name, "lowSurrogate") == 0 && arg_count >= 1) {
        int32_t res = (cp >= 0x10000) ? (((cp - 0x10000) & 0x3FF) + 0xDC00) : 0;
        if (out_ret) *out_ret = art_val_int(res);
        return 1;
    }
    if (strcmp(method_name, "isSupplementaryCodePoint") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int((cp >= 0x10000 && cp <= 0x10FFFF) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isValidCodePoint") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int((cp >= 0 && cp <= 0x10FFFF) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "toChars") == 0 && arg_count >= 1) {
        int n = (cp >= 0x10000) ? 2 : 1;
        if (arg_count >= 3 && args[1].kind == ART_VAL_OBJECT && args[1].v.l &&
            args[1].v.l->kind == ART_OBJ_ARRAY) {
            art_object_t *dst = args[1].v.l;
            int32_t idx = args[2].v.i;
            if (n == 1 && idx >= 0 && idx < dst->array_len) {
                dst->array_data[idx] = art_val_int(cp & 0xFFFF);
            } else if (n == 2 && idx >= 0 && idx + 1 < dst->array_len) {
                dst->array_data[idx] = art_val_int((((cp - 0x10000) >> 10) + 0xD800) & 0xFFFF);
                dst->array_data[idx + 1] = art_val_int((((cp - 0x10000) & 0x3FF) + 0xDC00) & 0xFFFF);
            }
            if (out_ret) *out_ret = art_val_int(n);
            return 1;
        }
        art_object_t *arr = art_vm_new_array(vm, "[C", n);
        if (arr) {
            if (n == 1) {
                arr->array_data[0] = art_val_int(cp & 0xFFFF);
            } else {
                arr->array_data[0] = art_val_int((((cp - 0x10000) >> 10) + 0xD800) & 0xFFFF);
                arr->array_data[1] = art_val_int((((cp - 0x10000) & 0x3FF) + 0xDC00) & 0xFFFF);
            }
        }
        if (out_ret) *out_ret = art_val_obj(arr);
        return 1;
    }
    if ((strcmp(method_name, "codePointAt") == 0 || strcmp(method_name, "codePointBefore") == 0) &&
        arg_count >= 2 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
        int is_before = (strcmp(method_name, "codePointBefore") == 0);
        int32_t idx = args[1].v.i;
        if (is_before) idx--;
        int32_t res = 0;
        art_object_t *src = args[0].v.l;
        if (src->kind == ART_OBJ_ARRAY) {
            int32_t lim = (arg_count >= 3 && !is_before) ? args[2].v.i : src->array_len;
            if (lim > src->array_len) lim = src->array_len;
            if (idx >= 0 && idx < lim) {
                int32_t c1 = src->array_data[idx].v.i & 0xFFFF;
                if (!is_before && c1 >= 0xD800 && c1 <= 0xDBFF && idx + 1 < lim) {
                    int32_t c2 = src->array_data[idx + 1].v.i & 0xFFFF;
                    if (c2 >= 0xDC00 && c2 <= 0xDFFF) res = ((c1 - 0xD800) << 10) + (c2 - 0xDC00) + 0x10000;
                    else res = c1;
                } else if (is_before && c1 >= 0xDC00 && c1 <= 0xDFFF && idx - 1 >= 0) {
                    int32_t c0 = src->array_data[idx - 1].v.i & 0xFFFF;
                    if (c0 >= 0xD800 && c0 <= 0xDBFF) res = ((c0 - 0xD800) << 10) + (c1 - 0xDC00) + 0x10000;
                    else res = c1;
                } else {
                    res = c1;
                }
            }
        } else {
            const char *cs = art_obj_get_string(src);
            if (!cs && src->str_buf) cs = src->str_buf;
            if (cs) {
                size_t slen = strlen(cs);
                res = is_before ? utf8_codepoint_before_u16(cs, slen, args[1].v.i)
                                : utf8_codepoint_at_u16(cs, slen, args[1].v.i);
            }
        }
        if (out_ret) *out_ret = art_val_int(res);
        return 1;
    }
    if (strcmp(method_name, "codePointCount") == 0 && arg_count >= 3) {
        if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->kind != ART_OBJ_ARRAY) {
            const char *cs = art_obj_get_string(args[0].v.l);
            if (!cs && args[0].v.l->str_buf) cs = args[0].v.l->str_buf;
            int32_t cnt = cs ? utf8_codepoint_count_u16(cs, strlen(cs), args[1].v.i, args[2].v.i) : 0;
            if (out_ret) *out_ret = art_val_int(cnt);
            return 1;
        }
        int32_t cnt = args[2].v.i - args[1].v.i;
        if (cnt < 0) cnt = 0;
        if (out_ret) *out_ret = art_val_int(cnt);
        return 1;
    }
    if (strcmp(method_name, "offsetByCodePoints") == 0 && arg_count >= 3 &&
        args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->kind != ART_OBJ_ARRAY) {
        const char *cs = art_obj_get_string(args[0].v.l);
        if (!cs && args[0].v.l->str_buf) cs = args[0].v.l->str_buf;
        int oob = 0;
        int32_t res = utf8_offset_by_codepoints_u16(cs ? cs : "", cs ? strlen(cs) : 0,
                                                    args[1].v.i, args[2].v.i, &oob);
        if (oob) {
            art_vm_throw(vm, "Ljava/lang/IndexOutOfBoundsException;", "offsetByCodePoints");
            return 1;
        }
        if (out_ret) *out_ret = art_val_int(res);
        return 1;
    }
    if (strcmp(method_name, "isDigit") == 0) {
        if (out_ret) *out_ret = art_val_int((ch >= 0 && isdigit(ch)) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isLetter") == 0) {
        if (out_ret) *out_ret = art_val_int(((ch >= 0 && isalpha(ch)) || cp >= 0xC0) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isLetterOrDigit") == 0) {
        if (out_ret) *out_ret = art_val_int(((ch >= 0 && isalnum(ch)) || cp >= 0xC0) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isWhitespace") == 0 || strcmp(method_name, "isSpaceChar") == 0) {
        int ws = (ch >= 0 && isspace(ch)) || cp == 0x00A0 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x3000;
        if (out_ret) *out_ret = art_val_int(ws ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isUpperCase") == 0) {
        if (out_ret) *out_ret = art_val_int((ch >= 0 && isupper(ch)) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isLowerCase") == 0) {
        if (out_ret) *out_ret = art_val_int((ch >= 0 && islower(ch)) ? 1 : 0);
        return 1;
    }
    if (strcmp(method_name, "isTitleCase") == 0) {
        if (out_ret) *out_ret = art_val_int(0);
        return 1;
    }
    if (strcmp(method_name, "isISOControl") == 0) {
        int ic = ((cp >= 0 && cp <= 0x1F) || (cp >= 0x7F && cp <= 0x9F)) ? 1 : 0;
        if (out_ret) *out_ret = art_val_int(ic);
        return 1;
    }
    if (strcmp(method_name, "getDirectionality") == 0) {
        if (out_ret) *out_ret = art_val_int(0); /* DIRECTIONALITY_LEFT_TO_RIGHT */
        return 1;
    }
    if (strcmp(method_name, "toLowerCase") == 0) {
        if (out_ret) *out_ret = art_val_int(ch >= 0 ? tolower(ch) : cp);
        return 1;
    }
    if (strcmp(method_name, "toUpperCase") == 0) {
        if (out_ret) *out_ret = art_val_int(ch >= 0 ? toupper(ch) : cp);
        return 1;
    }
    if (strcmp(method_name, "digit") == 0 && arg_count >= 2) {
        int radix = args[1].v.i;
        int d = -1;
        if (radix >= 2 && radix <= 36) {
            if (cp >= '0' && cp <= '9') d = cp - '0';
            else if (cp >= 'a' && cp <= 'z') d = 10 + (cp - 'a');
            else if (cp >= 'A' && cp <= 'Z') d = 10 + (cp - 'A');
            if (d >= radix) d = -1;
        }
        if (out_ret) *out_ret = art_val_int(d);
        return 1;
    }
    if (strcmp(method_name, "forDigit") == 0 && arg_count >= 2) {
        int d = args[0].v.i, radix = args[1].v.i;
        int res = 0;
        if (radix >= 2 && radix <= 36 && d >= 0 && d < radix) {
            res = (d < 10) ? ('0' + d) : ('a' + (d - 10));
        }
        if (out_ret) *out_ret = art_val_int(res);
        return 1;
    }
    if (strcmp(method_name, "getType") == 0) {
        int t = (ch >= 0) ? (isdigit(ch) ? 9 : (isupper(ch) ? 1 : (islower(ch) ? 2 : (isspace(ch) ? 12 : 24)))) : 5;
        if (out_ret) *out_ret = art_val_int(t);
        return 1;
    }
    if (strcmp(method_name, "valueOf") == 0) {
        art_object_t *o = art_vm_new_object(vm, "Ljava/lang/Character;");
        if (o) art_obj_set_field(o, "value", art_val_int(cp & 0xFFFF));
        if (out_ret) *out_ret = art_val_obj(o);
        return 1;
    }
    if (strcmp(method_name, "charValue") == 0 && this_obj) {
        art_value_t fv = art_val_int(0);
        art_obj_get_field(this_obj, "value", &fv);
        if (out_ret) *out_ret = fv;
        return 1;
    }
    if (strcmp(method_name, "hashCode") == 0) {
        int32_t cv = cp;
        if (arg_count == 0 && this_obj) {
            art_value_t fv = art_val_int(0);
            if (art_obj_get_field(this_obj, "value", &fv) == 0) cv = fv.v.i;
        }
        if (out_ret) *out_ret = art_val_int(cv & 0xFFFF);
        return 1;
    }
    if (strcmp(method_name, "toString") == 0) {
        int32_t cv = cp;
        if (arg_count == 0 && this_obj) {
            art_value_t fv = art_val_int(0);
            if (art_obj_get_field(this_obj, "value", &fv) == 0) cv = fv.v.i;
        }
        char sbuf[5];
        utf8_encode_cp(cv, sbuf);
        if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sbuf));
        return 1;
    }
    return 0;
}

static void utf8_encode_bmp(uint16_t cp, char out[4]) {
    if (cp < 0x80U) {
        out[0] = (char)cp;
        out[1] = '\0';
    } else if (cp < 0x800U) {
        out[0] = (char)(0xC0U | (cp >> 6));
        out[1] = (char)(0x80U | (cp & 0x3FU));
        out[2] = '\0';
    } else {
        out[0] = (char)(0xE0U | (cp >> 12));
        out[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        out[2] = (char)(0x80U | (cp & 0x3FU));
        out[3] = '\0';
    }
}

static int32_t utf8_decode_cp(const unsigned char *s, size_t len, size_t *pos) {
    size_t p = *pos;
    if (p >= len) return 0;
    uint8_t c0 = s[p];
    if (c0 < 0x80U) {
        *pos = p + 1;
        return (int32_t)c0;
    }
    if ((c0 & 0xE0U) == 0xC0U && p + 1 < len && (s[p + 1] & 0xC0U) == 0x80U) {
        *pos = p + 2;
        return (int32_t)(((uint32_t)(c0 & 0x1FU) << 6) | (uint32_t)(s[p + 1] & 0x3FU));
    }
    if ((c0 & 0xF0U) == 0xE0U && p + 2 < len &&
        (s[p + 1] & 0xC0U) == 0x80U && (s[p + 2] & 0xC0U) == 0x80U) {
        *pos = p + 3;
        return (int32_t)(((uint32_t)(c0 & 0x0FU) << 12) |
                         ((uint32_t)(s[p + 1] & 0x3FU) << 6) |
                         (uint32_t)(s[p + 2] & 0x3FU));
    }
    if ((c0 & 0xF8U) == 0xF0U && p + 3 < len &&
        (s[p + 1] & 0xC0U) == 0x80U && (s[p + 2] & 0xC0U) == 0x80U &&
        (s[p + 3] & 0xC0U) == 0x80U) {
        *pos = p + 4;
        return (int32_t)(((uint32_t)(c0 & 0x07U) << 18) |
                         ((uint32_t)(s[p + 1] & 0x3FU) << 12) |
                         ((uint32_t)(s[p + 2] & 0x3FU) << 6) |
                         (uint32_t)(s[p + 3] & 0x3FU));
    }
    *pos = p + 1;
    return (int32_t)c0;
}

static int32_t utf8_utf16_len(const char *s, size_t byte_len) {
    if (!s || byte_len == 0) return 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t pos = 0;
    int32_t count = 0;
    while (pos < byte_len) {
        int32_t cp = utf8_decode_cp(u, byte_len, &pos);
        count += (cp > 0xFFFF) ? 2 : 1;
    }
    return count;
}

static uint16_t utf8_utf16_char_at(const char *s, size_t byte_len, int32_t target_u16) {
    if (!s || target_u16 < 0) return 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t pos = 0;
    int32_t cur = 0;
    while (pos < byte_len) {
        int32_t cp = utf8_decode_cp(u, byte_len, &pos);
        if (cp <= 0xFFFF) {
            if (cur == target_u16) return (uint16_t)cp;
            cur++;
        } else {
            uint32_t v = (uint32_t)(cp - 0x10000);
            if (cur == target_u16) return (uint16_t)(0xD800U | ((v >> 10) & 0x3FFU));
            if (cur + 1 == target_u16) return (uint16_t)(0xDC00U | (v & 0x3FFU));
            cur += 2;
        }
    }
    return 0;
}

static size_t utf8_u16_to_byte_off(const char *s, size_t byte_len, int32_t target_u16) {
    if (!s || target_u16 <= 0) return 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t pos = 0;
    int32_t cur = 0;
    while (pos < byte_len) {
        if (cur >= target_u16) return pos;
        size_t prev = pos;
        int32_t cp = utf8_decode_cp(u, byte_len, &pos);
        int32_t step = (cp > 0xFFFF) ? 2 : 1;
        if (cur + step > target_u16) return prev;
        cur += step;
    }
    return byte_len;
}

static int32_t utf8_byte_to_u16_off(const char *s, size_t byte_off) {
    return utf8_utf16_len(s, byte_off);
}

static void utf8_encode_cp(int32_t cp, char out[5]) {
    uint32_t u = (uint32_t)cp;
    if (cp < 0 || u > 0x10FFFFU) {
        out[0] = '\0';
        return;
    }
    if (u < 0x80U) {
        out[0] = (char)u;
        out[1] = '\0';
    } else if (u < 0x800U) {
        out[0] = (char)(0xC0U | (u >> 6));
        out[1] = (char)(0x80U | (u & 0x3FU));
        out[2] = '\0';
    } else if (u < 0x10000U) {
        out[0] = (char)(0xE0U | (u >> 12));
        out[1] = (char)(0x80U | ((u >> 6) & 0x3FU));
        out[2] = (char)(0x80U | (u & 0x3FU));
        out[3] = '\0';
    } else {
        out[0] = (char)(0xF0U | (u >> 18));
        out[1] = (char)(0x80U | ((u >> 12) & 0x3FU));
        out[2] = (char)(0x80U | ((u >> 6) & 0x3FU));
        out[3] = (char)(0x80U | (u & 0x3FU));
        out[4] = '\0';
    }
}

static int32_t utf8_codepoint_at_u16(const char *s, size_t byte_len, int32_t target_u16) {
    if (!s || target_u16 < 0) return 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t pos = 0;
    int32_t cur = 0;
    while (pos < byte_len) {
        int32_t cp = utf8_decode_cp(u, byte_len, &pos);
        if (cp <= 0xFFFF) {
            if (cur == target_u16) return cp;
            cur++;
        } else {
            if (cur == target_u16) return cp;
            if (cur + 1 == target_u16) {
                return (int32_t)(0xDC00U | ((uint32_t)(cp - 0x10000) & 0x3FFU));
            }
            cur += 2;
        }
    }
    return 0;
}

static int32_t utf8_codepoint_before_u16(const char *s, size_t byte_len, int32_t target_u16) {
    if (!s || target_u16 <= 0) return 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t pos = 0;
    int32_t cur = 0;
    while (pos < byte_len) {
        int32_t cp = utf8_decode_cp(u, byte_len, &pos);
        int32_t step = (cp > 0xFFFF) ? 2 : 1;
        if (cur + step == target_u16) return cp;
        if (step == 2 && cur + 1 == target_u16) {
            return (int32_t)(0xD800U | (((uint32_t)(cp - 0x10000) >> 10) & 0x3FFU));
        }
        cur += step;
    }
    return 0;
}

static int32_t utf8_codepoint_count_u16(const char *s, size_t byte_len,
                                        int32_t begin_u16, int32_t end_u16) {
    if (!s || begin_u16 >= end_u16) return 0;
    if (begin_u16 < 0) begin_u16 = 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t pos = 0;
    int32_t cur = 0;
    int32_t cnt = 0;
    while (pos < byte_len) {
        if (cur >= end_u16) break;
        int32_t cp = utf8_decode_cp(u, byte_len, &pos);
        int32_t step = (cp > 0xFFFF) ? 2 : 1;
        if (cur + step > begin_u16) cnt++;
        cur += step;
    }
    return cnt;
}

static int32_t utf8_offset_by_codepoints_u16(const char *s, size_t byte_len,
                                           int32_t index, int32_t cp_offset, int *out_oob) {
    if (out_oob) *out_oob = 0;
    if (!s) s = "";
    int32_t u16_len = utf8_utf16_len(s, byte_len);
    if (index < 0 || index > u16_len) {
        if (out_oob) *out_oob = 1;
        return -1;
    }
    if (cp_offset == 0) return index;

    const unsigned char *u = (const unsigned char *)s;
    if (cp_offset > 0) {
        size_t pos = 0;
        int32_t cur = 0;
        while (pos < byte_len && cur < index) {
            int32_t cp = utf8_decode_cp(u, byte_len, &pos);
            int32_t step = (cp > 0xFFFF) ? 2 : 1;
            if (cur < index && cur + step > index) {
                cur += step;
                cp_offset--;
                break;
            }
            cur += step;
        }
        while (cp_offset > 0 && pos < byte_len) {
            int32_t cp = utf8_decode_cp(u, byte_len, &pos);
            cur += (cp > 0xFFFF) ? 2 : 1;
            cp_offset--;
        }
        if (cp_offset > 0) {
            if (out_oob) *out_oob = 1;
            return -1;
        }
        return cur;
    }

    size_t bpos = utf8_u16_to_byte_off(s, byte_len, index);
    int32_t cur = index;
    int32_t b_u16 = utf8_byte_to_u16_off(s, bpos);
    if (b_u16 < cur) {
        cur = b_u16;
        cp_offset++;
    }
    while (cp_offset < 0) {
        if (bpos == 0) {
            if (out_oob) *out_oob = 1;
            return -1;
        }
        bpos--;
        while (bpos > 0 && ((u[bpos] & 0xC0U) == 0x80U)) bpos--;
        size_t p2 = bpos;
        int32_t cp = utf8_decode_cp(u, byte_len, &p2);
        cur -= (cp > 0xFFFF) ? 2 : 1;
        cp_offset++;
    }
    return cur;
}

static void utf8_copy_u16_range(const char *s, int32_t src_begin, int32_t src_end,
                                art_object_t *dst, int32_t dst_begin) {
    if (!s || !dst || dst->kind != ART_OBJ_ARRAY || src_end <= src_begin) return;
    if (src_begin < 0) src_begin = 0;
    if (dst_begin < 0) dst_begin = 0;
    size_t blen = strlen(s);
    const unsigned char *u = (const unsigned char *)s;
    size_t pos = 0;
    int32_t u16_idx = 0;
    int32_t out_idx = dst_begin;
    while (pos < blen && u16_idx < src_end && out_idx < dst->array_len) {
        int32_t cp = utf8_decode_cp(u, blen, &pos);
        if (cp <= 0xFFFF) {
            if (u16_idx >= src_begin) {
                art_array_set(dst, out_idx++, art_val_int(cp));
            }
            u16_idx++;
        } else {
            uint32_t v = (uint32_t)(cp - 0x10000);
            int32_t hi = (int32_t)(0xD800U | ((v >> 10) & 0x3FFU));
            int32_t lo = (int32_t)(0xDC00U | (v & 0x3FFU));
            if (u16_idx >= src_begin && u16_idx < src_end && out_idx < dst->array_len) {
                art_array_set(dst, out_idx++, art_val_int(hi));
            }
            u16_idx++;
            if (u16_idx >= src_begin && u16_idx < src_end && out_idx < dst->array_len) {
                art_array_set(dst, out_idx++, art_val_int(lo));
            }
            u16_idx++;
        }
    }
}

static __attribute__((noinline)) int libcore_invoke_lang(art_vm_t *vm,
                                                         const char *class_desc,
                                                         const char *method_name,
                                                         const char *method_sig,
                                                         art_object_t *this_obj,
                                                         const art_value_t *args,
                                                         int arg_count,
                                                         art_value_t *out_ret) {
    char tmp[128];
    (void)method_sig;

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
                char cbuf[4];
                utf8_encode_bmp((uint16_t)(args[0].v.i & 0xFFFF), cbuf);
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
        if (strcmp(method_name, "deleteCharAt") == 0 && this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            if (this_obj->str_buf && idx >= 0 && (size_t)idx < this_obj->str_len) {
                memmove(this_obj->str_buf + idx, this_obj->str_buf + idx + 1,
                        this_obj->str_len - (size_t)idx);
                this_obj->str_len--;
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getChars") == 0 && this_obj && arg_count >= 4 &&
            args[2].kind == ART_VAL_OBJECT && args[2].v.l) {
            utf8_copy_u16_range(this_obj->str_buf ? this_obj->str_buf : "",
                                args[0].v.i, args[1].v.i, args[2].v.l, args[3].v.i);
            return 1;
        }
        if (strcmp(method_name, "delete") == 0 && this_obj && arg_count >= 2) {
            int32_t start = args[0].v.i;
            int32_t end = args[1].v.i;
            if (start < 0) start = 0;
            if (end > (int32_t)this_obj->str_len) end = (int32_t)this_obj->str_len;
            if (this_obj->str_buf && start < end) {
                size_t rem = this_obj->str_len - (size_t)end;
                memmove(this_obj->str_buf + start, this_obj->str_buf + end, rem + 1);
                this_obj->str_len -= (size_t)(end - start);
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "indexOf") == 0 && this_obj && arg_count >= 1) {
            const char *hay = this_obj->str_buf ? this_obj->str_buf : "";
            const char *ndl = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                              ? art_obj_get_string(args[0].v.l) : NULL;
            int32_t from = (arg_count >= 2) ? args[1].v.i : 0;
            if (from < 0) from = 0;
            int32_t res = -1;
            if (ndl) {
                size_t hlen = this_obj->str_len;
                if ((size_t)from <= hlen) {
                    const char *p = strstr(hay + from, ndl);
                    if (p) res = (int32_t)(p - hay);
                }
            }
            if (out_ret) *out_ret = art_val_int(res);
            return 1;
        }
        if (strcmp(method_name, "lastIndexOf") == 0 && this_obj && arg_count >= 1) {
            const char *hay = this_obj->str_buf ? this_obj->str_buf : "";
            const char *ndl = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                              ? art_obj_get_string(args[0].v.l) : NULL;
            size_t hlen = this_obj->str_len;
            int32_t from = (arg_count >= 2) ? args[1].v.i : (int32_t)hlen;
            int32_t res = -1;
            if (ndl && from >= 0) {
                size_t nlen = strlen(ndl);
                if (nlen == 0) {
                    res = (from > (int32_t)hlen) ? (int32_t)hlen : from;
                } else if (nlen <= hlen) {
                    int32_t start = (from > (int32_t)(hlen - nlen)) ? (int32_t)(hlen - nlen) : from;
                    for (int32_t i = start; i >= 0; i--) {
                        if (memcmp(hay + i, ndl, nlen) == 0) { res = i; break; }
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(res);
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
            char ctmp[4];
            const char *s;
            if (method_sig && strncmp(method_sig, "(Z)", 3) == 0) s = args[0].v.i ? "true" : "false";
            else if (method_sig && strncmp(method_sig, "(C)", 3) == 0) {
                utf8_encode_bmp((uint16_t)(args[0].v.i & 0xFFFF), ctmp);
                s = ctmp;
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
            if (out_ret) *out_ret = art_val_int(utf8_utf16_len(s, strlen(s)));
            return 1;
        }
        if (strcmp(method_name, "isEmpty") == 0) {
            if (out_ret) *out_ret = art_val_int(s[0] == '\0' ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "charAt") == 0 && arg_count >= 1) {
            size_t blen = strlen(s);
            if (out_ret) *out_ret = art_val_int((int32_t)utf8_utf16_char_at(s, blen, args[0].v.i));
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
        if (strcmp(method_name, "regionMatches") == 0 && arg_count >= 4) {
            int ignore_case = 0;
            int32_t toff = 0, ooff = 0, rlen = 0;
            const char *other = NULL;
            if (arg_count >= 5) {
                ignore_case = args[0].v.i ? 1 : 0;
                toff = args[1].v.i;
                other = (args[2].kind == ART_VAL_OBJECT && args[2].v.l) ? art_obj_get_string(args[2].v.l) : NULL;
                ooff = args[3].v.i;
                rlen = args[4].v.i;
            } else {
                toff = args[0].v.i;
                other = (args[1].kind == ART_VAL_OBJECT && args[1].v.l) ? art_obj_get_string(args[1].v.l) : NULL;
                ooff = args[2].v.i;
                rlen = args[3].v.i;
            }
            int match = 0;
            if (other) {
                int64_t sl = (int64_t)strlen(s);
                int64_t ol = (int64_t)strlen(other);
                if (toff >= 0 && ooff >= 0 &&
                    (int64_t)toff + (int64_t)rlen <= sl &&
                    (int64_t)ooff + (int64_t)rlen <= ol) {
                    match = 1;
                    for (int32_t i = 0; i < rlen; i++) {
                        unsigned char ca = (unsigned char)s[toff + i];
                        unsigned char cb = (unsigned char)other[ooff + i];
                        if (ignore_case) {
                            ca = (unsigned char)tolower(ca);
                            cb = (unsigned char)tolower(cb);
                        }
                        if (ca != cb) { match = 0; break; }
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(match);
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
            if (!pre) {
                art_vm_throw(vm, "Ljava/lang/NullPointerException;", "prefix");
                return 1;
            }
            int32_t off = arg_count > 1 ? args[1].v.i : 0;
            int match = 0;
            if (off == 0) {
                match = strncmp(s, pre, strlen(pre)) == 0;
            } else if (off > 0) {
                size_t len = strlen(s);
                if (off <= utf8_utf16_len(s, len)) {
                    size_t start = utf8_u16_to_byte_off(s, len, off);
                    /* A low-surrogate offset is not the start of its code point. */
                    match = !*pre || (utf8_utf16_len(s, start) == off &&
                                      strncmp(s + start, pre, strlen(pre)) == 0);
                }
            }
            if (out_ret) *out_ret = art_val_int(match);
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
            size_t blen = strlen(s);
            int32_t u16_len = utf8_utf16_len(s, blen);
            int32_t from = (arg_count >= 2) ? args[1].v.i : 0;
            if (from < 0) from = 0;
            int32_t idx = -1;
            if (from <= u16_len) {
                size_t boff = utf8_u16_to_byte_off(s, blen, from);
                if (args[0].kind == ART_VAL_OBJECT) {
                    const char *sub = art_obj_get_string(args[0].v.l);
                    if (sub) {
                        const char *f = strstr(s + boff, sub);
                        if (f) idx = utf8_byte_to_u16_off(s, (size_t)(f - s));
                    }
                } else {
                    uint16_t ch = (uint16_t)(args[0].v.i & 0xFFFF);
                    if (ch != 0) {
                        char nbuf[4];
                        utf8_encode_bmp(ch, nbuf);
                        const char *f = strstr(s + boff, nbuf);
                        if (f) idx = utf8_byte_to_u16_off(s, (size_t)(f - s));
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(idx);
            return 1;
        }
        if (strcmp(method_name, "lastIndexOf") == 0 && arg_count >= 1) {
            size_t blen = strlen(s);
            int32_t u16_len = utf8_utf16_len(s, blen);
            int32_t from = (arg_count >= 2) ? args[1].v.i : u16_len;
            int32_t idx = -1;
            if (from >= 0) {
                size_t max_boff = (from >= u16_len) ? blen : utf8_u16_to_byte_off(s, blen, from);
                const char *ndl = NULL;
                char nbuf[4];
                if (args[0].kind == ART_VAL_OBJECT) {
                    ndl = art_obj_get_string(args[0].v.l);
                    if (ndl && !*ndl) ndl = NULL;
                } else {
                    uint16_t ch = (uint16_t)(args[0].v.i & 0xFFFF);
                    if (ch != 0) {
                        utf8_encode_bmp(ch, nbuf);
                        ndl = nbuf;
                    }
                }
                if (ndl) {
                    const char *p = s, *found = NULL;
                    while ((p = strstr(p, ndl)) != NULL) {
                        if ((size_t)(p - s) > max_boff) break;
                        found = p;
                        p++;
                    }
                    if (found) idx = utf8_byte_to_u16_off(s, (size_t)(found - s));
                }
            }
            if (out_ret) *out_ret = art_val_int(idx);
            return 1;
        }
        if ((strcmp(method_name, "substring") == 0 || strcmp(method_name, "subSequence") == 0) && arg_count >= 1) {
            size_t blen = strlen(s);
            int32_t u16_len = utf8_utf16_len(s, blen);
            int32_t b = args[0].v.i;
            int32_t e = (arg_count >= 2) ? args[1].v.i : u16_len;
            if (b < 0) b = 0;
            if (b > u16_len) b = u16_len;
            if (e < b) e = b;
            if (e > u16_len) e = u16_len;
            size_t boff = utf8_u16_to_byte_off(s, blen, b);
            size_t eoff = utf8_u16_to_byte_off(s, blen, e);
            size_t n = (eoff > boff) ? (eoff - boff) : 0;
            char *sub = (char *)malloc(n + 1);
            if (sub) {
                if (n > 0) memcpy(sub, s + boff, n);
                sub[n] = '\0';
            }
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
            size_t blen = strlen(s);
            int32_t u16_len = utf8_utf16_len(s, blen);
            art_object_t *arr = art_vm_new_array(vm, "C", u16_len);
            const unsigned char *u = (const unsigned char *)s;
            size_t pos = 0;
            int32_t out_i = 0;
            while (pos < blen && out_i < u16_len) {
                int32_t cp = utf8_decode_cp(u, blen, &pos);
                if (cp <= 0xFFFF) {
                    art_array_set(arr, out_i++, art_val_int(cp));
                } else {
                    uint32_t v = (uint32_t)(cp - 0x10000);
                    art_array_set(arr, out_i++, art_val_int((int32_t)(0xD800U | ((v >> 10) & 0x3FFU))));
                    if (out_i < u16_len) {
                        art_array_set(arr, out_i++, art_val_int((int32_t)(0xDC00U | (v & 0x3FFU))));
                    }
                }
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if ((strcmp(method_name, "getChars") == 0 || strcmp(method_name, "getCharsNoCheck") == 0) &&
            arg_count >= 4 && args[2].kind == ART_VAL_OBJECT && args[2].v.l) {
            utf8_copy_u16_range(s, args[0].v.i, args[1].v.i, args[2].v.l, args[3].v.i);
            return 1;
        }
        if (strcmp(method_name, "getBytes") == 0) {
            size_t len = strlen(s);
            art_object_t *arr = art_vm_new_array(vm, "B", (int32_t)len);
            for (size_t i = 0; i < len; i++) art_array_set(arr, (int32_t)i, art_val_int((int8_t)s[i]));
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "codePointAt") == 0 && arg_count >= 1) {
            int32_t cp = utf8_codepoint_at_u16(s, strlen(s), args[0].v.i);
            if (out_ret) *out_ret = art_val_int(cp);
            return 1;
        }
        if (strcmp(method_name, "codePointBefore") == 0 && arg_count >= 1) {
            int32_t cp = utf8_codepoint_before_u16(s, strlen(s), args[0].v.i);
            if (out_ret) *out_ret = art_val_int(cp);
            return 1;
        }
        if (strcmp(method_name, "codePointCount") == 0 && arg_count >= 2) {
            int32_t cnt = utf8_codepoint_count_u16(s, strlen(s), args[0].v.i, args[1].v.i);
            if (out_ret) *out_ret = art_val_int(cnt);
            return 1;
        }
        if (strcmp(method_name, "offsetByCodePoints") == 0 && arg_count >= 2) {
            int oob = 0;
            int32_t res = utf8_offset_by_codepoints_u16(s, strlen(s), args[0].v.i, args[1].v.i, &oob);
            if (oob) {
                art_vm_throw(vm, "Ljava/lang/IndexOutOfBoundsException;", "offsetByCodePoints");
                return 1;
            }
            if (out_ret) *out_ret = art_val_int(res);
            return 1;
        }
        if (strcmp(method_name, "matches") == 0 && arg_count >= 1) {
            const char *re_src = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            int matched = 0;
            if (re_src) {
                char pat[512];
                size_t p = 0;
                pat[p++] = '^';
                pat[p++] = '(';
                for (size_t i = 0; re_src[i] && p + 16 < sizeof(pat); i++) {
                    if (re_src[i] == '\\' && re_src[i + 1] != '\0') {
                        char nc = re_src[i + 1];
                        const char *rep = NULL;
                        if (nc == 'd') rep = "[0-9]";
                        else if (nc == 'w') rep = "[A-Za-z0-9_]";
                        else if (nc == 's') rep = "[[:space:]]";
                        if (rep) {
                            size_t rlen = strlen(rep);
                            memcpy(pat + p, rep, rlen);
                            p += rlen;
                            i++;
                            continue;
                        }
                    }
                    pat[p++] = re_src[i];
                }
                pat[p++] = ')';
                pat[p++] = '$';
                pat[p] = '\0';
                regex_t re;
                if (regcomp(&re, pat, REG_EXTENDED | REG_NOSUB) == 0) {
                    matched = (regexec(&re, s, 0, NULL, 0) == 0) ? 1 : 0;
                    regfree(&re);
                }
            }
            if (out_ret) *out_ret = art_val_int(matched);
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
        if (strcmp(method_name, "hashCode") == 0) {
            if (out_ret) *out_ret = art_val_int(java_string_hash(s));
            return 1;
        }
    }

    /* 2b. java.lang.Character */
    if (strcmp(class_desc, "Ljava/lang/Character;") == 0) {
        if (libcore_invoke_character(vm, method_name, this_obj, args, arg_count, out_ret)) return 1;
    }

    /* 3. java.lang.System */
    if (strcmp(class_desc, "Ljava/lang/System;") == 0) {
        if (strcmp(method_name, "loadLibrary") == 0 && arg_count >= 1) {
            const char *lib = art_obj_get_string(args[0].v.l);
            if (load_native_lib_with_fallback(vm, lib ? lib : "") != 0) {
                art_vm_throw(vm, "Ljava/lang/UnsatisfiedLinkError;", lib ? lib : "null");
            }
            return 1;
        }
        if (strcmp(method_name, "load") == 0 && arg_count >= 1) {
            const char *path = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                               ? art_obj_get_string(args[0].v.l) : NULL;
            if (load_native_lib_with_fallback(vm, path ? path : "") != 0) {
                art_vm_throw(vm, "Ljava/lang/UnsatisfiedLinkError;", path ? path : "null");
            }
            return 1;
        }
        if (strcmp(method_name, "mapLibraryName") == 0 && arg_count >= 1) {
            const char *name = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                               ? art_obj_get_string(args[0].v.l) : NULL;
            if (!name) {
                if (out_ret) *out_ret = art_val_obj(NULL);
            } else {
                char lbuf[256];
                snprintf(lbuf, sizeof(lbuf), "lib%.240s.so", name);
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, lbuf));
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
            else if (k && strcmp(k, "path.separator") == 0) val = ":";
            else if (k && strcmp(k, "java.io.tmpdir") == 0) val = "data/tmp";
            if (out_ret) *out_ret = art_val_obj(val ? art_vm_new_string(vm, val) : NULL);
            return 1;
        }
        if (strcmp(method_name, "getProperties") == 0) {
            art_value_t pv = art_val_obj(NULL);
            if (art_vm_get_static_field(vm, "Ljava/lang/System;", "__props", &pv) != 0 || !pv.v.l) {
                art_object_t *props = art_vm_new_object(vm, "Ljava/util/Properties;");
                if (props) {
                    static const char *const k_sys_props[][2] = {
                        { "os.name", "Linux" },
                        { "java.vm.name", "Dalvik" },
                        { "java.vm.version", "2.1.0" },
                        { "file.separator", "/" },
                        { "line.separator", "\n" },
                        { "path.separator", ":" },
                        { "user.dir", "/" },
                        { "java.io.tmpdir", "data/tmp" },
                        { "http.agent", "Dalvik/2.1.0 (Linux; U; Android 7.1.2; BB10)" }
                    };
                    for (size_t i = 0; i < sizeof(k_sys_props) / sizeof(k_sys_props[0]); i++) {
                        art_object_t *ko = art_vm_new_string(vm, k_sys_props[i][0]);
                        art_object_t *vo = art_vm_new_string(vm, k_sys_props[i][1]);
                        obj_map_put_kv(props, k_sys_props[i][0], art_val_obj(ko), art_val_obj(vo));
                    }
                    art_object_t *ako = art_vm_new_string(vm, "os.arch");
                    art_object_t *avo = art_vm_new_string(vm, apk_host_abi());
                    obj_map_put_kv(props, "os.arch", art_val_obj(ako), art_val_obj(avo));
                }
                pv = art_val_obj(props);
                art_vm_set_static_field(vm, "Ljava/lang/System;", "__props", pv);
            }
            if (out_ret) *out_ret = pv;
            return 1;
        }
        if (strcmp(method_name, "getenv") == 0) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                const char *k = art_obj_get_string(args[0].v.l);
                const char *v = k ? getenv(k) : NULL;
                if (out_ret) *out_ret = art_val_obj(v ? art_vm_new_string(vm, v) : NULL);
            } else {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/HashMap;"));
            }
            return 1;
        }
        if (strcmp(method_name, "getSecurityManager") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "identityHashCode") == 0 && arg_count >= 1) {
            int32_t hc = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                         ? (int32_t)((uintptr_t)args[0].v.l & 0x7FFFFFFFU) : 0;
            if (out_ret) *out_ret = art_val_int(hc);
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
        if (strcmp(method_name, "loadLibrary") == 0 && arg_count >= 1) {
            const char *lib = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                              ? art_obj_get_string(args[0].v.l) : NULL;
            if (load_native_lib_with_fallback(vm, lib ? lib : "") != 0) {
                art_vm_throw(vm, "Ljava/lang/UnsatisfiedLinkError;", lib ? lib : "null");
            }
            return 1;
        }
        if (strcmp(method_name, "load") == 0 && arg_count >= 1) {
            const char *path = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                               ? art_obj_get_string(args[0].v.l) : NULL;
            if (load_native_lib_with_fallback(vm, path ? path : "") != 0) {
                art_vm_throw(vm, "Ljava/lang/UnsatisfiedLinkError;", path ? path : "null");
            }
            return 1;
        }
        if (strcmp(method_name, "exec") == 0) {
            art_vm_throw(vm, "Ljava/io/IOException;", "exec not permitted in BB10 sandbox");
            return 1;
        }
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
        if (strcmp(method_name, "join") == 0 && arg_count >= 2) {
            const char *delim = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                ? art_obj_get_string(args[0].v.l) : "";
            if (!delim) delim = "";
            art_object_t *sb = art_vm_new_object(vm, "Ljava/lang/StringBuilder;");
            art_object_t *tokens = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            if (sb && tokens) {
                if (tokens->kind == ART_OBJ_ARRAY) {
                    for (int32_t i = 0; i < tokens->array_len; i++) {
                        if (i > 0) sb_append_cstr(sb, delim);
                        sb_append_cstr(sb, val_to_cstr(vm, &tokens->array_data[i], tmp, sizeof(tmp)));
                    }
                } else {
                    art_value_t itv = art_val_obj(NULL);
                    if (art_vm_invoke_resolved(vm, tokens->class_desc, "iterator",
                                               "()Ljava/util/Iterator;",
                                               tokens, NULL, 0, 0, &itv) == 0 &&
                        !vm->pending_exception &&
                        itv.kind == ART_VAL_OBJECT && itv.v.l) {
                        art_object_t *it = itv.v.l;
                        int first = 1;
                        int guard = 0;
                        while (guard++ < 100000) {
                            art_value_t hnv = art_val_int(0);
                            if (art_vm_invoke_resolved(vm, it->class_desc, "hasNext", "()Z",
                                                       it, NULL, 0, 0, &hnv) != 0 ||
                                vm->pending_exception || !hnv.v.i) {
                                break;
                            }
                            art_value_t nv = art_val_obj(NULL);
                            if (art_vm_invoke_resolved(vm, it->class_desc, "next", "()Ljava/lang/Object;",
                                                       it, NULL, 0, 0, &nv) != 0 ||
                                vm->pending_exception) {
                                break;
                            }
                            if (!first) sb_append_cstr(sb, delim);
                            first = 0;
                            sb_append_cstr(sb, val_to_cstr(vm, &nv, tmp, sizeof(tmp)));
                        }
                    } else if (tokens->map_count > 0 && tokens->map_vals) {
                        vm->pending_exception = NULL;
                        for (size_t i = 0; i < tokens->map_count; i++) {
                            if (i > 0) sb_append_cstr(sb, delim);
                            sb_append_cstr(sb, val_to_cstr(vm, &tokens->map_vals[i], tmp, sizeof(tmp)));
                        }
                    }
                }
            }
            const char *res = (sb && sb->str_buf) ? sb->str_buf : "";
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, res));
            return 1;
        }
        if (strcmp(method_name, "split") == 0 && arg_count >= 2) {
            const char *s = (args[0].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[0].v.l) : NULL;
            const char *expr = (args[1].kind == ART_VAL_OBJECT) ? art_obj_get_string(args[1].v.l) : NULL;
            if (!s || s[0] == '\0') {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "[Ljava/lang/String;", 0));
                return 1;
            }
            char unesc[4];
            const char *delim = expr;
            if (delim && delim[0] == '\\' && delim[1] != '\0' && delim[2] == '\0') {
                unesc[0] = delim[1];
                unesc[1] = '\0';
                delim = unesc;
            }
            if (!delim || delim[0] == '\0') {
                art_object_t *arr = art_vm_new_array(vm, "[Ljava/lang/String;", 1);
                if (arr) art_array_set(arr, 0, art_val_obj(art_vm_new_string(vm, s)));
                if (out_ret) *out_ret = art_val_obj(arr);
                return 1;
            }
            size_t dlen = strlen(delim);
            int32_t parts = 1;
            for (const char *p = s; (p = strstr(p, delim)) != NULL; p += dlen) parts++;
            art_object_t *arr = art_vm_new_array(vm, "[Ljava/lang/String;", parts);
            if (arr) {
                const char *cur = s;
                for (int32_t idx = 0; idx < parts; idx++) {
                    const char *hit = strstr(cur, delim);
                    size_t plen = hit ? (size_t)(hit - cur) : strlen(cur);
                    char *seg = (char *)malloc(plen + 1);
                    if (seg) {
                        memcpy(seg, cur, plen);
                        seg[plen] = '\0';
                    }
                    art_array_set(arr, idx, art_val_obj(art_vm_new_string(vm, seg ? seg : "")));
                    free(seg);
                    if (!hit) break;
                    cur = hit + dlen;
                }
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/UUID;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            uint64_t msb = (uint64_t)args[0].v.j;
            uint64_t lsb = (uint64_t)args[1].v.j;
            uuid_format_bits(msb, lsb, tmp, sizeof(tmp));
            art_obj_set_field(this_obj, "__msb", art_val_long((int64_t)msb));
            art_obj_set_field(this_obj, "__lsb", art_val_long((int64_t)lsb));
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, tmp)));
            return 1;
        }
        if (strcmp(method_name, "randomUUID") == 0) {
            art_object_t *u = art_vm_new_object(vm, "Ljava/util/UUID;");
            uint64_t msb = ((uint64_t)(uint32_t)rand() << 32) ^
                           ((uint64_t)(uint32_t)rand() << 16) ^ (uint64_t)(uint32_t)rand();
            uint64_t lsb = ((uint64_t)(uint32_t)rand() << 32) ^
                           ((uint64_t)(uint32_t)rand() << 16) ^ (uint64_t)(uint32_t)rand();
            msb = (msb & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
            lsb = (lsb & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
            uuid_format_bits(msb, lsb, tmp, sizeof(tmp));
            art_obj_set_field(u, "__msb", art_val_long((int64_t)msb));
            art_obj_set_field(u, "__lsb", art_val_long((int64_t)lsb));
            art_obj_set_field(u, "__text", art_val_obj(art_vm_new_string(vm, tmp)));
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
        if (strcmp(method_name, "fromString") == 0 && arg_count >= 1) {
            const char *s = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_object_t *u = art_vm_new_object(vm, "Ljava/util/UUID;");
            uint64_t msb = 0, lsb = 0;
            if (s) {
                int nib = 0;
                for (size_t i = 0; s[i] && nib < 32; i++) {
                    int hv = -1;
                    if (s[i] >= '0' && s[i] <= '9') hv = s[i] - '0';
                    else if (s[i] >= 'a' && s[i] <= 'f') hv = 10 + (s[i] - 'a');
                    else if (s[i] >= 'A' && s[i] <= 'F') hv = 10 + (s[i] - 'A');
                    if (hv >= 0) {
                        if (nib < 16) msb = (msb << 4) | (uint64_t)hv;
                        else lsb = (lsb << 4) | (uint64_t)hv;
                        nib++;
                    }
                }
            }
            uuid_format_bits(msb, lsb, tmp, sizeof(tmp));
            art_obj_set_field(u, "__msb", art_val_long((int64_t)msb));
            art_obj_set_field(u, "__lsb", art_val_long((int64_t)lsb));
            art_obj_set_field(u, "__text", art_val_obj(art_vm_new_string(vm, (s && *s) ? s : tmp)));
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
        if (strcmp(method_name, "getMostSignificantBits") == 0 && this_obj) {
            art_value_t v = art_val_long(0);
            art_obj_get_field(this_obj, "__msb", &v);
            if (out_ret) *out_ret = art_val_long(v.v.j);
            return 1;
        }
        if (strcmp(method_name, "getLeastSignificantBits") == 0 && this_obj) {
            art_value_t v = art_val_long(0);
            art_obj_get_field(this_obj, "__lsb", &v);
            if (out_ret) *out_ret = art_val_long(v.v.j);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0 && this_obj) {
            art_value_t tv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__text", &tv) == 0 && tv.v.l) {
                if (out_ret) *out_ret = tv;
            } else {
                art_value_t mv = art_val_long(0), lv = art_val_long(0);
                art_obj_get_field(this_obj, "__msb", &mv);
                art_obj_get_field(this_obj, "__lsb", &lv);
                uuid_format_bits((uint64_t)mv.v.j, (uint64_t)lv.v.j, tmp, sizeof(tmp));
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            }
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && this_obj && arg_count >= 1) {
            int eq = 0;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                strcmp(args[0].v.l->class_desc, "Ljava/util/UUID;") == 0) {
                art_value_t m1 = art_val_long(0), l1 = art_val_long(0);
                art_value_t m2 = art_val_long(0), l2 = art_val_long(0);
                art_obj_get_field(this_obj, "__msb", &m1);
                art_obj_get_field(this_obj, "__lsb", &l1);
                art_obj_get_field(args[0].v.l, "__msb", &m2);
                art_obj_get_field(args[0].v.l, "__lsb", &l2);
                eq = (m1.v.j == m2.v.j && l1.v.j == l2.v.j) ? 1 : 0;
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
        if (strcmp(method_name, "hashCode") == 0 && this_obj) {
            art_value_t mv = art_val_long(0), lv = art_val_long(0);
            art_obj_get_field(this_obj, "__msb", &mv);
            art_obj_get_field(this_obj, "__lsb", &lv);
            uint64_t h = (uint64_t)mv.v.j ^ (uint64_t)lv.v.j;
            if (out_ret) *out_ret = art_val_int((int32_t)((h >> 32) ^ (h & 0xFFFFFFFFULL)));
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

    /* 5. Boxed primitives: Number, Integer, Long, Float, Double, Boolean */
    if ((strcmp(method_name, "intValue") == 0 || strcmp(method_name, "longValue") == 0 ||
         strcmp(method_name, "floatValue") == 0 || strcmp(method_name, "doubleValue") == 0 ||
         strcmp(method_name, "shortValue") == 0 || strcmp(method_name, "byteValue") == 0) &&
        this_obj &&
        (strcmp(class_desc, "Ljava/lang/Number;") == 0 ||
         art_obj_is_instance_of(vm, this_obj, "Ljava/lang/Number;")) &&
        !art_vm_has_non_peer_boot_override(vm, this_obj->class_desc, method_name, method_sig)) {
        if (this_obj) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(this_obj, "value", &fv);
            double dv = 0.0;
            int64_t jv = 0;
            if (fv.kind == ART_VAL_LONG) { jv = fv.v.j; dv = (double)fv.v.j; }
            else if (fv.kind == ART_VAL_FLOAT) { jv = (int64_t)fv.v.f; dv = (double)fv.v.f; }
            else if (fv.kind == ART_VAL_DOUBLE) { jv = (int64_t)fv.v.d; dv = fv.v.d; }
            else { jv = (int64_t)fv.v.i; dv = (double)fv.v.i; }
            if (out_ret) {
                if (strcmp(method_name, "longValue") == 0) *out_ret = art_val_long(jv);
                else if (strcmp(method_name, "floatValue") == 0) *out_ret = art_val_float((float)dv);
                else if (strcmp(method_name, "doubleValue") == 0) *out_ret = art_val_double(dv);
                else if (strcmp(method_name, "shortValue") == 0) *out_ret = art_val_int((int16_t)jv);
                else if (strcmp(method_name, "byteValue") == 0) *out_ret = art_val_int((int8_t)jv);
                else *out_ret = art_val_int((int32_t)jv);
            }
            return 1;
        }
    }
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
            if (arg_count >= 2 && args[1].v.i == 16) {
                snprintf(tmp, sizeof(tmp), "%x", (unsigned int)iv);
            } else {
                snprintf(tmp, sizeof(tmp), "%d", iv);
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            return 1;
        }
        if (strcmp(method_name, "toHexString") == 0 && arg_count >= 1) {
            snprintf(tmp, sizeof(tmp), "%x", (unsigned int)args[0].v.i);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            return 1;
        }
        if (strcmp(method_name, "toOctalString") == 0 && arg_count >= 1) {
            snprintf(tmp, sizeof(tmp), "%o", (unsigned int)args[0].v.i);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            return 1;
        }
        if (strcmp(method_name, "toUnsignedString") == 0 && arg_count >= 1) {
            snprintf(tmp, sizeof(tmp), "%u", (unsigned int)args[0].v.i);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            return 1;
        }
        if (strcmp(method_name, "toBinaryString") == 0 && arg_count >= 1) {
            uint32_t u = (uint32_t)args[0].v.i;
            char bbuf[40];
            int bp = 0;
            if (u == 0) {
                bbuf[bp++] = '0';
            } else {
                int started = 0;
                for (int bit = 31; bit >= 0; bit--) {
                    if ((u >> bit) & 1U) { started = 1; bbuf[bp++] = '1'; }
                    else if (started) { bbuf[bp++] = '0'; }
                }
            }
            bbuf[bp] = '\0';
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, bbuf));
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
        if (strcmp(method_name, "hashCode") == 0) {
            int32_t iv = 0;
            if (arg_count >= 1) iv = args[0].v.i;
            else if (this_obj) {
                art_value_t fv = art_val_int(0);
                if (art_obj_get_field(this_obj, "value", &fv) == 0) iv = fv.v.i;
            }
            if (out_ret) *out_ret = art_val_int(iv);
            return 1;
        }
        if (strcmp(method_name, "numberOfTrailingZeros") == 0 && arg_count >= 1) {
            uint32_t u = (uint32_t)args[0].v.i;
            if (out_ret) *out_ret = art_val_int(u == 0 ? 32 : __builtin_ctz(u));
            return 1;
        }
        if (strcmp(method_name, "numberOfLeadingZeros") == 0 && arg_count >= 1) {
            uint32_t u = (uint32_t)args[0].v.i;
            if (out_ret) *out_ret = art_val_int(u == 0 ? 32 : __builtin_clz(u));
            return 1;
        }
        if (strcmp(method_name, "bitCount") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(__builtin_popcount((uint32_t)args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "highestOneBit") == 0 && arg_count >= 1) {
            uint32_t u = (uint32_t)args[0].v.i;
            int32_t r = u ? (int32_t)(1U << (31 - __builtin_clz(u))) : 0;
            if (out_ret) *out_ret = art_val_int(r);
            return 1;
        }
        if (strcmp(method_name, "lowestOneBit") == 0 && arg_count >= 1) {
            uint32_t u = (uint32_t)args[0].v.i;
            if (out_ret) *out_ret = art_val_int((int32_t)(u & (0U - u)));
            return 1;
        }
        if ((strcmp(method_name, "rotateLeft") == 0 || strcmp(method_name, "rotateRight") == 0) &&
            arg_count >= 2) {
            uint32_t u = (uint32_t)args[0].v.i;
            uint32_t s = (uint32_t)args[1].v.i & 31U;
            if (strcmp(method_name, "rotateRight") == 0 && s != 0) s = 32U - s;
            uint32_t r = (s == 0) ? u : ((u << s) | (u >> (32U - s)));
            if (out_ret) *out_ret = art_val_int((int32_t)r);
            return 1;
        }
        if (strcmp(method_name, "reverseBytes") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int((int32_t)__builtin_bswap32((uint32_t)args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "signum") == 0 && arg_count >= 1) {
            int32_t v = args[0].v.i;
            if (out_ret) *out_ret = art_val_int((v > 0) - (v < 0));
            return 1;
        }
        if (strcmp(method_name, "compare") == 0 && arg_count >= 2) {
            int32_t a = args[0].v.i, b = args[1].v.i;
            if (out_ret) *out_ret = art_val_int((a > b) - (a < b));
            return 1;
        }
        if (strcmp(method_name, "compareTo") == 0 && this_obj && arg_count >= 1) {
            art_value_t fv1 = art_val_int(0);
            art_obj_get_field(this_obj, "value", &fv1);
            int32_t a = fv1.v.i, b = args[0].v.i;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t fv2 = art_val_int(0);
                art_obj_get_field(args[0].v.l, "value", &fv2);
                b = fv2.v.i;
            }
            if (out_ret) *out_ret = art_val_int((a > b) - (a < b));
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
        if (strcmp(method_name, "compareTo") == 0 && this_obj && arg_count >= 1) {
            art_value_t fv1 = art_val_long(0);
            art_obj_get_field(this_obj, "value", &fv1);
            int cmp = 0;
            if (strcmp(class_desc, "Ljava/lang/Long;") == 0) {
                int64_t a = fv1.v.j, b = args[0].v.j;
                if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                    art_value_t fv2 = art_val_long(0);
                    art_obj_get_field(args[0].v.l, "value", &fv2);
                    b = fv2.v.j;
                }
                cmp = (a > b) - (a < b);
            } else {
                double a = val_to_double(&fv1);
                double b = val_to_double(&args[0]);
                cmp = (a > b) - (a < b);
            }
            if (out_ret) *out_ret = art_val_int(cmp);
            return 1;
        }
        if (strcmp(method_name, "compare") == 0 && arg_count >= 2) {
            int cmp = 0;
            if (strcmp(class_desc, "Ljava/lang/Float;") == 0) {
                float f1 = args[0].v.f, f2 = args[1].v.f;
                if (f1 < f2) cmp = -1;
                else if (f1 > f2) cmp = 1;
                else {
                    int32_t b1 = 0x7FC00000, b2 = 0x7FC00000;
                    if (!isnan(f1)) memcpy(&b1, &f1, sizeof(b1));
                    if (!isnan(f2)) memcpy(&b2, &f2, sizeof(b2));
                    cmp = (b1 > b2) - (b1 < b2);
                }
            } else if (strcmp(class_desc, "Ljava/lang/Double;") == 0) {
                double d1 = args[0].v.d, d2 = args[1].v.d;
                if (d1 < d2) cmp = -1;
                else if (d1 > d2) cmp = 1;
                else {
                    int64_t b1 = 0x7FF8000000000000LL, b2 = 0x7FF8000000000000LL;
                    if (!isnan(d1)) memcpy(&b1, &d1, sizeof(b1));
                    if (!isnan(d2)) memcpy(&b2, &d2, sizeof(b2));
                    cmp = (b1 > b2) - (b1 < b2);
                }
            } else if (strcmp(class_desc, "Ljava/lang/Long;") == 0) {
                int64_t a = args[0].v.j, b = args[1].v.j;
                cmp = (a > b) - (a < b);
            } else {
                int a = (args[0].v.i != 0) ? 1 : 0;
                int b = (args[1].v.i != 0) ? 1 : 0;
                cmp = a - b;
            }
            if (out_ret) *out_ret = art_val_int(cmp);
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
        if ((strcmp(method_name, "floatToIntBits") == 0 ||
             strcmp(method_name, "floatToRawIntBits") == 0) && arg_count >= 1) {
            float fv = args[0].v.f;
            int32_t bits = 0;
            if (strcmp(method_name, "floatToIntBits") == 0 && isnan(fv)) {
                bits = 0x7FC00000;
            } else {
                memcpy(&bits, &fv, sizeof(bits));
            }
            if (out_ret) *out_ret = art_val_int(bits);
            return 1;
        }
        if (strcmp(method_name, "intBitsToFloat") == 0 && arg_count >= 1) {
            int32_t bits = args[0].v.i;
            float fv = 0.0f;
            memcpy(&fv, &bits, sizeof(fv));
            if (out_ret) *out_ret = art_val_float(fv);
            return 1;
        }
        if ((strcmp(method_name, "doubleToLongBits") == 0 ||
             strcmp(method_name, "doubleToRawLongBits") == 0) && arg_count >= 1) {
            double dv = args[0].v.d;
            int64_t bits = 0;
            if (strcmp(method_name, "doubleToLongBits") == 0 && isnan(dv)) {
                bits = 0x7FF8000000000000LL;
            } else {
                memcpy(&bits, &dv, sizeof(bits));
            }
            if (out_ret) *out_ret = art_val_long(bits);
            return 1;
        }
        if (strcmp(method_name, "longBitsToDouble") == 0 && arg_count >= 1) {
            int64_t bits = args[0].v.j;
            double dv = 0.0;
            memcpy(&dv, &bits, sizeof(dv));
            if (out_ret) *out_ret = art_val_double(dv);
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
        if (strcmp(method_name, "getBoolean") == 0 && strcmp(class_desc, "Ljava/lang/Boolean;") == 0 && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            const char *ev = k ? getenv(k) : NULL;
            int bv = (ev && (strcmp(ev, "true") == 0 || strcmp(ev, "TRUE") == 0)) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(bv);
            return 1;
        }
        if (strcmp(method_name, "getInteger") == 0 && strcmp(class_desc, "Ljava/lang/Integer;") == 0 && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            const char *ev = k ? getenv(k) : NULL;
            long long parsed = 0;
            if (ev && parse_strict_long(ev, 0, &parsed) == 0) {
                art_object_t *io = art_vm_new_object(vm, "Ljava/lang/Integer;");
                if (io) art_obj_set_field(io, "value", art_val_int((int32_t)parsed));
                if (out_ret) *out_ret = art_val_obj(io);
            } else if (arg_count >= 2) {
                if (args[1].kind == ART_VAL_OBJECT) {
                    if (out_ret) *out_ret = args[1];
                } else {
                    art_object_t *io = art_vm_new_object(vm, "Ljava/lang/Integer;");
                    if (io) art_obj_set_field(io, "value", art_val_int(args[1].v.i));
                    if (out_ret) *out_ret = art_val_obj(io);
                }
            } else {
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "toString") == 0) {
            const char *sv = "";
            if (arg_count == 0 && this_obj) {
                art_value_t tv = art_val_obj(this_obj);
                sv = val_to_cstr(vm, &tv, tmp, sizeof(tmp));
            } else if (arg_count >= 1) {
                if (strcmp(class_desc, "Ljava/lang/Boolean;") == 0) {
                    sv = args[0].v.i ? "true" : "false";
                } else if (strcmp(class_desc, "Ljava/lang/Long;") == 0 && arg_count >= 2 && args[1].v.i == 16) {
                    snprintf(tmp, sizeof(tmp), "%llx", (unsigned long long)args[0].v.j);
                    sv = tmp;
                } else {
                    sv = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
                }
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sv));
            return 1;
        }
        if (strcmp(method_name, "hashCode") == 0) {
            art_value_t hv = (arg_count >= 1) ? args[0] : art_val_int(0);
            if (arg_count == 0 && this_obj) art_obj_get_field(this_obj, "value", &hv);
            int32_t h = 0;
            if (strcmp(class_desc, "Ljava/lang/Long;") == 0) {
                uint64_t u = (uint64_t)hv.v.j;
                h = (int32_t)(u ^ (u >> 32));
            } else if (strcmp(class_desc, "Ljava/lang/Boolean;") == 0) {
                h = hv.v.i ? 1231 : 1237;
            } else if (strcmp(class_desc, "Ljava/lang/Float;") == 0) {
                uint32_t b = 0;
                float fv = (hv.kind == ART_VAL_FLOAT) ? hv.v.f : (float)val_to_double(&hv);
                memcpy(&b, &fv, sizeof(b));
                h = (int32_t)b;
            } else if (strcmp(class_desc, "Ljava/lang/Double;") == 0) {
                uint64_t b = 0;
                double dv = val_to_double(&hv);
                memcpy(&b, &dv, sizeof(b));
                h = (int32_t)(b ^ (b >> 32));
            }
            if (out_ret) *out_ret = art_val_int(h);
            return 1;
        }
        if (strcmp(class_desc, "Ljava/lang/Long;") == 0) {
            if (strcmp(method_name, "getLong") == 0 && arg_count >= 1) {
                const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                ? art_obj_get_string(args[0].v.l) : NULL;
                const char *ev = k ? getenv(k) : NULL;
                long long parsed = 0;
                if (ev && parse_strict_long(ev, 0, &parsed) == 0) {
                    art_object_t *lo = art_vm_new_object(vm, "Ljava/lang/Long;");
                    if (lo) art_obj_set_field(lo, "value", art_val_long((int64_t)parsed));
                    if (out_ret) *out_ret = art_val_obj(lo);
                } else if (arg_count >= 2) {
                    if (args[1].kind == ART_VAL_OBJECT) {
                        if (out_ret) *out_ret = args[1];
                    } else {
                        art_object_t *lo = art_vm_new_object(vm, "Ljava/lang/Long;");
                        if (lo) art_obj_set_field(lo, "value", art_val_long(args[1].v.j));
                        if (out_ret) *out_ret = art_val_obj(lo);
                    }
                } else {
                    if (out_ret) *out_ret = art_val_obj(NULL);
                }
                return 1;
            }
            if (strcmp(method_name, "numberOfTrailingZeros") == 0 && arg_count >= 1) {
                uint64_t u = (uint64_t)args[0].v.j;
                if (out_ret) *out_ret = art_val_int(u == 0 ? 64 : __builtin_ctzll(u));
                return 1;
            }
            if (strcmp(method_name, "numberOfLeadingZeros") == 0 && arg_count >= 1) {
                uint64_t u = (uint64_t)args[0].v.j;
                if (out_ret) *out_ret = art_val_int(u == 0 ? 64 : __builtin_clzll(u));
                return 1;
            }
            if (strcmp(method_name, "bitCount") == 0 && arg_count >= 1) {
                if (out_ret) *out_ret = art_val_int(__builtin_popcountll((uint64_t)args[0].v.j));
                return 1;
            }
            if (strcmp(method_name, "highestOneBit") == 0 && arg_count >= 1) {
                uint64_t u = (uint64_t)args[0].v.j;
                int64_t r = u ? (int64_t)(1ULL << (63 - __builtin_clzll(u))) : 0;
                if (out_ret) *out_ret = art_val_long(r);
                return 1;
            }
            if (strcmp(method_name, "lowestOneBit") == 0 && arg_count >= 1) {
                uint64_t u = (uint64_t)args[0].v.j;
                if (out_ret) *out_ret = art_val_long((int64_t)(u & (0ULL - u)));
                return 1;
            }
            if ((strcmp(method_name, "rotateLeft") == 0 || strcmp(method_name, "rotateRight") == 0) &&
                arg_count >= 2) {
                uint64_t u = (uint64_t)args[0].v.j;
                uint32_t s = (uint32_t)args[1].v.i & 63U;
                if (strcmp(method_name, "rotateRight") == 0 && s != 0) s = 64U - s;
                uint64_t r = (s == 0) ? u : ((u << s) | (u >> (64U - s)));
                if (out_ret) *out_ret = art_val_long((int64_t)r);
                return 1;
            }
            if (strcmp(method_name, "reverseBytes") == 0 && arg_count >= 1) {
                if (out_ret) *out_ret = art_val_long((int64_t)__builtin_bswap64((uint64_t)args[0].v.j));
                return 1;
            }
            if (strcmp(method_name, "signum") == 0 && arg_count >= 1) {
                int64_t v = args[0].v.j;
                if (out_ret) *out_ret = art_val_int((v > 0) - (v < 0));
                return 1;
            }
            if (strcmp(method_name, "compare") == 0 && arg_count >= 2) {
                int64_t a = args[0].v.j, b = args[1].v.j;
                if (out_ret) *out_ret = art_val_int((a > b) - (a < b));
                return 1;
            }
            if (strcmp(method_name, "toHexString") == 0 && arg_count >= 1) {
                snprintf(tmp, sizeof(tmp), "%llx", (unsigned long long)args[0].v.j);
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
                return 1;
            }
            if (strcmp(method_name, "toOctalString") == 0 && arg_count >= 1) {
                snprintf(tmp, sizeof(tmp), "%llo", (unsigned long long)args[0].v.j);
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
                return 1;
            }
            if (strcmp(method_name, "toUnsignedString") == 0 && arg_count >= 1) {
                snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)args[0].v.j);
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
                return 1;
            }
            if (strcmp(method_name, "toBinaryString") == 0 && arg_count >= 1) {
                uint64_t u = (uint64_t)args[0].v.j;
                char bbuf[72];
                int bp = 0;
                if (u == 0) {
                    bbuf[bp++] = '0';
                } else {
                    int started = 0;
                    for (int bit = 63; bit >= 0; bit--) {
                        if ((u >> bit) & 1ULL) { started = 1; bbuf[bp++] = '1'; }
                        else if (started) { bbuf[bp++] = '0'; }
                    }
                }
                bbuf[bp] = '\0';
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, bbuf));
                return 1;
            }
        }
    }
    return 0;
}

static __attribute__((noinline)) int collection_val_equals(art_vm_t *vm,
                                                           const art_value_t *a,
                                                           const art_value_t *b) {
    if (!a || !b) return 0;
    if (a->kind == ART_VAL_OBJECT && b->kind == ART_VAL_OBJECT) {
        if (a->v.l == b->v.l) return 1;
        if (!a->v.l || !b->v.l) return 0;
    }
    char ba[128], bb[128];
    const char *sa = val_to_cstr(vm, a, ba, sizeof(ba));
    const char *sb = val_to_cstr(vm, b, bb, sizeof(bb));
    return strcmp(sa, sb) == 0;
}

static __attribute__((noinline)) void fill_random_bytes(uint8_t *dst, size_t n) {
    if (!dst || n == 0) return;
    size_t got = 0;
    FILE *ur = fopen("/dev/urandom", "rb");
    if (ur) {
        got = fread(dst, 1, n, ur);
        fclose(ur);
    }
    if (got < n) {
        static uint64_t s = 0;
        if (s == 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            s = ((uint64_t)ts.tv_sec << 32) ^ (uint64_t)ts.tv_nsec ^ (uintptr_t)dst ^ 0x9E3779B97F4A7C15ULL;
            if (s == 0) s = 0x2545F4914F6CDD1DULL;
        }
        for (size_t i = got; i < n; i++) {
            s ^= s >> 12;
            s ^= s << 25;
            s ^= s >> 27;
            dst[i] = (uint8_t)((s * 0x2545F4914F6CDD1DULL) >> 56);
        }
    }
}

static __attribute__((noinline)) int libcore_invoke_collections(art_vm_t *vm,
                                                                const char *class_desc,
                                                                const char *method_name,
                                                                const char *method_sig,
                                                                art_object_t *this_obj,
                                                                const art_value_t *args,
                                                                int arg_count,
                                                                art_value_t *out_ret) {
    char tmp[128];
    (void)method_sig;

    if (this_obj && (strcmp(this_obj->class_desc, "Ljava/util/Collections$EmptyList;") == 0 ||
                     strcmp(this_obj->class_desc, "Ljava/util/Collections$EmptySet;") == 0)) {
        if (strcmp(method_name, "isEmpty") == 0 || strcmp(method_name, "size") == 0) {
            if (out_ret) *out_ret = art_val_int(strcmp(method_name, "isEmpty") == 0);
            return 1;
        }
        if (strcmp(method_name, "add") == 0 || strcmp(method_name, "set") == 0 ||
            (strcmp(method_name, "addAll") == 0 && arg_count && args[arg_count-1].kind == ART_VAL_OBJECT &&
             args[arg_count-1].v.l && args[arg_count-1].v.l->map_count)) {
            art_vm_throw(vm, "Ljava/lang/UnsupportedOperationException;", method_name);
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
        strcmp(class_desc, "Ljava/util/AbstractCollection;") == 0 ||
        strcmp(class_desc, "Ljava/util/AbstractList;") == 0 ||
        strcmp(class_desc, "Ljava/util/AbstractSet;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/CopyOnWriteArrayList;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/CopyOnWriteArraySet;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ConcurrentLinkedQueue;") == 0 ||
        strcmp(class_desc, "Ljava/util/Set;") == 0 ||
        strcmp(class_desc, "Ljava/util/Collection;") == 0 ||
        strcmp(class_desc, "Ljava/util/List;") == 0 ||
        (this_obj && (art_obj_is_instance_of(vm, this_obj, "Ljava/util/ArrayList;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/HashSet;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/TreeSet;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/AbstractCollection;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/concurrent/CopyOnWriteArrayList;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/LinkedList;")))) {
        if (strcmp(method_name, "<init>") == 0) {
            if (this_obj && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT &&
                args[0].v.l && args[0].v.l->map_count > 0 &&
                (!args[0].v.l->map_keys || args[0].v.l->map_keys[0] == NULL)) {
                art_object_t *src = args[0].v.l;
                for (size_t i = 0; i < src->map_count; i++) obj_list_add(this_obj, src->map_vals[i]);
            }
            return 1;
        }
        if (strcmp(method_name, "push") == 0 && this_obj && arg_count >= 1) {
            obj_list_add(this_obj, args[0]);
            if (out_ret) {
                if (strcmp(class_desc, "Ljava/util/Stack;") == 0 ||
                    strcmp(this_obj->class_desc, "Ljava/util/Stack;") == 0) {
                    *out_ret = args[0];
                } else {
                    *out_ret = art_val_int(1);
                }
            }
            return 1;
        }
        if ((strcmp(method_name, "addFirst") == 0 || strcmp(method_name, "offerFirst") == 0) &&
            this_obj && arg_count >= 1) {
            obj_list_add(this_obj, args[0]);
            if (this_obj->map_count > 1) {
                memmove(&this_obj->map_vals[1], &this_obj->map_vals[0],
                        (this_obj->map_count - 1) * sizeof(art_value_t));
                this_obj->map_vals[0] = args[0];
            }
            if (out_ret && strcmp(method_name, "offerFirst") == 0) *out_ret = art_val_int(1);
            return 1;
        }
        if ((strcmp(method_name, "add") == 0 || strcmp(method_name, "addLast") == 0 ||
             strcmp(method_name, "offerLast") == 0 || strcmp(method_name, "offer") == 0) &&
            this_obj && arg_count >= 1) {
            obj_list_add(this_obj, args[arg_count - 1]);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "addIfAbsent") == 0 && this_obj && arg_count >= 1) {
            int present = 0;
            const art_value_t cand = args[0];
            const char *cand_str = (cand.kind == ART_VAL_OBJECT && cand.v.l) ? art_obj_get_string(cand.v.l) : NULL;
            for (size_t i = 0; i < this_obj->map_count; i++) {
                const art_value_t cur = this_obj->map_vals[i];
                if (cur.kind != cand.kind) continue;
                if (cand.kind == ART_VAL_OBJECT) {
                    if (cur.v.l == cand.v.l) { present = 1; break; }
                    if (cand_str && cur.v.l) {
                        const char *cur_str = art_obj_get_string(cur.v.l);
                        if (cur_str && strcmp(cur_str, cand_str) == 0) { present = 1; break; }
                    }
                } else if (cur.v.j == cand.v.j) {
                    present = 1;
                    break;
                }
            }
            if (!present) obj_list_add(this_obj, cand);
            if (out_ret) *out_ret = art_val_int(present ? 0 : 1);
            return 1;
        }
        if (strcmp(method_name, "pop") == 0 && this_obj) {
            int is_stack = (strcmp(class_desc, "Ljava/util/Stack;") == 0 ||
                            strcmp(this_obj->class_desc, "Ljava/util/Stack;") == 0);
            if (this_obj->map_count == 0) {
                art_vm_throw(vm, is_stack ? "Ljava/util/EmptyStackException;" : "Ljava/util/NoSuchElementException;",
                             "empty");
                return 1;
            }
            art_value_t val;
            if (is_stack) {
                val = this_obj->map_vals[this_obj->map_count - 1];
                this_obj->map_count--;
            } else {
                val = this_obj->map_vals[0];
                for (size_t i = 1; i < this_obj->map_count; i++) {
                    this_obj->map_vals[i - 1] = this_obj->map_vals[i];
                }
                this_obj->map_count--;
            }
            if (out_ret) *out_ret = val;
            return 1;
        }
        if (strcmp(method_name, "empty") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int(this_obj->map_count == 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "search") == 0 && this_obj && arg_count >= 1) {
            const char *needle = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            int32_t found = -1;
            for (size_t rev = 0; rev < this_obj->map_count; rev++) {
                size_t idx = this_obj->map_count - 1 - rev;
                char b2[128];
                if ((args[0].kind == ART_VAL_OBJECT && this_obj->map_vals[idx].kind == ART_VAL_OBJECT &&
                     this_obj->map_vals[idx].v.l == args[0].v.l) ||
                    strcmp(val_to_cstr(vm, &this_obj->map_vals[idx], b2, sizeof(b2)), needle) == 0) {
                    found = (int32_t)(rev + 1);
                    break;
                }
            }
            if (out_ret) *out_ret = art_val_int(found);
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
        if (strcmp(method_name, "set") == 0 && this_obj && arg_count >= 2) {
            int32_t idx = args[0].v.i;
            art_value_t prev = art_val_obj(NULL);
            if (idx >= 0 && (size_t)idx < this_obj->map_count) {
                prev = this_obj->map_vals[idx];
                this_obj->map_vals[idx] = args[1];
            }
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if (strcmp(method_name, "peek") == 0 && this_obj) {
            int is_stack = (strcmp(class_desc, "Ljava/util/Stack;") == 0 ||
                            strcmp(this_obj->class_desc, "Ljava/util/Stack;") == 0);
            if (is_stack) {
                if (this_obj->map_count == 0) {
                    art_vm_throw(vm, "Ljava/util/EmptyStackException;", "empty");
                    return 1;
                }
                if (out_ret) *out_ret = this_obj->map_vals[this_obj->map_count - 1];
            } else {
                if (out_ret) *out_ret = (this_obj->map_count > 0) ? this_obj->map_vals[0] : art_val_obj(NULL);
            }
            return 1;
        }
        if ((strcmp(method_name, "getFirst") == 0 || strcmp(method_name, "peekFirst") == 0) && this_obj) {
            if (out_ret) *out_ret = (this_obj->map_count > 0) ? this_obj->map_vals[0] : art_val_obj(NULL);
            return 1;
        }
        if ((strcmp(method_name, "getLast") == 0 || strcmp(method_name, "peekLast") == 0) && this_obj) {
            if (out_ret) *out_ret = (this_obj->map_count > 0) ? this_obj->map_vals[this_obj->map_count - 1] : art_val_obj(NULL);
            return 1;
        }
        if ((strcmp(method_name, "removeLast") == 0 || strcmp(method_name, "pollLast") == 0) && this_obj) {
            art_value_t last = art_val_obj(NULL);
            if (this_obj->map_count > 0) {
                last = this_obj->map_vals[--this_obj->map_count];
            }
            if (out_ret) *out_ret = last;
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
            if (args[0].kind == ART_VAL_OBJECT) {
                int removed_any = 0;
                for (size_t i = 0; i < this_obj->map_count; i++) {
                    if (collection_val_equals(vm, &this_obj->map_vals[i], &args[0])) {
                        for (size_t j = i + 1; j < this_obj->map_count; j++) {
                            this_obj->map_vals[j - 1] = this_obj->map_vals[j];
                        }
                        this_obj->map_count--;
                        removed_any = 1;
                        break;
                    }
                }
                if (out_ret) *out_ret = art_val_int(removed_any);
                return 1;
            }
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if ((strcmp(method_name, "removeAll") == 0 ||
             strcmp(method_name, "retainAll") == 0 ||
             strcmp(method_name, "containsAll") == 0) && this_obj && arg_count >= 1) {
            art_object_t *other = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            if (strcmp(method_name, "containsAll") == 0) {
                int all_found = 1;
                if (other) {
                    for (size_t j = 0; j < other->map_count; j++) {
                        int found = 0;
                        for (size_t i = 0; i < this_obj->map_count; i++) {
                            if (collection_val_equals(vm, &this_obj->map_vals[i], &other->map_vals[j])) {
                                found = 1;
                                break;
                            }
                        }
                        if (!found) { all_found = 0; break; }
                    }
                }
                if (out_ret) *out_ret = art_val_int(all_found);
                return 1;
            }
            int is_remove = (strcmp(method_name, "removeAll") == 0);
            int modified = 0;
            size_t w = 0;
            for (size_t i = 0; i < this_obj->map_count; i++) {
                int in_other = 0;
                if (other) {
                    for (size_t j = 0; j < other->map_count; j++) {
                        if (collection_val_equals(vm, &this_obj->map_vals[i], &other->map_vals[j])) {
                            in_other = 1;
                            break;
                        }
                    }
                }
                int keep = is_remove ? !in_other : in_other;
                if (keep) {
                    this_obj->map_vals[w++] = this_obj->map_vals[i];
                } else {
                    modified = 1;
                }
            }
            this_obj->map_count = w;
            if (out_ret) *out_ret = art_val_int(modified);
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
        if (strcmp(method_name, "listIterator") == 0 && this_obj) {
            int32_t pos = (arg_count >= 1) ? args[0].v.i : 0;
            if (pos < 0) pos = 0;
            if ((size_t)pos > this_obj->map_count) pos = (int32_t)this_obj->map_count;
            art_object_t *it = art_vm_new_object(vm, "Ljava/util/ListIterator;");
            art_obj_set_field(it, "__list", art_val_obj(this_obj));
            art_obj_set_field(it, "__pos", art_val_int(pos));
            art_obj_set_field(it, "__lastIdx", art_val_int(-1));
            if (out_ret) *out_ret = art_val_obj(it);
            return 1;
        }
        if (strcmp(method_name, "toArray") == 0 && this_obj) {
            art_object_t *arr = NULL;
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT &&
                args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *tmpl = args[0].v.l;
                if (tmpl->array_len >= (int32_t)this_obj->map_count) {
                    arr = tmpl;
                    if (tmpl->array_len > (int32_t)this_obj->map_count) {
                        art_array_set(arr, (int32_t)this_obj->map_count, art_val_obj(NULL));
                    }
                } else {
                    arr = art_vm_new_array(vm, tmpl->class_desc, (int32_t)this_obj->map_count);
                }
            } else {
                arr = art_vm_new_array(vm, "[Ljava/lang/Object;", (int32_t)this_obj->map_count);
            }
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

    if (strcmp(class_desc, "Ljava/util/ListIterator;") == 0) {
        art_value_t lv = art_val_obj(NULL), pv = art_val_int(0), liv = art_val_int(-1);
        if (this_obj) {
            art_obj_get_field(this_obj, "__list", &lv);
            art_obj_get_field(this_obj, "__pos", &pv);
            art_obj_get_field(this_obj, "__lastIdx", &liv);
        }
        art_object_t *list = (lv.kind == ART_VAL_OBJECT) ? lv.v.l : NULL;
        int32_t pos = pv.v.i;
        if (strcmp(method_name, "hasNext") == 0) {
            int hn = (list && pos >= 0 && (size_t)pos < list->map_count) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(hn);
            return 1;
        }
        if (strcmp(method_name, "next") == 0) {
            art_value_t v = art_val_obj(NULL);
            if (list && pos >= 0 && (size_t)pos < list->map_count) {
                v = list->map_vals[pos];
                art_obj_set_field(this_obj, "__lastIdx", art_val_int(pos));
                art_obj_set_field(this_obj, "__pos", art_val_int(pos + 1));
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "hasPrevious") == 0) {
            int hp = (list && pos > 0 && (size_t)pos <= list->map_count) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(hp);
            return 1;
        }
        if (strcmp(method_name, "previous") == 0) {
            art_value_t v = art_val_obj(NULL);
            if (list && pos > 0 && (size_t)pos <= list->map_count) {
                pos--;
                v = list->map_vals[pos];
                art_obj_set_field(this_obj, "__pos", art_val_int(pos));
                art_obj_set_field(this_obj, "__lastIdx", art_val_int(pos));
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "nextIndex") == 0) {
            if (out_ret) *out_ret = art_val_int(pos);
            return 1;
        }
        if (strcmp(method_name, "previousIndex") == 0) {
            if (out_ret) *out_ret = art_val_int(pos - 1);
            return 1;
        }
        if (strcmp(method_name, "remove") == 0) {
            int32_t li = liv.v.i;
            if (list && li >= 0 && (size_t)li < list->map_count) {
                for (size_t i = (size_t)li + 1; i < list->map_count; i++) {
                    list->map_vals[i - 1] = list->map_vals[i];
                }
                list->map_count--;
                if (li < pos) art_obj_set_field(this_obj, "__pos", art_val_int(pos - 1));
                art_obj_set_field(this_obj, "__lastIdx", art_val_int(-1));
            }
            return 1;
        }
        if (strcmp(method_name, "set") == 0 && arg_count >= 1) {
            int32_t li = liv.v.i;
            if (list && li >= 0 && (size_t)li < list->map_count) {
                list->map_vals[li] = args[0];
            }
            return 1;
        }
        if (strcmp(method_name, "add") == 0 && arg_count >= 1) {
            if (list) {
                int32_t ins = pos;
                if (ins < 0) ins = 0;
                if ((size_t)ins > list->map_count) ins = (int32_t)list->map_count;
                obj_list_add(list, args[0]);
                if ((size_t)(ins + 1) < list->map_count) {
                    art_value_t added = list->map_vals[list->map_count - 1];
                    memmove(&list->map_vals[ins + 1], &list->map_vals[ins],
                            (list->map_count - 1 - (size_t)ins) * sizeof(art_value_t));
                    list->map_vals[ins] = added;
                }
                art_obj_set_field(this_obj, "__pos", art_val_int(ins + 1));
                art_obj_set_field(this_obj, "__lastIdx", art_val_int(-1));
            }
            return 1;
        }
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
            int is_range = (strcmp(method_name, "copyOfRange") == 0);
            art_object_t *src = args[0].v.l;
            int32_t from = (is_range && arg_count >= 3) ? args[1].v.i : 0;
            int32_t to = (is_range && arg_count >= 3) ? args[2].v.i : args[1].v.i;
            int32_t nlen = (to > from) ? (to - from) : 0;
            const char *dst_desc = (src && src->class_desc[0]) ? src->class_desc : "[Ljava/lang/Object;";
            int cls_arg = is_range ? 3 : 2;
            if (arg_count > cls_arg && args[cls_arg].kind == ART_VAL_OBJECT &&
                args[cls_arg].v.l && args[cls_arg].v.l->kind == ART_OBJ_CLASS) {
                art_value_t nv = art_val_obj(NULL);
                if (art_obj_get_field(args[cls_arg].v.l, "name", &nv) == 0 && nv.v.l) {
                    const char *cn = art_obj_get_string(nv.v.l);
                    if (cn && cn[0]) dst_desc = cn;
                }
            }
            art_object_t *dst = art_vm_new_array(vm, dst_desc, nlen);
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
        if (strcmp(method_name, "toString") == 0 && arg_count >= 1) {
            art_object_t *arr = args[0].v.l;
            if (!arr) {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "null"));
                return 1;
            }
            if (arr->kind != ART_OBJ_ARRAY) {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "[]"));
                return 1;
            }
            char abuf[512];
            size_t pos = 0;
            abuf[pos++] = '[';
            for (int32_t i = 0; i < arr->array_len && pos + 32 < sizeof(abuf); i++) {
                if (i > 0) { abuf[pos++] = ','; abuf[pos++] = ' '; }
                const char *es = val_to_cstr(vm, &arr->array_data[i], tmp, sizeof(tmp));
                int n = snprintf(abuf + pos, sizeof(abuf) - pos, "%s", es ? es : "null");
                if (n > 0) pos += ((size_t)n < sizeof(abuf) - pos) ? (size_t)n : (sizeof(abuf) - pos - 1);
            }
            if (pos + 2 < sizeof(abuf)) {
                abuf[pos++] = ']';
                abuf[pos] = '\0';
            } else {
                strcpy(abuf + sizeof(abuf) - 5, "...]");
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, abuf));
            return 1;
        }
        if (strcmp(method_name, "sort") == 0) return 1;
        if (strcmp(method_name, "binarySearch") == 0 && arg_count >= 2) {
            art_object_t *arr = args[0].v.l;
            int32_t from = 0;
            int32_t to = (arr && arr->kind == ART_OBJ_ARRAY) ? arr->array_len : 0;
            int32_t key = args[arg_count - 1].v.i;
            if (arg_count >= 4) {
                from = args[1].v.i;
                to = args[2].v.i;
            }
            if (!arr || arr->kind != ART_OBJ_ARRAY) {
                if (out_ret) *out_ret = art_val_int(-1);
                return 1;
            }
            if (from < 0) from = 0;
            if (to > arr->array_len) to = arr->array_len;
            int32_t lo = from;
            int32_t hi = to - 1;
            while (lo <= hi) {
                int32_t mid = lo + (hi - lo) / 2;
                int32_t mv = arr->array_data[mid].v.i;
                if (mv < key) lo = mid + 1;
                else if (mv > key) hi = mid - 1;
                else {
                    if (out_ret) *out_ret = art_val_int(mid);
                    return 1;
                }
            }
            if (out_ret) *out_ret = art_val_int(-lo - 1);
            return 1;
        }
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
        if (strcmp(method_name, "singletonMap") == 0 && arg_count >= 2) {
            art_object_t *m = art_vm_new_object(vm, "Ljava/util/HashMap;");
            if (m) {
                const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
                obj_map_put_kv(m, k, args[0], args[1]);
            }
            if (out_ret) *out_ret = art_val_obj(m);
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
        if (strcmp(method_name, "addAll") == 0 && arg_count >= 2 &&
            args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
            args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
            art_object_t *coll = args[0].v.l;
            art_object_t *arr = args[1].v.l;
            int changed = 0;
            if (arr->kind == ART_OBJ_ARRAY && arr->array_len > 0) {
                for (int32_t i = 0; i < arr->array_len; i++) {
                    art_value_t elem = arr->array_data[i];
                    art_value_t add_ret = art_val_int(0);
                    if (art_vm_invoke_resolved(vm, coll->class_desc, "add", "(Ljava/lang/Object;)Z",
                                               coll, &elem, 1, 0, &add_ret) == 0) {
                        if (add_ret.v.i) changed = 1;
                    } else {
                        obj_list_add(coll, elem);
                        changed = 1;
                    }
                    if (vm->pending_exception) break;
                }
            }
            if (out_ret) *out_ret = art_val_int(changed);
            return 1;
        }
        if (strcmp(method_name, "list") == 0 && arg_count >= 1) {
            art_object_t *al = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            art_object_t *en = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            if (al && en) {
                for (int k = 0; k < 4096; k++) {
                    art_value_t hv = art_val_int(0);
                    if (art_vm_invoke_resolved(vm, en->class_desc, "hasMoreElements", "()Z",
                                               en, NULL, 0, 0, &hv) != 0 ||
                        vm->pending_exception || !hv.v.i) {
                        break;
                    }
                    art_value_t ev = art_val_obj(NULL);
                    if (art_vm_invoke_resolved(vm, en->class_desc, "nextElement", "()Ljava/lang/Object;",
                                               en, NULL, 0, 0, &ev) != 0 ||
                        vm->pending_exception) {
                        break;
                    }
                    obj_list_add(al, ev);
                }
            }
            if (out_ret) *out_ret = art_val_obj(al);
            return 1;
        }
    }

    /* 6b. android.util.SparseLongArray / SparseIntArray / SparseBooleanArray / SparseArray / LongSparseArray (and subclasses) */
    {
        int sp_kind = 0; /* 1=Long, 2=Int, 3=Boolean, 4=Obj, 5=LongSparseArray (64-bit key -> Obj) */
        if (strcmp(class_desc, "Landroid/util/SparseLongArray;") == 0 ||
            (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/util/SparseLongArray;"))) sp_kind = 1;
        else if (strcmp(class_desc, "Landroid/util/SparseIntArray;") == 0 ||
                 (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/util/SparseIntArray;"))) sp_kind = 2;
        else if (strcmp(class_desc, "Landroid/util/SparseBooleanArray;") == 0 ||
                 (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/util/SparseBooleanArray;"))) sp_kind = 3;
        else if (strcmp(class_desc, "Landroid/util/SparseArray;") == 0 ||
                 (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/util/SparseArray;"))) sp_kind = 4;
        else if (strcmp(class_desc, "Landroid/util/LongSparseArray;") == 0 ||
                 strcmp(class_desc, "Landroidx/collection/LongSparseArray;") == 0 ||
                 (this_obj && (art_obj_is_instance_of(vm, this_obj, "Landroid/util/LongSparseArray;") ||
                               art_obj_is_instance_of(vm, this_obj, "Landroidx/collection/LongSparseArray;")))) sp_kind = 5;

        if (sp_kind != 0) {
            if (strcmp(method_name, "<init>") == 0) return 1;
            if (strcmp(method_name, "get") == 0 && this_obj && arg_count >= 1) {
                size_t pos = 0;
                int found = (sp_kind == 5)
                            ? sparse_longkey_find(this_obj, args[0].v.j, &pos)
                            : sparse_long_find(this_obj, args[0].v.i, &pos);
                if (out_ret) {
                    if (found) {
                        *out_ret = this_obj->map_vals[pos];
                    } else if (arg_count >= 2) {
                        *out_ret = args[1];
                    } else if (sp_kind == 1) {
                        *out_ret = art_val_long(0LL);
                    } else if (sp_kind == 2 || sp_kind == 3) {
                        *out_ret = art_val_int(0);
                    } else {
                        *out_ret = art_val_obj(NULL);
                    }
                }
                return 1;
            }
            if ((strcmp(method_name, "put") == 0 || strcmp(method_name, "append") == 0) &&
                this_obj && arg_count >= 2) {
                art_value_t v = args[1];
                if (sp_kind == 1) v = art_val_long(args[1].v.j);
                else if (sp_kind == 2) v = art_val_int(args[1].v.i);
                else if (sp_kind == 3) v = art_val_int(args[1].v.i ? 1 : 0);
                if (sp_kind == 5) sparse_longkey_put(this_obj, args[0].v.j, v);
                else sparse_intkey_put(this_obj, args[0].v.i, v);
                return 1;
            }
            if ((strcmp(method_name, "delete") == 0 || strcmp(method_name, "remove") == 0) &&
                this_obj && arg_count >= 1) {
                size_t pos = 0;
                int found = (sp_kind == 5)
                            ? sparse_longkey_find(this_obj, args[0].v.j, &pos)
                            : sparse_long_find(this_obj, args[0].v.i, &pos);
                if (found) {
                    if (pos + 1 < this_obj->map_count) {
                        memmove(&this_obj->map_key_objs[pos], &this_obj->map_key_objs[pos + 1],
                                (this_obj->map_count - pos - 1) * sizeof(art_value_t));
                        memmove(&this_obj->map_vals[pos], &this_obj->map_vals[pos + 1],
                                (this_obj->map_count - pos - 1) * sizeof(art_value_t));
                    }
                    this_obj->map_count--;
                }
                return 1;
            }
            if (strcmp(method_name, "removeAt") == 0 && this_obj && arg_count >= 1) {
                int32_t idx = args[0].v.i;
                if (idx >= 0 && (size_t)idx < this_obj->map_count) {
                    size_t pos = (size_t)idx;
                    if (pos + 1 < this_obj->map_count) {
                        memmove(&this_obj->map_key_objs[pos], &this_obj->map_key_objs[pos + 1],
                                (this_obj->map_count - pos - 1) * sizeof(art_value_t));
                        memmove(&this_obj->map_vals[pos], &this_obj->map_vals[pos + 1],
                                (this_obj->map_count - pos - 1) * sizeof(art_value_t));
                    }
                    this_obj->map_count--;
                }
                return 1;
            }
            if (strcmp(method_name, "size") == 0 && this_obj) {
                if (out_ret) *out_ret = art_val_int((int32_t)this_obj->map_count);
                return 1;
            }
            if (strcmp(method_name, "keyAt") == 0 && this_obj && arg_count >= 1) {
                int32_t idx = args[0].v.i;
                if (sp_kind == 5) {
                    int64_t lk = (idx >= 0 && (size_t)idx < this_obj->map_count && this_obj->map_key_objs)
                                 ? this_obj->map_key_objs[idx].v.j : 0LL;
                    if (out_ret) *out_ret = art_val_long(lk);
                } else {
                    int32_t k = (idx >= 0 && (size_t)idx < this_obj->map_count && this_obj->map_key_objs)
                                ? this_obj->map_key_objs[idx].v.i : 0;
                    if (out_ret) *out_ret = art_val_int(k);
                }
                return 1;
            }
            if (strcmp(method_name, "valueAt") == 0 && this_obj && arg_count >= 1) {
                int32_t idx = args[0].v.i;
                if (out_ret) {
                    if (idx >= 0 && (size_t)idx < this_obj->map_count && this_obj->map_vals) {
                        *out_ret = this_obj->map_vals[idx];
                    } else if (sp_kind == 1) {
                        *out_ret = art_val_long(0LL);
                    } else if (sp_kind == 2 || sp_kind == 3) {
                        *out_ret = art_val_int(0);
                    } else {
                        *out_ret = art_val_obj(NULL);
                    }
                }
                return 1;
            }
            if (strcmp(method_name, "setValueAt") == 0 && this_obj && arg_count >= 2) {
                int32_t idx = args[0].v.i;
                if (idx >= 0 && (size_t)idx < this_obj->map_count && this_obj->map_vals) {
                    art_value_t v = args[1];
                    if (sp_kind == 1) v = art_val_long(args[1].v.j);
                    else if (sp_kind == 2) v = art_val_int(args[1].v.i);
                    else if (sp_kind == 3) v = art_val_int(args[1].v.i ? 1 : 0);
                    this_obj->map_vals[idx] = v;
                }
                return 1;
            }
            if (strcmp(method_name, "indexOfKey") == 0 && this_obj && arg_count >= 1) {
                size_t pos = 0;
                int found = (sp_kind == 5)
                            ? sparse_longkey_find(this_obj, args[0].v.j, &pos)
                            : sparse_long_find(this_obj, args[0].v.i, &pos);
                int32_t res = found ? (int32_t)pos : ~(int32_t)pos;
                if (out_ret) *out_ret = art_val_int(res);
                return 1;
            }
            if (strcmp(method_name, "indexOfValue") == 0 && this_obj && arg_count >= 1) {
                int32_t res = -1;
                for (size_t i = 0; i < this_obj->map_count; i++) {
                    if (sp_kind == 1 && this_obj->map_vals[i].v.j == args[0].v.j) { res = (int32_t)i; break; }
                    if ((sp_kind == 2 || sp_kind == 3) && this_obj->map_vals[i].v.i == args[0].v.i) { res = (int32_t)i; break; }
                    if ((sp_kind == 4 || sp_kind == 5) && this_obj->map_vals[i].v.l == args[0].v.l) { res = (int32_t)i; break; }
                }
                if (out_ret) *out_ret = art_val_int(res);
                return 1;
            }
            if (strcmp(method_name, "clear") == 0 && this_obj) {
                this_obj->map_count = 0;
                return 1;
            }
            if (strcmp(method_name, "clone") == 0 && this_obj) {
                art_object_t *cp = art_vm_new_object(vm, this_obj->class_desc);
                if (cp && this_obj->map_key_objs && this_obj->map_vals) {
                    for (size_t i = 0; i < this_obj->map_count; i++) {
                        if (sp_kind == 5) sparse_longkey_put(cp, this_obj->map_key_objs[i].v.j, this_obj->map_vals[i]);
                        else sparse_intkey_put(cp, this_obj->map_key_objs[i].v.i, this_obj->map_vals[i]);
                    }
                }
                if (out_ret) *out_ret = art_val_obj(cp);
                return 1;
            }
        }
    }

    /* 6c. java.util.BitSet */
    if (strcmp(class_desc, "Ljava/util/BitSet;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Ljava/util/BitSet;"))) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int32_t nbits = (arg_count >= 1) ? args[0].v.i : 64;
            int32_t nwords = (nbits > 0) ? ((nbits + 63) / 64) : 1;
            if (nwords > 65536) nwords = 65536;
            (void)bitset_get_words(vm, this_obj, nwords);
            return 1;
        }
        if (strcmp(method_name, "set") == 0 && this_obj && arg_count >= 1) {
            if (method_sig && strncmp(method_sig, "(IZ)", 4) == 0 && arg_count >= 2) {
                int32_t idx = args[0].v.i;
                int val = args[1].v.i != 0;
                if (idx >= 0) {
                    int32_t wi = idx / 64;
                    uint64_t mask = 1ULL << (idx % 64);
                    art_object_t *w = bitset_get_words(vm, this_obj, val ? (wi + 1) : 0);
                    if (w && wi < w->array_len) {
                        uint64_t cur = (uint64_t)w->array_data[wi].v.j;
                        cur = val ? (cur | mask) : (cur & ~mask);
                        w->array_data[wi] = art_val_long((int64_t)cur);
                    }
                }
            } else if ((method_sig && (strncmp(method_sig, "(II)", 4) == 0 ||
                                       strncmp(method_sig, "(IIZ)", 5) == 0)) && arg_count >= 2) {
                int32_t from = args[0].v.i;
                int32_t to = args[1].v.i;
                int val = (arg_count >= 3) ? (args[2].v.i != 0) : 1;
                if (from < 0) from = 0;
                if (to > from) {
                    int32_t last_w = (to - 1) / 64;
                    art_object_t *w = bitset_get_words(vm, this_obj, val ? (last_w + 1) : 0);
                    if (w) {
                        for (int32_t b = from; b < to; b++) {
                            int32_t wi = b / 64;
                            if (wi >= w->array_len) break;
                            uint64_t mask = 1ULL << (b % 64);
                            uint64_t cur = (uint64_t)w->array_data[wi].v.j;
                            cur = val ? (cur | mask) : (cur & ~mask);
                            w->array_data[wi] = art_val_long((int64_t)cur);
                        }
                    }
                }
            } else {
                int32_t idx = args[0].v.i;
                if (idx >= 0) {
                    int32_t wi = idx / 64;
                    art_object_t *w = bitset_get_words(vm, this_obj, wi + 1);
                    if (w && wi < w->array_len) {
                        uint64_t cur = (uint64_t)w->array_data[wi].v.j;
                        cur |= (1ULL << (idx % 64));
                        w->array_data[wi] = art_val_long((int64_t)cur);
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "clear") == 0 && this_obj) {
            art_object_t *w = bitset_get_words(vm, this_obj, 0);
            if (w) {
                if (arg_count == 0) {
                    for (int32_t i = 0; i < w->array_len; i++) w->array_data[i] = art_val_long(0);
                } else if (arg_count == 1) {
                    int32_t idx = args[0].v.i;
                    if (idx >= 0 && (idx / 64) < w->array_len) {
                        int32_t wi = idx / 64;
                        uint64_t cur = (uint64_t)w->array_data[wi].v.j;
                        cur &= ~(1ULL << (idx % 64));
                        w->array_data[wi] = art_val_long((int64_t)cur);
                    }
                } else if (arg_count >= 2) {
                    int32_t from = args[0].v.i;
                    int32_t to = args[1].v.i;
                    if (from < 0) from = 0;
                    for (int32_t b = from; b < to; b++) {
                        int32_t wi = b / 64;
                        if (wi >= w->array_len) break;
                        uint64_t cur = (uint64_t)w->array_data[wi].v.j;
                        cur &= ~(1ULL << (b % 64));
                        w->array_data[wi] = art_val_long((int64_t)cur);
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "flip") == 0 && this_obj && arg_count >= 1) {
            int32_t from = args[0].v.i;
            int32_t to = (arg_count >= 2) ? args[1].v.i : (from + 1);
            if (from < 0) from = 0;
            if (to > from) {
                art_object_t *w = bitset_get_words(vm, this_obj, ((to - 1) / 64) + 1);
                if (w) {
                    for (int32_t b = from; b < to; b++) {
                        int32_t wi = b / 64;
                        if (wi >= w->array_len) break;
                        uint64_t cur = (uint64_t)w->array_data[wi].v.j;
                        cur ^= (1ULL << (b % 64));
                        w->array_data[wi] = art_val_long((int64_t)cur);
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            int32_t bit = 0;
            art_object_t *w = bitset_get_words(vm, this_obj, 0);
            if (w && idx >= 0 && (idx / 64) < w->array_len) {
                bit = (int32_t)(((uint64_t)w->array_data[idx / 64].v.j >> (idx % 64)) & 1ULL);
            }
            if (out_ret) *out_ret = art_val_int(bit);
            return 1;
        }
        if (strcmp(method_name, "nextSetBit") == 0 && this_obj && arg_count >= 1) {
            int32_t from = args[0].v.i;
            if (from < 0) from = 0;
            int32_t found = -1;
            art_object_t *w = bitset_get_words(vm, this_obj, 0);
            if (w) {
                int32_t total = w->array_len * 64;
                for (int32_t wi = from / 64; wi < w->array_len; wi++) {
                    uint64_t word = (uint64_t)w->array_data[wi].v.j;
                    if (wi == from / 64) word &= (~0ULL << (from % 64));
                    if (word != 0ULL) {
                        for (int b = 0; b < 64; b++) {
                            if ((word >> b) & 1ULL) {
                                int32_t idx = wi * 64 + b;
                                if (idx < total) found = idx;
                                break;
                            }
                        }
                        break;
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(found);
            return 1;
        }
        if (strcmp(method_name, "nextClearBit") == 0 && this_obj && arg_count >= 1) {
            int32_t from = args[0].v.i;
            if (from < 0) from = 0;
            art_object_t *w = bitset_get_words(vm, this_obj, 0);
            int32_t res = from;
            if (w) {
                int32_t wi = from / 64;
                if (wi < w->array_len) {
                    res = w->array_len * 64;
                    for (; wi < w->array_len; wi++) {
                        uint64_t inv = ~(uint64_t)w->array_data[wi].v.j;
                        if (wi == from / 64) inv &= (~0ULL << (from % 64));
                        if (inv != 0ULL) {
                            for (int b = 0; b < 64; b++) {
                                if ((inv >> b) & 1ULL) {
                                    res = wi * 64 + b;
                                    break;
                                }
                            }
                            break;
                        }
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(res);
            return 1;
        }
        if (strcmp(method_name, "cardinality") == 0 && this_obj) {
            int32_t cnt = 0;
            art_object_t *w = bitset_get_words(vm, this_obj, 0);
            if (w) {
                for (int32_t i = 0; i < w->array_len; i++) {
                    uint64_t v = (uint64_t)w->array_data[i].v.j;
                    while (v) { v &= (v - 1ULL); cnt++; }
                }
            }
            if (out_ret) *out_ret = art_val_int(cnt);
            return 1;
        }
        if (strcmp(method_name, "length") == 0 && this_obj) {
            int32_t len = 0;
            art_object_t *w = bitset_get_words(vm, this_obj, 0);
            if (w) {
                for (int32_t wi = w->array_len - 1; wi >= 0; wi--) {
                    uint64_t v = (uint64_t)w->array_data[wi].v.j;
                    if (v != 0ULL) {
                        int hb = 63;
                        while (hb > 0 && ((v >> hb) & 1ULL) == 0ULL) hb--;
                        len = wi * 64 + hb + 1;
                        break;
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(len);
            return 1;
        }
        if (strcmp(method_name, "isEmpty") == 0 && this_obj) {
            int32_t empty = 1;
            art_object_t *w = bitset_get_words(vm, this_obj, 0);
            if (w) {
                for (int32_t i = 0; i < w->array_len; i++) {
                    if (w->array_data[i].v.j != 0) { empty = 0; break; }
                }
            }
            if (out_ret) *out_ret = art_val_int(empty);
            return 1;
        }
        if (strcmp(method_name, "size") == 0 && this_obj) {
            art_object_t *w = bitset_get_words(vm, this_obj, 0);
            if (out_ret) *out_ret = art_val_int(w ? w->array_len * 64 : 0);
            return 1;
        }
        if ((strcmp(method_name, "and") == 0 || strcmp(method_name, "or") == 0 ||
             strcmp(method_name, "xor") == 0 || strcmp(method_name, "andNot") == 0) &&
            this_obj && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            art_object_t *ow = bitset_get_words(vm, args[0].v.l, 0);
            int32_t olen = ow ? ow->array_len : 0;
            int is_and = (strcmp(method_name, "and") == 0);
            int is_or = (strcmp(method_name, "or") == 0);
            int is_xor = (strcmp(method_name, "xor") == 0);
            art_object_t *w = bitset_get_words(vm, this_obj, (is_or || is_xor) ? olen : 0);
            if (w) {
                for (int32_t i = 0; i < w->array_len; i++) {
                    uint64_t a = (uint64_t)w->array_data[i].v.j;
                    uint64_t b = (ow && i < olen) ? (uint64_t)ow->array_data[i].v.j : 0ULL;
                    uint64_t r = is_and ? (a & b) : (is_or ? (a | b) : (is_xor ? (a ^ b) : (a & ~b)));
                    w->array_data[i] = art_val_long((int64_t)r);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "clone") == 0 && this_obj) {
            art_object_t *cp = art_vm_new_object(vm, this_obj->class_desc);
            art_object_t *w = bitset_get_words(vm, this_obj, 0);
            if (cp && w && w->array_len > 0) {
                art_object_t *cw = bitset_get_words(vm, cp, w->array_len);
                if (cw) {
                    memcpy(cw->array_data, w->array_data,
                           (size_t)w->array_len * sizeof(art_value_t));
                }
            }
            if (out_ret) *out_ret = art_val_obj(cp);
            return 1;
        }
    }

    /* 7. java.util.HashMap / LinkedHashMap / TreeMap / NavigableMap / SortedMap / EnumMap / WeakHashMap / ConcurrentHashMap / AbstractMap / Hashtable */
    if (strcmp(class_desc, "Ljava/util/HashMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/LinkedHashMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/TreeMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/NavigableMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/SortedMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/EnumMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/WeakHashMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ConcurrentHashMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/AbstractMap;") == 0 ||
        strcmp(class_desc, "Ljava/util/Hashtable;") == 0 ||
        strcmp(class_desc, "Ljava/util/Properties;") == 0 ||
        strcmp(class_desc, "Ljava/util/Map;") == 0 ||
        (this_obj && (art_obj_is_instance_of(vm, this_obj, "Ljava/util/HashMap;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/LinkedHashMap;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/TreeMap;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/EnumMap;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/WeakHashMap;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/Properties;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/concurrent/ConcurrentHashMap;") ||
                      art_obj_is_instance_of(vm, this_obj, "Ljava/util/AbstractMap;")))) {
        if (strcmp(method_name, "<init>") == 0) {
            if (this_obj && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT &&
                args[0].v.l && args[0].v.l->map_count > 0 && args[0].v.l->map_keys) {
                art_object_t *src = args[0].v.l;
                for (size_t i = 0; i < src->map_count; i++) {
                    if (src->map_keys[i]) {
                        art_value_t ko = (src->map_key_objs && i < src->map_cap) ? src->map_key_objs[i] : art_val_void();
                        obj_map_put_kv(this_obj, src->map_keys[i], ko, src->map_vals[i]);
                    }
                }
            }
            return 1;
        }
        if ((strcmp(method_name, "put") == 0 || strcmp(method_name, "setProperty") == 0) &&
            this_obj && arg_count >= 2) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t prev = art_val_obj(NULL);
            obj_map_get(this_obj, k, &prev);
            obj_map_put_kv(this_obj, k, args[0], args[1]);
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if (strcmp(method_name, "putIfAbsent") == 0 && this_obj && arg_count >= 2) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t prev = art_val_obj(NULL);
            if (obj_map_get(this_obj, k, &prev) == 0 && prev.v.l != NULL) {
                if (out_ret) *out_ret = prev;
            } else {
                obj_map_put_kv(this_obj, k, args[0], args[1]);
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "computeIfAbsent") == 0 && this_obj && arg_count >= 2) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t prev = art_val_obj(NULL);
            if (obj_map_get(this_obj, k, &prev) == 0 &&
                (prev.kind != ART_VAL_OBJECT || prev.v.l != NULL)) {
                if (out_ret) *out_ret = prev;
                return 1;
            }
            art_value_t computed = art_val_obj(NULL);
            if (args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                art_value_t fn_arg = args[0];
                (void)art_vm_invoke_resolved(vm, args[1].v.l->class_desc,
                                             "apply", "(Ljava/lang/Object;)Ljava/lang/Object;",
                                             args[1].v.l, &fn_arg, 1, 0, &computed);
                if (vm->pending_exception) return 1;
                if (computed.kind != ART_VAL_OBJECT || computed.v.l != NULL) {
                    obj_map_put_kv(this_obj, k, args[0], computed);
                }
            }
            if (out_ret) *out_ret = computed;
            return 1;
        }
        if ((strcmp(method_name, "get") == 0 || strcmp(method_name, "getProperty") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            art_value_t val = (arg_count >= 2) ? args[1] : art_val_obj(NULL);
            obj_map_get(this_obj, k, &val);
            if (out_ret) *out_ret = val;
            return 1;
        }
        if (strcmp(method_name, "store") == 0 || strcmp(method_name, "load") == 0) {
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
                        if (this_obj->map_key_objs) this_obj->map_key_objs[j - 1] = this_obj->map_key_objs[j];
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
                if (other->map_keys[i]) {
                    art_value_t ko = (other->map_key_objs && i < other->map_cap) ? other->map_key_objs[i] : art_val_void();
                    obj_map_put_kv(this_obj, other->map_keys[i], ko, other->map_vals[i]);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "values") == 0 && this_obj) {
            art_object_t *list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            for (size_t i = 0; i < this_obj->map_count; i++) obj_list_add(list, this_obj->map_vals[i]);
            if (out_ret) *out_ret = art_val_obj(list);
            return 1;
        }
        if ((strcmp(method_name, "keySet") == 0 || strcmp(method_name, "stringPropertyNames") == 0) &&
            this_obj) {
            art_object_t *set = art_vm_new_object(vm, "Ljava/util/HashSet;");
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (this_obj->map_keys[i]) {
                    art_value_t kv = (this_obj->map_key_objs && this_obj->map_key_objs[i].kind != ART_VAL_VOID)
                                     ? this_obj->map_key_objs[i]
                                     : art_val_obj(art_vm_new_string(vm, this_obj->map_keys[i]));
                    obj_list_add(set, kv);
                }
            }
            if (out_ret) *out_ret = art_val_obj(set);
            return 1;
        }
        if (strcmp(method_name, "entrySet") == 0 && this_obj) {
            art_object_t *set = art_vm_new_object(vm, "Ljava/util/HashSet;");
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (this_obj->map_keys[i]) {
                    art_object_t *ent = map_make_entry(vm, this_obj, i);
                    obj_list_add(set, art_val_obj(ent));
                }
            }
            if (out_ret) *out_ret = art_val_obj(set);
            return 1;
        }
        if ((strcmp(method_name, "firstEntry") == 0 || strcmp(method_name, "lastEntry") == 0 ||
             strcmp(method_name, "firstKey") == 0 || strcmp(method_name, "lastKey") == 0 ||
             strcmp(method_name, "pollFirstEntry") == 0 || strcmp(method_name, "pollLastEntry") == 0) &&
            this_obj) {
            int want_last = (strstr(method_name, "last") != NULL || strstr(method_name, "Last") != NULL);
            int want_key = (strstr(method_name, "Key") != NULL);
            int want_poll = (strncmp(method_name, "poll", 4) == 0);
            int found = 0;
            size_t best = 0;
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (!this_obj->map_keys || !this_obj->map_keys[i]) continue;
                if (!found) { best = i; found = 1; continue; }
                art_value_t ki = (this_obj->map_key_objs && this_obj->map_key_objs[i].kind != ART_VAL_VOID)
                                 ? this_obj->map_key_objs[i] : art_val_void();
                art_value_t kb = (this_obj->map_key_objs && this_obj->map_key_objs[best].kind != ART_VAL_VOID)
                                 ? this_obj->map_key_objs[best] : art_val_void();
                int cmp = map_compare_keys(&ki, this_obj->map_keys[i], &kb, this_obj->map_keys[best]);
                if ((!want_last && cmp < 0) || (want_last && cmp > 0)) best = i;
            }
            if (!found) {
                if (want_key) {
                    art_vm_throw(vm, "Ljava/util/NoSuchElementException;", "empty map");
                } else if (out_ret) {
                    *out_ret = art_val_obj(NULL);
                }
                return 1;
            }
            if (want_key) {
                art_value_t kv = (this_obj->map_key_objs && this_obj->map_key_objs[best].kind != ART_VAL_VOID)
                                 ? this_obj->map_key_objs[best]
                                 : art_val_obj(art_vm_new_string(vm, this_obj->map_keys[best]));
                if (out_ret) *out_ret = kv;
            } else {
                art_object_t *ent = map_make_entry(vm, this_obj, best);
                if (want_poll) {
                    free(this_obj->map_keys[best]);
                    for (size_t j = best + 1; j < this_obj->map_count; j++) {
                        this_obj->map_keys[j - 1] = this_obj->map_keys[j];
                        if (this_obj->map_key_objs) this_obj->map_key_objs[j - 1] = this_obj->map_key_objs[j];
                        this_obj->map_vals[j - 1] = this_obj->map_vals[j];
                    }
                    this_obj->map_count--;
                }
                if (out_ret) *out_ret = art_val_obj(ent);
            }
            return 1;
        }
        if ((strcmp(method_name, "floorEntry") == 0 || strcmp(method_name, "ceilingEntry") == 0 ||
             strcmp(method_name, "lowerEntry") == 0 || strcmp(method_name, "higherEntry") == 0 ||
             strcmp(method_name, "floorKey") == 0 || strcmp(method_name, "ceilingKey") == 0 ||
             strcmp(method_name, "lowerKey") == 0 || strcmp(method_name, "higherKey") == 0) &&
            this_obj && arg_count >= 1) {
            const char *tk = val_to_cstr(vm, &args[0], tmp, sizeof(tmp));
            int is_floor = (strncmp(method_name, "floor", 5) == 0);
            int is_ceil = (strncmp(method_name, "ceiling", 7) == 0);
            int is_lower = (strncmp(method_name, "lower", 5) == 0);
            int want_key = (strstr(method_name, "Key") != NULL);
            int want_max = (is_floor || is_lower);
            int found = 0;
            size_t best = 0;
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (!this_obj->map_keys || !this_obj->map_keys[i]) continue;
                art_value_t ki = (this_obj->map_key_objs && this_obj->map_key_objs[i].kind != ART_VAL_VOID)
                                 ? this_obj->map_key_objs[i] : art_val_void();
                int cmp = map_compare_keys(&ki, this_obj->map_keys[i], &args[0], tk);
                int ok = is_floor ? (cmp <= 0) : (is_lower ? (cmp < 0) : (is_ceil ? (cmp >= 0) : (cmp > 0)));
                if (!ok) continue;
                if (!found) { best = i; found = 1; continue; }
                art_value_t kb = (this_obj->map_key_objs && this_obj->map_key_objs[best].kind != ART_VAL_VOID)
                                 ? this_obj->map_key_objs[best] : art_val_void();
                int bcmp = map_compare_keys(&ki, this_obj->map_keys[i], &kb, this_obj->map_keys[best]);
                if ((want_max && bcmp > 0) || (!want_max && bcmp < 0)) best = i;
            }
            if (!found) {
                if (out_ret) *out_ret = art_val_obj(NULL);
            } else if (want_key) {
                art_value_t kv = (this_obj->map_key_objs && this_obj->map_key_objs[best].kind != ART_VAL_VOID)
                                 ? this_obj->map_key_objs[best]
                                 : art_val_obj(art_vm_new_string(vm, this_obj->map_keys[best]));
                if (out_ret) *out_ret = kv;
            } else {
                if (out_ret) *out_ret = art_val_obj(map_make_entry(vm, this_obj, best));
            }
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/Map$Entry;") == 0 ||
        strcmp(class_desc, "Ljava/util/AbstractMap$SimpleEntry;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "__key", args[0]);
            art_obj_set_field(this_obj, "__val", args[1]);
            return 1;
        }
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
        if (strcmp(method_name, "setValue") == 0 && this_obj && arg_count >= 1) {
            art_value_t oldv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__val", &oldv);
            art_obj_set_field(this_obj, "__val", args[0]);
            if (out_ret) *out_ret = oldv;
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/util/Pair;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "first", args[0]);
            art_obj_set_field(this_obj, "second", args[1]);
            return 1;
        }
        if (strcmp(method_name, "create") == 0 && arg_count >= 2) {
            art_object_t *pr = art_vm_new_object(vm, "Landroid/util/Pair;");
            if (pr) {
                art_obj_set_field(pr, "first", args[0]);
                art_obj_set_field(pr, "second", args[1]);
            }
            if (out_ret) *out_ret = art_val_obj(pr);
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && this_obj && arg_count >= 1) {
            int eq = 0;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                strcmp(args[0].v.l->class_desc, "Landroid/util/Pair;") == 0) {
                art_value_t f1 = art_val_obj(NULL), s1 = art_val_obj(NULL);
                art_value_t f2 = art_val_obj(NULL), s2 = art_val_obj(NULL);
                art_obj_get_field(this_obj, "first", &f1);
                art_obj_get_field(this_obj, "second", &s1);
                art_obj_get_field(args[0].v.l, "first", &f2);
                art_obj_get_field(args[0].v.l, "second", &s2);
                eq = (f1.v.l == f2.v.l && s1.v.l == s2.v.l) ? 1 : 0;
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
    }

    /* 7b. NumberFormat / DecimalFormat / Pattern / Matcher */
    if (strcmp(class_desc, "Ljava/text/BreakIterator;") == 0) {
        if (strcmp(method_name, "getCharacterInstance") == 0 ||
            strcmp(method_name, "getWordInstance") == 0 ||
            strcmp(method_name, "getLineInstance") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/text/BreakIterator;"));
            return 1;
        }
        if (strcmp(method_name, "setText") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__text", args[0]);
            art_obj_set_field(this_obj, "__pos", art_val_int(0));
            return 1;
        }
        if (strcmp(method_name, "first") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__pos", art_val_int(0));
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "current") == 0 && this_obj) {
            art_value_t pv = art_val_int(0);
            art_obj_get_field(this_obj, "__pos", &pv);
            if (out_ret) *out_ret = pv;
            return 1;
        }
        if ((strcmp(method_name, "last") == 0 || strcmp(method_name, "next") == 0) && this_obj) {
            art_value_t tv = art_val_obj(NULL), pv = art_val_int(0);
            art_obj_get_field(this_obj, "__text", &tv);
            art_obj_get_field(this_obj, "__pos", &pv);
            const char *ts = art_obj_get_string(tv.v.l);
            int32_t tlen = ts ? (int32_t)strlen(ts) : 0;
            if (strcmp(method_name, "last") == 0) {
                art_obj_set_field(this_obj, "__pos", art_val_int(tlen));
                if (out_ret) *out_ret = art_val_int(tlen);
                return 1;
            }
            int32_t pos = pv.v.i;
            if (pos < 0 || pos >= tlen) {
                if (out_ret) *out_ret = art_val_int(-1);
                return 1;
            }
            uint8_t lead = (uint8_t)ts[pos];
            int step = (lead >= 0xF0) ? 4 : (lead >= 0xE0) ? 3 : (lead >= 0xC0) ? 2 : 1;
            if (pos + step > tlen) step = tlen - pos;
            pos += step;
            art_obj_set_field(this_obj, "__pos", art_val_int(pos));
            if (out_ret) *out_ret = art_val_int(pos);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/text/DecimalFormatSymbols;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "getInstance") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/text/DecimalFormatSymbols;"));
            return 1;
        }
        if (strcmp(method_name, "getDecimalSeparator") == 0) {
            if (out_ret) *out_ret = art_val_int('.');
            return 1;
        }
        if (strcmp(method_name, "getGroupingSeparator") == 0) {
            if (out_ret) *out_ret = art_val_int(',');
            return 1;
        }
        if (strcmp(method_name, "getMinusSign") == 0) {
            if (out_ret) *out_ret = art_val_int('-');
            return 1;
        }
        if (strcmp(method_name, "getPercent") == 0) {
            if (out_ret) *out_ret = art_val_int('%');
            return 1;
        }
        if (strcmp(method_name, "getZeroDigit") == 0) {
            if (out_ret) *out_ret = art_val_int('0');
            return 1;
        }
        if (strcmp(method_name, "getNaN") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "NaN"));
            return 1;
        }
        if (strcmp(method_name, "getInfinity") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "∞"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/text/NumberFormat;") == 0 ||
        strcmp(class_desc, "Ljava/text/DecimalFormat;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Ljava/text/NumberFormat;"))) {
        if (strcmp(method_name, "<init>") == 0) {
            if (this_obj && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__pat", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "getInstance") == 0 ||
            strcmp(method_name, "getNumberInstance") == 0 ||
            strcmp(method_name, "getIntegerInstance") == 0 ||
            strcmp(method_name, "getPercentInstance") == 0) {
            art_object_t *df = art_vm_new_object(vm, "Ljava/text/DecimalFormat;");
            if (df) {
                if (strcmp(method_name, "getPercentInstance") == 0) {
                    art_obj_set_field(df, "__pat", art_val_obj(art_vm_new_string(vm, "#%")));
                } else if (strcmp(method_name, "getIntegerInstance") == 0) {
                    art_obj_set_field(df, "__pat", art_val_obj(art_vm_new_string(vm, "#")));
                }
            }
            if (out_ret) *out_ret = art_val_obj(df);
            return 1;
        }
        if (strcmp(method_name, "parse") == 0 && arg_count >= 1) {
            const char *s = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            if (!s) {
                art_vm_throw(vm, "Ljava/lang/NullPointerException;", "source == null");
                return 1;
            }
            int32_t start_idx = 0;
            art_object_t *pp = (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            if (pp) {
                art_value_t iv = art_val_int(0);
                if (art_obj_get_field(pp, "index", &iv) == 0 && iv.v.i > 0) start_idx = iv.v.i;
            }
            size_t slen = strlen(s);
            const char *pstr = (start_idx >= 0 && (size_t)start_idx <= slen) ? (s + start_idx) : "";
            char suffix[32];
            suffix[0] = '\0';
            if (this_obj) {
                art_value_t pv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__pat", &pv) == 0 && pv.v.l) {
                    const char *pat = art_obj_get_string(pv.v.l);
                    if (pat) {
                        const char *last_num = NULL;
                        for (const char *q = pat; *q; q++) {
                            if (*q == '#' || *q == '0') last_num = q;
                        }
                        if (last_num) {
                            size_t sp = 0;
                            for (const char *q = last_num + 1; *q && sp + 1 < sizeof(suffix); q++) {
                                if (*q != '\'') suffix[sp++] = *q;
                            }
                            suffix[sp] = '\0';
                        }
                    }
                }
            }
            char *ep = NULL;
            double dv = strtod(pstr, &ep);
            int parsed = (ep && ep > pstr);
            if (parsed && suffix[0] != '\0') {
                size_t suflen = strlen(suffix);
                if (strncmp(ep, suffix, suflen) == 0) {
                    ep += suflen;
                } else {
                    parsed = 0;
                }
            }
            if (!parsed) {
                if (pp) {
                    art_obj_set_field(pp, "errorIndex", art_val_int(start_idx));
                    if (out_ret) *out_ret = art_val_obj(NULL);
                } else {
                    art_vm_throw(vm, "Ljava/text/ParseException;", s);
                }
                return 1;
            }
            if (strcmp(suffix, "%") == 0) dv /= 100.0;
            if (pp) art_obj_set_field(pp, "index", art_val_int((int32_t)(ep - s)));
            art_object_t *num = art_vm_new_object(vm, "Ljava/lang/Double;");
            if (num) art_obj_set_field(num, "value", art_val_double(dv));
            if (out_ret) *out_ret = art_val_obj(num);
            return 1;
        }
        if (strcmp(method_name, "format") == 0 && arg_count >= 1) {
            snprintf(tmp, sizeof(tmp), "%.2f", val_to_double(&args[0]));
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tmp));
            return 1;
        }
        if (strcmp(method_name, "setMaximumFractionDigits") == 0 ||
            strcmp(method_name, "setMinimumFractionDigits") == 0 ||
            strcmp(method_name, "setGroupingUsed") == 0 ||
            strcmp(method_name, "setParseIntegerOnly") == 0) return 1;
    }

    if (strcmp(class_desc, "Ljava/text/SimpleDateFormat;") == 0 ||
        strcmp(class_desc, "Ljava/text/DateFormat;") == 0) {
        if (strcmp(method_name, "<init>") == 0 || strcmp(method_name, "setTimeZone") == 0) return 1;
        if (strcmp(method_name, "format") == 0) {
            time_t sec = time(NULL);
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t mv = art_val_long(0);
                if (art_obj_get_field(args[0].v.l, "__ms", &mv) == 0 && mv.v.j > 0) {
                    sec = (time_t)(mv.v.j / 1000LL);
                }
            }
            struct tm *tmv = gmtime(&sec);
            char dbuf[64];
            if (tmv) {
                snprintf(dbuf, sizeof(dbuf), "%04d-%02d-%02d %02d:%02d:%02d",
                         tmv->tm_year + 1900, tmv->tm_mon + 1, tmv->tm_mday,
                         tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
            } else {
                snprintf(dbuf, sizeof(dbuf), "2026-12-15 00:00:00");
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, dbuf));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/regex/Pattern;") == 0) {
        if (strcmp(method_name, "compile") == 0 && arg_count >= 1) {
            art_object_t *p = art_vm_new_object(vm, "Ljava/util/regex/Pattern;");
            art_obj_set_field(p, "__pat", args[0]);
            art_obj_set_field(p, "__flags", art_val_int((arg_count >= 2) ? args[1].v.i : 0));
            if (out_ret) *out_ret = art_val_obj(p);
            return 1;
        }
        if (strcmp(method_name, "pattern") == 0 && this_obj) {
            art_value_t pv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__pat", &pv);
            if (out_ret) *out_ret = pv;
            return 1;
        }
        if (strcmp(method_name, "flags") == 0 && this_obj) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(this_obj, "__flags", &fv);
            if (out_ret) *out_ret = art_val_int(fv.v.i);
            return 1;
        }
        if (strcmp(method_name, "quote") == 0 && arg_count >= 1) {
            const char *s = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : "";
            size_t sl = s ? strlen(s) : 0;
            char *q = (char *)malloc(sl + 6);
            if (q) {
                memcpy(q, "\\Q", 2);
                if (sl > 0) memcpy(q + 2, s, sl);
                memcpy(q + 2 + sl, "\\E", 3);
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, q ? q : ""));
            free(q);
            return 1;
        }
        if (strcmp(method_name, "matches") == 0 && arg_count >= 2) {
            art_object_t *m = art_vm_new_object(vm, "Ljava/util/regex/Matcher;");
            art_obj_set_field(m, "__pat", args[0]);
            art_obj_set_field(m, "__flags", art_val_int(0));
            art_obj_set_field(m, "__input", args[1]);
            art_obj_set_field(m, "__regionStart", art_val_int(0));
            art_obj_set_field(m, "__regionEnd", art_val_int(-1));
            int ok = matcher_exec_regex(vm, m, 1, 0);
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "matcher") == 0 && this_obj && arg_count >= 1) {
            art_object_t *m = art_vm_new_object(vm, "Ljava/util/regex/Matcher;");
            art_value_t pv = art_val_obj(NULL), fv = art_val_int(0);
            art_obj_get_field(this_obj, "__pat", &pv);
            art_obj_get_field(this_obj, "__flags", &fv);
            art_obj_set_field(m, "__pat", pv);
            art_obj_set_field(m, "__flags", fv);
            art_obj_set_field(m, "__input", args[0]);
            art_obj_set_field(m, "__pos", art_val_int(0));
            art_obj_set_field(m, "__regionStart", art_val_int(0));
            art_obj_set_field(m, "__regionEnd", art_val_int(-1));
            art_obj_set_field(m, "__matched", art_val_int(0));
            art_obj_set_field(m, "__matchStart", art_val_int(-1));
            art_obj_set_field(m, "__matchEnd", art_val_int(-1));
            art_obj_set_field(m, "__appendPos", art_val_int(0));
            if (out_ret) *out_ret = art_val_obj(m);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/regex/Matcher;") == 0) {
        art_value_t iv = art_val_obj(NULL);
        if (this_obj) art_obj_get_field(this_obj, "__input", &iv);
        const char *inp = iv.v.l ? art_obj_get_string(iv.v.l) : NULL;
        int32_t inp_len = inp ? (int32_t)strlen(inp) : 0;

        if (strcmp(method_name, "find") == 0 && this_obj) {
            int32_t pos = 0;
            if (arg_count >= 1) {
                pos = args[0].v.i;
            } else {
                art_value_t pv = art_val_int(0);
                art_obj_get_field(this_obj, "__pos", &pv);
                pos = pv.v.i;
            }
            int ok = matcher_exec_regex(vm, this_obj, 0, pos);
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "matches") == 0 && this_obj) {
            int ok = matcher_exec_regex(vm, this_obj, 1, 0);
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "lookingAt") == 0 && this_obj) {
            int ok = matcher_exec_regex(vm, this_obj, 2, 0);
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        if (strcmp(method_name, "start") == 0 && this_obj) {
            int32_t res = -1;
            art_value_t mv = art_val_int(0);
            art_obj_get_field(this_obj, "__matched", &mv);
            if (mv.v.i) {
                if (arg_count >= 1) {
                    art_value_t gsv = art_val_obj(NULL);
                    if (art_obj_get_field(this_obj, "__gStarts", &gsv) == 0 &&
                        gsv.v.l && gsv.v.l->kind == ART_OBJ_ARRAY &&
                        args[0].v.i >= 0 && args[0].v.i < gsv.v.l->array_len) {
                        res = gsv.v.l->array_data[args[0].v.i].v.i;
                    }
                } else {
                    art_value_t sv = art_val_int(-1);
                    art_obj_get_field(this_obj, "__matchStart", &sv);
                    res = sv.v.i;
                }
            }
            if (out_ret) *out_ret = art_val_int(res);
            return 1;
        }
        if (strcmp(method_name, "end") == 0 && this_obj) {
            int32_t res = -1;
            art_value_t mv = art_val_int(0);
            art_obj_get_field(this_obj, "__matched", &mv);
            if (mv.v.i) {
                if (arg_count >= 1) {
                    art_value_t gev = art_val_obj(NULL);
                    if (art_obj_get_field(this_obj, "__gEnds", &gev) == 0 &&
                        gev.v.l && gev.v.l->kind == ART_OBJ_ARRAY &&
                        args[0].v.i >= 0 && args[0].v.i < gev.v.l->array_len) {
                        res = gev.v.l->array_data[args[0].v.i].v.i;
                    }
                } else {
                    art_value_t ev = art_val_int(-1);
                    art_obj_get_field(this_obj, "__matchEnd", &ev);
                    res = ev.v.i;
                }
            }
            if (out_ret) *out_ret = art_val_int(res);
            return 1;
        }
        if (strcmp(method_name, "group") == 0 && this_obj) {
            art_object_t *res = NULL;
            art_value_t mv = art_val_int(0);
            art_obj_get_field(this_obj, "__matched", &mv);
            if (mv.v.i && inp) {
                int32_t g = (arg_count >= 1) ? args[0].v.i : 0;
                int32_t s0 = -1, e0 = -1;
                if (g == 0) {
                    art_value_t sv = art_val_int(-1), ev = art_val_int(-1);
                    art_obj_get_field(this_obj, "__matchStart", &sv);
                    art_obj_get_field(this_obj, "__matchEnd", &ev);
                    s0 = sv.v.i;
                    e0 = ev.v.i;
                } else {
                    art_value_t gsv = art_val_obj(NULL), gev = art_val_obj(NULL);
                    if (art_obj_get_field(this_obj, "__gStarts", &gsv) == 0 &&
                        art_obj_get_field(this_obj, "__gEnds", &gev) == 0 &&
                        gsv.v.l && gev.v.l && g >= 0 &&
                        g < gsv.v.l->array_len && g < gev.v.l->array_len) {
                        s0 = gsv.v.l->array_data[g].v.i;
                        e0 = gev.v.l->array_data[g].v.i;
                    }
                }
                if (s0 >= 0 && e0 >= s0 && e0 <= inp_len) {
                    size_t gl = (size_t)(e0 - s0);
                    char *gb = (char *)malloc(gl + 1);
                    if (gb) {
                        if (gl > 0) memcpy(gb, inp + s0, gl);
                        gb[gl] = '\0';
                        res = art_vm_new_string(vm, gb);
                        free(gb);
                    }
                }
            }
            if (out_ret) *out_ret = art_val_obj(res);
            return 1;
        }
        if (strcmp(method_name, "groupCount") == 0 && this_obj) {
            art_value_t gc = art_val_int(0);
            art_obj_get_field(this_obj, "__groupCount", &gc);
            if (out_ret) *out_ret = art_val_int(gc.v.i);
            return 1;
        }
        if (strcmp(method_name, "reset") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__input", args[0]);
            art_obj_set_field(this_obj, "__pos", art_val_int(0));
            art_obj_set_field(this_obj, "__regionStart", art_val_int(0));
            art_obj_set_field(this_obj, "__regionEnd", art_val_int(-1));
            art_obj_set_field(this_obj, "__matched", art_val_int(0));
            art_obj_set_field(this_obj, "__matchStart", art_val_int(-1));
            art_obj_set_field(this_obj, "__matchEnd", art_val_int(-1));
            art_obj_set_field(this_obj, "__appendPos", art_val_int(0));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "region") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "__regionStart", art_val_int(args[0].v.i));
            art_obj_set_field(this_obj, "__regionEnd", art_val_int(args[1].v.i));
            art_obj_set_field(this_obj, "__pos", art_val_int(args[0].v.i));
            art_obj_set_field(this_obj, "__matched", art_val_int(0));
            art_obj_set_field(this_obj, "__matchStart", art_val_int(-1));
            art_obj_set_field(this_obj, "__matchEnd", art_val_int(-1));
            art_obj_set_field(this_obj, "__appendPos", art_val_int(0));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "regionStart") == 0 && this_obj) {
            art_value_t rsv = art_val_int(0);
            art_obj_get_field(this_obj, "__regionStart", &rsv);
            if (out_ret) *out_ret = art_val_int(rsv.v.i < 0 ? 0 : rsv.v.i);
            return 1;
        }
        if (strcmp(method_name, "regionEnd") == 0 && this_obj) {
            art_value_t rev = art_val_int(-1);
            art_obj_get_field(this_obj, "__regionEnd", &rev);
            int32_t re = (rev.v.i < 0 || rev.v.i > inp_len) ? inp_len : rev.v.i;
            if (out_ret) *out_ret = art_val_int(re);
            return 1;
        }
        if (strcmp(method_name, "appendReplacement") == 0 && this_obj && arg_count >= 2) {
            art_object_t *sb = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            const char *rep = (args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                              ? art_obj_get_string(args[1].v.l) : "";
            art_value_t apv = art_val_int(0), msv = art_val_int(-1), mev = art_val_int(-1);
            art_obj_get_field(this_obj, "__appendPos", &apv);
            art_obj_get_field(this_obj, "__matchStart", &msv);
            art_obj_get_field(this_obj, "__matchEnd", &mev);
            int32_t ap = apv.v.i < 0 ? 0 : apv.v.i;
            if (sb && inp && msv.v.i >= ap && msv.v.i <= inp_len) {
                sb_append_slice(sb, inp + ap, (size_t)(msv.v.i - ap));
                matcher_append_expanded_rep(sb, this_obj, inp, rep ? rep : "");
                if (mev.v.i >= 0) art_obj_set_field(this_obj, "__appendPos", art_val_int(mev.v.i));
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "appendTail") == 0 && this_obj && arg_count >= 1) {
            art_object_t *sb = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            art_value_t apv = art_val_int(0);
            art_obj_get_field(this_obj, "__appendPos", &apv);
            int32_t ap = apv.v.i < 0 ? 0 : apv.v.i;
            if (sb && inp && ap < inp_len) {
                sb_append_slice(sb, inp + ap, (size_t)(inp_len - ap));
            }
            art_obj_set_field(this_obj, "__appendPos", art_val_int(inp_len));
            if (out_ret) *out_ret = art_val_obj(sb);
            return 1;
        }
        if ((strcmp(method_name, "replaceAll") == 0 || strcmp(method_name, "replaceFirst") == 0) &&
            this_obj && arg_count >= 1) {
            const char *rep = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                              ? art_obj_get_string(args[0].v.l) : "";
            int is_first = (strcmp(method_name, "replaceFirst") == 0);
            art_obj_set_field(this_obj, "__pos", art_val_int(0));
            art_obj_set_field(this_obj, "__appendPos", art_val_int(0));
            art_object_t *sb = art_vm_new_object(vm, "Ljava/lang/StringBuilder;");
            int32_t ap = 0;
            int guard = 0;
            while (inp && guard++ < 100000) {
                art_value_t pv = art_val_int(0);
                art_obj_get_field(this_obj, "__pos", &pv);
                if (!matcher_exec_regex(vm, this_obj, 0, pv.v.i)) break;
                art_value_t msv = art_val_int(-1), mev = art_val_int(-1);
                art_obj_get_field(this_obj, "__matchStart", &msv);
                art_obj_get_field(this_obj, "__matchEnd", &mev);
                if (msv.v.i >= ap && msv.v.i <= inp_len) {
                    sb_append_slice(sb, inp + ap, (size_t)(msv.v.i - ap));
                }
                matcher_append_expanded_rep(sb, this_obj, inp, rep ? rep : "");
                ap = (mev.v.i >= ap && mev.v.i <= inp_len) ? mev.v.i : inp_len;
                if (is_first) break;
            }
            if (inp && ap < inp_len) {
                sb_append_slice(sb, inp + ap, (size_t)(inp_len - ap));
            }
            const char *out_s = (sb && sb->str_buf) ? sb->str_buf : "";
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, out_s));
            return 1;
        }
    }
    return 0;
}

static __attribute__((noinline)) void libcore_view_invalidate_ancestors(art_vm_t *vm,
                                                                        art_object_t *view) {
    if (!vm || !view || !vm->has_bridge || !vm->bridge.view_invalidate) return;
    art_object_t *cur = view;
    for (int depth = 0; cur && depth < 32; depth++) {
        if (cur->native_peer) {
            vm->bridge.view_invalidate(vm->bridge.user_data, cur->native_peer);
        }
        art_value_t pv = art_val_obj(NULL);
        if (art_obj_get_field(cur, "__parent", &pv) != 0 ||
            pv.kind != ART_VAL_OBJECT || !pv.v.l || pv.v.l == cur) {
            break;
        }
        cur = pv.v.l;
    }
}

static __attribute__((noinline)) void libcore_viewgroup_dispatch_draw(art_vm_t *vm,
                                                                      art_object_t *vg,
                                                                      art_value_t canvas_val) {
    if (!vm || !vg || vg->map_count == 0 || !vg->map_vals) return;
    int32_t count = (int32_t)vg->map_count;
    int has_order = (art_vm_find_dex_method(vm, vg->class_desc, "getChildDrawingOrder",
                                            "(II)I", 1) != NULL);
    void *cnv = (canvas_val.kind == ART_VAL_OBJECT && canvas_val.v.l)
                ? canvas_val.v.l->native_peer : NULL;
    for (int32_t i = 0; i < count; i++) {
        int32_t idx = i;
        if (has_order) {
            art_value_t oargs[2] = { art_val_int(count), art_val_int(i) };
            art_value_t oret = art_val_int(i);
            if (art_vm_invoke_resolved(vm, vg->class_desc, "getChildDrawingOrder", "(II)I",
                                       vg, oargs, 2, 0, &oret) == 0) {
                idx = oret.v.i;
            }
            if (vm->pending_exception) vm->pending_exception = NULL;
        }
        if (idx < 0 || (size_t)idx >= vg->map_count) continue;
        if (vg->map_vals[idx].kind != ART_VAL_OBJECT || !vg->map_vals[idx].v.l) continue;
        art_object_t *ch = vg->map_vals[idx].v.l;
        art_value_t vis = art_val_int(0);
        if (art_obj_get_field(ch, "__visibility", &vis) == 0 && vis.v.i != 0) continue;
        art_value_t lv = art_val_int(0), tv = art_val_int(0);
        art_obj_get_field(ch, "__left", &lv);
        art_obj_get_field(ch, "__top", &tv);
        int saved = 0;
        if (cnv && vm->has_bridge && vm->bridge.canvas_save) {
            (void)vm->bridge.canvas_save(vm->bridge.user_data, cnv);
            saved = 1;
            if ((lv.v.i != 0 || tv.v.i != 0) && vm->bridge.canvas_translate) {
                vm->bridge.canvas_translate(vm->bridge.user_data, cnv,
                                            (float)lv.v.i, (float)tv.v.i);
            }
        }
        art_value_t dr = art_val_void();
        (void)art_vm_invoke_resolved(vm, ch->class_desc, "draw", "(Landroid/graphics/Canvas;)V",
                                     ch, &canvas_val, 1, 0, &dr);
        if (vm->pending_exception) vm->pending_exception = NULL;
        if (saved && vm->bridge.canvas_restore) {
            vm->bridge.canvas_restore(vm->bridge.user_data, cnv);
        }
    }
}

static __attribute__((noinline)) void libcore_view_draw_helper(art_vm_t *vm,
                                                               art_object_t *view,
                                                               art_value_t canvas_val) {
    if (!vm || !view) return;
    void *cnv = (canvas_val.kind == ART_VAL_OBJECT && canvas_val.v.l)
                ? canvas_val.v.l->native_peer : NULL;
    art_value_t wv = art_val_int(0), hv = art_val_int(0);
    art_obj_get_field(view, "__width", &wv);
    art_obj_get_field(view, "__height", &hv);
    int w = wv.v.i, h = hv.v.i;
    if ((w <= 0 || h <= 0) && cnv && vm->has_bridge) {
        if (w <= 0 && vm->bridge.canvas_get_width) w = vm->bridge.canvas_get_width(vm->bridge.user_data, cnv);
        if (h <= 0 && vm->bridge.canvas_get_height) h = vm->bridge.canvas_get_height(vm->bridge.user_data, cnv);
    }

    if (getenv("ART_TRACE_EXC")) {
        static int s_vdh_log = 0;
        if (s_vdh_log < 30) {
            s_vdh_log++;
            art_value_t a04v = art_val_obj(NULL);
            size_t a04_len = 0;
            if (art_obj_get_field(view, "A04", &a04v) == 0 && a04v.kind == ART_VAL_OBJECT && a04v.v.l) {
                a04_len = a04v.v.l->array_len;
            }
            fprintf(stderr, "[ART_VDH] cls=%s %dx%d map=%zu A04=%zu\n",
                    view->class_desc, w, h, view->map_count, a04_len);
        }
    }

    /* 1. Draw view background (Drawable or solid background color) */
    art_value_t bg = art_val_obj(NULL);
    if (art_obj_get_field(view, "__background", &bg) == 0 &&
        bg.kind == ART_VAL_OBJECT && bg.v.l) {
        if (w > 0 && h > 0) {
            art_value_t bargs[4] = { art_val_int(0), art_val_int(0), art_val_int(w), art_val_int(h) };
            art_value_t br = art_val_void();
            (void)art_vm_invoke_resolved(vm, bg.v.l->class_desc, "setBounds", "(IIII)V",
                                         bg.v.l, bargs, 4, 0, &br);
        }
        art_value_t dr = art_val_void();
        (void)art_vm_invoke_resolved(vm, bg.v.l->class_desc, "draw", "(Landroid/graphics/Canvas;)V",
                                     bg.v.l, &canvas_val, 1, 0, &dr);
        if (vm->pending_exception) vm->pending_exception = NULL;
    } else if (cnv && vm->has_bridge && vm->bridge.canvas_draw_rect && w > 0 && h > 0) {
        art_value_t bgc = art_val_int(0);
        if (art_obj_get_field(view, "__bgColor", &bgc) == 0 && ((uint32_t)bgc.v.i >> 24) != 0U) {
            art_paint_state_t pst;
            memset(&pst, 0, sizeof(pst));
            pst.color = (uint32_t)bgc.v.i;
            pst.style = ART_PAINT_STYLE_FILL;
            pst.flags = ART_PAINT_FLAG_AA;
            vm->bridge.canvas_draw_rect(vm->bridge.user_data, cnv,
                                        0.0f, 0.0f, (float)w, (float)h, &pst);
        }
    }

    /* 2. Draw view's own content (DEX onDraw, else builtin ImageView/TextView/EditText/Button) */
    art_value_t dr = art_val_void();
    if (art_vm_find_dex_method(vm, view->class_desc, "onDraw",
                               "(Landroid/graphics/Canvas;)V", 1) != NULL) {
        (void)art_vm_invoke_resolved(vm, view->class_desc, "onDraw",
                                     "(Landroid/graphics/Canvas;)V",
                                     view, &canvas_val, 1, 0, &dr);
        if (vm->pending_exception) vm->pending_exception = NULL;
    } else {
        art_value_t img = art_val_obj(NULL);
        if (art_obj_get_field(view, "__imageDrawable", &img) == 0 &&
            img.kind == ART_VAL_OBJECT && img.v.l) {
            if (w > 0 && h > 0) {
                art_value_t bargs[4] = { art_val_int(0), art_val_int(0), art_val_int(w), art_val_int(h) };
                art_value_t br = art_val_void();
                (void)art_vm_invoke_resolved(vm, img.v.l->class_desc, "setBounds", "(IIII)V",
                                             img.v.l, bargs, 4, 0, &br);
            }
            (void)art_vm_invoke_resolved(vm, img.v.l->class_desc, "draw", "(Landroid/graphics/Canvas;)V",
                                         img.v.l, &canvas_val, 1, 0, &dr);
            if (vm->pending_exception) vm->pending_exception = NULL;
        }
        if (cnv && vm->has_bridge && vm->bridge.canvas_draw_text) {
            art_value_t tv = art_val_obj(NULL);
            const char *txt = NULL;
            int is_hint = 0;
            if (art_obj_get_field(view, "__text", &tv) == 0 && tv.v.l) {
                txt = art_obj_get_string(tv.v.l);
            }
            if ((!txt || !txt[0]) && art_obj_get_field(view, "__hint", &tv) == 0 && tv.v.l) {
                txt = art_obj_get_string(tv.v.l);
                is_hint = 1;
            }
            if (txt && txt[0]) {
                art_value_t tc = art_val_int((int32_t)(is_hint ? 0xFF777777U : 0xFF1C1E21U));
                art_value_t ts = art_val_float(28.0f);
                if (!is_hint) (void)art_obj_get_field(view, "__textColor", &tc);
                (void)art_obj_get_field(view, "__textSize", &ts);
                art_paint_state_t pst;
                memset(&pst, 0, sizeof(pst));
                pst.color = (uint32_t)tc.v.i;
                pst.text_size = (ts.v.f > 1.0f) ? ts.v.f : 28.0f;
                pst.flags = ART_PAINT_FLAG_AA;
                float baseline = (h > 0) ? (0.5f * (float)h + 0.35f * pst.text_size) : pst.text_size;
                vm->bridge.canvas_draw_text(vm->bridge.user_data, cnv, txt, (int)strlen(txt),
                                            12.0f, baseline, &pst);
            }
        }
    }

    /* 3. Draw children (DEX dispatchDraw, else default ViewGroup child draw) */
    if (art_vm_find_dex_method(vm, view->class_desc, "dispatchDraw",
                               "(Landroid/graphics/Canvas;)V", 1) != NULL) {
        (void)art_vm_invoke_resolved(vm, view->class_desc, "dispatchDraw",
                                     "(Landroid/graphics/Canvas;)V",
                                     view, &canvas_val, 1, 0, &dr);
        if (vm->pending_exception) vm->pending_exception = NULL;
    } else if (view->map_count > 0) {
        libcore_viewgroup_dispatch_draw(vm, view, canvas_val);
    }
}

static __attribute__((noinline)) int libcore_invoke_color(const char *method_name,
                                                          const art_value_t *args,
                                                          int arg_count,
                                                          art_value_t *out_ret) {
    if (strcmp(method_name, "alpha") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int((int32_t)(((uint32_t)args[0].v.i >> 24) & 0xFFU));
        return 1;
    }
    if (strcmp(method_name, "red") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int((int32_t)(((uint32_t)args[0].v.i >> 16) & 0xFFU));
        return 1;
    }
    if (strcmp(method_name, "green") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int((int32_t)(((uint32_t)args[0].v.i >> 8) & 0xFFU));
        return 1;
    }
    if (strcmp(method_name, "blue") == 0 && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int((int32_t)((uint32_t)args[0].v.i & 0xFFU));
        return 1;
    }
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
        const char *s = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                        ? art_obj_get_string(args[0].v.l) : NULL;
        uint32_t c = 0xFF000000U;
        if (s && s[0] == '#') {
            unsigned long v = strtoul(s + 1, NULL, 16);
            c = (strlen(s + 1) <= 6) ? (0xFF000000U | (uint32_t)v) : (uint32_t)v;
        } else if (s) {
            if (strcmp(s, "white") == 0) c = 0xFFFFFFFFU;
            else if (strcmp(s, "black") == 0) c = 0xFF000000U;
            else if (strcmp(s, "red") == 0) c = 0xFFFF0000U;
            else if (strcmp(s, "green") == 0) c = 0xFF00FF00U;
            else if (strcmp(s, "blue") == 0) c = 0xFF0000FFU;
            else if (strcmp(s, "gray") == 0 || strcmp(s, "grey") == 0) c = 0xFF888888U;
            else if (strcmp(s, "darkgray") == 0 || strcmp(s, "darkgrey") == 0) c = 0xFF444444U;
            else if (strcmp(s, "lightgray") == 0 || strcmp(s, "lightgrey") == 0) c = 0xFFCCCCCCU;
            else if (strcmp(s, "transparent") == 0) c = 0x00000000U;
        }
        if (out_ret) *out_ret = art_val_int((int32_t)c);
        return 1;
    }
    if (strcmp(method_name, "luminance") == 0 && arg_count >= 1) {
        uint32_t c = (uint32_t)args[0].v.i;
        float rf = (float)((c >> 16) & 0xFFU) / 255.0f;
        float gf = (float)((c >> 8) & 0xFFU) / 255.0f;
        float bf = (float)(c & 0xFFU) / 255.0f;
        float lum = 0.2126f * rf + 0.7152f * gf + 0.0722f * bf;
        if (out_ret) *out_ret = art_val_float(lum);
        return 1;
    }
    if ((strcmp(method_name, "RGBToHSV") == 0 && arg_count >= 4) ||
        (strcmp(method_name, "colorToHSV") == 0 && arg_count >= 2)) {
        int ri, gi, bi;
        art_object_t *hsv = NULL;
        if (strcmp(method_name, "colorToHSV") == 0) {
            uint32_t c = (uint32_t)args[0].v.i;
            ri = (int)((c >> 16) & 0xFFU);
            gi = (int)((c >> 8) & 0xFFU);
            bi = (int)(c & 0xFFU);
            hsv = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
        } else {
            ri = args[0].v.i; gi = args[1].v.i; bi = args[2].v.i;
            hsv = (args[3].kind == ART_VAL_OBJECT) ? args[3].v.l : NULL;
        }
        if (hsv && hsv->kind == ART_OBJ_ARRAY && hsv->array_len >= 3) {
            float r = (float)ri / 255.0f, g = (float)gi / 255.0f, b = (float)bi / 255.0f;
            float mx = (r > g ? (r > b ? r : b) : (g > b ? g : b));
            float mn = (r < g ? (r < b ? r : b) : (g < b ? g : b));
            float d = mx - mn;
            float h = 0.0f;
            if (d > 1e-6f) {
                if (mx == r) h = 60.0f * fmodf((g - b) / d, 6.0f);
                else if (mx == g) h = 60.0f * (((b - r) / d) + 2.0f);
                else h = 60.0f * (((r - g) / d) + 4.0f);
                if (h < 0.0f) h += 360.0f;
            }
            float s = (mx > 1e-6f) ? (d / mx) : 0.0f;
            hsv->array_data[0] = art_val_float(h);
            hsv->array_data[1] = art_val_float(s);
            hsv->array_data[2] = art_val_float(mx);
        }
        return 1;
    }
    if (strcmp(method_name, "HSVToColor") == 0 && arg_count >= 1) {
        int a = (arg_count >= 2) ? (args[0].v.i & 0xFF) : 255;
        art_object_t *hsv = (arg_count >= 2) ? args[1].v.l : args[0].v.l;
        float h = 0.0f, s = 0.0f, v = 0.0f;
        if (hsv && hsv->kind == ART_OBJ_ARRAY && hsv->array_len >= 3) {
            h = fmodf(hsv->array_data[0].v.f, 360.0f);
            if (h < 0.0f) h += 360.0f;
            s = hsv->array_data[1].v.f;
            v = hsv->array_data[2].v.f;
        }
        float c = v * s;
        float x = c * (1.0f - fabsf(fmodf(h / 60.0f, 2.0f) - 1.0f));
        float m = v - c;
        float rf = 0, gf = 0, bf = 0;
        if (h < 60.0f)       { rf = c; gf = x; bf = 0; }
        else if (h < 120.0f) { rf = x; gf = c; bf = 0; }
        else if (h < 180.0f) { rf = 0; gf = c; bf = x; }
        else if (h < 240.0f) { rf = 0; gf = x; bf = c; }
        else if (h < 300.0f) { rf = x; gf = 0; bf = c; }
        else                 { rf = c; gf = 0; bf = x; }
        uint32_t ri = (uint32_t)((rf + m) * 255.0f + 0.5f) & 0xFFU;
        uint32_t gi = (uint32_t)((gf + m) * 255.0f + 0.5f) & 0xFFU;
        uint32_t bi = (uint32_t)((bf + m) * 255.0f + 0.5f) & 0xFFU;
        uint32_t col = ((uint32_t)a << 24) | (ri << 16) | (gi << 8) | bi;
        if (out_ret) *out_ret = art_val_int((int32_t)col);
        return 1;
    }
    return 0;
}

static __attribute__((noinline)) int libcore_invoke_bundle_views(art_vm_t *vm,
                                                                 const char *class_desc,
                                                                 const char *method_name,
                                                                 const char *method_sig,
                                                                 art_object_t *this_obj,
                                                                 const art_value_t *args,
                                                                 int arg_count,
                                                                 art_value_t *out_ret) {
    char tmp[128];
    (void)tmp;
    (void)method_sig;

    /* 8. android.util.Log */
    if (strcmp(class_desc, "Landroid/util/Log;") == 0) {
        if (strcmp(method_name, "getStackTraceString") == 0) {
            char sbuf[512] = "";
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_object_t *ex = args[0].v.l;
                art_value_t mv = art_val_obj(NULL);
                const char *msg = NULL;
                if (art_obj_get_field(ex, "detailMessage", &mv) == 0 && mv.v.l) {
                    msg = art_obj_get_string(mv.v.l);
                }
                snprintf(sbuf, sizeof(sbuf), "%.200s%s%.280s",
                         ex->class_desc[0] ? ex->class_desc : "Throwable",
                         (msg && *msg) ? ": " : "",
                         (msg && *msg) ? msg : "");
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sbuf));
            return 1;
        }
        if (strcmp(method_name, "isLoggable") == 0) {
            int ok = (arg_count >= 2 && args[1].v.i >= 4) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(ok);
            return 1;
        }
        int prio = 4;
        int tag_idx = 0, msg_idx = 1;
        if (strcmp(method_name, "println") == 0 && arg_count >= 3) {
            prio = args[0].v.i;
            tag_idx = 1;
            msg_idx = 2;
        } else {
            if (strcmp(method_name, "v") == 0) prio = 2;
            else if (strcmp(method_name, "d") == 0) prio = 3;
            else if (strcmp(method_name, "i") == 0) prio = 4;
            else if (strcmp(method_name, "w") == 0) prio = 5;
            else if (strcmp(method_name, "e") == 0) prio = 6;
        }
        const char *tag = (arg_count > tag_idx && args[tag_idx].kind == ART_VAL_OBJECT && args[tag_idx].v.l)
                          ? art_obj_get_string(args[tag_idx].v.l) : "ART";
        const char *msg = (arg_count > msg_idx && args[msg_idx].kind == ART_VAL_OBJECT && args[msg_idx].v.l)
                          ? art_obj_get_string(args[msg_idx].v.l) : "";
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
                art_object_t *a0 = args[0].v.l;
                if (strcmp(a0->class_desc, "Landroid/content/Intent;") == 0 ||
                    strcmp(a0->class_desc, "Landroid/os/Bundle;") == 0) {
                    static const char *const k_copy_fields[] = {
                        "__action", "__targetClass", "__component", "__package",
                        "__flags", "__categories", "__category", "__extras",
                        "__sourceBounds", "__selector", "__clipData", "__data", "__type"
                    };
                    for (size_t fi = 0; fi < sizeof(k_copy_fields) / sizeof(k_copy_fields[0]); fi++) {
                        art_value_t fv = art_val_void();
                        if (art_obj_get_field(a0, k_copy_fields[fi], &fv) == 0) {
                            art_obj_set_field(this_obj, k_copy_fields[fi], fv);
                        }
                    }
                    for (size_t mi = 0; mi < a0->map_count; mi++) {
                        if (a0->map_keys && a0->map_keys[mi]) {
                            obj_map_put(this_obj, a0->map_keys[mi], a0->map_vals[mi]);
                        }
                    }
                } else {
                    art_obj_set_field(this_obj, "__action", args[0]);
                }
            } else if (this_obj && arg_count == 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                if (strcmp(args[1].v.l->class_desc, "Landroid/net/Uri;") == 0) {
                    art_obj_set_field(this_obj, "__action", args[0]);
                    art_obj_set_field(this_obj, "__data", args[1]);
                } else {
                    art_value_t cname = art_val_obj(NULL);
                    art_obj_get_field(args[1].v.l, "name", &cname);
                    art_obj_set_field(this_obj, "__targetClass", cname);
                    const char *raw_cls = cname.v.l ? art_obj_get_string(cname.v.l) : "";
                    art_object_t *cn = make_component_name(vm, vm_default_package_name(vm), raw_cls);
                    art_obj_set_field(this_obj, "__component", art_val_obj(cn));
                }
            } else if (this_obj && arg_count == 4) {
                art_obj_set_field(this_obj, "__action", args[0]);
                art_obj_set_field(this_obj, "__data", args[1]);
                if (args[3].kind == ART_VAL_OBJECT && args[3].v.l) {
                    art_value_t cname = art_val_obj(NULL);
                    art_obj_get_field(args[3].v.l, "name", &cname);
                    art_obj_set_field(this_obj, "__targetClass", cname);
                    const char *raw_cls = cname.v.l ? art_obj_get_string(cname.v.l) : "";
                    art_object_t *cn = make_component_name(vm, vm_default_package_name(vm), raw_cls);
                    art_obj_set_field(this_obj, "__component", art_val_obj(cn));
                }
            }
            return 1;
        }
        if (strcmp(method_name, "setComponent") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__component", args[0]);
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t cv = art_val_obj(NULL);
                if (art_obj_get_field(args[0].v.l, "__cls", &cv) == 0 && cv.v.l) {
                    art_obj_set_field(this_obj, "__targetClass", cv);
                }
            } else {
                art_obj_set_field(this_obj, "__targetClass", art_val_obj(NULL));
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getComponent") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__component", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setClass") == 0 && this_obj && arg_count >= 2) {
            if (args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                art_value_t nv = art_val_obj(NULL);
                if (art_obj_get_field(args[1].v.l, "name", &nv) == 0 && nv.v.l) {
                    art_obj_set_field(this_obj, "__targetClass", nv);
                    const char *raw_cls = art_obj_get_string(nv.v.l);
                    art_object_t *cn = make_component_name(vm, vm_default_package_name(vm), raw_cls);
                    art_obj_set_field(this_obj, "__component", art_val_obj(cn));
                }
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "setClassName") == 0 && this_obj && arg_count >= 2) {
            const char *pkg = vm_default_package_name(vm);
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && art_obj_get_string(args[0].v.l)) {
                pkg = art_obj_get_string(args[0].v.l);
            }
            const char *cls = (args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                              ? art_obj_get_string(args[1].v.l) : "";
            art_object_t *cn = make_component_name(vm, pkg, cls ? cls : "");
            art_obj_set_field(this_obj, "__component", art_val_obj(cn));
            art_obj_set_field(this_obj, "__targetClass",
                              art_val_obj(art_vm_new_string(vm, cls ? cls : "")));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "setPackage") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__package", args[0]);
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getPackage") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__package", &v);
            if (out_ret) *out_ret = v;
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
        if (strcmp(method_name, "setFlags") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__flags", art_val_int(args[0].v.i));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "addFlags") == 0 && this_obj && arg_count >= 1) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(this_obj, "__flags", &fv);
            art_obj_set_field(this_obj, "__flags", art_val_int(fv.v.i | args[0].v.i));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getFlags") == 0 && this_obj) {
            art_value_t fv = art_val_int(0);
            art_obj_get_field(this_obj, "__flags", &fv);
            if (out_ret) *out_ret = art_val_int(fv.v.i);
            return 1;
        }
        if (strcmp(method_name, "addCategory") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__category", args[0]);
            art_value_t csv = art_val_obj(NULL);
            art_object_t *set = NULL;
            if (art_obj_get_field(this_obj, "__categories", &csv) == 0 && csv.v.l) {
                set = csv.v.l;
            } else {
                set = art_vm_new_object(vm, "Ljava/util/HashSet;");
                art_obj_set_field(this_obj, "__categories", art_val_obj(set));
            }
            if (set && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                const char *cs = art_obj_get_string(args[0].v.l);
                int dup = 0;
                for (size_t i = 0; i < set->map_count; i++) {
                    const char *ex = (set->map_vals[i].kind == ART_VAL_OBJECT && set->map_vals[i].v.l)
                                     ? art_obj_get_string(set->map_vals[i].v.l) : NULL;
                    if (cs && ex && strcmp(cs, ex) == 0) { dup = 1; break; }
                }
                if (!dup) obj_list_add(set, args[0]);
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getCategories") == 0 && this_obj) {
            art_value_t csv = art_val_obj(NULL);
            art_object_t *set = NULL;
            if (art_obj_get_field(this_obj, "__categories", &csv) == 0 && csv.v.l) {
                set = csv.v.l;
            } else {
                set = art_vm_new_object(vm, "Ljava/util/HashSet;");
            }
            if (out_ret) *out_ret = art_val_obj(set);
            return 1;
        }
        if (strcmp(method_name, "hasCategory") == 0 && arg_count >= 1) {
            const char *c = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            int has = 0;
            if (this_obj && c) {
                art_value_t csv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__categories", &csv) == 0 && csv.v.l) {
                    art_object_t *set = csv.v.l;
                    for (size_t i = 0; i < set->map_count; i++) {
                        const char *sc = (set->map_vals[i].kind == ART_VAL_OBJECT && set->map_vals[i].v.l)
                                         ? art_obj_get_string(set->map_vals[i].v.l) : NULL;
                        if (sc && strcmp(sc, c) == 0) { has = 1; break; }
                    }
                }
                if (!has) {
                    art_value_t cv = art_val_obj(NULL);
                    if (art_obj_get_field(this_obj, "__category", &cv) == 0 && cv.v.l) {
                        const char *sc = art_obj_get_string(cv.v.l);
                        if (sc && strcmp(sc, c) == 0) has = 1;
                    }
                }
            }
            if (!has && c && strcmp(c, "android.intent.category.LAUNCHER") == 0) has = 1;
            if (out_ret) *out_ret = art_val_int(has);
            return 1;
        }
        if (strcmp(method_name, "setSourceBounds") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__sourceBounds", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getSourceBounds") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__sourceBounds", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setSelector") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__selector", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getSelector") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__selector", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setClipData") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__clipData", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getClipData") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__clipData", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setData") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__data", args[0]);
            art_obj_set_field(this_obj, "__type", art_val_obj(NULL));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getData") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__data", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setType") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__type", args[0]);
            art_obj_set_field(this_obj, "__data", art_val_obj(NULL));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getType") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__type", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "setDataAndType") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "__data", args[0]);
            art_obj_set_field(this_obj, "__type", args[1]);
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getDataString") == 0 && this_obj) {
            art_value_t dv = art_val_obj(NULL);
            art_object_t *res = NULL;
            if (art_obj_get_field(this_obj, "__data", &dv) == 0 && dv.v.l) {
                art_value_t tv = art_val_obj(NULL);
                if (art_obj_get_field(dv.v.l, "__text", &tv) == 0 && tv.v.l) res = tv.v.l;
            }
            if (out_ret) *out_ret = art_val_obj(res);
            return 1;
        }
        if (strcmp(method_name, "getScheme") == 0 && this_obj) {
            art_value_t dv = art_val_obj(NULL);
            art_object_t *res = NULL;
            if (art_obj_get_field(this_obj, "__data", &dv) == 0 && dv.v.l) {
                art_value_t tv = art_val_obj(NULL);
                if (art_obj_get_field(dv.v.l, "__text", &tv) == 0 && tv.v.l) {
                    const char *s = art_obj_get_string(tv.v.l);
                    const char *col = s ? strchr(s, ':') : NULL;
                    if (col && col > s) {
                        size_t sl = (size_t)(col - s);
                        if (sl >= sizeof(tmp)) sl = sizeof(tmp) - 1;
                        memcpy(tmp, s, sl);
                        tmp[sl] = '\0';
                        res = art_vm_new_string(vm, tmp);
                    }
                }
            }
            if (out_ret) *out_ret = art_val_obj(res);
            return 1;
        }
        if (strcmp(method_name, "setExtrasClassLoader") == 0) {
            return 1;
        }
        if (strcmp(method_name, "setClassLoader") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__classLoader", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getClassLoader") == 0 && this_obj) {
            art_value_t cv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__classLoader", &cv) != 0 || !cv.v.l) {
                cv = art_val_obj(vm->app_loader);
            }
            if (out_ret) *out_ret = cv;
            return 1;
        }
        if (strcmp(method_name, "getExtras") == 0 && this_obj) {
            art_value_t ev = art_val_obj(NULL);
            art_object_t *bnd = NULL;
            if (art_obj_get_field(this_obj, "__extras", &ev) == 0 && ev.v.l) {
                bnd = ev.v.l;
            } else if (this_obj->map_count > 0) {
                bnd = art_vm_new_object(vm, "Landroid/os/Bundle;");
                if (bnd) {
                    for (size_t i = 0; i < this_obj->map_count; i++) {
                        if (this_obj->map_keys && this_obj->map_keys[i]) {
                            obj_map_put(bnd, this_obj->map_keys[i], this_obj->map_vals[i]);
                        }
                    }
                    art_obj_set_field(this_obj, "__extras", art_val_obj(bnd));
                }
            }
            if (out_ret) *out_ret = art_val_obj(bnd);
            return 1;
        }
        if ((strcmp(method_name, "putExtras") == 0 || strcmp(method_name, "putAll") == 0) &&
            this_obj && arg_count >= 1) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_object_t *src = args[0].v.l;
                art_value_t ev = art_val_obj(NULL);
                art_object_t *bnd = NULL;
                if (strcmp(class_desc, "Landroid/content/Intent;") == 0) {
                    if (art_obj_get_field(this_obj, "__extras", &ev) == 0 && ev.v.l) {
                        bnd = ev.v.l;
                    } else {
                        bnd = art_vm_new_object(vm, "Landroid/os/Bundle;");
                        art_obj_set_field(this_obj, "__extras", art_val_obj(bnd));
                    }
                }
                for (size_t i = 0; i < src->map_count; i++) {
                    if (src->map_keys && src->map_keys[i]) {
                        obj_map_put(this_obj, src->map_keys[i], src->map_vals[i]);
                        if (bnd) obj_map_put(bnd, src->map_keys[i], src->map_vals[i]);
                    }
                }
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "hasExtra") == 0 || strcmp(method_name, "containsKey") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            int found = (k && obj_map_get(this_obj, k, NULL) == 0) ? 1 : 0;
            if (!found && k) {
                art_value_t ev = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__extras", &ev) == 0 && ev.v.l &&
                    obj_map_get(ev.v.l, k, NULL) == 0) {
                    found = 1;
                }
            }
            if (out_ret) *out_ret = art_val_int(found);
            return 1;
        }
        if ((strcmp(method_name, "putString") == 0 || strcmp(method_name, "putInt") == 0 ||
             strcmp(method_name, "putLong") == 0 || strcmp(method_name, "putFloat") == 0 ||
             strcmp(method_name, "putDouble") == 0 || strcmp(method_name, "putBoolean") == 0 ||
             strcmp(method_name, "putBundle") == 0 || strcmp(method_name, "putParcelable") == 0 ||
             strcmp(method_name, "putSerializable") == 0 || strcmp(method_name, "putStringArray") == 0 ||
             strcmp(method_name, "putExtra") == 0) &&
            this_obj && arg_count >= 2) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            if (k) {
                obj_map_put(this_obj, k, args[1]);
                art_value_t ev = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__extras", &ev) == 0 && ev.v.l) {
                    obj_map_put(ev.v.l, k, args[1]);
                }
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "getString") == 0 || strcmp(method_name, "getStringExtra") == 0 ||
             strcmp(method_name, "getBundle") == 0 || strcmp(method_name, "getBundleExtra") == 0 ||
             strcmp(method_name, "getParcelable") == 0 || strcmp(method_name, "getParcelableExtra") == 0 ||
             strcmp(method_name, "getSerializable") == 0 || strcmp(method_name, "getSerializableExtra") == 0 ||
             strcmp(method_name, "getStringArray") == 0 || strcmp(method_name, "getStringArrayExtra") == 0 ||
             strcmp(method_name, "get") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_obj(NULL);
            if (k && obj_map_get(this_obj, k, &v) != 0) {
                art_value_t ev = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__extras", &ev) == 0 && ev.v.l) {
                    (void)obj_map_get(ev.v.l, k, &v);
                }
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if ((strcmp(method_name, "getInt") == 0 || strcmp(method_name, "getIntExtra") == 0 ||
             strcmp(method_name, "getBoolean") == 0 || strcmp(method_name, "getBooleanExtra") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_int(0);
            if (k && obj_map_get(this_obj, k, &v) != 0) {
                art_value_t ev = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__extras", &ev) == 0 && ev.v.l) {
                    (void)obj_map_get(ev.v.l, k, &v);
                }
            }
            if (out_ret) *out_ret = v;
            return 1;
        }
        if ((strcmp(method_name, "getLong") == 0 || strcmp(method_name, "getLongExtra") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_long(0);
            if (k && obj_map_get(this_obj, k, &v) != 0) {
                art_value_t ev = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__extras", &ev) == 0 && ev.v.l) {
                    (void)obj_map_get(ev.v.l, k, &v);
                }
            }
            if (out_ret) *out_ret = art_val_long(val_to_long(&v));
            return 1;
        }
        if ((strcmp(method_name, "getFloat") == 0 || strcmp(method_name, "getFloatExtra") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_float(0.0f);
            if (k && obj_map_get(this_obj, k, &v) != 0) {
                art_value_t ev = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__extras", &ev) == 0 && ev.v.l) {
                    (void)obj_map_get(ev.v.l, k, &v);
                }
            }
            if (out_ret) *out_ret = art_val_float((float)val_to_double(&v));
            return 1;
        }
        if ((strcmp(method_name, "getDouble") == 0 || strcmp(method_name, "getDoubleExtra") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            art_value_t v = (arg_count >= 2) ? args[1] : art_val_double(0.0);
            if (k && obj_map_get(this_obj, k, &v) != 0) {
                art_value_t ev = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__extras", &ev) == 0 && ev.v.l) {
                    (void)obj_map_get(ev.v.l, k, &v);
                }
            }
            if (out_ret) *out_ret = art_val_double(val_to_double(&v));
            return 1;
        }
        if ((strcmp(method_name, "remove") == 0 || strcmp(method_name, "removeExtra") == 0) &&
            this_obj && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            if (k) {
                for (size_t i = 0; i < this_obj->map_count; i++) {
                    if (this_obj->map_keys && this_obj->map_keys[i] &&
                        strcmp(this_obj->map_keys[i], k) == 0) {
                        free(this_obj->map_keys[i]);
                        for (size_t j = i + 1; j < this_obj->map_count; j++) {
                            this_obj->map_keys[j - 1] = this_obj->map_keys[j];
                            if (this_obj->map_key_objs) this_obj->map_key_objs[j - 1] = this_obj->map_key_objs[j];
                            this_obj->map_vals[j - 1] = this_obj->map_vals[j];
                        }
                        this_obj->map_count--;
                        break;
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "keySet") == 0 && this_obj) {
            art_object_t *set = art_vm_new_object(vm, "Ljava/util/HashSet;");
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (this_obj->map_keys && this_obj->map_keys[i]) {
                    obj_list_add(set, art_val_obj(art_vm_new_string(vm, this_obj->map_keys[i])));
                }
            }
            if (out_ret) *out_ret = art_val_obj(set);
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

    /* 10. android.graphics.Color */
    if (strcmp(class_desc, "Landroid/graphics/Color;") == 0) {
        if (libcore_invoke_color(method_name, args, arg_count, out_ret)) return 1;
    }

    /* 11. Android Views & Widgets (bridge + headless state mirror) */
    if (is_view_class(vm, class_desc, this_obj)) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_set_field(this_obj, "__ctx", args[0]);
            }
            const char *vt = view_short_type(this_obj->class_desc);
            if (!vt) {
                /* Direct custom View/ViewGroup subclasses (not concrete layouts/widgets like
                 * FrameLayout/LinearLayout/TextView) overriding onDraw or dispatchDraw
                 * (e.g. Litho ComponentHost or custom XMob Canvas views) need a full-size
                 * Canvas SurfaceView peer so layout gives them viewport height and
                 * afr_pump_view_draws composites their Canvas onto screen. */
                int is_generic_base = (strcmp(class_desc, "Landroid/view/View;") == 0 ||
                                       strcmp(class_desc, "Landroid/view/ViewGroup;") == 0 ||
                                       view_short_type(class_desc) == NULL);
                if (is_generic_base &&
                    (art_vm_find_dex_method(vm, this_obj->class_desc, "onDraw",
                                            "(Landroid/graphics/Canvas;)V", 1) != NULL ||
                     art_vm_find_dex_method(vm, this_obj->class_desc, "dispatchDraw",
                                            "(Landroid/graphics/Canvas;)V", 1) != NULL ||
                     art_vm_find_dex_method(vm, this_obj->class_desc, "draw",
                                            "(Landroid/graphics/Canvas;)V", 1) != NULL)) {
                    vt = "SurfaceView";
                }
            }
            if (!vt) vt = view_short_type(class_desc);
            if (!vt) vt = "View";
            if (!this_obj->native_peer && vm->has_bridge && vm->bridge.view_create) {
                this_obj->native_peer = vm->bridge.view_create(vm->bridge.user_data, vt, this_obj);
                if (this_obj->native_peer) {
                    vm->compat.created_views++;
                }
            }
            /* AOSP ViewStub starts GONE and does not draw until inflated */
            if (art_obj_is_instance_of(vm, this_obj, "Landroid/view/ViewStub;")) {
                art_obj_set_field(this_obj, "__visibility", art_val_int(8));
                if (this_obj->native_peer && vm->has_bridge && vm->bridge.view_set_visibility) {
                    vm->bridge.view_set_visibility(vm->bridge.user_data, this_obj->native_peer, 8);
                }
            }
            return 1;
        }
        if ((strcmp(method_name, "addView") == 0 ||
             strcmp(method_name, "addViewInLayout") == 0 ||
             strcmp(method_name, "attachViewToParent") == 0) &&
            this_obj && arg_count >= 1 && args[0].v.l) {
            art_object_t *child = args[0].v.l;
            obj_list_add(this_obj, args[0]);
            art_obj_set_field(child, "__parent", art_val_obj(this_obj));
            art_object_t *lp_obj = NULL;
            for (int a = 1; a < arg_count; a++) {
                if (args[a].kind == ART_VAL_OBJECT && args[a].v.l &&
                    art_obj_is_instance_of(vm, args[a].v.l, "Landroid/view/ViewGroup$LayoutParams;")) {
                    lp_obj = args[a].v.l;
                    art_obj_set_field(child, "__layoutParams", args[a]);
                    break;
                }
            }
            if (!lp_obj) {
                art_value_t existing_lp = art_val_obj(NULL);
                if (art_obj_get_field(child, "__layoutParams", &existing_lp) == 0 && existing_lp.v.l) {
                    lp_obj = existing_lp.v.l;
                } else {
                    lp_obj = make_default_layout_params(vm, this_obj);
                    art_obj_set_field(child, "__layoutParams", art_val_obj(lp_obj));
                }
            }
            if (!child->native_peer && vm->has_bridge && vm->bridge.view_create) {
                const char *cvt = view_short_type(child->class_desc);
                if (!cvt &&
                    (art_vm_find_dex_method(vm, child->class_desc, "onDraw",
                                            "(Landroid/graphics/Canvas;)V", 1) != NULL ||
                     art_vm_find_dex_method(vm, child->class_desc, "dispatchDraw",
                                            "(Landroid/graphics/Canvas;)V", 1) != NULL ||
                     art_vm_find_dex_method(vm, child->class_desc, "draw",
                                            "(Landroid/graphics/Canvas;)V", 1) != NULL)) {
                    cvt = "SurfaceView";
                }
                if (!cvt) cvt = "View";
                child->native_peer = vm->bridge.view_create(vm->bridge.user_data, cvt, child);
            }
            if (lp_obj) sync_view_layout_params_to_native(vm, child, lp_obj);
            if (vm->has_bridge && vm->bridge.view_add_child) {
                vm->bridge.view_add_child(vm->bridge.user_data, this_obj->native_peer, child->native_peer);
            }
            libcore_view_invalidate_ancestors(vm, this_obj);
            if (strcmp(method_name, "addViewInLayout") == 0 && out_ret) {
                *out_ret = art_val_int(1);
            }
            return 1;
        }
        if (strcmp(method_name, "removeAllViews") == 0 && this_obj) {
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (this_obj->map_vals && this_obj->map_vals[i].kind == ART_VAL_OBJECT &&
                    this_obj->map_vals[i].v.l) {
                    art_obj_set_field(this_obj->map_vals[i].v.l, "__parent", art_val_obj(NULL));
                }
            }
            this_obj->map_count = 0;
            if (vm->has_bridge && vm->bridge.view_remove_all) {
                vm->bridge.view_remove_all(vm->bridge.user_data, this_obj->native_peer);
            }
            return 1;
        }
        if ((strcmp(method_name, "removeView") == 0 ||
             strcmp(method_name, "removeViewInLayout") == 0) &&
            this_obj && arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            art_object_t *target = args[0].v.l;
            int found = 0;
            for (size_t i = 0; i < this_obj->map_count; i++) {
                if (this_obj->map_vals && this_obj->map_vals[i].kind == ART_VAL_OBJECT &&
                    this_obj->map_vals[i].v.l == target) {
                    art_obj_set_field(target, "__parent", art_val_obj(NULL));
                    if (this_obj->map_keys && this_obj->map_keys[i]) {
                        free(this_obj->map_keys[i]);
                    }
                    for (size_t j = i + 1; j < this_obj->map_count; j++) {
                        if (this_obj->map_keys) this_obj->map_keys[j - 1] = this_obj->map_keys[j];
                        if (this_obj->map_key_objs) this_obj->map_key_objs[j - 1] = this_obj->map_key_objs[j];
                        this_obj->map_vals[j - 1] = this_obj->map_vals[j];
                    }
                    this_obj->map_count--;
                    found = 1;
                    break;
                }
            }
            if (found && this_obj->native_peer && vm->has_bridge && vm->bridge.view_remove_all) {
                vm->bridge.view_remove_all(vm->bridge.user_data, this_obj->native_peer);
                if (vm->bridge.view_add_child) {
                    for (size_t i = 0; i < this_obj->map_count; i++) {
                        if (this_obj->map_vals[i].kind == ART_VAL_OBJECT &&
                            this_obj->map_vals[i].v.l && this_obj->map_vals[i].v.l->native_peer) {
                            vm->bridge.view_add_child(vm->bridge.user_data,
                                                      this_obj->native_peer,
                                                      this_obj->map_vals[i].v.l->native_peer);
                        }
                    }
                }
            }
            return 1;
        }
        if ((strcmp(method_name, "removeViewAt") == 0 ||
             strcmp(method_name, "removeViews") == 0 ||
             strcmp(method_name, "removeViewsInLayout") == 0) &&
            this_obj && arg_count >= 1) {
            int32_t start = args[0].v.i;
            int32_t cnt = (strcmp(method_name, "removeViewAt") == 0 || arg_count < 2) ? 1 : args[1].v.i;
            int removed = 0;
            if (start >= 0 && cnt > 0 && (size_t)start < this_obj->map_count) {
                size_t end = (size_t)start + (size_t)cnt;
                if (end > this_obj->map_count) end = this_obj->map_count;
                size_t nrem = end - (size_t)start;
                for (size_t i = (size_t)start; i < end; i++) {
                    if (this_obj->map_vals && this_obj->map_vals[i].kind == ART_VAL_OBJECT &&
                        this_obj->map_vals[i].v.l) {
                        art_obj_set_field(this_obj->map_vals[i].v.l, "__parent", art_val_obj(NULL));
                    }
                    if (this_obj->map_keys && this_obj->map_keys[i]) {
                        free(this_obj->map_keys[i]);
                    }
                }
                for (size_t j = end; j < this_obj->map_count; j++) {
                    if (this_obj->map_keys) this_obj->map_keys[j - nrem] = this_obj->map_keys[j];
                    if (this_obj->map_key_objs) this_obj->map_key_objs[j - nrem] = this_obj->map_key_objs[j];
                    this_obj->map_vals[j - nrem] = this_obj->map_vals[j];
                }
                this_obj->map_count -= nrem;
                removed = 1;
            }
            if (removed && this_obj->native_peer && vm->has_bridge && vm->bridge.view_remove_all) {
                vm->bridge.view_remove_all(vm->bridge.user_data, this_obj->native_peer);
                if (vm->bridge.view_add_child) {
                    for (size_t i = 0; i < this_obj->map_count; i++) {
                        if (this_obj->map_vals[i].kind == ART_VAL_OBJECT &&
                            this_obj->map_vals[i].v.l && this_obj->map_vals[i].v.l->native_peer) {
                            vm->bridge.view_add_child(vm->bridge.user_data,
                                                      this_obj->native_peer,
                                                      this_obj->map_vals[i].v.l->native_peer);
                        }
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "indexOfChild") == 0 && this_obj && arg_count >= 1) {
            int32_t idx = -1;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                for (size_t i = 0; i < this_obj->map_count; i++) {
                    if (this_obj->map_vals && this_obj->map_vals[i].kind == ART_VAL_OBJECT &&
                        this_obj->map_vals[i].v.l == args[0].v.l) {
                        idx = (int32_t)i;
                        break;
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(idx);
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
        if (strcmp(method_name, "setSystemUiVisibility") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__sysUiVis", args[0]);
            return 1;
        }
        if (strcmp(method_name, "setDefaultFocusHighlightEnabled") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getRootWindowInsets") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/view/WindowInsets;"));
            return 1;
        }
        if (strcmp(method_name, "getSystemUiVisibility") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__sysUiVis", &v);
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
            art_object_t *found = headless_find_view_by_id(this_obj, args[0].v.i);
            if (!found && vm->has_bridge && vm->bridge.view_find_by_id && vm->bridge.view_get_java_obj) {
                void *peer = vm->bridge.view_find_by_id(vm->bridge.user_data, this_obj->native_peer, args[0].v.i);
                if (peer) found = vm->bridge.view_get_java_obj(vm->bridge.user_data, peer);
            }
            if (out_ret) *out_ret = art_val_obj(found);
            return 1;
        }
        if (strcmp(method_name, "requestFocus") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "invalidate") == 0 || strcmp(method_name, "postInvalidate") == 0 ||
            strcmp(method_name, "postInvalidateOnAnimation") == 0 ||
            strcmp(method_name, "invalidateDrawable") == 0) {
            if (this_obj) libcore_view_invalidate_ancestors(vm, this_obj);
            return 1;
        }
        if (strcmp(method_name, "scheduleDrawable") == 0 && arg_count >= 3) {
            if (args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                int64_t delay = args[2].v.j - art_vm_now_ms();
                art_vm_post_message(vm, NULL, args[1].v.l, NULL, 0, delay > 0 ? delay : 0);
            }
            return 1;
        }
        if (strcmp(method_name, "unscheduleDrawable") == 0) {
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
            strcmp(method_name, "onDraw") == 0 ||
            strcmp(method_name, "onAttachedToWindow") == 0 ||
            strcmp(method_name, "onDetachedFromWindow") == 0 ||
            strcmp(method_name, "onSizeChanged") == 0 ||
            strcmp(method_name, "onWindowFocusChanged") == 0 ||
            strcmp(method_name, "setClipChildren") == 0 ||
            strcmp(method_name, "setClipToPadding") == 0 ||
            strcmp(method_name, "setChildrenDrawingOrderEnabled") == 0 ||
            strcmp(method_name, "clearFocus") == 0 ||
            strcmp(method_name, "setGravity") == 0 ||
            strcmp(method_name, "setFocusableInTouchMode") == 0 ||
            strcmp(method_name, "setContentDescription") == 0 ||
            strcmp(method_name, "setImageResource") == 0 ||
            strcmp(method_name, "setBackgroundResource") == 0 ||
            strcmp(method_name, "setError") == 0 ||
            strcmp(method_name, "setWillNotDraw") == 0 ||
            strcmp(method_name, "setZOrderOnTop") == 0 ||
            strcmp(method_name, "setZOrderMediaOverlay") == 0 ||
            strcmp(method_name, "onFinishInflate") == 0 ||
            strcmp(method_name, "bringToFront") == 0 ||
            strcmp(method_name, "setImportantForAccessibility") == 0 ||
            strcmp(method_name, "setLayerType") == 0 ||
            strcmp(method_name, "refreshDrawableState") == 0 ||
            strcmp(method_name, "drawableStateChanged") == 0) {
            return 1;
        }
        if (strcmp(method_name, "isPressed") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__pressed", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setPressed") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__pressed", art_val_int(args[0].v.i ? 1 : 0));
            return 1;
        }
        if (strcmp(method_name, "isSelected") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__selected", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setSelected") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__selected", art_val_int(args[0].v.i ? 1 : 0));
            return 1;
        }
        if (strcmp(method_name, "isHovered") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__hovered", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setHovered") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__hovered", art_val_int(args[0].v.i ? 1 : 0));
            return 1;
        }
        if (strcmp(method_name, "isActivated") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__activated", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setActivated") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__activated", art_val_int(args[0].v.i ? 1 : 0));
            return 1;
        }
        if (strcmp(method_name, "isClickable") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__clickable", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setClickable") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__clickable", art_val_int(args[0].v.i ? 1 : 0));
            return 1;
        }
        if (strcmp(method_name, "isFocusable") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__focusable", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setFocusable") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__focusable", art_val_int(args[0].v.i ? 1 : 0));
            return 1;
        }
        if ((strcmp(method_name, "isFocused") == 0 || strcmp(method_name, "hasFocus") == 0) && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__focused", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "getDrawableState") == 0 && this_obj) {
            art_value_t en = art_val_int(1);
            art_obj_get_field(this_obj, "__enabled", &en);
            art_object_t *st = art_vm_new_array(vm, "[I", en.v.i ? 1 : 0);
            if (st && en.v.i) art_array_set(st, 0, art_val_int(16842910)); /* android.R.attr.state_enabled */
            if (out_ret) *out_ret = art_val_obj(st);
            return 1;
        }
        if ((strcmp(method_name, "setBackground") == 0 ||
             strcmp(method_name, "setBackgroundDrawable") == 0) && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__background", args[0]);
            libcore_view_invalidate_ancestors(vm, this_obj);
            return 1;
        }
        if (strcmp(method_name, "getBackground") == 0 && this_obj) {
            art_value_t bg = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__background", &bg);
            if (out_ret) *out_ret = bg;
            return 1;
        }
        if (strcmp(method_name, "setImageDrawable") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__imageDrawable", args[0]);
            libcore_view_invalidate_ancestors(vm, this_obj);
            return 1;
        }
        if (strcmp(method_name, "getDrawable") == 0 && this_obj) {
            art_value_t dr = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__imageDrawable", &dr);
            if (out_ret) *out_ret = dr;
            return 1;
        }
        if (strcmp(method_name, "getImportantForAccessibility") == 0 ||
            strcmp(method_name, "isHardwareAccelerated") == 0 ||
            strcmp(method_name, "getLayerType") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "isLayoutRequested") == 0 && this_obj) {
            art_value_t nl = art_val_int(0);
            art_obj_get_field(this_obj, "__needsLayout", &nl);
            if (out_ret) *out_ret = art_val_int(nl.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "hasTransientState") == 0 && this_obj) {
            art_value_t ts = art_val_int(0);
            art_obj_get_field(this_obj, "__transientState", &ts);
            if (out_ret) *out_ret = art_val_int(ts.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "setHasTransientState") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__transientState", art_val_int(args[0].v.i ? 1 : 0));
            return 1;
        }
        if (strcmp(method_name, "getDrawingTime") == 0) {
            if (out_ret) *out_ret = art_val_long(art_vm_now_ms());
            return 1;
        }
        if ((strcmp(method_name, "getLocalVisibleRect") == 0 ||
             strcmp(method_name, "getGlobalVisibleRect") == 0) && this_obj &&
            arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            art_value_t wv = art_val_int(0), hv = art_val_int(0);
            art_obj_get_field(this_obj, "__width", &wv);
            art_obj_get_field(this_obj, "__height", &hv);
            int w = wv.v.i, h = hv.v.i;
            if (w <= 0 || h <= 0) {
                int dw = 720, dh = 720; float dens = 2.0f;
                if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                    vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
                }
                if (w <= 0) w = dw;
                if (h <= 0) h = dh;
            }
            art_obj_set_field(args[0].v.l, "left", art_val_int(0));
            art_obj_set_field(args[0].v.l, "top", art_val_int(0));
            art_obj_set_field(args[0].v.l, "right", art_val_int(w));
            art_obj_set_field(args[0].v.l, "bottom", art_val_int(h));
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if ((strcmp(method_name, "getLocationOnScreen") == 0 ||
             strcmp(method_name, "getLocationInWindow") == 0) && this_obj &&
            arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
            args[0].v.l->kind == ART_OBJ_ARRAY && args[0].v.l->array_len >= 2) {
            int32_t x = 0, y = 0;
            art_object_t *cur = this_obj;
            for (int depth = 0; cur && depth < 32; depth++) {
                art_value_t lv = art_val_int(0), tv = art_val_int(0), pv = art_val_obj(NULL);
                art_obj_get_field(cur, "__left", &lv);
                art_obj_get_field(cur, "__top", &tv);
                x += lv.v.i; y += tv.v.i;
                if (art_obj_get_field(cur, "__parent", &pv) != 0 || !pv.v.l || pv.v.l == cur) break;
                cur = pv.v.l;
            }
            args[0].v.l->array_data[0] = art_val_int(x);
            args[0].v.l->array_data[1] = art_val_int(y);
            return 1;
        }
        if (strcmp(method_name, "measure") == 0 && this_obj && arg_count >= 2) {
            if (art_vm_find_dex_method(vm, this_obj->class_desc, "onMeasure", "(II)V", 1) != NULL) {
                art_value_t mr = art_val_void();
                (void)art_vm_invoke_resolved(vm, this_obj->class_desc, "onMeasure", "(II)V",
                                             this_obj, args, 2, 0, &mr);
            } else {
                int32_t mw = args[0].v.i & 0x3FFFFFFF;
                int32_t mh = args[1].v.i & 0x3FFFFFFF;
                art_obj_set_field(this_obj, "__measuredWidth", art_val_int(mw));
                art_obj_set_field(this_obj, "__measuredHeight", art_val_int(mh));
            }
            return 1;
        }
        if (strcmp(method_name, "layout") == 0 && this_obj && arg_count >= 4) {
            int32_t l = args[0].v.i, t = args[1].v.i, r = args[2].v.i, b = args[3].v.i;
            art_value_t ol = art_val_int(0), ot = art_val_int(0), or_ = art_val_int(0), ob = art_val_int(0);
            art_obj_get_field(this_obj, "__left", &ol);
            art_obj_get_field(this_obj, "__top", &ot);
            art_obj_get_field(this_obj, "__right", &or_);
            art_obj_get_field(this_obj, "__bottom", &ob);
            int changed = (l != ol.v.i || t != ot.v.i || r != or_.v.i || b != ob.v.i) ? 1 : 0;
            art_obj_set_field(this_obj, "__left", art_val_int(l));
            art_obj_set_field(this_obj, "__top", art_val_int(t));
            art_obj_set_field(this_obj, "__right", art_val_int(r));
            art_obj_set_field(this_obj, "__bottom", art_val_int(b));
            art_obj_set_field(this_obj, "__width", art_val_int(r - l));
            art_obj_set_field(this_obj, "__height", art_val_int(b - t));
            art_obj_set_field(this_obj, "__laidOut", art_val_int(1));
            if (art_vm_find_dex_method(vm, this_obj->class_desc, "onLayout", "(ZIIII)V", 1) != NULL) {
                art_value_t largs[5] = {
                    art_val_int(changed), art_val_int(l), art_val_int(t), art_val_int(r), art_val_int(b)
                };
                art_value_t lr = art_val_void();
                (void)art_vm_invoke_resolved(vm, this_obj->class_desc, "onLayout", "(ZIIII)V",
                                             this_obj, largs, 5, 0, &lr);
            }
            libcore_view_invalidate_ancestors(vm, this_obj);
            return 1;
        }
        if (strcmp(method_name, "setMeasuredDimension") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "__measuredWidth", art_val_int(args[0].v.i));
            art_obj_set_field(this_obj, "__measuredHeight", art_val_int(args[1].v.i));
            art_obj_set_field(this_obj, "__width", art_val_int(args[0].v.i));
            art_obj_set_field(this_obj, "__height", art_val_int(args[1].v.i));
            return 1;
        }
        if (strcmp(method_name, "requestLayout") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__needsLayout", art_val_int(1));
            libcore_view_invalidate_ancestors(vm, this_obj);
            return 1;
        }
        if ((strcmp(method_name, "post") == 0 || strcmp(method_name, "postDelayed") == 0) &&
            arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            int64_t delay = (strcmp(method_name, "postDelayed") == 0 && arg_count >= 2) ? args[1].v.j : 0;
            art_vm_post_message(vm, NULL, args[0].v.l, NULL, 0, delay);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getLeft") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__left", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getTop") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__top", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "getRight") == 0 && this_obj) {
            art_value_t rv = art_val_int(0);
            if (art_obj_get_field(this_obj, "__right", &rv) == 0 && rv.v.i > 0) {
                if (out_ret) *out_ret = rv;
                return 1;
            }
            art_value_t lv = art_val_int(0), wv = art_val_int(0);
            art_obj_get_field(this_obj, "__left", &lv);
            if (art_obj_get_field(this_obj, "__width", &wv) != 0 || wv.v.i <= 0) {
                int dw = 720, dh = 720; float dens = 2.0f;
                if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                    vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
                }
                wv = art_val_int(dw);
            }
            if (out_ret) *out_ret = art_val_int(lv.v.i + wv.v.i);
            return 1;
        }
        if (strcmp(method_name, "getBottom") == 0 && this_obj) {
            art_value_t bv = art_val_int(0);
            if (art_obj_get_field(this_obj, "__bottom", &bv) == 0 && bv.v.i > 0) {
                if (out_ret) *out_ret = bv;
                return 1;
            }
            art_value_t tv = art_val_int(0), hv = art_val_int(0);
            art_obj_get_field(this_obj, "__top", &tv);
            if (art_obj_get_field(this_obj, "__height", &hv) != 0 || hv.v.i <= 0) {
                int dw = 720, dh = 720; float dens = 2.0f;
                if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                    vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
                }
                hv = art_val_int(dh);
            }
            if (out_ret) *out_ret = art_val_int(tv.v.i + hv.v.i);
            return 1;
        }
        if (strcmp(method_name, "getChildCount") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_int((int32_t)this_obj->map_count);
            return 1;
        }
        if (strcmp(method_name, "getChildAt") == 0 && this_obj && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            art_value_t ch = (idx >= 0 && (size_t)idx < this_obj->map_count)
                             ? this_obj->map_vals[idx] : art_val_obj(NULL);
            if (out_ret) *out_ret = ch;
            return 1;
        }
        if (strcmp(method_name, "dispatchDraw") == 0 && this_obj && arg_count >= 1) {
            libcore_viewgroup_dispatch_draw(vm, this_obj, args[0]);
            return 1;
        }
        if (strcmp(method_name, "drawChild") == 0 && this_obj && arg_count >= 2 &&
            args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
            art_object_t *ch = args[1].v.l;
            art_value_t lv = art_val_int(0), tv = art_val_int(0);
            art_obj_get_field(ch, "__left", &lv);
            art_obj_get_field(ch, "__top", &tv);
            void *cnv = (args[0].kind == ART_VAL_OBJECT && args[0].v.l) ? args[0].v.l->native_peer : NULL;
            int saved = 0;
            if (cnv && vm->has_bridge && vm->bridge.canvas_save) {
                (void)vm->bridge.canvas_save(vm->bridge.user_data, cnv);
                saved = 1;
                if ((lv.v.i != 0 || tv.v.i != 0) && vm->bridge.canvas_translate) {
                    vm->bridge.canvas_translate(vm->bridge.user_data, cnv, (float)lv.v.i, (float)tv.v.i);
                }
            }
            art_value_t dr = art_val_void();
            (void)art_vm_invoke_resolved(vm, ch->class_desc, "draw", "(Landroid/graphics/Canvas;)V",
                                         ch, &args[0], 1, 0, &dr);
            if (vm->pending_exception) vm->pending_exception = NULL;
            if (saved && vm->bridge.canvas_restore) {
                vm->bridge.canvas_restore(vm->bridge.user_data, cnv);
            }
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "draw") == 0 && this_obj && arg_count >= 1) {
            libcore_view_draw_helper(vm, this_obj, args[0]);
            return 1;
        }
        if (strcmp(method_name, "setInflatedId") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__inflatedId", art_val_int(args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "getInflatedId") == 0 && this_obj) {
            art_value_t v = art_val_int(-1);
            art_obj_get_field(this_obj, "__inflatedId", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i);
            return 1;
        }
        if (strcmp(method_name, "setLayoutResource") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__layoutResId", art_val_int(args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "getLayoutResource") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "__layoutResId", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i);
            return 1;
        }
        if (strcmp(method_name, "setLayoutInflater") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__inflater", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getLayoutInflater") == 0 && this_obj &&
            art_obj_is_instance_of(vm, this_obj, "Landroid/view/ViewStub;")) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__inflater", &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if (strcmp(method_name, "generateDefaultLayoutParams") == 0 && this_obj) {
            if (out_ret) *out_ret = art_val_obj(make_default_layout_params(vm, this_obj));
            return 1;
        }
        if (strcmp(method_name, "getParent") == 0 && this_obj) {
            art_value_t pv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__parent", &pv);
            if (out_ret) *out_ret = pv;
            return 1;
        }
        if (strcmp(method_name, "getRootView") == 0 && this_obj) {
            art_object_t *cur = this_obj;
            for (int d = 0; d < 32; d++) {
                art_value_t pv = art_val_obj(NULL);
                if (art_obj_get_field(cur, "__parent", &pv) != 0 || !pv.v.l) break;
                cur = pv.v.l;
            }
            if (out_ret) *out_ret = art_val_obj(cur);
            return 1;
        }
        if (strcmp(method_name, "getWindowToken") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "isAttachedToWindow") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "inflate") == 0 && this_obj &&
            art_obj_is_instance_of(vm, this_obj, "Landroid/view/ViewStub;")) {
            art_value_t resv = art_val_int(0), idv = art_val_int(-1);
            art_value_t pv = art_val_obj(NULL), cv = art_val_obj(NULL), infv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__layoutResId", &resv);
            art_obj_get_field(this_obj, "__inflatedId", &idv);
            art_obj_get_field(this_obj, "__parent", &pv);
            art_obj_get_field(this_obj, "__ctx", &cv);
            art_obj_get_field(this_obj, "__inflater", &infv);
            art_object_t *parent = (pv.kind == ART_VAL_OBJECT) ? pv.v.l : NULL;
            art_object_t *ctx = (cv.kind == ART_VAL_OBJECT && cv.v.l) ? cv.v.l
                              : (vm->main_activity_obj ? vm->main_activity_obj : vm->application_obj);
            art_object_t *inf = (infv.kind == ART_VAL_OBJECT) ? infv.v.l : NULL;
            if (!inf && ctx) {
                art_value_t c_arg = art_val_obj(ctx);
                art_value_t fv = art_val_obj(NULL);
                if (art_vm_invoke_resolved(vm, "Landroid/view/LayoutInflater;", "from",
                                           "(Landroid/content/Context;)Landroid/view/LayoutInflater;",
                                           NULL, &c_arg, 1, 0, &fv) == 0 &&
                    !vm->pending_exception && fv.kind == ART_VAL_OBJECT) {
                    inf = fv.v.l;
                }
                if (vm->pending_exception) return 1;
            }
            art_object_t *inflated = NULL;
            if (inf && resv.v.i != 0) {
                art_value_t iargs[3] = { art_val_int(resv.v.i), art_val_obj(parent), art_val_int(0) };
                art_value_t rv = art_val_obj(NULL);
                if (art_vm_invoke_resolved(vm, inf->class_desc, "inflate",
                                           "(ILandroid/view/ViewGroup;Z)Landroid/view/View;",
                                           inf, iargs, 3, 0, &rv) == 0 &&
                    !vm->pending_exception && rv.kind == ART_VAL_OBJECT && rv.v.l) {
                    inflated = rv.v.l;
                }
                if (vm->pending_exception) return 1;
            }
            if (!inflated && resv.v.i != 0 && vm->has_bridge && vm->bridge.layout_inflate) {
                inflated = vm->bridge.layout_inflate(vm->bridge.user_data, vm, ctx, resv.v.i);
            }
            if (!inflated) {
                inflated = art_vm_new_object(vm, "Landroid/view/View;");
            }
            if (inflated) {
                if (idv.v.i != -1 && idv.v.i != 0) {
                    art_obj_set_field(inflated, "__id", art_val_int(idv.v.i));
                    if (vm->has_bridge && vm->bridge.view_set_id && inflated->native_peer) {
                        vm->bridge.view_set_id(vm->bridge.user_data, inflated->native_peer, idv.v.i);
                    }
                }
                if (parent) {
                    art_obj_set_field(inflated, "__parent", art_val_obj(parent));
                    art_value_t slp = art_val_obj(NULL), ilp = art_val_obj(NULL);
                    if ((art_obj_get_field(inflated, "__layoutParams", &ilp) != 0 || !ilp.v.l) &&
                        art_obj_get_field(this_obj, "__layoutParams", &slp) == 0 && slp.v.l) {
                        art_obj_set_field(inflated, "__layoutParams", slp);
                    }
                    int replaced = 0;
                    for (size_t i = 0; i < parent->map_count; i++) {
                        if (parent->map_vals[i].kind == ART_VAL_OBJECT &&
                            parent->map_vals[i].v.l == this_obj) {
                            parent->map_vals[i] = art_val_obj(inflated);
                            replaced = 1;
                            break;
                        }
                    }
                    if (!replaced) obj_list_add(parent, art_val_obj(inflated));
                    if (vm->has_bridge && vm->bridge.view_add_child &&
                        parent->native_peer && inflated->native_peer) {
                        vm->bridge.view_add_child(vm->bridge.user_data,
                                                  parent->native_peer, inflated->native_peer);
                    }
                }
            }
            if (out_ret) *out_ret = art_val_obj(inflated);
            return 1;
        }
        if (strcmp(method_name, "setLayoutParams") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__layoutParams", args[0]);
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                sync_view_layout_params_to_native(vm, this_obj, args[0].v.l);
            }
            art_obj_set_field(this_obj, "__needsLayout", art_val_int(1));
            return 1;
        }
        if (strcmp(method_name, "getLayoutParams") == 0 && this_obj) {
            art_value_t lp = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__layoutParams", &lp) != 0 || !lp.v.l) {
                art_value_t pv = art_val_obj(NULL);
                (void)art_obj_get_field(this_obj, "__parent", &pv);
                lp = art_val_obj(make_default_layout_params(vm, pv.v.l));
                art_obj_set_field(this_obj, "__layoutParams", lp);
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
        if (strcmp(method_name, "getViewTreeObserver") == 0 && this_obj) {
            art_value_t vv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__vto", &vv) != 0 || !vv.v.l) {
                vv = art_val_obj(art_vm_new_object(vm, "Landroid/view/ViewTreeObserver;"));
                art_obj_set_field(this_obj, "__vto", vv);
            }
            if (out_ret) *out_ret = vv;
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
    return 0;
}

static __attribute__((noinline)) int libcore_invoke_context_res(art_vm_t *vm,
                                                                const char *class_desc,
                                                                const char *method_name,
                                                                const char *method_sig,
                                                                art_object_t *this_obj,
                                                                const art_value_t *args,
                                                                int arg_count,
                                                                art_value_t *out_ret) {
    char tmp[128];
    (void)tmp;

    /* 12. android.app.Activity & android.content.Context */
    if (is_activity_or_context(vm, class_desc, this_obj)) {
        if (strcmp(method_name, "setContentView") == 0 && this_obj && arg_count >= 1) {
            if (args[0].kind == ART_VAL_INT || (method_sig && strncmp(method_sig, "(I)", 3) == 0)) {
                art_object_t *root_obj = NULL;
                /* 1. If Activity overrides getSystemService("layout_inflater") (e.g. X2C LayoutInflater),
                 *    delegate layout inflation to the custom Java LayoutInflater first. */
                if (art_vm_find_dex_method(vm, this_obj->class_desc, "getSystemService",
                                           "(Ljava/lang/String;)Ljava/lang/Object;", 1) != NULL) {
                    art_value_t sarg = art_val_obj(art_vm_new_string(vm, "layout_inflater"));
                    art_value_t inf_v = art_val_obj(NULL);
                    if (art_vm_invoke_resolved(vm, this_obj->class_desc, "getSystemService",
                                               "(Ljava/lang/String;)Ljava/lang/Object;",
                                               this_obj, &sarg, 1, 0, &inf_v) == 0 &&
                        !vm->pending_exception &&
                        inf_v.kind == ART_VAL_OBJECT && inf_v.v.l) {
                        art_object_t *inf = inf_v.v.l;
                        if (art_vm_find_dex_method(vm, inf->class_desc, "inflate",
                                                   "(ILandroid/view/ViewGroup;Z)Landroid/view/View;", 1) != NULL) {
                            art_value_t iargs[3] = {
                                art_val_int(args[0].v.i), art_val_obj(NULL), art_val_int(0)
                            };
                            art_value_t rv = art_val_obj(NULL);
                            if (art_vm_invoke_resolved(vm, inf->class_desc, "inflate",
                                                       "(ILandroid/view/ViewGroup;Z)Landroid/view/View;",
                                                       inf, iargs, 3, 0, &rv) == 0 &&
                                !vm->pending_exception &&
                                rv.kind == ART_VAL_OBJECT && rv.v.l) {
                                root_obj = rv.v.l;
                            }
                        } else if (art_vm_find_dex_method(vm, inf->class_desc, "inflate",
                                                          "(ILandroid/view/ViewGroup;)Landroid/view/View;", 1) != NULL) {
                            art_value_t iargs[2] = {
                                art_val_int(args[0].v.i), art_val_obj(NULL)
                            };
                            art_value_t rv = art_val_obj(NULL);
                            if (art_vm_invoke_resolved(vm, inf->class_desc, "inflate",
                                                       "(ILandroid/view/ViewGroup;)Landroid/view/View;",
                                                       inf, iargs, 2, 0, &rv) == 0 &&
                                !vm->pending_exception &&
                                rv.kind == ART_VAL_OBJECT && rv.v.l) {
                                root_obj = rv.v.l;
                            }
                        }
                    }
                    if (vm->pending_exception) return 1;
                }
                /* 2. Binary AXML LayoutInflater fallback: setContentView(R.layout.*) */
                if (!root_obj && vm->has_bridge && vm->bridge.layout_inflate) {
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
            art_value_t cv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__contentView", &cv) == 0 && cv.v.l) {
                found = headless_find_view_by_id(cv.v.l, args[0].v.i);
            }
            if (!found && vm->has_bridge && vm->bridge.view_find_by_id && vm->bridge.view_get_java_obj) {
                void *peer = vm->bridge.view_find_by_id(vm->bridge.user_data, NULL, args[0].v.i);
                if (peer) found = vm->bridge.view_get_java_obj(vm->bridge.user_data, peer);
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
            if (this_obj &&
                art_vm_find_dex_method(vm, this_obj->class_desc, "getSystemService",
                                       "(Ljava/lang/String;)Ljava/lang/Object;", 1) != NULL) {
                art_value_t sarg = art_val_obj(art_vm_new_string(vm, "layout_inflater"));
                art_value_t inf_v = art_val_obj(NULL);
                if (art_vm_invoke_resolved(vm, this_obj->class_desc, "getSystemService",
                                           "(Ljava/lang/String;)Ljava/lang/Object;",
                                           this_obj, &sarg, 1, 0, &inf_v) == 0 &&
                    !vm->pending_exception &&
                    inf_v.kind == ART_VAL_OBJECT && inf_v.v.l) {
                    if (out_ret) *out_ret = inf_v;
                    return 1;
                }
                if (vm->pending_exception) return 1;
            }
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
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->kind == ART_OBJ_CLASS) {
                art_value_t nv = art_val_obj(NULL);
                art_obj_get_field(args[0].v.l, "name", &nv);
                const char *cname = art_obj_get_string(nv.v.l);
                char norm_cls[192];
                if (cname && *cname) {
                    art_normalize_class_desc(cname, norm_cls, sizeof(norm_cls));
                } else {
                    snprintf(norm_cls, sizeof(norm_cls), "Ljava/lang/Object;");
                }
                art_object_t *svc = art_vm_new_object(vm, norm_cls);
                art_obj_set_field(svc, "__ctx", art_val_obj(this_obj));
                if (out_ret) *out_ret = art_val_obj(svc);
                return 1;
            }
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
            else if (sname && strcmp(sname, "jobscheduler") == 0) cls = "Landroid/app/job/JobScheduler;";
            else if (sname && strcmp(sname, "account") == 0) cls = "Landroid/accounts/AccountManager;";
            else if (sname && strcmp(sname, "telephony_subscription_service") == 0) cls = "Landroid/telephony/SubscriptionManager;";
            else if (sname && strcmp(sname, "uimode") == 0) cls = "Landroid/app/UiModeManager;";
            else if (sname && strcmp(sname, "user") == 0) cls = "Landroid/os/UserManager;";
            else if (sname && strcmp(sname, "storage") == 0) cls = "Landroid/os/storage/StorageManager;";
            else if (sname && strcmp(sname, "batterymanager") == 0) cls = "Landroid/os/BatteryManager;";
            else if (sname && strcmp(sname, "keyguard") == 0) cls = "Landroid/app/KeyguardManager;";
            else if (sname && strcmp(sname, "download") == 0) cls = "Landroid/app/DownloadManager;";
            else if (sname && strcmp(sname, "appops") == 0) cls = "Landroid/app/AppOpsManager;";
            else if (sname && strcmp(sname, "usagestats") == 0) cls = "Landroid/app/usage/UsageStatsManager;";
            else if (sname && strcmp(sname, "shortcut") == 0) cls = "Landroid/content/pm/ShortcutManager;";
            else if (sname && strcmp(sname, "accessibility") == 0) cls = "Landroid/view/accessibility/AccessibilityManager;";
            else if (sname && strcmp(sname, "systemhealth") == 0) cls = "Landroid/os/health/SystemHealthManager;";
            art_object_t *svc = art_vm_new_object(vm, cls);
            art_obj_set_field(svc, "__ctx", art_val_obj(this_obj));
            if (out_ret) *out_ret = art_val_obj(svc);
            return 1;
        }
        if (strcmp(method_name, "setTheme") == 0) {
            if (this_obj && arg_count >= 1) art_obj_set_field(this_obj, "__themeResId", args[0]);
            return 1;
        }
        if (strcmp(method_name, "onAttachedToWindow") == 0 ||
            strcmp(method_name, "onWindowFocusChanged") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getCurrentFocus") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "getClassLoader") == 0) {
            if (out_ret) *out_ret = art_val_obj(vm->app_loader);
            return 1;
        }
        if (strcmp(method_name, "getResourceAsStream") == 0 ||
            strcmp(method_name, "getResource") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "getPackageManager") == 0) {
            art_object_t *pm = art_vm_new_object(vm, "Landroid/content/pm/PackageManager;");
            if (out_ret) *out_ret = art_val_obj(pm);
            return 1;
        }
        if (strcmp(method_name, "getApplicationInfo") == 0) {
            if (out_ret) *out_ret = art_val_obj(make_application_info(vm));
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
        if (strcmp(method_name, "getFileStreamPath") == 0 && arg_count >= 1) {
            const char *dir = (vm->has_bridge && vm->bridge.context_get_files_dir)
                              ? vm->bridge.context_get_files_dir(vm->bridge.user_data) : "data/files";
            const char *fn = art_obj_get_string(args[0].v.l);
            char pbuf[512];
            snprintf(pbuf, sizeof(pbuf), "%.250s/%.200s", dir ? dir : "data/files", fn ? fn : "");
            art_object_t *f = art_vm_new_object(vm, "Ljava/io/File;");
            art_value_t fa = art_val_obj(art_vm_new_string(vm, pbuf));
            art_value_t dummy = art_val_void();
            (void)art_vm_invoke_resolved(vm, "Ljava/io/File;", "<init>", "(Ljava/lang/String;)V",
                                         f, &fa, 1, 0, &dummy);
            if (out_ret) *out_ret = art_val_obj(f);
            return 1;
        }
        if (strcmp(method_name, "deleteFile") == 0 && arg_count >= 1) {
            const char *dir = (vm->has_bridge && vm->bridge.context_get_files_dir)
                              ? vm->bridge.context_get_files_dir(vm->bridge.user_data) : "data/files";
            const char *fn = art_obj_get_string(args[0].v.l);
            char pbuf[512];
            snprintf(pbuf, sizeof(pbuf), "%.250s/%.200s", dir ? dir : "data/files", fn ? fn : "");
            int ok = (fn && *fn && unlink(pbuf) == 0) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(ok);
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
        if (strcmp(method_name, "createPackageContext") == 0) {
            const char *req_pkg = (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                  ? art_obj_get_string(args[0].v.l) : NULL;
            const char *own_pkg = (vm->has_bridge && vm->bridge.context_get_package_name)
                                  ? vm->bridge.context_get_package_name(vm->bridge.user_data)
                                  : "com.bb10.android7";
            if (!req_pkg || !req_pkg[0] || (own_pkg && strcmp(req_pkg, own_pkg) == 0)) {
                if (out_ret) *out_ret = art_val_obj(this_obj ? this_obj : vm->application_obj);
                return 1;
            }
            art_vm_throw(vm, "Landroid/content/pm/PackageManager$NameNotFoundException;", req_pkg);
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
            /* Return a plain Context (not a ContextWrapper) so unwrap loops like
             * while (ctx instanceof ContextWrapper) ctx = ctx.getBaseContext() terminate. */
            art_value_t bcv = art_val_obj(NULL);
            if (this_obj) {
                if (art_obj_get_field(this_obj, "__baseCtx", &bcv) != 0 || !bcv.v.l) {
                    bcv = art_val_obj(art_vm_new_object(vm, "Landroid/content/Context;"));
                    art_obj_set_field(this_obj, "__baseCtx", bcv);
                }
            } else {
                bcv = art_val_obj(art_vm_new_object(vm, "Landroid/content/Context;"));
            }
            if (out_ret) *out_ret = bcv;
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
        if (strcmp(method_name, "registerActivityLifecycleCallbacks") == 0 ||
            strcmp(method_name, "unregisterActivityLifecycleCallbacks") == 0 ||
            strcmp(method_name, "registerComponentCallbacks") == 0 ||
            strcmp(method_name, "unregisterComponentCallbacks") == 0) {
            return 1;
        }
        if (strcmp(method_name, "isDeviceProtectedStorage") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getProcessName") == 0) {
            const char *pname = vm->compat.package_name[0] ? vm->compat.package_name : "com.bb10.android7";
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, pname));
            return 1;
        }
        if (strcmp(method_name, "setRequestedOrientation") == 0 && arg_count >= 1) {
            if (this_obj) art_obj_set_field(this_obj, "__orientation", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getRequestedOrientation") == 0) {
            art_value_t ov = art_val_int(-1);
            if (this_obj) (void)art_obj_get_field(this_obj, "__orientation", &ov);
            if (out_ret) *out_ret = art_val_int(ov.v.i);
            return 1;
        }
        if (strcmp(method_name, "isTaskRoot") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getReferrer") == 0 ||
            strcmp(method_name, "getCallingPackage") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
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
        if (strcmp(method_name, "obtainStyledAttributes") == 0) {
            if (out_ret) *out_ret = art_val_obj(make_typed_array(vm, args, arg_count));
            return 1;
        }
        if (strcmp(method_name, "getTheme") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/content/res/Resources$Theme;"));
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

    if (strcmp(class_desc, "Landroid/content/res/Resources$Theme;") == 0) {
        if (strcmp(method_name, "obtainStyledAttributes") == 0) {
            if (out_ret) *out_ret = art_val_obj(make_typed_array(vm, args, arg_count));
            return 1;
        }
        if (strcmp(method_name, "resolveAttribute") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "applyStyle") == 0 || strcmp(method_name, "setTo") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/content/res/TypedArray;") == 0) {
        if (strcmp(method_name, "getColor") == 0 ||
            strcmp(method_name, "getDimensionPixelSize") == 0 ||
            strcmp(method_name, "getDimensionPixelOffset") == 0 ||
            strcmp(method_name, "getInt") == 0 ||
            strcmp(method_name, "getInteger") == 0 ||
            strcmp(method_name, "getResourceId") == 0 ||
            strcmp(method_name, "getLayoutDimension") == 0) {
            int32_t def = (arg_count >= 2) ? args[1].v.i : 0;
            if (out_ret) *out_ret = art_val_int(def);
            return 1;
        }
        if (strcmp(method_name, "getBoolean") == 0) {
            int32_t def = (arg_count >= 2 && args[1].v.i != 0) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(def);
            return 1;
        }
        if (strcmp(method_name, "getDimension") == 0 ||
            strcmp(method_name, "getFloat") == 0) {
            float def = (arg_count >= 2) ? args[1].v.f : 0.0f;
            if (out_ret) *out_ret = art_val_float(def);
            return 1;
        }
        if (strcmp(method_name, "getColorStateList") == 0 ||
            strcmp(method_name, "getString") == 0 ||
            strcmp(method_name, "getText") == 0 ||
            strcmp(method_name, "getDrawable") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "hasValue") == 0 ||
            strcmp(method_name, "getIndexCount") == 0 ||
            strcmp(method_name, "getIndex") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "length") == 0) {
            art_value_t lv = art_val_int(0);
            if (this_obj) (void)art_obj_get_field(this_obj, "__len", &lv);
            if (out_ret) *out_ret = art_val_int(lv.v.i);
            return 1;
        }
        if (strcmp(method_name, "recycle") == 0 || strcmp(method_name, "close") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/view/KeyCharacterMap;") == 0) {
        if (strcmp(method_name, "deviceHasKey") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "deviceHasKeys") == 0 && arg_count >= 1 &&
            args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "[Z", args[0].v.l->array_len));
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/view/KeyEvent;") == 0) {
        if (strcmp(method_name, "getEventTime") == 0 || strcmp(method_name, "getDownTime") == 0) {
            const char *fld = (strcmp(method_name, "getDownTime") == 0) ? "__downTime" : "__eventTime";
            art_value_t tv = art_val_long(0);
            if (!this_obj || art_obj_get_field(this_obj, fld, &tv) != 0) {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                tv = art_val_long((int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L));
            }
            if (out_ret) *out_ret = art_val_long(tv.v.j);
            return 1;
        }
        if (strcmp(method_name, "getRepeatCount") == 0) {
            art_value_t rv = art_val_int(0);
            if (this_obj) (void)art_obj_get_field(this_obj, "__repeatCount", &rv);
            if (out_ret) *out_ret = art_val_int(rv.v.i);
            return 1;
        }
        if (strcmp(method_name, "getMetaState") == 0 ||
            strcmp(method_name, "isCanceled") == 0 ||
            strcmp(method_name, "isSystem") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "isTracking") == 0) {
            art_value_t tv = art_val_int(0);
            if (this_obj) (void)art_obj_get_field(this_obj, "__tracking", &tv);
            if (out_ret) *out_ret = art_val_int(tv.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "startTracking") == 0) {
            if (this_obj) art_obj_set_field(this_obj, "__tracking", art_val_int(1));
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/view/ViewTreeObserver;") == 0) {
        if (strcmp(method_name, "isAlive") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "addOnGlobalFocusChangeListener") == 0 ||
            strcmp(method_name, "removeOnGlobalFocusChangeListener") == 0 ||
            strcmp(method_name, "addOnGlobalLayoutListener") == 0 ||
            strcmp(method_name, "removeOnGlobalLayoutListener") == 0 ||
            strcmp(method_name, "removeGlobalOnLayoutListener") == 0 ||
            strcmp(method_name, "addOnPreDrawListener") == 0 ||
            strcmp(method_name, "removeOnPreDrawListener") == 0 ||
            strcmp(method_name, "addOnDrawListener") == 0 ||
            strcmp(method_name, "removeOnDrawListener") == 0 ||
            strcmp(method_name, "addOnWindowFocusChangeListener") == 0 ||
            strcmp(method_name, "removeOnWindowFocusChangeListener") == 0 ||
            strcmp(method_name, "addOnScrollChangedListener") == 0 ||
            strcmp(method_name, "removeOnScrollChangedListener") == 0 ||
            strcmp(method_name, "addOnTouchModeChangeListener") == 0 ||
            strcmp(method_name, "removeOnTouchModeChangeListener") == 0 ||
            strcmp(method_name, "addOnWindowAttachListener") == 0 ||
            strcmp(method_name, "removeOnWindowAttachListener") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/view/accessibility/AccessibilityManager;") == 0) {
        if (strcmp(method_name, "isEnabled") == 0 ||
            strcmp(method_name, "isTouchExplorationEnabled") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getEnabledAccessibilityServiceList") == 0 ||
            strcmp(method_name, "getInstalledAccessibilityServiceList") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
        if (strcmp(method_name, "addAccessibilityStateChangeListener") == 0 ||
            strcmp(method_name, "removeAccessibilityStateChangeListener") == 0 ||
            strcmp(method_name, "addTouchExplorationStateChangeListener") == 0 ||
            strcmp(method_name, "removeTouchExplorationStateChangeListener") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "sendAccessibilityEvent") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/appwidget/AppWidgetManager;") == 0) {
        if (strcmp(method_name, "getInstance") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/appwidget/AppWidgetManager;"));
            return 1;
        }
        if (strcmp(method_name, "getAppWidgetIds") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "[I", 0));
            return 1;
        }
        if (strcmp(method_name, "updateAppWidget") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/logging/Logger;") == 0) {
        if (strcmp(method_name, "getLogger") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/logging/Logger;"));
            return 1;
        }
        if (strcmp(method_name, "isLoggable") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getLevel") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "log") == 0 || strcmp(method_name, "logp") == 0 ||
            strcmp(method_name, "logrb") == 0 || strcmp(method_name, "info") == 0 ||
            strcmp(method_name, "warning") == 0 || strcmp(method_name, "severe") == 0 ||
            strcmp(method_name, "config") == 0 || strcmp(method_name, "fine") == 0 ||
            strcmp(method_name, "finer") == 0 || strcmp(method_name, "finest") == 0 ||
            strcmp(method_name, "setLevel") == 0 || strcmp(method_name, "addHandler") == 0 ||
            strcmp(method_name, "removeHandler") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/security/Security;") == 0) {
        if (strcmp(method_name, "getProvider") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "getProviders") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "[Ljava/security/Provider;", 0));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljavax/crypto/KeyGenerator;") == 0) {
        if (strcmp(method_name, "getInstance") == 0 && arg_count >= 1) {
            art_object_t *kg = art_vm_new_object(vm, "Ljavax/crypto/KeyGenerator;");
            if (kg) {
                art_value_t av = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                                 ? args[0] : art_val_obj(art_vm_new_string(vm, "AES"));
                art_obj_set_field(kg, "__alg", av);
                art_obj_set_field(kg, "__keyBits", art_val_int(128));
            }
            if (out_ret) *out_ret = art_val_obj(kg);
            return 1;
        }
        if (strcmp(method_name, "init") == 0 && this_obj) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_INT) {
                art_obj_set_field(this_obj, "__keyBits", art_val_int(args[0].v.i));
            }
            return 1;
        }
        if (strcmp(method_name, "generateKey") == 0 && this_obj) {
            art_value_t av = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__alg", &av);
            if (!av.v.l) av = art_val_obj(art_vm_new_string(vm, "AES"));
            art_value_t kv = art_val_int(128);
            art_obj_get_field(this_obj, "__keyBits", &kv);
            int bits = kv.v.i;
            if (bits < 64) bits = 64;
            if (bits > 512) bits = 512;
            int nbytes = bits / 8;
            art_object_t *raw = art_vm_new_array(vm, "B", nbytes);
            if (raw) {
                uint64_t seed = (uint64_t)time(NULL) ^ (uint64_t)(uintptr_t)this_obj;
                for (int i = 0; i < nbytes; i++) {
                    seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
                    art_array_set(raw, i, art_val_int((int8_t)((seed >> 24) & 0xFFU)));
                }
            }
            art_object_t *sk = art_vm_new_object(vm, "Ljavax/crypto/spec/SecretKeySpec;");
            if (sk) {
                art_obj_set_field(sk, "__key", art_val_obj(raw));
                art_obj_set_field(sk, "__alg", av);
            }
            if (out_ret) *out_ret = art_val_obj(sk);
            return 1;
        }
        if (strcmp(method_name, "getAlgorithm") == 0 && this_obj) {
            art_value_t av = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__alg", &av);
            if (out_ret) *out_ret = av.v.l ? av : art_val_obj(art_vm_new_string(vm, "AES"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljavax/crypto/spec/SecretKeySpec;") == 0 ||
        strcmp(class_desc, "Ljavax/crypto/SecretKey;") == 0 ||
        strcmp(class_desc, "Ljava/security/Key;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            art_object_t *src = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            int off = 0;
            int len = (src && src->kind == ART_OBJ_ARRAY) ? src->array_len : 0;
            art_value_t alg_v = args[arg_count - 1];
            if (arg_count >= 4 && args[1].kind == ART_VAL_INT && args[2].kind == ART_VAL_INT) {
                off = args[1].v.i;
                len = args[2].v.i;
            }
            if (off < 0) off = 0;
            if (len < 0) len = 0;
            if (src && src->kind == ART_OBJ_ARRAY && off + len > src->array_len) {
                len = (off < src->array_len) ? (src->array_len - off) : 0;
            }
            art_object_t *copy = art_vm_new_array(vm, "B", len);
            if (copy && src && src->kind == ART_OBJ_ARRAY) {
                for (int i = 0; i < len; i++) {
                    art_value_t bv = art_val_int(0);
                    art_array_get(src, off + i, &bv);
                    art_array_set(copy, i, bv);
                }
            }
            art_obj_set_field(this_obj, "__key", art_val_obj(copy));
            art_obj_set_field(this_obj, "__alg", alg_v);
            return 1;
        }
        if (strcmp(method_name, "getEncoded") == 0 && this_obj) {
            art_value_t kv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__key", &kv);
            if (out_ret) *out_ret = kv;
            return 1;
        }
        if (strcmp(method_name, "getAlgorithm") == 0 && this_obj) {
            art_value_t av = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__alg", &av);
            if (out_ret) *out_ret = av.v.l ? av : art_val_obj(art_vm_new_string(vm, "AES"));
            return 1;
        }
        if (strcmp(method_name, "getFormat") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "RAW"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljavax/crypto/spec/IvParameterSpec;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_object_t *src = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            int off = 0;
            int len = (src && src->kind == ART_OBJ_ARRAY) ? src->array_len : 0;
            if (arg_count >= 3 && args[1].kind == ART_VAL_INT && args[2].kind == ART_VAL_INT) {
                off = args[1].v.i;
                len = args[2].v.i;
            }
            if (off < 0) off = 0;
            if (len < 0) len = 0;
            if (src && src->kind == ART_OBJ_ARRAY && off + len > src->array_len) {
                len = (off < src->array_len) ? (src->array_len - off) : 0;
            }
            art_object_t *copy = art_vm_new_array(vm, "B", len);
            if (copy && src && src->kind == ART_OBJ_ARRAY) {
                for (int i = 0; i < len; i++) {
                    art_value_t bv = art_val_int(0);
                    art_array_get(src, off + i, &bv);
                    art_array_set(copy, i, bv);
                }
            }
            art_obj_set_field(this_obj, "__iv", art_val_obj(copy));
            return 1;
        }
        if (strcmp(method_name, "getIV") == 0 && this_obj) {
            art_value_t ivv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__iv", &ivv);
            if (out_ret) *out_ret = ivv;
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/database/sqlite/SQLiteOpenHelper;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/database/sqlite/SQLiteOpenHelper;"))) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 2) art_obj_set_field(this_obj, "__dbName", args[1]);
            return 1;
        }
        if ((strcmp(method_name, "getWritableDatabase") == 0 ||
             strcmp(method_name, "getReadableDatabase") == 0) && this_obj) {
            art_value_t dbv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__db", &dbv) != 0 || !dbv.v.l) {
                art_object_t *db = art_vm_new_object(vm, "Landroid/database/sqlite/SQLiteDatabase;");
                dbv = art_val_obj(db);
                art_obj_set_field(this_obj, "__db", dbv);
                if (db && art_vm_find_dex_method(vm, this_obj->class_desc, "onCreate",
                                                 "(Landroid/database/sqlite/SQLiteDatabase;)V", 1) != NULL) {
                    art_value_t dummy = art_val_void();
                    (void)art_vm_invoke_resolved(vm, this_obj->class_desc, "onCreate",
                                                 "(Landroid/database/sqlite/SQLiteDatabase;)V",
                                                 this_obj, &dbv, 1, 0, &dummy);
                }
            }
            if (out_ret) *out_ret = dbv;
            return 1;
        }
        if (strcmp(method_name, "getDatabaseName") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__dbName", &nv);
            if (out_ret) *out_ret = nv;
            return 1;
        }
        if (strcmp(method_name, "close") == 0 ||
            strcmp(method_name, "setWriteAheadLoggingEnabled") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/database/sqlite/SQLiteDatabase;") == 0) {
        if (strcmp(method_name, "execSQL") == 0 ||
            strcmp(method_name, "beginTransaction") == 0 ||
            strcmp(method_name, "beginTransactionNonExclusive") == 0 ||
            strcmp(method_name, "setTransactionSuccessful") == 0 ||
            strcmp(method_name, "endTransaction") == 0 ||
            strcmp(method_name, "setVersion") == 0 ||
            strcmp(method_name, "close") == 0) {
            return 1;
        }
        if (strcmp(method_name, "delete") == 0 || strcmp(method_name, "update") == 0 ||
            strcmp(method_name, "isReadOnly") == 0 || strcmp(method_name, "inTransaction") == 0 ||
            strcmp(method_name, "isDbLockedByCurrentThread") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "isOpen") == 0 ||
            strcmp(method_name, "enableWriteAheadLogging") == 0 ||
            strcmp(method_name, "getVersion") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "insert") == 0 || strcmp(method_name, "insertOrThrow") == 0 ||
            strcmp(method_name, "insertWithOnConflict") == 0 ||
            strcmp(method_name, "replace") == 0 || strcmp(method_name, "replaceOrThrow") == 0) {
            if (out_ret) *out_ret = art_val_long(1LL);
            return 1;
        }
        if (strcmp(method_name, "query") == 0 || strcmp(method_name, "queryWithFactory") == 0 ||
            strcmp(method_name, "rawQuery") == 0 || strcmp(method_name, "rawQueryWithFactory") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/database/Cursor;"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/database/Cursor;") == 0) {
        if (strcmp(method_name, "moveToFirst") == 0 || strcmp(method_name, "moveToNext") == 0 ||
            strcmp(method_name, "moveToLast") == 0 || strcmp(method_name, "moveToPrevious") == 0 ||
            strcmp(method_name, "moveToPosition") == 0 || strcmp(method_name, "getCount") == 0 ||
            strcmp(method_name, "getColumnIndex") == 0 || strcmp(method_name, "getColumnIndexOrThrow") == 0 ||
            strcmp(method_name, "getColumnCount") == 0 || strcmp(method_name, "getPosition") == 0 ||
            strcmp(method_name, "getInt") == 0 || strcmp(method_name, "isClosed") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "isNull") == 0 || strcmp(method_name, "isAfterLast") == 0 ||
            strcmp(method_name, "isBeforeFirst") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getLong") == 0) { if (out_ret) *out_ret = art_val_long(0LL); return 1; }
        if (strcmp(method_name, "getFloat") == 0) { if (out_ret) *out_ret = art_val_float(0.0f); return 1; }
        if (strcmp(method_name, "getDouble") == 0) { if (out_ret) *out_ret = art_val_double(0.0); return 1; }
        if (strcmp(method_name, "getString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
        if (strcmp(method_name, "getBlob") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "[B", 0));
            return 1;
        }
        if (strcmp(method_name, "close") == 0) return 1;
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
            int dw = 1440, dh = 1440;
            float dens = 2.0f;
            if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
            }
            float d = (dens > 0.1f) ? dens : 1.0f;
            int32_t wdp = (int32_t)((float)dw / d);
            int32_t hdp = (int32_t)((float)dh / d);
            art_object_t *loc = NULL;
            art_object_t *ll = make_default_locale_list(vm, &loc);
            art_object_t *wc = art_vm_new_object(vm, "Landroid/app/WindowConfiguration;");
            art_object_t *cfg = art_vm_new_object(vm, "Landroid/content/res/Configuration;");
            if (cfg) {
                art_obj_set_field(cfg, "orientation", art_val_int((dw > dh) ? 2 : 1));
                art_obj_set_field(cfg, "fontScale", art_val_float(1.0f));
                art_obj_set_field(cfg, "densityDpi", art_val_int((int32_t)(d * 160.0f)));
                art_obj_set_field(cfg, "screenWidthDp", art_val_int(wdp));
                art_obj_set_field(cfg, "screenHeightDp", art_val_int(hdp));
                art_obj_set_field(cfg, "smallestScreenWidthDp", art_val_int(wdp < hdp ? wdp : hdp));
                art_obj_set_field(cfg, "uiMode", art_val_int(0x11));
                art_obj_set_field(cfg, "screenLayout", art_val_int(0x02));
                art_obj_set_field(cfg, "locale", art_val_obj(loc));
                art_obj_set_field(cfg, "mLocaleList", art_val_obj(ll));
                art_obj_set_field(cfg, "windowConfiguration", art_val_obj(wc));
            }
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
        if (strcmp(method_name, "obtainTypedArray") == 0 ||
            strcmp(method_name, "obtainAttributes") == 0) {
            if (out_ret) *out_ret = art_val_obj(make_typed_array(vm, args, arg_count));
            return 1;
        }
        if (strcmp(method_name, "newTheme") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/content/res/Resources$Theme;"));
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

    if (strcmp(class_desc, "Landroid/view/ViewGroup$LayoutParams;") == 0 ||
        strcmp(class_desc, "Landroid/view/ViewGroup$MarginLayoutParams;") == 0 ||
        strcmp(class_desc, "Landroid/widget/FrameLayout$LayoutParams;") == 0 ||
        strcmp(class_desc, "Landroid/widget/LinearLayout$LayoutParams;") == 0 ||
        strcmp(class_desc, "Landroid/widget/RelativeLayout$LayoutParams;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/view/ViewGroup$LayoutParams;"))) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 2 && args[0].kind == ART_VAL_INT && args[1].kind == ART_VAL_INT) {
                art_obj_set_field(this_obj, "width", args[0]);
                art_obj_set_field(this_obj, "height", args[1]);
                if (arg_count >= 3) {
                    if (args[2].kind == ART_VAL_FLOAT) art_obj_set_field(this_obj, "weight", args[2]);
                    else if (args[2].kind == ART_VAL_INT) art_obj_set_field(this_obj, "gravity", args[2]);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "setMargins") == 0 && this_obj && arg_count >= 4) {
            art_obj_set_field(this_obj, "leftMargin", args[0]);
            art_obj_set_field(this_obj, "topMargin", args[1]);
            art_obj_set_field(this_obj, "rightMargin", args[2]);
            art_obj_set_field(this_obj, "bottomMargin", args[3]);
            return 1;
        }
        if (strcmp(method_name, "setMarginStart") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "leftMargin", args[0]);
            return 1;
        }
        if (strcmp(method_name, "setMarginEnd") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "rightMargin", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getMarginStart") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "leftMargin", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i);
            return 1;
        }
        if (strcmp(method_name, "getMarginEnd") == 0 && this_obj) {
            art_value_t v = art_val_int(0);
            art_obj_get_field(this_obj, "rightMargin", &v);
            if (out_ret) *out_ret = art_val_int(v.v.i);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/UserManager;") == 0) {
        if (strcmp(method_name, "isUserUnlocked") == 0 ||
            strcmp(method_name, "isUserRunning") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/view/LayoutInflater;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/view/LayoutInflater;"))) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count == 1) {
                art_obj_set_field(this_obj, "__ctx", args[0]);
            } else if (arg_count >= 2) {
                art_obj_set_field(this_obj, "__orig", args[0]);
                art_obj_set_field(this_obj, "__ctx", args[1]);
            }
            return 1;
        }
        if (strcmp(method_name, "getContext") == 0 && this_obj) {
            art_value_t cv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__ctx", &cv);
            if (out_ret) *out_ret = cv;
            return 1;
        }
        if (strcmp(method_name, "cloneInContext") == 0 && arg_count >= 1) {
            art_object_t *inf = art_vm_new_object(vm, "Landroid/view/LayoutInflater;");
            art_obj_set_field(inf, "__ctx", args[0]);
            if (out_ret) *out_ret = art_val_obj(inf);
            return 1;
        }
        if (strcmp(method_name, "from") == 0 && arg_count >= 1) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                art_vm_find_dex_method(vm, args[0].v.l->class_desc, "getSystemService",
                                       "(Ljava/lang/String;)Ljava/lang/Object;", 1) != NULL) {
                art_value_t sarg = art_val_obj(art_vm_new_string(vm, "layout_inflater"));
                art_value_t inf_v = art_val_obj(NULL);
                if (art_vm_invoke_resolved(vm, args[0].v.l->class_desc, "getSystemService",
                                           "(Ljava/lang/String;)Ljava/lang/Object;",
                                           args[0].v.l, &sarg, 1, 0, &inf_v) == 0 &&
                    !vm->pending_exception &&
                    inf_v.kind == ART_VAL_OBJECT && inf_v.v.l) {
                    if (out_ret) *out_ret = inf_v;
                    return 1;
                }
                if (vm->pending_exception) return 1;
            }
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
                if (attach && arg_count >= 2 && args[1].v.l) {
                    obj_list_add(args[1].v.l, art_val_obj(root_obj));
                    art_obj_set_field(root_obj, "__parent", args[1]);
                    if (vm->has_bridge && vm->bridge.view_add_child) {
                        vm->bridge.view_add_child(vm->bridge.user_data, args[1].v.l->native_peer, root_obj->native_peer);
                    }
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
    return 0;
}

static __attribute__((noinline)) int libcore_invoke_uri(art_vm_t *vm,
                                                        const char *class_desc,
                                                        const char *method_name,
                                                        const char *method_sig,
                                                        art_object_t *this_obj,
                                                        const art_value_t *args,
                                                        int arg_count,
                                                        art_value_t *out_ret) {
    (void)method_sig;
    char ubuf[768];
    char ubase[512];

    if (strcmp(class_desc, "Landroid/net/Uri;") == 0) {
        art_value_t utv = art_val_obj(NULL);
        const char *ustr = "";
        if (this_obj && art_obj_get_field(this_obj, "__text", &utv) == 0 && utv.v.l) {
            const char *s = art_obj_get_string(utv.v.l);
            if (s) ustr = s;
        }
        if (strcmp(method_name, "parse") == 0 && arg_count >= 1) {
            art_object_t *u = art_vm_new_object(vm, "Landroid/net/Uri;");
            art_obj_set_field(u, "__text", args[0]);
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
        if (strcmp(method_name, "fromFile") == 0 && arg_count >= 1) {
            const char *p = NULL;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t fv = art_val_obj(NULL);
                if (art_obj_get_field(args[0].v.l, "path", &fv) == 0 && fv.v.l) {
                    p = art_obj_get_string(fv.v.l);
                }
            }
            char buf[544];
            snprintf(buf, sizeof(buf), "file://%.500s", p ? p : "");
            art_object_t *u = art_vm_new_object(vm, "Landroid/net/Uri;");
            if (u) art_obj_set_field(u, "__text", art_val_obj(art_vm_new_string(vm, buf)));
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
        if (strcmp(method_name, "withAppendedPath") == 0 && arg_count >= 2) {
            const char *base = "";
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t bv = art_val_obj(NULL);
                if (art_obj_get_field(args[0].v.l, "__text", &bv) == 0 && bv.v.l) {
                    const char *s = art_obj_get_string(bv.v.l);
                    if (s) base = s;
                }
            }
            const char *seg = (args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                              ? art_obj_get_string(args[1].v.l) : "";
            if (!seg) seg = "";
            while (*seg == '/') seg++;
            size_t blen = strlen(base);
            char buf[768];
            if (blen > 0 && base[blen - 1] == '/') {
                snprintf(buf, sizeof(buf), "%.500s%.250s", base, seg);
            } else {
                snprintf(buf, sizeof(buf), "%.500s/%.250s", base, seg);
            }
            art_object_t *u = art_vm_new_object(vm, "Landroid/net/Uri;");
            if (u) art_obj_set_field(u, "__text", art_val_obj(art_vm_new_string(vm, buf)));
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
        if (strcmp(method_name, "buildUpon") == 0) {
            art_object_t *b = art_vm_new_object(vm, "Landroid/net/Uri$Builder;");
            if (b) art_obj_set_field(b, "__text", art_val_obj(art_vm_new_string(vm, ustr)));
            if (out_ret) *out_ret = art_val_obj(b);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ustr));
            return 1;
        }
        if (strcmp(method_name, "getScheme") == 0) {
            const char *col = strstr(ustr, "://");
            if (!col) col = strchr(ustr, ':');
            if (!col || col == ustr) {
                if (out_ret) *out_ret = art_val_obj(NULL);
            } else {
                size_t n = (size_t)(col - ustr);
                char buf[128];
                if (n >= sizeof(buf)) n = sizeof(buf) - 1;
                memcpy(buf, ustr, n);
                buf[n] = '\0';
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, buf));
            }
            return 1;
        }
        if (strcmp(method_name, "getHost") == 0) {
            const char *ss = strstr(ustr, "://");
            if (!ss) {
                if (out_ret) *out_ret = art_val_obj(NULL);
            } else {
                const char *hs = ss + 3;
                const char *he = hs + strcspn(hs, "/:?#");
                if (he == hs) {
                    if (out_ret) *out_ret = art_val_obj(NULL);
                } else {
                    size_t n = (size_t)(he - hs);
                    char buf[256];
                    if (n >= sizeof(buf)) n = sizeof(buf) - 1;
                    memcpy(buf, hs, n);
                    buf[n] = '\0';
                    if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, buf));
                }
            }
            return 1;
        }
        if (strcmp(method_name, "getPath") == 0 || strcmp(method_name, "getLastPathSegment") == 0) {
            const char *ss = strstr(ustr, "://");
            const char *ps = ss ? strchr(ss + 3, '/') : ustr;
            char pbuf[512] = "";
            if (ps) {
                size_t plen = strcspn(ps, "?#");
                if (plen >= sizeof(pbuf)) plen = sizeof(pbuf) - 1;
                memcpy(pbuf, ps, plen);
                pbuf[plen] = '\0';
            }
            if (strcmp(method_name, "getPath") == 0) {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, pbuf));
            } else {
                const char *sl = strrchr(pbuf, '/');
                const char *seg = sl ? (sl + 1) : pbuf;
                if (out_ret) *out_ret = art_val_obj(*seg ? art_vm_new_string(vm, seg) : NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "getQueryParameter") == 0 && arg_count >= 1) {
            const char *key = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                              ? art_obj_get_string(args[0].v.l) : NULL;
            const char *q = strchr(ustr, '?');
            art_object_t *found = NULL;
            if (key && *key && q) {
                size_t klen = strlen(key);
                const char *p = q + 1;
                while (*p && *p != '#') {
                    const char *amp = p + strcspn(p, "&#");
                    const char *eq = memchr(p, '=', (size_t)(amp - p));
                    if (eq && (size_t)(eq - p) == klen && strncmp(p, key, klen) == 0) {
                        size_t vlen = (size_t)(amp - (eq + 1));
                        char vbuf[512];
                        if (vlen >= sizeof(vbuf)) vlen = sizeof(vbuf) - 1;
                        memcpy(vbuf, eq + 1, vlen);
                        vbuf[vlen] = '\0';
                        found = art_vm_new_string(vm, vbuf);
                        break;
                    }
                    if (*amp != '&') break;
                    p = amp + 1;
                }
            }
            if (out_ret) *out_ret = art_val_obj(found);
            return 1;
        }
        if (strcmp(method_name, "isOpaque") == 0) {
            const char *col = strchr(ustr, ':');
            const char *ss = strstr(ustr, "://");
            int opq = (col && (!ss || col < ss) && col[1] != '/') ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(opq);
            return 1;
        }
        if (strcmp(method_name, "getAuthority") == 0 || strcmp(method_name, "getEncodedAuthority") == 0 ||
            strcmp(method_name, "getUserInfo") == 0 || strcmp(method_name, "getPort") == 0) {
            const char *ss = strstr(ustr, "://");
            if (!ss) {
                if (out_ret) *out_ret = (strcmp(method_name, "getPort") == 0) ? art_val_int(-1) : art_val_obj(NULL);
                return 1;
            }
            const char *as = ss + 3;
            const char *ae = as + strcspn(as, "/?#");
            size_t alen = (size_t)(ae - as);
            char abuf[256];
            if (alen >= sizeof(abuf)) alen = sizeof(abuf) - 1;
            memcpy(abuf, as, alen);
            abuf[alen] = '\0';
            if (strcmp(method_name, "getAuthority") == 0 || strcmp(method_name, "getEncodedAuthority") == 0) {
                if (out_ret) *out_ret = art_val_obj(alen ? art_vm_new_string(vm, abuf) : NULL);
                return 1;
            }
            const char *at = strchr(abuf, '@');
            if (strcmp(method_name, "getUserInfo") == 0) {
                if (!at) {
                    if (out_ret) *out_ret = art_val_obj(NULL);
                } else {
                    size_t ulen = (size_t)(at - abuf);
                    char ubuf[128];
                    if (ulen >= sizeof(ubuf)) ulen = sizeof(ubuf) - 1;
                    memcpy(ubuf, abuf, ulen);
                    ubuf[ulen] = '\0';
                    if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ubuf));
                }
                return 1;
            }
            const char *hp = at ? (at + 1) : abuf;
            const char *col = strchr(hp, ':');
            int port = (col && col[1] >= '0' && col[1] <= '9') ? atoi(col + 1) : -1;
            if (out_ret) *out_ret = art_val_int(port);
            return 1;
        }
        if (strcmp(method_name, "getQuery") == 0 || strcmp(method_name, "getEncodedQuery") == 0) {
            const char *q = strchr(ustr, '?');
            if (!q) {
                if (out_ret) *out_ret = art_val_obj(NULL);
            } else {
                size_t qlen = strcspn(q + 1, "#");
                char qbuf[512];
                if (qlen >= sizeof(qbuf)) qlen = sizeof(qbuf) - 1;
                memcpy(qbuf, q + 1, qlen);
                qbuf[qlen] = '\0';
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, qbuf));
            }
            return 1;
        }
        if (strcmp(method_name, "getFragment") == 0 || strcmp(method_name, "getEncodedFragment") == 0) {
            const char *f = strchr(ustr, '#');
            if (out_ret) *out_ret = art_val_obj(f ? art_vm_new_string(vm, f + 1) : NULL);
            return 1;
        }
        if (strcmp(method_name, "getEncodedPath") == 0) {
            const char *ss = strstr(ustr, "://");
            const char *ps = ss ? strchr(ss + 3, '/') : ustr;
            char pbuf[512] = "";
            if (ps) {
                size_t plen = strcspn(ps, "?#");
                if (plen >= sizeof(pbuf)) plen = sizeof(pbuf) - 1;
                memcpy(pbuf, ps, plen);
                pbuf[plen] = '\0';
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, pbuf));
            return 1;
        }
        if (strcmp(method_name, "getEncodedUserInfo") == 0) {
            const char *ss = strstr(ustr, "://");
            art_object_t *res = NULL;
            if (ss) {
                const char *as = ss + 3;
                const char *ae = as + strcspn(as, "/?#");
                const char *at = memchr(as, '@', (size_t)(ae - as));
                if (at) {
                    size_t ulen = (size_t)(at - as);
                    char ubuf[128];
                    if (ulen >= sizeof(ubuf)) ulen = sizeof(ubuf) - 1;
                    memcpy(ubuf, as, ulen);
                    ubuf[ulen] = '\0';
                    res = art_vm_new_string(vm, ubuf);
                }
            }
            if (out_ret) *out_ret = art_val_obj(res);
            return 1;
        }
        if (strcmp(method_name, "getSchemeSpecificPart") == 0 ||
            strcmp(method_name, "getEncodedSchemeSpecificPart") == 0) {
            const char *col = strchr(ustr, ':');
            const char *sp = col ? (col + 1) : ustr;
            size_t slen = strcspn(sp, "#");
            char sbuf[512];
            if (slen >= sizeof(sbuf)) slen = sizeof(sbuf) - 1;
            memcpy(sbuf, sp, slen);
            sbuf[slen] = '\0';
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sbuf));
            return 1;
        }
        if (strcmp(method_name, "isHierarchical") == 0) {
            const char *col = strchr(ustr, ':');
            const char *ss = strstr(ustr, "://");
            int hier = (!col || (ss && col == ss) || col[1] == '/') ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(hier);
            return 1;
        }
        if (strcmp(method_name, "isAbsolute") == 0) {
            const char *col = strchr(ustr, ':');
            if (out_ret) *out_ret = art_val_int((col && col != ustr) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isRelative") == 0) {
            const char *col = strchr(ustr, ':');
            if (out_ret) *out_ret = art_val_int((!col || col == ustr) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && arg_count >= 1) {
            const char *o = NULL;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t ov = art_val_obj(NULL);
                if (art_obj_get_field(args[0].v.l, "__text", &ov) == 0 && ov.v.l) {
                    o = art_obj_get_string(ov.v.l);
                } else {
                    o = art_obj_get_string(args[0].v.l);
                }
            }
            if (out_ret) *out_ret = art_val_int((o && strcmp(ustr, o) == 0) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "hashCode") == 0) {
            if (out_ret) *out_ret = art_val_int(java_string_hash(ustr));
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/net/Uri$Builder;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, "")));
            return 1;
        }
        art_value_t btv = art_val_obj(NULL);
        const char *cur = "";
        if (this_obj && art_obj_get_field(this_obj, "__text", &btv) == 0 && btv.v.l) {
            const char *s = art_obj_get_string(btv.v.l);
            if (s) cur = s;
        }
        if (strcmp(method_name, "scheme") == 0 && this_obj && arg_count >= 1) {
            const char *sc = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                             ? art_obj_get_string(args[0].v.l) : "";
            snprintf(ubuf, sizeof(ubuf), "%.120s://", sc ? sc : "");
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, ubuf)));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "authority") == 0 || strcmp(method_name, "encodedAuthority") == 0) &&
            this_obj && arg_count >= 1) {
            const char *au = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                             ? art_obj_get_string(args[0].v.l) : "";
            snprintf(ubuf, sizeof(ubuf), "%.380s%.380s", cur, au ? au : "");
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, ubuf)));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "path") == 0 || strcmp(method_name, "encodedPath") == 0) &&
            this_obj && arg_count >= 1) {
            const char *pa = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                             ? art_obj_get_string(args[0].v.l) : "";
            snprintf(ubuf, sizeof(ubuf), "%.380s%.380s", cur, pa ? pa : "");
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, ubuf)));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "appendPath") == 0 || strcmp(method_name, "appendEncodedPath") == 0) &&
            this_obj && arg_count >= 1) {
            const char *seg = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                              ? art_obj_get_string(args[0].v.l) : "";
            if (!seg) seg = "";
            while (*seg == '/') seg++;
            size_t clen = strlen(cur);
            if (clen > 0 && cur[clen - 1] == '/') {
                snprintf(ubuf, sizeof(ubuf), "%.500s%.250s", cur, seg);
            } else {
                snprintf(ubuf, sizeof(ubuf), "%.500s/%.250s", cur, seg);
            }
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, ubuf)));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "appendQueryParameter") == 0 && this_obj && arg_count >= 2) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : "";
            const char *v = (args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                            ? art_obj_get_string(args[1].v.l) : "";
            char sep = strchr(cur, '?') ? '&' : '?';
            snprintf(ubuf, sizeof(ubuf), "%.500s%c%.120s=%.120s",
                     cur, sep, k ? k : "", v ? v : "");
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, ubuf)));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "query") == 0 || strcmp(method_name, "encodedQuery") == 0) &&
            this_obj && arg_count >= 1) {
            const char *q = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            snprintf(ubase, sizeof(ubase), "%s", cur);
            char *qpos = strchr(ubase, '?');
            if (qpos) *qpos = '\0';
            if (q && *q) snprintf(ubuf, sizeof(ubuf), "%.500s?%.250s", ubase, q);
            else snprintf(ubuf, sizeof(ubuf), "%s", ubase);
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, ubuf)));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "fragment") == 0 || strcmp(method_name, "encodedFragment") == 0) &&
            this_obj && arg_count >= 1) {
            const char *f = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            snprintf(ubase, sizeof(ubase), "%s", cur);
            char *fpos = strchr(ubase, '#');
            if (fpos) *fpos = '\0';
            if (f && *f) snprintf(ubuf, sizeof(ubuf), "%.500s#%.250s", ubase, f);
            else snprintf(ubuf, sizeof(ubuf), "%s", ubase);
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, ubuf)));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if ((strcmp(method_name, "opaquePart") == 0 || strcmp(method_name, "encodedOpaquePart") == 0) &&
            this_obj && arg_count >= 1) {
            const char *op = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                             ? art_obj_get_string(args[0].v.l) : "";
            snprintf(ubase, sizeof(ubase), "%s", cur);
            size_t bl = strlen(ubase);
            if (bl >= 3 && strcmp(ubase + bl - 3, "://") == 0) {
                ubase[bl - 2] = '\0'; /* "scheme://" -> "scheme:" */
            }
            snprintf(ubuf, sizeof(ubuf), "%.240s%.510s", ubase, op ? op : "");
            art_obj_set_field(this_obj, "__text", art_val_obj(art_vm_new_string(vm, ubuf)));
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "build") == 0) {
            art_object_t *u = art_vm_new_object(vm, "Landroid/net/Uri;");
            if (u) art_obj_set_field(u, "__text", art_val_obj(art_vm_new_string(vm, cur)));
            if (out_ret) *out_ret = art_val_obj(u);
            return 1;
        }
        if (strcmp(method_name, "toString") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, cur));
            return 1;
        }
    }
    return 0;
}

static __attribute__((noinline)) int libcore_invoke_android_os(art_vm_t *vm,
                                                               const char *class_desc,
                                                               const char *method_name,
                                                               const char *method_sig,
                                                               art_object_t *this_obj,
                                                               const art_value_t *args,
                                                               int arg_count,
                                                               art_value_t *out_ret) {
    char tmp[128];
    (void)tmp;
    (void)method_sig;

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
        if (strcmp(method_name, "getCurrentWindowMetrics") == 0 ||
            strcmp(method_name, "getMaximumWindowMetrics") == 0) {
            int dw = 1440, dh = 1440;
            float dens = 2.0f;
            if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
            }
            art_object_t *rc = art_vm_new_object(vm, "Landroid/graphics/Rect;");
            if (rc) {
                art_obj_set_field(rc, "left", art_val_int(0));
                art_obj_set_field(rc, "top", art_val_int(0));
                art_obj_set_field(rc, "right", art_val_int(dw));
                art_obj_set_field(rc, "bottom", art_val_int(dh));
            }
            art_object_t *wi = art_vm_new_object(vm, "Landroid/view/WindowInsets;");
            art_object_t *wm = art_vm_new_object(vm, "Landroid/view/WindowMetrics;");
            if (wm) {
                art_obj_set_field(wm, "mBounds", art_val_obj(rc));
                art_obj_set_field(wm, "mWindowInsets", art_val_obj(wi));
            }
            if (out_ret) *out_ret = art_val_obj(wm);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/WindowMetrics;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "mBounds", args[0]);
            if (arg_count >= 2) art_obj_set_field(this_obj, "mWindowInsets", args[1]);
            return 1;
        }
        if (strcmp(method_name, "getBounds") == 0) {
            art_value_t bv = art_val_obj(NULL);
            if (this_obj && art_obj_get_field(this_obj, "mBounds", &bv) == 0 && bv.v.l) {
                if (out_ret) *out_ret = bv;
                return 1;
            }
            int dw = 1440, dh = 1440;
            float dens = 2.0f;
            if (vm->has_bridge && vm->bridge.activity_get_display_size) {
                vm->bridge.activity_get_display_size(vm->bridge.user_data, &dw, &dh, &dens);
            }
            art_object_t *rc = art_vm_new_object(vm, "Landroid/graphics/Rect;");
            if (rc) {
                art_obj_set_field(rc, "left", art_val_int(0));
                art_obj_set_field(rc, "top", art_val_int(0));
                art_obj_set_field(rc, "right", art_val_int(dw));
                art_obj_set_field(rc, "bottom", art_val_int(dh));
            }
            if (out_ret) *out_ret = art_val_obj(rc);
            return 1;
        }
        if (strcmp(method_name, "getWindowInsets") == 0) {
            art_value_t wv = art_val_obj(NULL);
            if (this_obj && art_obj_get_field(this_obj, "mWindowInsets", &wv) == 0 && wv.v.l) {
                if (out_ret) *out_ret = wv;
                return 1;
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/view/WindowInsets;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/WindowInsets;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "getInsets") == 0 ||
            strcmp(method_name, "getInsetsIgnoringVisibility") == 0) {
            art_object_t *in = art_vm_new_object(vm, "Landroid/graphics/Insets;");
            if (in) {
                art_obj_set_field(in, "left", art_val_int(0));
                art_obj_set_field(in, "top", art_val_int(0));
                art_obj_set_field(in, "right", art_val_int(0));
                art_obj_set_field(in, "bottom", art_val_int(0));
            }
            if (out_ret) *out_ret = art_val_obj(in);
            return 1;
        }
        if (strcmp(method_name, "getSystemWindowInsetLeft") == 0 ||
            strcmp(method_name, "getSystemWindowInsetTop") == 0 ||
            strcmp(method_name, "getSystemWindowInsetRight") == 0 ||
            strcmp(method_name, "getSystemWindowInsetBottom") == 0 ||
            strcmp(method_name, "getStableInsetLeft") == 0 ||
            strcmp(method_name, "getStableInsetTop") == 0 ||
            strcmp(method_name, "getStableInsetRight") == 0 ||
            strcmp(method_name, "getStableInsetBottom") == 0 ||
            strcmp(method_name, "hasInsets") == 0 ||
            strcmp(method_name, "hasSystemWindowInsets") == 0 ||
            strcmp(method_name, "isConsumed") == 0 ||
            strcmp(method_name, "isVisible") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "consumeSystemWindowInsets") == 0 ||
            strcmp(method_name, "consumeStableInsets") == 0 ||
            strcmp(method_name, "consumeDisplayCutout") == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "getDisplayCutout") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/view/WindowInsets$Type;") == 0) {
        int32_t mask = 0;
        if (strcmp(method_name, "statusBars") == 0) mask = 1;
        else if (strcmp(method_name, "navigationBars") == 0) mask = 2;
        else if (strcmp(method_name, "captionBar") == 0) mask = 4;
        else if (strcmp(method_name, "ime") == 0) mask = 8;
        else if (strcmp(method_name, "systemGestures") == 0) mask = 16;
        else if (strcmp(method_name, "mandatorySystemGestures") == 0) mask = 32;
        else if (strcmp(method_name, "tappableElement") == 0) mask = 64;
        else if (strcmp(method_name, "displayCutout") == 0) mask = 128;
        else if (strcmp(method_name, "systemBars") == 0) mask = 7;
        if (out_ret) *out_ret = art_val_int(mask);
        return 1;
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
            const char *pkg = (arg_count >= 1 && args[0].v.l) ? art_obj_get_string(args[0].v.l) : "";
            int same_pkg = (!pkg || !pkg[0] || !vm->compat.package_name[0] ||
                            strcmp(pkg, vm->compat.package_name) == 0);
            if (!same_pkg && pkg &&
                (strcmp(pkg, "com.google.android.gms") == 0 ||
                 strcmp(pkg, "com.android.vending") == 0)) {
                art_vm_throw(vm, "Landroid/content/pm/PackageManager$NameNotFoundException;", pkg);
                return 1;
            }
            art_object_t *pi = art_vm_new_object(vm, "Landroid/content/pm/PackageInfo;");
            const char *ver_name = (same_pkg && vm->compat.version_name[0]) ? vm->compat.version_name : "1.0";
            int32_t ver_code = (same_pkg && vm->compat.version_code > 0) ? vm->compat.version_code : 1;
            art_obj_set_field(pi, "packageName", art_val_obj(art_vm_new_string(vm, pkg ? pkg : "")));
            art_obj_set_field(pi, "versionName", art_val_obj(art_vm_new_string(vm, ver_name)));
            art_obj_set_field(pi, "versionCode", art_val_int(ver_code));
            art_object_t *ai = make_application_info(vm);
            if (ai && pkg && pkg[0]) {
                art_obj_set_field(ai, "packageName", art_val_obj(art_vm_new_string(vm, pkg)));
            }
            art_obj_set_field(pi, "applicationInfo", art_val_obj(ai));
            if (out_ret) *out_ret = art_val_obj(pi);
            return 1;
        }
        if (strcmp(method_name, "getApplicationInfo") == 0) {
            const char *pkg = (arg_count >= 1 && args[0].v.l) ? art_obj_get_string(args[0].v.l) : "";
            int same_pkg = (!pkg || !pkg[0] || !vm->compat.package_name[0] ||
                            strcmp(pkg, vm->compat.package_name) == 0);
            if (!same_pkg && pkg &&
                (strcmp(pkg, "com.google.android.gms") == 0 ||
                 strcmp(pkg, "com.android.vending") == 0)) {
                art_vm_throw(vm, "Landroid/content/pm/PackageManager$NameNotFoundException;", pkg);
                return 1;
            }
            art_object_t *ai = make_application_info(vm);
            if (ai && arg_count >= 1 && args[0].v.l) {
                art_obj_set_field(ai, "packageName", args[0]);
            }
            if (out_ret) *out_ret = art_val_obj(ai);
            return 1;
        }
        if (strcmp(method_name, "hasSystemFeature") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "checkPermission") == 0 ||
            strcmp(method_name, "checkSignatures") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "setComponentEnabledSetting") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getInstallerPackageName") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "queryIntentActivities") == 0 ||
            strcmp(method_name, "queryIntentServices") == 0 ||
            strcmp(method_name, "queryBroadcastReceivers") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
        if (strcmp(method_name, "getPackageInstaller") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/content/pm/PackageInstaller;"));
            return 1;
        }
        if (strcmp(method_name, "getReceiverInfo") == 0 ||
            strcmp(method_name, "getActivityInfo") == 0 ||
            strcmp(method_name, "getServiceInfo") == 0) {
            const char *pkg = vm->compat.package_name[0] ? vm->compat.package_name : "com.bb10.android7";
            const char *cls = "";
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t pv = art_val_obj(NULL), cv = art_val_obj(NULL);
                if (art_obj_get_field(args[0].v.l, "__pkg", &pv) == 0 && pv.v.l && art_obj_get_string(pv.v.l)) {
                    pkg = art_obj_get_string(pv.v.l);
                }
                if (art_obj_get_field(args[0].v.l, "__cls", &cv) == 0 && cv.v.l && art_obj_get_string(cv.v.l)) {
                    cls = art_obj_get_string(cv.v.l);
                }
            }
            if (strcmp(pkg, "com.google.android.gms") == 0 || strcmp(pkg, "com.android.vending") == 0) {
                art_vm_throw(vm, "Landroid/content/pm/PackageManager$NameNotFoundException;", pkg);
                return 1;
            }
            const char *info_cls = (strcmp(method_name, "getServiceInfo") == 0)
                                   ? "Landroid/content/pm/ServiceInfo;"
                                   : "Landroid/content/pm/ActivityInfo;";
            art_object_t *ai = art_vm_new_object(vm, info_cls);
            if (ai) {
                art_obj_set_field(ai, "packageName", art_val_obj(art_vm_new_string(vm, pkg)));
                art_obj_set_field(ai, "name", art_val_obj(art_vm_new_string(vm, cls)));
                art_obj_set_field(ai, "enabled", art_val_int(1));
                art_obj_set_field(ai, "exported", art_val_int(1));
                art_obj_set_field(ai, "applicationInfo", art_val_obj(make_application_info(vm)));
            }
            if (out_ret) *out_ret = art_val_obj(ai);
            return 1;
        }
        if (strcmp(method_name, "getInstalledPackages") == 0) {
            art_object_t *list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            art_object_t *pi = art_vm_new_object(vm, "Landroid/content/pm/PackageInfo;");
            const char *pkg = vm->compat.package_name[0] ? vm->compat.package_name : "com.bb10.android7";
            const char *ver_name = vm->compat.version_name[0] ? vm->compat.version_name : "1.0";
            int32_t ver_code = vm->compat.version_code > 0 ? vm->compat.version_code : 1;
            if (pi) {
                art_obj_set_field(pi, "packageName", art_val_obj(art_vm_new_string(vm, pkg)));
                art_obj_set_field(pi, "versionName", art_val_obj(art_vm_new_string(vm, ver_name)));
                art_obj_set_field(pi, "versionCode", art_val_int(ver_code));
                art_obj_set_field(pi, "firstInstallTime", art_val_long(1700000000000LL));
                art_obj_set_field(pi, "lastUpdateTime", art_val_long(1700000000000LL));
                art_obj_set_field(pi, "applicationInfo", art_val_obj(make_application_info(vm)));
            }
            if (list && pi) obj_list_add(list, art_val_obj(pi));
            if (out_ret) *out_ret = art_val_obj(list);
            return 1;
        }
        if (strcmp(method_name, "resolveActivity") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "getSystemAvailableFeatures") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "[Landroid/content/pm/FeatureInfo;", 0));
            return 1;
        }
        if (strcmp(method_name, "getInstalledModules") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/content/pm/PackageInstaller;") == 0) {
        if (strcmp(method_name, "getAllSessions") == 0 ||
            strcmp(method_name, "getMySessions") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
        if (strcmp(method_name, "getSessionInfo") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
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
    if (strcmp(class_desc, "Landroid/os/ConditionVariable;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int32_t open_init = (arg_count >= 1 && args[0].v.i) ? 1 : 0;
            art_obj_set_field(this_obj, "__open", art_val_int(open_init));
            return 1;
        }
        if (strcmp(method_name, "open") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__open", art_val_int(1));
            art_vm_notify_cond(vm);
            return 1;
        }
        if (strcmp(method_name, "close") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__open", art_val_int(0));
            return 1;
        }
        if (strcmp(method_name, "block") == 0 && this_obj) {
            art_value_t ov = art_val_int(0);
            (void)art_obj_get_field(this_obj, "__open", &ov);
            int32_t is_open = ov.v.i ? 1 : 0;
            if (!is_open) {
                int64_t limit_ms = 3000;
                if (arg_count >= 1) {
                    int64_t req = (args[0].kind == ART_VAL_LONG) ? args[0].v.j : (int64_t)args[0].v.i;
                    if (req > 0) limit_ms = (req > 5000) ? 5000 : req;
                }
                int64_t deadline = art_vm_now_ms() + limit_ms;
                while (!is_open && !vm->shutting_down && art_vm_now_ms() < deadline) {
                    art_vm_wait_cond(vm, 50);
                    ov = art_val_int(0);
                    (void)art_obj_get_field(this_obj, "__open", &ov);
                    is_open = ov.v.i ? 1 : 0;
                }
            }
            if (out_ret && arg_count >= 1) {
                *out_ret = art_val_int(is_open ? 1 : 0);
            }
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/PowerManager;") == 0) {
        if (strcmp(method_name, "newWakeLock") == 0) {
            art_object_t *wl = art_vm_new_object(vm, "Landroid/os/PowerManager$WakeLock;");
            if (wl) art_obj_set_field(wl, "__held", art_val_int(0));
            if (out_ret) *out_ret = art_val_obj(wl);
            return 1;
        }
        if (strcmp(method_name, "isScreenOn") == 0 ||
            strcmp(method_name, "isInteractive") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/PowerManager$WakeLock;") == 0) {
        if (strcmp(method_name, "setReferenceCounted") == 0) return 1;
        if (strcmp(method_name, "acquire") == 0) {
            if (this_obj) art_obj_set_field(this_obj, "__held", art_val_int(1));
            return 1;
        }
        if (strcmp(method_name, "release") == 0) {
            if (this_obj) art_obj_set_field(this_obj, "__held", art_val_int(0));
            return 1;
        }
        if (strcmp(method_name, "isHeld") == 0) {
            art_value_t hv = art_val_int(0);
            if (this_obj) (void)art_obj_get_field(this_obj, "__held", &hv);
            if (out_ret) *out_ret = art_val_int(hv.v.i ? 1 : 0);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/provider/Settings$Secure;") == 0 ||
        strcmp(class_desc, "Landroid/provider/Settings$System;") == 0 ||
        strcmp(class_desc, "Landroid/provider/Settings$Global;") == 0) {
        if (strcmp(method_name, "getString") == 0) {
            const char *key = (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                              ? art_obj_get_string(args[1].v.l) : NULL;
            art_object_t *res = (key && strcmp(key, "android_id") == 0)
                                ? art_vm_new_string(vm, "bb10passport2501") : NULL;
            if (out_ret) *out_ret = art_val_obj(res);
            return 1;
        }
        if (strcmp(method_name, "getInt") == 0) {
            int32_t def = (arg_count >= 3) ? args[2].v.i : 0;
            if (out_ret) *out_ret = art_val_int(def);
            return 1;
        }
        if (strcmp(method_name, "getLong") == 0) {
            int64_t def = (arg_count >= 3) ? args[2].v.j : 0;
            if (out_ret) *out_ret = art_val_long(def);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/text/format/Time;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__ms", art_val_long((int64_t)time(NULL) * 1000LL));
            return 1;
        }
        if (strcmp(method_name, "setToNow") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__ms", art_val_long((int64_t)time(NULL) * 1000LL));
            return 1;
        }
        if (strcmp(method_name, "set") == 0 && this_obj) {
            if (arg_count == 1 && args[0].kind == ART_VAL_LONG) {
                art_obj_set_field(this_obj, "__ms", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "toMillis") == 0 || strcmp(method_name, "normalize") == 0) {
            art_value_t mv = art_val_long(0);
            if (this_obj) (void)art_obj_get_field(this_obj, "__ms", &mv);
            if (out_ret) *out_ret = art_val_long(mv.v.j);
            return 1;
        }
        if (strcmp(method_name, "format3339") == 0 || strcmp(method_name, "format2445") == 0) {
            art_value_t mv = art_val_long(0);
            if (this_obj) (void)art_obj_get_field(this_obj, "__ms", &mv);
            time_t sec = (time_t)(mv.v.j / 1000LL);
            struct tm *tmv = gmtime(&sec);
            char tbuf[64];
            if (tmv) {
                if (strcmp(method_name, "format2445") == 0) {
                    snprintf(tbuf, sizeof(tbuf), "%04d%02d%02dT%02d%02d%02dZ",
                             tmv->tm_year + 1900, tmv->tm_mon + 1, tmv->tm_mday,
                             tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
                } else if (arg_count >= 1 && args[0].v.i) {
                    snprintf(tbuf, sizeof(tbuf), "%04d-%02d-%02d",
                             tmv->tm_year + 1900, tmv->tm_mon + 1, tmv->tm_mday);
                } else {
                    snprintf(tbuf, sizeof(tbuf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                             tmv->tm_year + 1900, tmv->tm_mon + 1, tmv->tm_mday,
                             tmv->tm_hour, tmv->tm_min, tmv->tm_sec);
                }
            } else {
                snprintf(tbuf, sizeof(tbuf), "2026-01-01T00:00:00Z");
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, tbuf));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/StatFs;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "getBlockSize") == 0) {
            if (out_ret) *out_ret = art_val_int(4096);
            return 1;
        }
        if (strcmp(method_name, "getBlockSizeLong") == 0) {
            if (out_ret) *out_ret = art_val_long(4096LL);
            return 1;
        }
        if (strcmp(method_name, "getAvailableBlocks") == 0 ||
            strcmp(method_name, "getFreeBlocks") == 0) {
            if (out_ret) *out_ret = art_val_int(262144);
            return 1;
        }
        if (strcmp(method_name, "getAvailableBlocksLong") == 0 ||
            strcmp(method_name, "getFreeBlocksLong") == 0) {
            if (out_ret) *out_ret = art_val_long(262144LL);
            return 1;
        }
        if (strcmp(method_name, "getBlockCount") == 0) {
            if (out_ret) *out_ret = art_val_int(1048576);
            return 1;
        }
        if (strcmp(method_name, "getBlockCountLong") == 0) {
            if (out_ret) *out_ret = art_val_long(1048576LL);
            return 1;
        }
        if (strcmp(method_name, "getAvailableBytes") == 0 ||
            strcmp(method_name, "getFreeBytes") == 0) {
            if (out_ret) *out_ret = art_val_long(1073741824LL);
            return 1;
        }
        if (strcmp(method_name, "getTotalBytes") == 0) {
            if (out_ret) *out_ret = art_val_long(4294967296LL);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/app/ActivityManager;") == 0) {
        if (strcmp(method_name, "getMemoryClass") == 0 || strcmp(method_name, "getLargeMemoryClass") == 0) {
            if (out_ret) *out_ret = art_val_int(192);
            return 1;
        }
        if (strcmp(method_name, "getMemoryInfo") == 0 && arg_count >= 1 &&
            args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            art_obj_set_field(args[0].v.l, "availMem", art_val_long(1610612736LL));
            art_obj_set_field(args[0].v.l, "totalMem", art_val_long(3221225472LL));
            art_obj_set_field(args[0].v.l, "threshold", art_val_long(134217728LL));
            art_obj_set_field(args[0].v.l, "lowMemory", art_val_int(0));
            return 1;
        }
        if (strcmp(method_name, "getRunningAppProcesses") == 0) {
            art_object_t *list = art_vm_new_object(vm, "Ljava/util/ArrayList;");
            art_object_t *info = art_vm_new_object(vm, "Landroid/app/ActivityManager$RunningAppProcessInfo;");
            if (info) {
                const char *pname = vm->compat.package_name[0] ? vm->compat.package_name : "com.bb10.android7";
                art_obj_set_field(info, "pid", art_val_int(1000));
                art_obj_set_field(info, "uid", art_val_int(1000));
                art_obj_set_field(info, "importance", art_val_int(100));
                art_obj_set_field(info, "processName", art_val_obj(art_vm_new_string(vm, pname)));
            }
            if (list && info) {
                art_value_t arg = art_val_obj(info);
                art_value_t dummy = art_val_int(0);
                (void)art_vm_call_method(vm, list, "add", "(Ljava/lang/Object;)Z", &arg, 1, &dummy);
            }
            if (out_ret) *out_ret = art_val_obj(list);
            return 1;
        }
        if (strcmp(method_name, "getProcessesInErrorState") == 0 ||
            strcmp(method_name, "getRunningServices") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/health/SystemHealthManager;") == 0) {
        if (strcmp(method_name, "takeMyUidSnapshot") == 0 ||
            strcmp(method_name, "takeUidSnapshot") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/os/health/HealthStats;"));
            return 1;
        }
        if (strcmp(method_name, "takeUidSnapshots") == 0) {
            int32_t cnt = 0;
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT &&
                args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                cnt = args[0].v.l->array_len;
            }
            art_object_t *arr = art_vm_new_array(vm, "[Landroid/os/health/HealthStats;", cnt);
            if (arr) {
                for (int32_t i = 0; i < cnt; i++) {
                    art_array_set(arr, i, art_val_obj(art_vm_new_object(vm, "Landroid/os/health/HealthStats;")));
                }
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/app/NotificationManager;") == 0) {
        if (strcmp(method_name, "areNotificationsEnabled") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getImportance") == 0) {
            if (out_ret) *out_ret = art_val_int(3);
            return 1;
        }
        if (strcmp(method_name, "getActiveNotifications") == 0) {
            art_object_t *arr = art_vm_new_array(vm, "[Landroid/service/notification/StatusBarNotification;", 0);
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "notify") == 0 ||
            strcmp(method_name, "cancel") == 0 ||
            strcmp(method_name, "cancelAll") == 0 ||
            strcmp(method_name, "createNotificationChannel") == 0 ||
            strcmp(method_name, "createNotificationChannels") == 0 ||
            strcmp(method_name, "createNotificationChannelGroup") == 0 ||
            strcmp(method_name, "createNotificationChannelGroups") == 0 ||
            strcmp(method_name, "deleteNotificationChannel") == 0 ||
            strcmp(method_name, "deleteNotificationChannelGroup") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getNotificationChannel") == 0 ||
            strcmp(method_name, "getNotificationChannelGroup") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "getNotificationChannels") == 0 ||
            strcmp(method_name, "getNotificationChannelGroups") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/app/job/JobScheduler;") == 0) {
        if (strcmp(method_name, "schedule") == 0) {
            if (out_ret) *out_ret = art_val_int(1); /* RESULT_SUCCESS */
            return 1;
        }
        if (strcmp(method_name, "cancel") == 0 || strcmp(method_name, "cancelAll") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getAllPendingJobs") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
        if (strcmp(method_name, "getPendingJob") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/app/job/JobInfo$Builder;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__jobId", art_val_int(args[0].v.i));
            if (arg_count >= 2) art_obj_set_field(this_obj, "__component", args[1]);
            return 1;
        }
        if (strcmp(method_name, "build") == 0) {
            art_object_t *ji = art_vm_new_object(vm, "Landroid/app/job/JobInfo;");
            if (ji && this_obj) {
                art_value_t jv = art_val_int(0), cv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__jobId", &jv) == 0) {
                    art_obj_set_field(ji, "__jobId", jv);
                }
                if (art_obj_get_field(this_obj, "__component", &cv) == 0) {
                    art_obj_set_field(ji, "__component", cv);
                }
            }
            if (out_ret) *out_ret = art_val_obj(ji);
            return 1;
        }
        if (strncmp(method_name, "set", 3) == 0 || strncmp(method_name, "add", 3) == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/app/job/JobInfo;") == 0) {
        if (strcmp(method_name, "getId") == 0 && this_obj) {
            art_value_t jv = art_val_int(0);
            art_obj_get_field(this_obj, "__jobId", &jv);
            if (out_ret) *out_ret = art_val_int(jv.v.i);
            return 1;
        }
        if (strcmp(method_name, "getService") == 0 && this_obj) {
            art_value_t cv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__component", &cv);
            if (out_ret) *out_ret = cv;
            return 1;
        }
        if (strcmp(method_name, "getExtras") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/os/PersistableBundle;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/app/PendingIntent;") == 0) {
        if (strcmp(method_name, "getBroadcast") == 0 ||
            strcmp(method_name, "getActivity") == 0 ||
            strcmp(method_name, "getActivities") == 0 ||
            strcmp(method_name, "getService") == 0 ||
            strcmp(method_name, "getForegroundService") == 0) {
            art_object_t *pi = art_vm_new_object(vm, "Landroid/app/PendingIntent;");
            if (pi && arg_count >= 3) art_obj_set_field(pi, "__intent", args[2]);
            if (out_ret) *out_ret = art_val_obj(pi);
            return 1;
        }
        if (strcmp(method_name, "cancel") == 0 || strcmp(method_name, "send") == 0) {
            return 1;
        }
        if (strcmp(method_name, "getCreatorPackage") == 0 ||
            strcmp(method_name, "getTargetPackage") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, vm_default_package_name(vm)));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/app/AlarmManager;") == 0) {
        if (strcmp(method_name, "setInexactRepeating") == 0 ||
            strcmp(method_name, "set") == 0 ||
            strcmp(method_name, "setExact") == 0 ||
            strcmp(method_name, "setRepeating") == 0 ||
            strcmp(method_name, "setWindow") == 0 ||
            strcmp(method_name, "setAndAllowWhileIdle") == 0 ||
            strcmp(method_name, "setExactAndAllowWhileIdle") == 0 ||
            strcmp(method_name, "setAlarmClock") == 0 ||
            strcmp(method_name, "cancel") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/accounts/AccountManager;") == 0) {
        if (strcmp(method_name, "get") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/accounts/AccountManager;"));
            return 1;
        }
        if (strcmp(method_name, "getAccounts") == 0 ||
            strcmp(method_name, "getAccountsByType") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "[Landroid/accounts/Account;", 0));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/Parcel;") == 0) {
        if (strcmp(method_name, "obtain") == 0) {
            art_object_t *p = art_vm_new_object(vm, "Landroid/os/Parcel;");
            if (p) {
                (void)parcel_ensure_buf(vm, p, 64);
                art_obj_set_field(p, "__pos", art_val_int(0));
                art_obj_set_field(p, "__size", art_val_int(0));
            }
            if (out_ret) *out_ret = art_val_obj(p);
            return 1;
        }
        if (strcmp(method_name, "recycle") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__pos", art_val_int(0));
            art_obj_set_field(this_obj, "__size", art_val_int(0));
            return 1;
        }
        if (strcmp(method_name, "writeByte") == 0 && this_obj && arg_count >= 1) {
            uint8_t b = (uint8_t)(args[0].v.i & 0xFF);
            parcel_write_bytes(vm, this_obj, &b, 1);
            return 1;
        }
        if (strcmp(method_name, "writeInt") == 0 && this_obj && arg_count >= 1) {
            uint32_t v = (uint32_t)args[0].v.i;
            uint8_t b[4] = {
                (uint8_t)(v & 0xFFU), (uint8_t)((v >> 8) & 0xFFU),
                (uint8_t)((v >> 16) & 0xFFU), (uint8_t)((v >> 24) & 0xFFU)
            };
            parcel_write_bytes(vm, this_obj, b, 4);
            return 1;
        }
        if (strcmp(method_name, "writeLong") == 0 && this_obj && arg_count >= 1) {
            uint64_t v = (uint64_t)args[0].v.j;
            uint8_t b[8];
            for (int i = 0; i < 8; i++) b[i] = (uint8_t)((v >> (i * 8)) & 0xFFULL);
            parcel_write_bytes(vm, this_obj, b, 8);
            return 1;
        }
        if (strcmp(method_name, "writeFloat") == 0 && this_obj && arg_count >= 1) {
            uint32_t v = 0;
            memcpy(&v, &args[0].v.f, 4);
            uint8_t b[4] = {
                (uint8_t)(v & 0xFFU), (uint8_t)((v >> 8) & 0xFFU),
                (uint8_t)((v >> 16) & 0xFFU), (uint8_t)((v >> 24) & 0xFFU)
            };
            parcel_write_bytes(vm, this_obj, b, 4);
            return 1;
        }
        if (strcmp(method_name, "writeDouble") == 0 && this_obj && arg_count >= 1) {
            uint64_t v = 0;
            memcpy(&v, &args[0].v.d, 8);
            uint8_t b[8];
            for (int i = 0; i < 8; i++) b[i] = (uint8_t)((v >> (i * 8)) & 0xFFULL);
            parcel_write_bytes(vm, this_obj, b, 8);
            return 1;
        }
        if (strcmp(method_name, "writeString") == 0 && this_obj && arg_count >= 1) {
            const char *s = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            int32_t slen = s ? (int32_t)strlen(s) : -1;
            uint32_t uv = (uint32_t)slen;
            uint8_t lb[4] = {
                (uint8_t)(uv & 0xFFU), (uint8_t)((uv >> 8) & 0xFFU),
                (uint8_t)((uv >> 16) & 0xFFU), (uint8_t)((uv >> 24) & 0xFFU)
            };
            parcel_write_bytes(vm, this_obj, lb, 4);
            if (s && slen > 0) parcel_write_bytes(vm, this_obj, (const uint8_t *)s, slen);
            return 1;
        }
        if (strcmp(method_name, "writeByteArray") == 0 && this_obj && arg_count >= 1) {
            art_object_t *src = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            if (!src || src->kind != ART_OBJ_ARRAY) {
                uint8_t neg[4] = { 0xFF, 0xFF, 0xFF, 0xFF };
                parcel_write_bytes(vm, this_obj, neg, 4);
            } else {
                int32_t off = (arg_count >= 3) ? args[1].v.i : 0;
                int32_t len = (arg_count >= 3) ? args[2].v.i : src->array_len;
                if (off < 0) off = 0;
                if (off > src->array_len) off = src->array_len;
                if (len < 0) len = 0;
                if (off + len > src->array_len) len = src->array_len - off;
                uint32_t uv = (uint32_t)len;
                uint8_t lb[4] = {
                    (uint8_t)(uv & 0xFFU), (uint8_t)((uv >> 8) & 0xFFU),
                    (uint8_t)((uv >> 16) & 0xFFU), (uint8_t)((uv >> 24) & 0xFFU)
                };
                parcel_write_bytes(vm, this_obj, lb, 4);
                for (int32_t i = 0; i < len; i++) {
                    uint8_t b = (uint8_t)(src->array_data[off + i].v.i & 0xFF);
                    parcel_write_bytes(vm, this_obj, &b, 1);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "marshall") == 0 && this_obj) {
            art_value_t bv = art_val_obj(NULL), sv = art_val_int(0);
            art_obj_get_field(this_obj, "__buf", &bv);
            art_obj_get_field(this_obj, "__size", &sv);
            int32_t sz = sv.v.i > 0 ? sv.v.i : 0;
            art_object_t *arr = (bv.kind == ART_VAL_OBJECT) ? bv.v.l : NULL;
            if (arr && sz > arr->array_len) sz = arr->array_len;
            art_object_t *out = art_vm_new_array(vm, "[B", sz);
            if (out && arr && sz > 0) {
                memcpy(out->array_data, arr->array_data, (size_t)sz * sizeof(art_value_t));
            }
            if (out_ret) *out_ret = art_val_obj(out);
            return 1;
        }
        if (strcmp(method_name, "unmarshall") == 0 && this_obj && arg_count >= 3) {
            art_object_t *src = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            int32_t off = args[1].v.i;
            int32_t len = args[2].v.i;
            if (src && src->kind == ART_OBJ_ARRAY) {
                if (off < 0) off = 0;
                if (off > src->array_len) off = src->array_len;
                if (len < 0) len = 0;
                if (off + len > src->array_len) len = src->array_len - off;
                art_object_t *dst = parcel_ensure_buf(vm, this_obj, len);
                if (dst && len > 0) {
                    memcpy(dst->array_data, &src->array_data[off],
                           (size_t)len * sizeof(art_value_t));
                }
                art_obj_set_field(this_obj, "__size", art_val_int(len));
                art_obj_set_field(this_obj, "__pos", art_val_int(0));
            }
            return 1;
        }
        if (strcmp(method_name, "readByte") == 0 && this_obj) {
            uint8_t b = 0;
            (void)parcel_read_bytes(this_obj, &b, 1);
            if (out_ret) *out_ret = art_val_int((int8_t)b);
            return 1;
        }
        if (strcmp(method_name, "readInt") == 0 && this_obj) {
            uint8_t b[4] = {0};
            (void)parcel_read_bytes(this_obj, b, 4);
            uint32_t v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                         ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
            if (out_ret) *out_ret = art_val_int((int32_t)v);
            return 1;
        }
        if (strcmp(method_name, "readLong") == 0 && this_obj) {
            uint8_t b[8] = {0};
            (void)parcel_read_bytes(this_obj, b, 8);
            uint64_t v = 0;
            for (int i = 0; i < 8; i++) v |= ((uint64_t)b[i] << (i * 8));
            if (out_ret) *out_ret = art_val_long((int64_t)v);
            return 1;
        }
        if (strcmp(method_name, "readFloat") == 0 && this_obj) {
            uint8_t b[4] = {0};
            (void)parcel_read_bytes(this_obj, b, 4);
            uint32_t v = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                         ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
            float f = 0.0f;
            memcpy(&f, &v, 4);
            if (out_ret) *out_ret = art_val_float(f);
            return 1;
        }
        if (strcmp(method_name, "readDouble") == 0 && this_obj) {
            uint8_t b[8] = {0};
            (void)parcel_read_bytes(this_obj, b, 8);
            uint64_t v = 0;
            for (int i = 0; i < 8; i++) v |= ((uint64_t)b[i] << (i * 8));
            double d = 0.0;
            memcpy(&d, &v, 8);
            if (out_ret) *out_ret = art_val_double(d);
            return 1;
        }
        if (strcmp(method_name, "readString") == 0 && this_obj) {
            uint8_t lb[4] = {0};
            if (!parcel_read_bytes(this_obj, lb, 4)) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            int32_t slen = (int32_t)((uint32_t)lb[0] | ((uint32_t)lb[1] << 8) |
                                     ((uint32_t)lb[2] << 16) | ((uint32_t)lb[3] << 24));
            if (slen < 0 || slen > 1048576) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            char *sbuf = (char *)malloc((size_t)slen + 1);
            if (!sbuf) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            if (slen > 0) (void)parcel_read_bytes(this_obj, (uint8_t *)sbuf, slen);
            sbuf[slen] = '\0';
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sbuf));
            free(sbuf);
            return 1;
        }
        if (strcmp(method_name, "createByteArray") == 0 && this_obj) {
            uint8_t lb[4] = {0};
            if (!parcel_read_bytes(this_obj, lb, 4)) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            int32_t len = (int32_t)((uint32_t)lb[0] | ((uint32_t)lb[1] << 8) |
                                    ((uint32_t)lb[2] << 16) | ((uint32_t)lb[3] << 24));
            if (len < 0 || len > 1048576) {
                if (out_ret) *out_ret = art_val_obj(NULL);
                return 1;
            }
            art_object_t *out = art_vm_new_array(vm, "[B", len);
            if (out && len > 0) {
                for (int32_t i = 0; i < len; i++) {
                    uint8_t b = 0;
                    (void)parcel_read_bytes(this_obj, &b, 1);
                    out->array_data[i] = art_val_int((int8_t)b);
                }
            }
            if (out_ret) *out_ret = art_val_obj(out);
            return 1;
        }
        if (strcmp(method_name, "dataPosition") == 0 && this_obj) {
            art_value_t pv = art_val_int(0);
            art_obj_get_field(this_obj, "__pos", &pv);
            if (out_ret) *out_ret = art_val_int(pv.v.i);
            return 1;
        }
        if (strcmp(method_name, "setDataPosition") == 0 && this_obj && arg_count >= 1) {
            art_value_t sv = art_val_int(0);
            art_obj_get_field(this_obj, "__size", &sv);
            int32_t np = args[0].v.i;
            if (np < 0) np = 0;
            if (np > sv.v.i) np = sv.v.i;
            art_obj_set_field(this_obj, "__pos", art_val_int(np));
            return 1;
        }
        if (strcmp(method_name, "dataSize") == 0 && this_obj) {
            art_value_t sv = art_val_int(0);
            art_obj_get_field(this_obj, "__size", &sv);
            if (out_ret) *out_ret = art_val_int(sv.v.i);
            return 1;
        }
        if (strcmp(method_name, "dataAvail") == 0 && this_obj) {
            art_value_t pv = art_val_int(0), sv = art_val_int(0);
            art_obj_get_field(this_obj, "__pos", &pv);
            art_obj_get_field(this_obj, "__size", &sv);
            int32_t av = sv.v.i - pv.v.i;
            if (out_ret) *out_ret = art_val_int(av > 0 ? av : 0);
            return 1;
        }
        if (strcmp(method_name, "writeInterfaceToken") == 0 && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__ifaceToken", args[0]);
            return 1;
        }
        if (strcmp(method_name, "enforceInterface") == 0 ||
            strcmp(method_name, "writeNoException") == 0 ||
            strcmp(method_name, "readException") == 0 ||
            strcmp(method_name, "writeFileDescriptor") == 0) {
            return 1;
        }
        if ((strcmp(method_name, "writeStrongBinder") == 0 ||
             strcmp(method_name, "writeStrongInterface") == 0) && this_obj) {
            if (arg_count >= 1) art_obj_set_field(this_obj, "__strongBinder", args[0]);
            return 1;
        }
        if (strcmp(method_name, "readStrongBinder") == 0 && this_obj) {
            art_value_t bv = art_val_obj(NULL);
            (void)art_obj_get_field(this_obj, "__strongBinder", &bv);
            if (out_ret) *out_ret = bv;
            return 1;
        }
        if (strcmp(method_name, "readFileDescriptor") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/system/OsConstants;") == 0) {
        if (strcmp(method_name, "initConstants") == 0) return 1;
        if (arg_count >= 1) {
            int32_t m = args[0].v.i;
            if (strcmp(method_name, "S_ISREG") == 0) { if (out_ret) *out_ret = art_val_int((m & 0170000) == 0100000); return 1; }
            if (strcmp(method_name, "S_ISDIR") == 0) { if (out_ret) *out_ret = art_val_int((m & 0170000) == 0040000); return 1; }
            if (strcmp(method_name, "S_ISLNK") == 0) { if (out_ret) *out_ret = art_val_int((m & 0170000) == 0120000); return 1; }
            if (strcmp(method_name, "S_ISCHR") == 0) { if (out_ret) *out_ret = art_val_int((m & 0170000) == 0020000); return 1; }
            if (strcmp(method_name, "S_ISBLK") == 0) { if (out_ret) *out_ret = art_val_int((m & 0170000) == 0060000); return 1; }
            if (strcmp(method_name, "S_ISFIFO") == 0) { if (out_ret) *out_ret = art_val_int((m & 0170000) == 0010000); return 1; }
            if (strcmp(method_name, "S_ISSOCK") == 0) { if (out_ret) *out_ret = art_val_int((m & 0170000) == 0140000); return 1; }
            if (strcmp(method_name, "errnoName") == 0 || strcmp(method_name, "gaiName") == 0) {
                const char *es = strerror(m);
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, es ? es : ""));
                return 1;
            }
        }
    }
    if (strcmp(class_desc, "Lcom/android/internal/os/BinderInternal;") == 0) {
        if (strcmp(method_name, "getContextObject") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/os/Binder;"));
            return 1;
        }
        if (strcmp(method_name, "forceGc") == 0 ||
            strcmp(method_name, "joinThreadPool") == 0 ||
            strcmp(method_name, "disableBackgroundScheduling") == 0 ||
            strcmp(method_name, "setMaxThreads") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/FileObserver$ObserverThread;") == 0) {
        if (strcmp(method_name, "init") == 0 ||
            strcmp(method_name, "startWatching") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "stopWatching") == 0 ||
            strcmp(method_name, "observe") == 0 ||
            strcmp(method_name, "onEvent") == 0 ||
            strcmp(method_name, "<init>") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Ldalvik/system/BlockGuard;") == 0) {
        if (strcmp(method_name, "getThreadPolicy") == 0 ||
            strcmp(method_name, "getVmPolicy") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ldalvik/system/BlockGuard$Policy;"));
            return 1;
        }
        if (strcmp(method_name, "setThreadPolicy") == 0 ||
            strcmp(method_name, "setVmPolicy") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Ldalvik/system/BlockGuard$Policy;") == 0) {
        if (strcmp(method_name, "getPolicyMask") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "onReadFromDisk") == 0 ||
            strcmp(method_name, "onWriteToDisk") == 0 ||
            strcmp(method_name, "onNetwork") == 0 ||
            strcmp(method_name, "onUnbufferedIO") == 0 ||
            strcmp(method_name, "onExplicitGc") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/system/Os;") == 0) {
        if (strcmp(method_name, "sysconf") == 0 && arg_count >= 1) {
            int32_t name = args[0].v.i;
            int64_t val = 0LL;
            if (name == 30 || name == 39) val = 4096LL;          /* _SC_PAGESIZE */
            else if (name == 2 || name == 6) val = 100LL;        /* _SC_CLK_TCK */
            else if (name == 83 || name == 84 || name == 96 || name == 97) val = 4LL; /* _SC_NPROCESSORS_* */
            if (out_ret) *out_ret = art_val_long(val);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/util/Base64;") == 0) {
        if ((strcmp(method_name, "encodeToString") == 0 || strcmp(method_name, "encode") == 0) &&
            arg_count >= 2 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
            args[0].v.l->kind == ART_OBJ_ARRAY) {
            art_object_t *src = args[0].v.l;
            int32_t off = 0, len = src->array_len, flags = 0;
            if (arg_count >= 4) {
                off = args[1].v.i;
                len = args[2].v.i;
                flags = args[3].v.i;
            } else {
                flags = args[1].v.i;
            }
            if (off < 0) off = 0;
            if (off > src->array_len) off = src->array_len;
            if (len < 0) len = 0;
            if (off + len > src->array_len) len = src->array_len - off;
            const int url_safe = (flags & 0x08) != 0;
            const int no_pad = (flags & 0x01) != 0;
            const char *alpha = url_safe
                ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
                : "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            size_t out_cap = ((size_t)(len + 2) / 3) * 4 + 1;
            char *out = (char *)malloc(out_cap);
            size_t olen = 0;
            if (out) {
                for (int32_t i = 0; i < len; i += 3) {
                    uint32_t b0 = (uint8_t)(src->array_data[off + i].v.i & 0xFF);
                    uint32_t b1 = (i + 1 < len) ? (uint8_t)(src->array_data[off + i + 1].v.i & 0xFF) : 0;
                    uint32_t b2 = (i + 2 < len) ? (uint8_t)(src->array_data[off + i + 2].v.i & 0xFF) : 0;
                    uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
                    out[olen++] = alpha[(triple >> 18) & 0x3F];
                    out[olen++] = alpha[(triple >> 12) & 0x3F];
                    if (i + 1 < len) out[olen++] = alpha[(triple >> 6) & 0x3F];
                    else if (!no_pad) out[olen++] = '=';
                    if (i + 2 < len) out[olen++] = alpha[triple & 0x3F];
                    else if (!no_pad) out[olen++] = '=';
                }
                out[olen] = '\0';
            }
            if (strcmp(method_name, "encodeToString") == 0) {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, out ? out : ""));
            } else {
                art_object_t *barr = art_vm_new_array(vm, "[B", (int32_t)olen);
                if (barr && out) {
                    for (size_t i = 0; i < olen; i++) {
                        barr->array_data[i] = art_val_int((int8_t)out[i]);
                    }
                }
                if (out_ret) *out_ret = art_val_obj(barr);
            }
            free(out);
            return 1;
        }
        if (strcmp(method_name, "decode") == 0 && arg_count >= 2 &&
            args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            const char *in_str = NULL;
            size_t in_len = 0;
            char *tmp_in = NULL;
            if (args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *arr = args[0].v.l;
                int32_t off = (arg_count >= 4) ? args[1].v.i : 0;
                int32_t len = (arg_count >= 4) ? args[2].v.i : arr->array_len;
                if (off < 0) off = 0;
                if (off > arr->array_len) off = arr->array_len;
                if (len < 0) len = 0;
                if (off + len > arr->array_len) len = arr->array_len - off;
                tmp_in = (char *)malloc((size_t)len + 1);
                if (tmp_in) {
                    for (int32_t i = 0; i < len; i++) {
                        tmp_in[i] = (char)(arr->array_data[off + i].v.i & 0xFF);
                    }
                    tmp_in[len] = '\0';
                }
                in_str = tmp_in;
                in_len = (size_t)len;
            } else {
                in_str = art_obj_get_string(args[0].v.l);
                in_len = in_str ? strlen(in_str) : 0;
            }
            uint8_t *dec = in_len ? (uint8_t *)malloc((in_len * 3) / 4 + 4) : NULL;
            size_t dlen = 0;
            if (in_str && dec) {
                uint32_t buf = 0;
                int bits = 0;
                for (size_t i = 0; i < in_len; i++) {
                    unsigned char c = (unsigned char)in_str[i];
                    if (c == '=' || c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
                    int val = -1;
                    if (c >= 'A' && c <= 'Z') val = c - 'A';
                    else if (c >= 'a' && c <= 'z') val = c - 'a' + 26;
                    else if (c >= '0' && c <= '9') val = c - '0' + 52;
                    else if (c == '+' || c == '-') val = 62;
                    else if (c == '/' || c == '_') val = 63;
                    if (val < 0) continue;
                    buf = (buf << 6) | (uint32_t)val;
                    bits += 6;
                    if (bits >= 8) {
                        bits -= 8;
                        dec[dlen++] = (uint8_t)((buf >> bits) & 0xFF);
                    }
                }
            }
            art_object_t *barr = art_vm_new_array(vm, "[B", (int32_t)dlen);
            if (barr && dec) {
                for (size_t i = 0; i < dlen; i++) {
                    barr->array_data[i] = art_val_int((int8_t)dec[i]);
                }
            }
            free(dec);
            free(tmp_in);
            if (out_ret) *out_ret = art_val_obj(barr);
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
        if (strcmp(method_name, "isExternalStorageEmulated") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getExternalStorageDirectory") == 0 ||
            strcmp(method_name, "getExternalStoragePublicDirectory") == 0 ||
            strcmp(method_name, "getDataDirectory") == 0) {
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
    if (strcmp(class_desc, "Landroid/graphics/Typeface;") == 0) {
        if (strcmp(method_name, "<clinit>") == 0 || strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "nativeGetReleaseFunc") == 0) {
            if (out_ret) *out_ret = art_val_long(0);
            return 1;
        }
        if (strcmp(method_name, "create") == 0 || strcmp(method_name, "createFromFile") == 0 ||
            strcmp(method_name, "createFromAsset") == 0 || strcmp(method_name, "defaultFromStyle") == 0) {
            art_object_t *tf = art_vm_new_object(vm, "Landroid/graphics/Typeface;");
            int32_t st = 0;
            if (arg_count >= 2 && args[1].kind == ART_VAL_INT) st = args[1].v.i;
            else if (arg_count >= 1 && args[0].kind == ART_VAL_INT) st = args[0].v.i;
            if (tf) art_obj_set_field(tf, "__style", art_val_int(st));
            if (out_ret) *out_ret = art_val_obj(tf);
            return 1;
        }
        if (strcmp(method_name, "getStyle") == 0 && this_obj) {
            art_value_t sv = art_val_int(0);
            art_obj_get_field(this_obj, "__style", &sv);
            if (out_ret) *out_ret = art_val_int(sv.v.i);
            return 1;
        }
        if (strcmp(method_name, "isBold") == 0 && this_obj) {
            art_value_t sv = art_val_int(0);
            art_obj_get_field(this_obj, "__style", &sv);
            if (out_ret) *out_ret = art_val_int((sv.v.i & 1) != 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "isItalic") == 0 && this_obj) {
            art_value_t sv = art_val_int(0);
            art_obj_get_field(this_obj, "__style", &sv);
            if (out_ret) *out_ret = art_val_int((sv.v.i & 2) != 0 ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "getWeight") == 0) {
            if (out_ret) *out_ret = art_val_int(400);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/graphics/Typeface$Builder;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "setWeight") == 0 || strcmp(method_name, "setItalic") == 0 ||
            strcmp(method_name, "setTtcIndex") == 0 || strcmp(method_name, "setFontVariationSettings") == 0 ||
            strcmp(method_name, "setFallback") == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "build") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/graphics/Typeface;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/graphics/fonts/Font$Builder;") == 0) {
        if (strcmp(method_name, "<clinit>") == 0 || strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "nInitBuilder") == 0) {
            if (out_ret) *out_ret = art_val_long(1);
            return 1;
        }
        if (strcmp(method_name, "nGetReleaseNativeFont") == 0) {
            if (out_ret) *out_ret = art_val_long(0);
            return 1;
        }
        if (strcmp(method_name, "setWeight") == 0 || strcmp(method_name, "setSlant") == 0 ||
            strcmp(method_name, "setTtcIndex") == 0 || strcmp(method_name, "setFontVariationSettings") == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "build") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/graphics/fonts/Font;"));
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
    if (strcmp(class_desc, "Ljava/util/Random;") == 0 ||
        strcmp(class_desc, "Ljava/security/SecureRandom;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/ThreadLocalRandom;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "current") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/ThreadLocalRandom;"));
            return 1;
        }
        if (strcmp(method_name, "nextInt") == 0) {
            int32_t res;
            if (arg_count >= 2 && args[1].v.i > args[0].v.i) {
                uint32_t span = (uint32_t)args[1].v.i - (uint32_t)args[0].v.i;
                res = args[0].v.i + (int32_t)((uint32_t)rand() % span);
            } else if (arg_count >= 1) {
                int32_t bound = args[0].v.i;
                res = (bound > 0) ? (int32_t)((uint32_t)rand() % (uint32_t)bound) : 0;
            } else {
                res = (int32_t)rand();
            }
            if (out_ret) *out_ret = art_val_int(res);
            return 1;
        }
        if (strcmp(method_name, "nextLong") == 0) {
            uint64_t r = ((uint64_t)(uint32_t)rand() << 32) | (uint64_t)(uint32_t)rand();
            int64_t res;
            if (arg_count >= 2 && args[1].v.j > args[0].v.j) {
                uint64_t span = (uint64_t)args[1].v.j - (uint64_t)args[0].v.j;
                res = args[0].v.j + (int64_t)(r % span);
            } else if (arg_count >= 1) {
                int64_t bound = args[0].v.j;
                res = (bound > 0) ? (int64_t)(r % (uint64_t)bound) : 0;
            } else {
                res = (int64_t)r;
            }
            if (out_ret) *out_ret = art_val_long(res);
            return 1;
        }
        if (strcmp(method_name, "nextBoolean") == 0) {
            if (out_ret) *out_ret = art_val_int(rand() & 1);
            return 1;
        }
        if (strcmp(method_name, "nextFloat") == 0) {
            if (out_ret) *out_ret = art_val_float((float)rand() / ((float)RAND_MAX + 1.0f));
            return 1;
        }
        if (strcmp(method_name, "nextDouble") == 0) {
            double d = (double)rand() / ((double)RAND_MAX + 1.0);
            if (arg_count >= 2 && args[1].v.d > args[0].v.d) {
                d = args[0].v.d + d * (args[1].v.d - args[0].v.d);
            } else if (arg_count >= 1 && args[0].v.d > 0.0) {
                d = d * args[0].v.d;
            }
            if (out_ret) *out_ret = art_val_double(d);
            return 1;
        }
        if (strcmp(method_name, "nextBytes") == 0 && arg_count >= 1 &&
            args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->array_len > 0) {
            art_object_t *ba = args[0].v.l;
            int32_t len = ba->array_len;
            uint8_t chunk[64];
            int32_t off = 0;
            while (off < len) {
                int32_t step = (len - off > (int32_t)sizeof(chunk)) ? (int32_t)sizeof(chunk) : (len - off);
                fill_random_bytes(chunk, (size_t)step);
                for (int32_t i = 0; i < step; i++) {
                    ba->array_data[off + i] = art_val_int((int8_t)chunk[i]);
                }
                off += step;
            }
            return 1;
        }
        if (strcmp(method_name, "generateSeed") == 0 && arg_count >= 1) {
            int32_t len = args[0].v.i > 0 ? args[0].v.i : 0;
            art_object_t *ba = art_vm_new_array(vm, "[B", len);
            if (ba && len > 0) {
                uint8_t chunk[64];
                int32_t off = 0;
                while (off < len) {
                    int32_t step = (len - off > (int32_t)sizeof(chunk)) ? (int32_t)sizeof(chunk) : (len - off);
                    fill_random_bytes(chunk, (size_t)step);
                    for (int32_t i = 0; i < step; i++) {
                        ba->array_data[off + i] = art_val_int((int8_t)chunk[i]);
                    }
                    off += step;
                }
            }
            if (out_ret) *out_ret = art_val_obj(ba);
            return 1;
        }
        if (strcmp(method_name, "setSeed") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/concurrent/locks/ReentrantReadWriteLock;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/locks/ReentrantLock;") == 0) {
        if (strcmp(method_name, "<init>") == 0) {
            if (this_obj) art_obj_set_field(this_obj, "__lockCount", art_val_int(0));
            return 1;
        }
        if (strcmp(method_name, "readLock") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/locks/ReentrantReadWriteLock$ReadLock;"));
            return 1;
        }
        if (strcmp(method_name, "writeLock") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/concurrent/locks/ReentrantReadWriteLock$WriteLock;"));
            return 1;
        }
        if (strcmp(method_name, "lock") == 0 || strcmp(method_name, "lockInterruptibly") == 0) {
            if (this_obj) {
                art_value_t lc = art_val_int(0);
                art_obj_get_field(this_obj, "__lockCount", &lc);
                art_obj_set_field(this_obj, "__lockCount", art_val_int(lc.v.i + 1));
            }
            return 1;
        }
        if (strcmp(method_name, "unlock") == 0) {
            if (this_obj) {
                art_value_t lc = art_val_int(0);
                art_obj_get_field(this_obj, "__lockCount", &lc);
                art_obj_set_field(this_obj, "__lockCount", art_val_int(lc.v.i > 0 ? lc.v.i - 1 : 0));
            }
            return 1;
        }
        if (strcmp(method_name, "tryLock") == 0) {
            if (this_obj) {
                art_value_t lc = art_val_int(0);
                art_obj_get_field(this_obj, "__lockCount", &lc);
                art_obj_set_field(this_obj, "__lockCount", art_val_int(lc.v.i + 1));
            }
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "isLocked") == 0 || strcmp(method_name, "isHeldByCurrentThread") == 0) {
            int32_t held = 0;
            if (this_obj) {
                art_value_t lc = art_val_int(0);
                if (art_obj_get_field(this_obj, "__lockCount", &lc) == 0 && lc.v.i > 0) held = 1;
            }
            if (out_ret) *out_ret = art_val_int(held);
            return 1;
        }
        if (strcmp(method_name, "getHoldCount") == 0) {
            int32_t cnt = 0;
            if (this_obj) {
                art_value_t lc = art_val_int(0);
                if (art_obj_get_field(this_obj, "__lockCount", &lc) == 0) cnt = lc.v.i;
            }
            if (out_ret) *out_ret = art_val_int(cnt);
            return 1;
        }
        if (strcmp(method_name, "newCondition") == 0) {
            art_object_t *cond = art_vm_new_object(vm, "Ljava/util/concurrent/locks/Condition;");
            if (cond) {
                art_obj_set_field(cond, "__lock", art_val_obj(this_obj));
                art_obj_set_field(cond, "__epoch", art_val_long(0));
            }
            if (out_ret) *out_ret = art_val_obj(cond);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/concurrent/locks/ReentrantReadWriteLock$ReadLock;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/locks/ReentrantReadWriteLock$WriteLock;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/locks/Lock;") == 0) {
        if (strcmp(method_name, "lock") == 0 || strcmp(method_name, "lockInterruptibly") == 0 ||
            strcmp(method_name, "unlock") == 0) return 1;
        if (strcmp(method_name, "tryLock") == 0) { if (out_ret) *out_ret = art_val_int(1); return 1; }
        if (strcmp(method_name, "newCondition") == 0) {
            art_object_t *cond = art_vm_new_object(vm, "Ljava/util/concurrent/locks/Condition;");
            if (cond) {
                art_obj_set_field(cond, "__lock", art_val_obj(this_obj));
                art_obj_set_field(cond, "__epoch", art_val_long(0));
            }
            if (out_ret) *out_ret = art_val_obj(cond);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/concurrent/locks/Condition;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Ljava/util/concurrent/locks/Condition;"))) {
        if ((strcmp(method_name, "signal") == 0 || strcmp(method_name, "signalAll") == 0) && this_obj) {
            art_value_t ep = art_val_long(0);
            art_obj_get_field(this_obj, "__epoch", &ep);
            art_obj_set_field(this_obj, "__epoch", art_val_long(ep.v.j + 1));
            art_vm_notify_cond(vm);
            return 1;
        }
        if ((strcmp(method_name, "await") == 0 || strcmp(method_name, "awaitUninterruptibly") == 0) &&
            this_obj && arg_count == 0) {
            art_value_t ep0 = art_val_long(0);
            art_obj_get_field(this_obj, "__epoch", &ep0);
            int64_t start_ep = ep0.v.j;
            int is_main = pthread_equal(pthread_self(), vm->threads[0].tid) ? 1 : 0;
            int64_t main_deadline = is_main ? (art_vm_now_ms() + 250) : 0;
            while (!vm->shutting_down) {
                art_value_t cur = art_val_long(0);
                art_obj_get_field(this_obj, "__epoch", &cur);
                if (cur.v.j != start_ep) break;
                if (is_main && art_vm_now_ms() >= main_deadline) break;
                art_vm_wait_cond(vm, 50);
            }
            return 1;
        }
        if (strcmp(method_name, "await") == 0 && this_obj && arg_count >= 2) {
            int64_t unit_ns = (args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                              ? timeunit_ns_scale(args[1].v.l) : 1000000LL;
            int64_t timeout_ms = timeunit_convert_ns(args[0].v.j, unit_ns, 1000000LL);
            if (timeout_ms <= 0 && args[0].v.j > 0) timeout_ms = 1;
            art_value_t ep0 = art_val_long(0);
            art_obj_get_field(this_obj, "__epoch", &ep0);
            int64_t start_ep = ep0.v.j;
            int64_t deadline = art_vm_now_ms() + (timeout_ms > 0 ? timeout_ms : 0);
            int signaled = 0;
            while (!vm->shutting_down) {
                art_value_t cur = art_val_long(0);
                art_obj_get_field(this_obj, "__epoch", &cur);
                if (cur.v.j != start_ep) { signaled = 1; break; }
                int64_t now = art_vm_now_ms();
                if (now >= deadline) break;
                int64_t step = deadline - now;
                if (step > 50) step = 50;
                art_vm_wait_cond(vm, step);
            }
            if (out_ret) *out_ret = art_val_int(signaled);
            return 1;
        }
        if (strcmp(method_name, "awaitNanos") == 0 && this_obj && arg_count >= 1) {
            int64_t nanos = args[0].v.j;
            if (nanos <= 0) {
                if (out_ret) *out_ret = art_val_long(0);
                return 1;
            }
            int64_t timeout_ms = (nanos + 999999LL) / 1000000LL;
            art_value_t ep0 = art_val_long(0);
            art_obj_get_field(this_obj, "__epoch", &ep0);
            int64_t start_ep = ep0.v.j;
            int64_t deadline = art_vm_now_ms() + timeout_ms;
            while (!vm->shutting_down) {
                art_value_t cur = art_val_long(0);
                art_obj_get_field(this_obj, "__epoch", &cur);
                if (cur.v.j != start_ep) break;
                int64_t now = art_vm_now_ms();
                if (now >= deadline) break;
                int64_t step = deadline - now;
                if (step > 50) step = 50;
                art_vm_wait_cond(vm, step);
            }
            int64_t rem_ms = deadline - art_vm_now_ms();
            if (out_ret) *out_ret = art_val_long(rem_ms > 0 ? rem_ms * 1000000LL : 0LL);
            return 1;
        }
        if (strcmp(method_name, "awaitUntil") == 0 && this_obj && arg_count >= 1) {
            int64_t target_ms = 0;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t tv = art_val_long(0);
                if (art_obj_get_field(args[0].v.l, "__time", &tv) == 0) target_ms = tv.v.j;
            }
            struct timespec rts;
            int64_t wall_now = 0;
            if (clock_gettime(CLOCK_REALTIME, &rts) == 0) {
                wall_now = (int64_t)rts.tv_sec * 1000LL + (int64_t)(rts.tv_nsec / 1000000L);
            }
            int64_t timeout_ms = target_ms - wall_now;
            art_value_t ep0 = art_val_long(0);
            art_obj_get_field(this_obj, "__epoch", &ep0);
            int64_t start_ep = ep0.v.j;
            int64_t deadline = art_vm_now_ms() + (timeout_ms > 0 ? timeout_ms : 0);
            int signaled = 0;
            while (!vm->shutting_down) {
                art_value_t cur = art_val_long(0);
                art_obj_get_field(this_obj, "__epoch", &cur);
                if (cur.v.j != start_ep) { signaled = 1; break; }
                int64_t now = art_vm_now_ms();
                if (now >= deadline) break;
                int64_t step = deadline - now;
                if (step > 50) step = 50;
                art_vm_wait_cond(vm, step);
            }
            if (out_ret) *out_ret = art_val_int(signaled);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/concurrent/TimeUnit;") == 0) {
        int64_t this_ns = timeunit_ns_scale(this_obj);
        if (strcmp(method_name, "convert") == 0 && arg_count >= 2) {
            int64_t src_ns = (args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                             ? timeunit_ns_scale(args[1].v.l) : 1000000LL;
            if (out_ret) *out_ret = art_val_long(timeunit_convert_ns(args[0].v.j, src_ns, this_ns));
            return 1;
        }
        if (strcmp(method_name, "toNanos") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_long(timeunit_convert_ns(args[0].v.j, this_ns, 1LL));
            return 1;
        }
        if (strcmp(method_name, "toMicros") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_long(timeunit_convert_ns(args[0].v.j, this_ns, 1000LL));
            return 1;
        }
        if (strcmp(method_name, "toMillis") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_long(timeunit_convert_ns(args[0].v.j, this_ns, 1000000LL));
            return 1;
        }
        if (strcmp(method_name, "toSeconds") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_long(timeunit_convert_ns(args[0].v.j, this_ns, 1000000000LL));
            return 1;
        }
        if (strcmp(method_name, "toMinutes") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_long(timeunit_convert_ns(args[0].v.j, this_ns, 60000000000LL));
            return 1;
        }
        if (strcmp(method_name, "toHours") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_long(timeunit_convert_ns(args[0].v.j, this_ns, 3600000000000LL));
            return 1;
        }
        if (strcmp(method_name, "toDays") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_long(timeunit_convert_ns(args[0].v.j, this_ns, 86400000000000LL));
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

    if (strcmp(class_desc, "Landroid/view/View$MeasureSpec;") == 0) {
        if (strcmp(method_name, "getSize") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(args[0].v.i & 0x3FFFFFFF);
            return 1;
        }
        if (strcmp(method_name, "getMode") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int((int32_t)((uint32_t)args[0].v.i & 0xC0000000U));
            return 1;
        }
        if (strcmp(method_name, "makeMeasureSpec") == 0 && arg_count >= 2) {
            int32_t sp = (args[0].v.i & 0x3FFFFFFF) | (int32_t)((uint32_t)args[1].v.i & 0xC0000000U);
            if (out_ret) *out_ret = art_val_int(sp);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/content/ContentResolver;") == 0) {
        if (strcmp(method_name, "registerContentObserver") == 0 ||
            strcmp(method_name, "unregisterContentObserver") == 0 ||
            strcmp(method_name, "notifyChange") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/HandlerThread;") == 0) {
        if (strcmp(method_name, "getThreadId") == 0) {
            if (out_ret) *out_ret = art_val_int(1001);
            return 1;
        }
        if (strcmp(method_name, "getLooper") == 0) {
            art_value_t lv = art_val_obj(NULL);
            if (this_obj) {
                if (art_obj_get_field(this_obj, "__looper", &lv) != 0 || !lv.v.l) {
                    art_object_t *looper = art_vm_new_object(vm, "Landroid/os/Looper;");
                    if (looper) art_obj_set_field(looper, "__thread", art_val_obj(this_obj));
                    lv = art_val_obj(looper);
                    art_obj_set_field(this_obj, "__looper", lv);
                } else {
                    art_value_t tv = art_val_obj(NULL);
                    if (art_obj_get_field(lv.v.l, "__thread", &tv) != 0 || !tv.v.l) {
                        art_obj_set_field(lv.v.l, "__thread", art_val_obj(this_obj));
                    }
                }
            } else {
                if (!vm->main_looper_obj) vm->main_looper_obj = art_vm_new_object(vm, "Landroid/os/Looper;");
                lv = art_val_obj(vm->main_looper_obj);
            }
            if (out_ret) *out_ret = lv;
            return 1;
        }
        if (strcmp(method_name, "quit") == 0 || strcmp(method_name, "quitSafely") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/Handler;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            if (arg_count >= 2) {
                if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                    art_obj_set_field(this_obj, "__looper", args[0]);
                }
                if (args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                    art_obj_set_field(this_obj, "__callback", args[1]);
                }
            } else if (arg_count == 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (strcmp(args[0].v.l->class_desc, "Landroid/os/Looper;") == 0) {
                    art_obj_set_field(this_obj, "__looper", args[0]);
                } else {
                    art_obj_set_field(this_obj, "__callback", args[0]);
                }
            }
            return 1;
        }
        if (strcmp(method_name, "createAsync") == 0) {
            art_object_t *h = art_vm_new_object(vm, "Landroid/os/Handler;");
            if (h) {
                if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                    art_obj_set_field(h, "__looper", args[0]);
                }
                if (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                    art_obj_set_field(h, "__callback", args[1]);
                }
            }
            if (out_ret) *out_ret = art_val_obj(h);
            return 1;
        }
        if (strcmp(method_name, "post") == 0 && arg_count >= 1) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_vm_post_message(vm, this_obj, args[0].v.l, NULL, 0, 0);
            }
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "postDelayed") == 0 && arg_count >= 2) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_vm_post_message(vm, this_obj, args[0].v.l, NULL, 0, args[1].v.j);
            }
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "postAtTime") == 0 && arg_count >= 2) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                int64_t uptime = (arg_count >= 3) ? args[2].v.j : args[1].v.j;
                int64_t delay = uptime - art_vm_now_ms();
                art_vm_post_message(vm, this_obj, args[0].v.l, NULL, 0, delay > 0 ? delay : 0);
            }
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "sendMessage") == 0 ||
            strcmp(method_name, "sendMessageAtFrontOfQueue") == 0) {
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t wv = art_val_int(0);
                art_obj_get_field(args[0].v.l, "what", &wv);
                art_vm_post_message(vm, this_obj, NULL, args[0].v.l, wv.v.i, 0);
            }
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "sendMessageDelayed") == 0 && arg_count >= 2) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t wv = art_val_int(0);
                art_obj_get_field(args[0].v.l, "what", &wv);
                int64_t delay = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
                art_vm_post_message(vm, this_obj, NULL, args[0].v.l, wv.v.i, delay);
            }
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "sendMessageAtTime") == 0 && arg_count >= 2) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t wv = art_val_int(0);
                art_obj_get_field(args[0].v.l, "what", &wv);
                int64_t uptime = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
                int64_t delay = uptime - art_vm_now_ms();
                art_vm_post_message(vm, this_obj, NULL, args[0].v.l, wv.v.i, delay > 0 ? delay : 0);
            }
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "dispatchMessage") == 0 && this_obj &&
            arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            art_object_t *msg_obj = args[0].v.l;
            art_value_t mcb = art_val_obj(NULL);
            art_value_t rtmp = art_val_void();
            if (art_obj_get_field(msg_obj, "callback", &mcb) == 0 &&
                mcb.kind == ART_VAL_OBJECT && mcb.v.l) {
                (void)art_vm_invoke_resolved(vm, mcb.v.l->class_desc, "run", "()V",
                                             mcb.v.l, NULL, 0, 0, &rtmp);
                return 1;
            }
            art_value_t hcb = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__callback", &hcb) == 0 &&
                hcb.kind == ART_VAL_OBJECT && hcb.v.l) {
                art_value_t a0 = art_val_obj(msg_obj);
                art_value_t cb_ret = art_val_int(0);
                (void)art_vm_invoke_resolved(vm, hcb.v.l->class_desc, "handleMessage",
                                             "(Landroid/os/Message;)Z",
                                             hcb.v.l, &a0, 1, 0, &cb_ret);
                if (cb_ret.v.i != 0) return 1;
            }
            {
                art_value_t a0 = art_val_obj(msg_obj);
                (void)art_vm_invoke_resolved(vm, this_obj->class_desc, "handleMessage",
                                             "(Landroid/os/Message;)V",
                                             this_obj, &a0, 1, 0, &rtmp);
            }
            return 1;
        }
        if (strcmp(method_name, "removeCallbacks") == 0 && arg_count >= 1) {
            art_vm_remove_messages(vm, this_obj,
                                   (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL,
                                   0, 0, 0);
            return 1;
        }
        if (strcmp(method_name, "removeCallbacksAndMessages") == 0) {
            art_vm_remove_messages(vm, this_obj, NULL, 0, 0, 1);
            return 1;
        }
        if (strcmp(method_name, "hasMessages") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(art_vm_has_messages(vm, this_obj, args[0].v.i));
            return 1;
        }
        if (strcmp(method_name, "hasCallbacks") == 0 && arg_count >= 1) {
            int found = 0;
            art_object_t *robj = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            if (robj) {
                for (size_t i = 0; i < vm->looper_msg_count; i++) {
                    if (!vm->looper_msgs[i].cancelled &&
                        (!this_obj || vm->looper_msgs[i].handler_obj == this_obj) &&
                        vm->looper_msgs[i].runnable_obj == robj) {
                        found = 1;
                        break;
                    }
                }
            }
            if (out_ret) *out_ret = art_val_int(found);
            return 1;
        }
        if ((strcmp(method_name, "sendEmptyMessage") == 0 ||
             strcmp(method_name, "sendEmptyMessageDelayed") == 0 ||
             strcmp(method_name, "sendEmptyMessageAtTime") == 0) && arg_count >= 1) {
            int64_t delay = 0;
            if (strcmp(method_name, "sendEmptyMessageDelayed") == 0 && arg_count >= 2) {
                delay = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
            } else if (strcmp(method_name, "sendEmptyMessageAtTime") == 0 && arg_count >= 2) {
                int64_t uptime = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
                delay = uptime - art_vm_now_ms();
                if (delay < 0) delay = 0;
            }
            art_vm_post_message(vm, this_obj, NULL, NULL, args[0].v.i, delay);
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/Message;") == 0) {
        if (strcmp(method_name, "getData") == 0 && this_obj) {
            art_value_t dv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__data", &dv) != 0 || !dv.v.l) {
                dv = art_val_obj(art_vm_new_object(vm, "Landroid/os/Bundle;"));
                art_obj_set_field(this_obj, "__data", dv);
            }
            if (out_ret) *out_ret = dv;
            return 1;
        }
        if (strcmp(method_name, "setData") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__data", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getTarget") == 0 && this_obj) {
            art_value_t tv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__target", &tv);
            if (out_ret) *out_ret = tv;
            return 1;
        }
        if (strcmp(method_name, "setTarget") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__target", args[0]);
            return 1;
        }
        if (strcmp(method_name, "recycle") == 0) {
            return 1;
        }
    }
    return 0;
}

static __attribute__((noinline)) int libcore_invoke_runtime_reflect(art_vm_t *vm,
                                                                    const char *class_desc,
                                                                    const char *method_name,
                                                                    const char *method_sig,
                                                                    art_object_t *this_obj,
                                                                    const art_value_t *args,
                                                                    int arg_count,
                                                                    art_value_t *out_ret) {
    char tmp[128];
    (void)method_sig;

    /* 12b. Real-world Android OS & Java concurrency/reflection basics */
    if (strcmp(class_desc, "Landroid/os/SystemClock;") == 0) {
        struct timespec ts;
        int64_t ms = 0;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
            ms = (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
        }
        if (strcmp(method_name, "uptimeMillis") == 0 ||
            strcmp(method_name, "elapsedRealtime") == 0 ||
            strcmp(method_name, "currentThreadTimeMillis") == 0) {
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
            strcmp(method_name, "getStartElapsedRealtime") == 0 ||
            strcmp(method_name, "getElapsedCpuTime") == 0) {
            if (out_ret) *out_ret = art_val_long(art_vm_now_ms());
            return 1;
        }
        if (strcmp(method_name, "is64Bit") == 0 ||
            strcmp(method_name, "getThreadPriority") == 0 ||
            strcmp(method_name, "readProcFile") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "setThreadPriority") == 0 ||
            strcmp(method_name, "readProcLines") == 0) {
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/Looper;") == 0) {
        if (strcmp(method_name, "getMainLooper") == 0) {
            if (!vm->main_thread_obj) {
                vm->main_thread_obj = art_vm_new_object(vm, "Ljava/lang/Thread;");
                art_obj_set_field(vm->main_thread_obj, "name", art_val_obj(art_vm_new_string(vm, "main")));
            }
            if (!vm->main_looper_obj) {
                vm->main_looper_obj = art_vm_new_object(vm, "Landroid/os/Looper;");
                art_obj_set_field(vm->main_looper_obj, "__thread", art_val_obj(vm->main_thread_obj));
            }
            if (out_ret) *out_ret = art_val_obj(vm->main_looper_obj);
            return 1;
        }
        if (strcmp(method_name, "myLooper") == 0) {
            art_thread_slot_t *tls = art_vm_tls(vm);
            if (tls && tls->thread_obj) {
                art_value_t lv = art_val_obj(NULL);
                if (art_obj_get_field(tls->thread_obj, "__looper", &lv) == 0 &&
                    lv.kind == ART_VAL_OBJECT && lv.v.l) {
                    if (out_ret) *out_ret = lv;
                    return 1;
                }
            }
            if (!vm->main_thread_obj) {
                vm->main_thread_obj = art_vm_new_object(vm, "Ljava/lang/Thread;");
                art_obj_set_field(vm->main_thread_obj, "name", art_val_obj(art_vm_new_string(vm, "main")));
            }
            if (!vm->main_looper_obj) {
                vm->main_looper_obj = art_vm_new_object(vm, "Landroid/os/Looper;");
                art_obj_set_field(vm->main_looper_obj, "__thread", art_val_obj(vm->main_thread_obj));
            }
            if (out_ret) *out_ret = art_val_obj(vm->main_looper_obj);
            return 1;
        }
        if (strcmp(method_name, "getQueue") == 0) {
            art_value_t qv = art_val_obj(NULL);
            if (!this_obj || art_obj_get_field(this_obj, "__queue", &qv) != 0 || !qv.v.l) {
                qv = art_val_obj(art_vm_new_object(vm, "Landroid/os/MessageQueue;"));
                if (this_obj) art_obj_set_field(this_obj, "__queue", qv);
            }
            if (out_ret) *out_ret = qv;
            return 1;
        }
        if (strcmp(method_name, "getThread") == 0) {
            if (this_obj) {
                art_value_t tv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__thread", &tv) == 0 &&
                    tv.kind == ART_VAL_OBJECT && tv.v.l) {
                    if (out_ret) *out_ret = tv;
                    return 1;
                }
            }
            if (!vm->main_thread_obj) {
                vm->main_thread_obj = art_vm_new_object(vm, "Ljava/lang/Thread;");
                art_obj_set_field(vm->main_thread_obj, "name", art_val_obj(art_vm_new_string(vm, "main")));
            }
            if (out_ret) *out_ret = art_val_obj(vm->main_thread_obj);
            return 1;
        }
        if (strcmp(method_name, "quit") == 0 || strcmp(method_name, "quitSafely") == 0) {
            return 1;
        }
    }

    /* NOTE: Only match exact Ljava/lang/Thread; so DEX Thread subclasses (e.g. LX/0SF;
     * ConnectingThread) walk up to Ljava/lang/Thread; and hit art_net_io_invoke FIRST
     * for <init>, start(), currentThread(), run(), join(), sleep(), isAlive(). */
    if (strcmp(class_desc, "Ljava/lang/Thread;") == 0) {
        if (strcmp(method_name, "getName") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            if (out_ret) *out_ret = nv.v.l ? nv : art_val_obj(art_vm_new_string(vm, "main"));
            return 1;
        }
        if (strcmp(method_name, "setName") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "name", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getId") == 0) {
            int64_t tid_val = this_obj ? (int64_t)(((uintptr_t)this_obj >> 4) & 0x7FFFFFFFU) : 1LL;
            if (tid_val == 0) tid_val = 1LL;
            if (out_ret) *out_ret = art_val_long(tid_val);
            return 1;
        }
        if (strcmp(method_name, "getPriority") == 0) {
            if (out_ret) *out_ret = art_val_int(5);
            return 1;
        }
        if (strcmp(method_name, "getThreadGroup") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/lang/ThreadGroup;"));
            return 1;
        }
        if (strcmp(method_name, "getState") == 0) {
            art_value_t st = art_val_obj(NULL);
            (void)art_vm_get_static_field(vm, "Ljava/lang/Thread$State;", "RUNNABLE", &st);
            if (out_ret) *out_ret = st;
            return 1;
        }
        if (strcmp(method_name, "setContextClassLoader") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__contextClassLoader", args[0]);
            return 1;
        }
        if (strcmp(method_name, "getContextClassLoader") == 0 && this_obj) {
            art_value_t cl = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__contextClassLoader", &cl) != 0 || !cl.v.l) {
                cl = art_val_obj(vm->app_loader);
                art_obj_set_field(this_obj, "__contextClassLoader", cl);
            }
            if (out_ret) *out_ret = cl;
            return 1;
        }
        if (strcmp(method_name, "interrupt") == 0) {
            if (this_obj) art_obj_set_field(this_obj, "__interrupted", art_val_int(1));
            g_unpark_epoch++;
            art_vm_notify_cond(vm);
            return 1;
        }
        if (strcmp(method_name, "isInterrupted") == 0) {
            int32_t intr = 0;
            if (this_obj) {
                art_value_t iv = art_val_int(0);
                if (art_obj_get_field(this_obj, "__interrupted", &iv) == 0 && iv.v.i) intr = 1;
            }
            if (out_ret) *out_ret = art_val_int(intr);
            return 1;
        }
        if (strcmp(method_name, "interrupted") == 0) {
            int32_t intr = 0;
            art_thread_slot_t *tls = art_vm_tls(vm);
            art_object_t *cur_t = (tls && tls->thread_obj) ? tls->thread_obj : vm->main_thread_obj;
            if (cur_t) {
                art_value_t iv = art_val_int(0);
                if (art_obj_get_field(cur_t, "__interrupted", &iv) == 0 && iv.v.i) {
                    intr = 1;
                    art_obj_set_field(cur_t, "__interrupted", art_val_int(0));
                }
            }
            if (out_ret) *out_ret = art_val_int(intr);
            return 1;
        }
        if (strcmp(method_name, "holdsLock") == 0) {
            int32_t hl = (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l != NULL) ? 1 : 0;
            if (out_ret) *out_ret = art_val_int(hl);
            return 1;
        }
        if (strcmp(method_name, "setPriority") == 0 ||
            strcmp(method_name, "setDaemon") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/lang/ThreadGroup;") == 0) {
        if (strcmp(method_name, "getName") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "main"));
            return 1;
        }
        if (strcmp(method_name, "getParent") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "activeCount") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/lang/ThreadLocal;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Ljava/lang/ThreadLocal;"))) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "withInitial") == 0 && arg_count >= 1) {
            art_object_t *tl = art_vm_new_object(vm, "Ljava/lang/ThreadLocal;");
            if (tl) art_obj_set_field(tl, "__supplier", args[0]);
            if (out_ret) *out_ret = art_val_obj(tl);
            return 1;
        }
        if (strcmp(method_name, "initialValue") == 0) {
            art_value_t sv = art_val_obj(NULL), res = art_val_obj(NULL);
            if (this_obj && art_obj_get_field(this_obj, "__supplier", &sv) == 0 && sv.v.l) {
                if (art_vm_call_method(vm, sv.v.l, "get", "()Ljava/lang/Object;", NULL, 0, &res) != 0) {
                    art_vm_clear_exception(vm);
                    res = art_val_obj(NULL);
                }
            }
            if (out_ret) *out_ret = res;
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && this_obj) {
            art_value_t hv = art_val_int(0), vv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__hasVal", &hv);
            if (!hv.v.i) {
                if (art_vm_call_method(vm, this_obj, "initialValue", "()Ljava/lang/Object;",
                                       NULL, 0, &vv) != 0) {
                    art_vm_clear_exception(vm);
                    vv = art_val_obj(NULL);
                }
                art_obj_set_field(this_obj, "__val", vv);
                art_obj_set_field(this_obj, "__hasVal", art_val_int(1));
            } else {
                art_obj_get_field(this_obj, "__val", &vv);
            }
            if (out_ret) *out_ret = vv;
            return 1;
        }
        if (strcmp(method_name, "set") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__val", args[0]);
            art_obj_set_field(this_obj, "__hasVal", art_val_int(1));
            return 1;
        }
        if (strcmp(method_name, "remove") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__val", art_val_obj(NULL));
            art_obj_set_field(this_obj, "__hasVal", art_val_int(0));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/SystemProperties;") == 0) {
        if (strcmp(method_name, "get") == 0) {
            const char *def = (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                              ? art_obj_get_string(args[1].v.l) : "";
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, def ? def : ""));
            return 1;
        }
        if (strcmp(method_name, "getInt") == 0 || strcmp(method_name, "getBoolean") == 0) {
            if (out_ret) *out_ret = art_val_int((arg_count >= 2) ? args[1].v.i : 0);
            return 1;
        }
        if (strcmp(method_name, "getLong") == 0) {
            if (out_ret) *out_ret = art_val_long((arg_count >= 2) ? args[1].v.j : 0LL);
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/ext/SdkExtensions;") == 0) {
        if (strcmp(method_name, "getExtensionVersion") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getAllExtensionVersions") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/HashMap;"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Ljava/util/Locale;") == 0) {
        if (strcmp(method_name, "setDefault") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/os/LocaleList;") == 0) {
        if (strcmp(method_name, "getDefault") == 0 ||
            strcmp(method_name, "getAdjustedDefault") == 0 ||
            strcmp(method_name, "forLanguageTags") == 0) {
            if (out_ret) *out_ret = art_val_obj(make_default_locale_list(vm, NULL));
            return 1;
        }
        if (strcmp(method_name, "getEmptyLocaleList") == 0) {
            art_object_t *ll = art_vm_new_object(vm, "Landroid/os/LocaleList;");
            if (ll) art_obj_set_field(ll, "__empty", art_val_int(1));
            if (out_ret) *out_ret = art_val_obj(ll);
            return 1;
        }
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int empty = 1;
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT &&
                args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY && args[0].v.l->array_len > 0) {
                art_obj_set_field(this_obj, "__locale", args[0].v.l->array_data[0]);
                empty = 0;
            }
            art_obj_set_field(this_obj, "__empty", art_val_int(empty));
            return 1;
        }
        if (strcmp(method_name, "isEmpty") == 0 && this_obj) {
            art_value_t ev = art_val_int(0);
            art_obj_get_field(this_obj, "__empty", &ev);
            if (out_ret) *out_ret = art_val_int(ev.v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "size") == 0 && this_obj) {
            art_value_t ev = art_val_int(0);
            art_obj_get_field(this_obj, "__empty", &ev);
            if (out_ret) *out_ret = art_val_int(ev.v.i ? 0 : 1);
            return 1;
        }
        if (strcmp(method_name, "get") == 0) {
            art_value_t lv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "__locale", &lv);
            if (!lv.v.l) {
                lv = art_val_obj(make_default_locale(vm));
            }
            if (out_ret) *out_ret = lv;
            return 1;
        }
        if (strcmp(method_name, "toLanguageTags") == 0 || strcmp(method_name, "toString") == 0) {
            art_value_t ev = art_val_int(0);
            if (this_obj) art_obj_get_field(this_obj, "__empty", &ev);
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ev.v.i ? "" : "en-US"));
            return 1;
        }
        if (strcmp(method_name, "equals") == 0) {
            int eq = 0;
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                if (args[0].v.l == this_obj) eq = 1;
                else if (this_obj &&
                         strcmp(args[0].v.l->class_desc, "Landroid/os/LocaleList;") == 0) {
                    art_value_t e1 = art_val_int(0), e2 = art_val_int(0);
                    art_obj_get_field(this_obj, "__empty", &e1);
                    art_obj_get_field(args[0].v.l, "__empty", &e2);
                    eq = ((e1.v.i ? 1 : 0) == (e2.v.i ? 1 : 0));
                }
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
        if (strcmp(method_name, "hashCode") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "indexOf") == 0) {
            art_value_t ev = art_val_int(0);
            if (this_obj) art_obj_get_field(this_obj, "__empty", &ev);
            if (out_ret) *out_ret = art_val_int(ev.v.i ? -1 : 0);
            return 1;
        }
        if (strcmp(method_name, "describeContents") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "writeToParcel") == 0) return 1;
    }
    if (strcmp(class_desc, "Ldalvik/system/VMRuntime;") == 0) {
        if (strcmp(method_name, "getRuntime") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ldalvik/system/VMRuntime;"));
            return 1;
        }
        if (strcmp(method_name, "vmInstructionSet") == 0) {
            const char *isa = (strcmp(apk_host_abi(), "armeabi-v7a") == 0) ? "arm" : "x86";
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, isa));
            return 1;
        }
        if (strcmp(method_name, "is64Bit") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "setMinimumHeapSize") == 0) {
            if (out_ret) *out_ret = art_val_long(0LL);
            return 1;
        }
        if (strcmp(method_name, "clearGrowthLimit") == 0 ||
            strcmp(method_name, "setTargetHeapUtilization") == 0 ||
            strcmp(method_name, "registerNativeAllocation") == 0 ||
            strcmp(method_name, "registerNativeFree") == 0) {
            return 1;
        }
        if ((strcmp(method_name, "newUnpaddedArray") == 0 ||
             strcmp(method_name, "newNonMovableArray") == 0) && arg_count >= 2) {
            int32_t len = args[1].v.i;
            if (len < 0) {
                art_vm_throw(vm, "Ljava/lang/NegativeArraySizeException;", "newUnpaddedArray");
                return 1;
            }
            const char *comp = "Ljava/lang/Object;";
            char norm[192];
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t nv = art_val_obj(NULL);
                if (art_obj_get_field(args[0].v.l, "name", &nv) == 0 && nv.v.l) {
                    const char *cn = art_obj_get_string(nv.v.l);
                    if (cn && *cn) {
                        if (cn[0] == '[' || (cn[0] == 'L' && cn[strlen(cn) - 1] == ';') ||
                            (cn[1] == '\0' && strchr("ZBSCIJFD", cn[0]) != NULL)) {
                            comp = cn;
                        } else if (strcmp(cn, "boolean") == 0) comp = "Z";
                        else if (strcmp(cn, "byte") == 0) comp = "B";
                        else if (strcmp(cn, "short") == 0) comp = "S";
                        else if (strcmp(cn, "char") == 0) comp = "C";
                        else if (strcmp(cn, "int") == 0) comp = "I";
                        else if (strcmp(cn, "long") == 0) comp = "J";
                        else if (strcmp(cn, "float") == 0) comp = "F";
                        else if (strcmp(cn, "double") == 0) comp = "D";
                        else {
                            size_t p = 0;
                            norm[p++] = 'L';
                            for (size_t i = 0; cn[i] && p + 2 < sizeof(norm); i++) {
                                norm[p++] = (cn[i] == '.') ? '/' : cn[i];
                            }
                            norm[p++] = ';';
                            norm[p] = '\0';
                            comp = norm;
                        }
                    }
                }
            }
            char arr_desc[200];
            snprintf(arr_desc, sizeof(arr_desc), "[%s", comp);
            art_object_t *arr = art_vm_new_array(vm, arr_desc, len);
            if (out_ret) *out_ret = art_val_obj(arr);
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
        if (strcmp(method_name, "getRestrictBackgroundStatus") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "isActiveNetworkMetered") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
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
        if (strcmp(method_name, "getSubtype") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getSubtypeName") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/telephony/SubscriptionManager;") == 0) {
        if (strcmp(method_name, "from") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Landroid/telephony/SubscriptionManager;"));
            return 1;
        }
        if (strcmp(method_name, "getActiveSubscriptionInfoList") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
        if (strcmp(method_name, "getActiveSubscriptionInfo") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
        if (strcmp(method_name, "getActiveSubscriptionInfoCount") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getActiveSubscriptionInfoCountMax") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getDefaultDataSubscriptionId") == 0 ||
            strcmp(method_name, "getDefaultSmsSubscriptionId") == 0 ||
            strcmp(method_name, "getDefaultVoiceSubscriptionId") == 0 ||
            strcmp(method_name, "getDefaultSubscriptionId") == 0) {
            if (out_ret) *out_ret = art_val_int(-1);
            return 1;
        }
        if (strcmp(method_name, "addOnSubscriptionsChangedListener") == 0 ||
            strcmp(method_name, "removeOnSubscriptionsChangedListener") == 0) {
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/telephony/SubscriptionInfo;") == 0) {
        if (strcmp(method_name, "isEmbedded") == 0 || strcmp(method_name, "getSimSlotIndex") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getSubscriptionId") == 0) {
            if (out_ret) *out_ret = art_val_int(-1);
            return 1;
        }
        if (strcmp(method_name, "getMcc") == 0) { if (out_ret) *out_ret = art_val_int(310); return 1; }
        if (strcmp(method_name, "getMnc") == 0) { if (out_ret) *out_ret = art_val_int(260); return 1; }
        if (strcmp(method_name, "getDisplayName") == 0 || strcmp(method_name, "getCarrierName") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
        if (strcmp(method_name, "getCountryIso") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "us"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/telephony/TelephonyManager;") == 0) {
        if (strcmp(method_name, "listen") == 0) return 1;
        if (strcmp(method_name, "getSimState") == 0 ||
            strcmp(method_name, "getPhoneType") == 0 ||
            strcmp(method_name, "getPhoneCount") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "getNetworkType") == 0 ||
            strcmp(method_name, "getDataNetworkType") == 0) {
            if (out_ret) *out_ret = art_val_int(13); /* NETWORK_TYPE_LTE */
            return 1;
        }
        if (strcmp(method_name, "isNetworkRoaming") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "getNetworkOperatorName") == 0 ||
            strcmp(method_name, "getSimOperatorName") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
        if (strcmp(method_name, "getNetworkOperator") == 0 ||
            strcmp(method_name, "getSimOperator") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "310260"));
            return 1;
        }
        if (strcmp(method_name, "getNetworkCountryIso") == 0 ||
            strcmp(method_name, "getSimCountryIso") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "us"));
            return 1;
        }
        if (strcmp(method_name, "getDeviceId") == 0 ||
            strcmp(method_name, "getSubscriberId") == 0 ||
            strcmp(method_name, "getLine1Number") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, "358240051111110"));
            return 1;
        }
    }
    if (strcmp(class_desc, "Landroid/location/LocationManager;") == 0 ||
        strcmp(class_desc, "Landroid/net/wifi/WifiManager;") == 0) {
        if (strcmp(method_name, "listen") == 0 || strcmp(method_name, "removeUpdates") == 0) return 1;
        if (strcmp(method_name, "getAllProviders") == 0 || strcmp(method_name, "getProviders") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ArrayList;"));
            return 1;
        }
        if (strcmp(method_name, "isProviderEnabled") == 0) { if (out_ret) *out_ret = art_val_int(0); return 1; }
        if (strcmp(method_name, "getLastKnownLocation") == 0) { if (out_ret) *out_ret = art_val_obj(NULL); return 1; }
    }

    if (strcmp(class_desc, "Landroid/content/ComponentName;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            const char *pkg = vm_default_package_name(vm);
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && art_obj_get_string(args[0].v.l)) {
                pkg = art_obj_get_string(args[0].v.l);
            }
            const char *cls = "";
            if (args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                cls = art_obj_get_string(args[1].v.l);
                if (!cls) {
                    art_value_t nv = art_val_obj(NULL);
                    if (art_obj_get_field(args[1].v.l, "name", &nv) == 0 && nv.v.l) {
                        cls = art_obj_get_string(nv.v.l);
                    }
                }
            }
            char dotted[256];
            desc_to_dotted_name(cls ? cls : "", dotted, sizeof(dotted));
            art_obj_set_field(this_obj, "__pkg", art_val_obj(art_vm_new_string(vm, pkg ? pkg : "")));
            art_obj_set_field(this_obj, "__cls", art_val_obj(art_vm_new_string(vm, dotted)));
            return 1;
        }
        if (strcmp(method_name, "getPackageName") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__pkg", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, vm_default_package_name(vm)));
            return 1;
        }
        if (strcmp(method_name, "getShortClassName") == 0 && this_obj) {
            art_value_t pv = art_val_obj(NULL), cv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__pkg", &pv);
            art_obj_get_field(this_obj, "__cls", &cv);
            const char *pkg = pv.v.l ? art_obj_get_string(pv.v.l) : "";
            const char *cls = cv.v.l ? art_obj_get_string(cv.v.l) : "";
            size_t plen = pkg ? strlen(pkg) : 0;
            if (cls && plen > 0 && strncmp(cls, pkg, plen) == 0 && cls[plen] == '.') {
                if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, cls + plen));
            } else {
                if (out_ret) *out_ret = cv.v.l ? cv : art_val_obj(art_vm_new_string(vm, ""));
            }
            return 1;
        }
        if (strcmp(method_name, "getClassName") == 0 && this_obj) {
            art_value_t v = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__cls", &v);
            if (out_ret) *out_ret = v.v.l ? v : art_val_obj(art_vm_new_string(vm, ""));
            return 1;
        }
        if ((strcmp(method_name, "flattenToShortString") == 0 ||
             strcmp(method_name, "flattenToString") == 0 ||
             strcmp(method_name, "toShortString") == 0) && this_obj) {
            art_value_t pv = art_val_obj(NULL), cv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__pkg", &pv);
            art_obj_get_field(this_obj, "__cls", &cv);
            const char *pkg = (pv.v.l && art_obj_get_string(pv.v.l)) ? art_obj_get_string(pv.v.l) : "";
            const char *cls = (cv.v.l && art_obj_get_string(cv.v.l)) ? art_obj_get_string(cv.v.l) : "";
            const char *short_cls = cls;
            size_t plen = strlen(pkg);
            if (strcmp(method_name, "flattenToString") != 0 &&
                plen > 0 && strncmp(cls, pkg, plen) == 0 && cls[plen] == '.') {
                short_cls = cls + plen;
            }
            char fbuf[384];
            if (strcmp(method_name, "toShortString") == 0) {
                snprintf(fbuf, sizeof(fbuf), "{%.180s/%.180s}", pkg, short_cls);
            } else {
                snprintf(fbuf, sizeof(fbuf), "%.180s/%.180s", pkg, short_cls);
            }
            if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, fbuf));
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && this_obj && arg_count >= 1) {
            int eq = 0;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                strcmp(args[0].v.l->class_desc, "Landroid/content/ComponentName;") == 0) {
                art_value_t p1 = art_val_obj(NULL), c1 = art_val_obj(NULL);
                art_value_t p2 = art_val_obj(NULL), c2 = art_val_obj(NULL);
                art_obj_get_field(this_obj, "__pkg", &p1);
                art_obj_get_field(this_obj, "__cls", &c1);
                art_obj_get_field(args[0].v.l, "__pkg", &p2);
                art_obj_get_field(args[0].v.l, "__cls", &c2);
                const char *sp1 = p1.v.l ? art_obj_get_string(p1.v.l) : "";
                const char *sc1 = c1.v.l ? art_obj_get_string(c1.v.l) : "";
                const char *sp2 = p2.v.l ? art_obj_get_string(p2.v.l) : "";
                const char *sc2 = c2.v.l ? art_obj_get_string(c2.v.l) : "";
                if (sp1 && sp2 && sc1 && sc2 && strcmp(sp1, sp2) == 0 && strcmp(sc1, sc2) == 0) {
                    eq = 1;
                }
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
    }

    /* Lorg/json/JSONObject; and Lorg/json/JSONArray; handled in libcore_invoke_json */

    if (strcmp(class_desc, "Ljava/lang/Enum;") == 0 ||
        strcmp(class_desc, "Landroid/util/JsonToken;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Ljava/lang/Enum;"))) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "__enumName", args[0]);
            art_obj_set_field(this_obj, "__enumOrdinal", args[1]);
            return 1;
        }
        if ((strcmp(method_name, "name") == 0 || strcmp(method_name, "toString") == 0) && this_obj) {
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
        if (strcmp(method_name, "compareTo") == 0 && this_obj && arg_count >= 1) {
            art_value_t a = art_val_int(0), b = art_val_int(0);
            art_obj_get_field(this_obj, "__enumOrdinal", &a);
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_obj_get_field(args[0].v.l, "__enumOrdinal", &b);
            }
            if (out_ret) *out_ret = art_val_int(a.v.i - b.v.i);
            return 1;
        }
        if (strcmp(method_name, "valueOf") == 0 && arg_count >= 2 &&
            args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
            args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(args[0].v.l, "name", &nv);
            const char *cname = art_obj_get_string(nv.v.l);
            const char *ename = art_obj_get_string(args[1].v.l);
            art_value_t ev = art_val_obj(NULL);
            if (cname && ename) {
                char cdesc[192];
                art_normalize_class_desc(cname, cdesc, sizeof(cdesc));
                (void)art_vm_ensure_clinit(vm, cdesc);
                (void)art_vm_get_static_field(vm, cdesc, ename, &ev);
            }
            if (out_ret) *out_ret = ev;
            return 1;
        }
        if (strcmp(method_name, "values") == 0 &&
            strcmp(class_desc, "Landroid/util/JsonToken;") == 0) {
            size_t n = sizeof(k_json_token_names) / sizeof(k_json_token_names[0]);
            art_object_t *arr = art_vm_new_array(vm, "[Landroid/util/JsonToken;", (int32_t)n);
            for (size_t i = 0; i < n; i++) {
                art_value_t tv = art_val_obj(NULL);
                art_vm_get_static_field(vm, "Landroid/util/JsonToken;", k_json_token_names[i], &tv);
                art_array_set(arr, (int32_t)i, tv);
            }
            if (out_ret) *out_ret = art_val_obj(arr);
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

    if (strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicReferenceArray;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj && arg_count >= 1) {
            art_object_t *arr = NULL;
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *src = args[0].v.l;
                arr = art_vm_new_array(vm, "[Ljava/lang/Object;", src->array_len);
                if (arr && src->array_len > 0) {
                    memcpy(arr->array_data, src->array_data,
                           (size_t)src->array_len * sizeof(art_value_t));
                }
            } else {
                int32_t len = args[0].v.i > 0 ? args[0].v.i : 0;
                arr = art_vm_new_array(vm, "[Ljava/lang/Object;", len);
            }
            art_obj_set_field(this_obj, "__arr", art_val_obj(arr));
            return 1;
        }
        art_value_t av = art_val_obj(NULL);
        if (this_obj) art_obj_get_field(this_obj, "__arr", &av);
        art_object_t *arr = (av.kind == ART_VAL_OBJECT && av.v.l && av.v.l->kind == ART_OBJ_ARRAY)
                            ? av.v.l : NULL;
        if (strcmp(method_name, "length") == 0) {
            if (out_ret) *out_ret = art_val_int(arr ? arr->array_len : 0);
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && arg_count >= 1) {
            int32_t idx = args[0].v.i;
            art_value_t v = (arr && idx >= 0 && idx < arr->array_len)
                            ? arr->array_data[idx] : art_val_obj(NULL);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if ((strcmp(method_name, "set") == 0 || strcmp(method_name, "lazySet") == 0) &&
            arg_count >= 2) {
            int32_t idx = args[0].v.i;
            if (arr && idx >= 0 && idx < arr->array_len) arr->array_data[idx] = args[1];
            return 1;
        }
        if (strcmp(method_name, "getAndSet") == 0 && arg_count >= 2) {
            int32_t idx = args[0].v.i;
            art_value_t prev = art_val_obj(NULL);
            if (arr && idx >= 0 && idx < arr->array_len) {
                prev = arr->array_data[idx];
                arr->array_data[idx] = args[1];
            }
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if ((strcmp(method_name, "compareAndSet") == 0 ||
             strcmp(method_name, "weakCompareAndSet") == 0) && arg_count >= 3) {
            int32_t idx = args[0].v.i;
            int eq = 0;
            if (arr && idx >= 0 && idx < arr->array_len &&
                arr->array_data[idx].v.l == args[1].v.l) {
                arr->array_data[idx] = args[2];
                eq = 1;
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicReferenceFieldUpdater;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicIntegerFieldUpdater;") == 0 ||
        strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicLongFieldUpdater;") == 0) {
        int is_int_u = (strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicIntegerFieldUpdater;") == 0);
        int is_long_u = (strcmp(class_desc, "Ljava/util/concurrent/atomic/AtomicLongFieldUpdater;") == 0);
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
            art_value_t v = is_long_u ? art_val_long(0) : (is_int_u ? art_val_int(0) : art_val_obj(NULL));
            art_obj_get_field(args[0].v.l, fname, &v);
            if (out_ret) *out_ret = v;
            return 1;
        }
        if ((strcmp(method_name, "set") == 0 || strcmp(method_name, "lazySet") == 0) &&
            arg_count >= 2 && args[0].v.l && fname) {
            art_obj_set_field(args[0].v.l, fname, args[1]);
            return 1;
        }
        if ((strcmp(method_name, "compareAndSet") == 0 || strcmp(method_name, "weakCompareAndSet") == 0) &&
            arg_count >= 3 && args[0].v.l && fname) {
            art_value_t cur = is_long_u ? art_val_long(0) : (is_int_u ? art_val_int(0) : art_val_obj(NULL));
            art_obj_get_field(args[0].v.l, fname, &cur);
            int eq = (args[1].kind == ART_VAL_OBJECT) ? (cur.v.l == args[1].v.l)
                   : (args[1].kind == ART_VAL_LONG)   ? (cur.v.j == args[1].v.j)
                   : (cur.v.i == args[1].v.i);
            if (eq) art_obj_set_field(args[0].v.l, fname, args[2]);
            if (out_ret) *out_ret = art_val_int(eq ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "getAndSet") == 0 && arg_count >= 2 && args[0].v.l && fname) {
            art_value_t prev = is_long_u ? art_val_long(0) : (is_int_u ? art_val_int(0) : art_val_obj(NULL));
            art_obj_get_field(args[0].v.l, fname, &prev);
            art_obj_set_field(args[0].v.l, fname, args[1]);
            if (out_ret) *out_ret = prev;
            return 1;
        }
        if ((is_int_u || is_long_u) && arg_count >= 1 && args[0].v.l && fname &&
            (strcmp(method_name, "incrementAndGet") == 0 ||
             strcmp(method_name, "decrementAndGet") == 0 ||
             strcmp(method_name, "addAndGet") == 0 ||
             strcmp(method_name, "getAndIncrement") == 0 ||
             strcmp(method_name, "getAndDecrement") == 0 ||
             strcmp(method_name, "getAndAdd") == 0)) {
            int ret_old = (strncmp(method_name, "getAnd", 6) == 0);
            if (is_long_u) {
                art_value_t cur = art_val_long(0);
                art_obj_get_field(args[0].v.l, fname, &cur);
                int64_t oldv = (cur.kind == ART_VAL_LONG) ? cur.v.j : (int64_t)cur.v.i;
                int64_t delta = 0;
                if (strcmp(method_name, "incrementAndGet") == 0 || strcmp(method_name, "getAndIncrement") == 0) delta = 1;
                else if (strcmp(method_name, "decrementAndGet") == 0 || strcmp(method_name, "getAndDecrement") == 0) delta = -1;
                else if (arg_count >= 2) delta = (args[1].kind == ART_VAL_LONG) ? args[1].v.j : (int64_t)args[1].v.i;
                int64_t newv = oldv + delta;
                art_obj_set_field(args[0].v.l, fname, art_val_long(newv));
                if (out_ret) *out_ret = art_val_long(ret_old ? oldv : newv);
            } else {
                art_value_t cur = art_val_int(0);
                art_obj_get_field(args[0].v.l, fname, &cur);
                int32_t oldv = cur.v.i;
                int32_t delta = 0;
                if (strcmp(method_name, "incrementAndGet") == 0 || strcmp(method_name, "getAndIncrement") == 0) delta = 1;
                else if (strcmp(method_name, "decrementAndGet") == 0 || strcmp(method_name, "getAndDecrement") == 0) delta = -1;
                else if (arg_count >= 2) delta = args[1].v.i;
                int32_t newv = oldv + delta;
                art_obj_set_field(args[0].v.l, fname, art_val_int(newv));
                if (out_ret) *out_ret = art_val_int(ret_old ? oldv : newv);
            }
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/util/LruCache;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Landroid/util/LruCache;"))) {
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
        if (strcmp(method_name, "remove") == 0 && this_obj && arg_count >= 1) {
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
        if (strcmp(method_name, "evictAll") == 0 && this_obj) {
            this_obj->map_count = 0;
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
        if (strcmp(method_name, "cast") == 0 && this_obj && arg_count >= 1) {
            if (args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
                art_value_t nv = art_val_obj(NULL);
                art_obj_get_field(this_obj, "name", &nv);
                const char *cname = nv.v.l ? art_obj_get_string(nv.v.l) : NULL;
                if (cname && *cname && !art_obj_is_instance_of(vm, args[0].v.l, cname)) {
                    art_vm_throw(vm, "Ljava/lang/ClassCastException;", cname);
                    return 1;
                }
            }
            if (out_ret) *out_ret = args[0];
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
        if (strcmp(method_name, "getClassLoader") == 0 && this_obj) {
            art_value_t name = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &name);
            const char *desc = art_obj_get_string(name.v.l);
            int boot = desc && !art_vm_find_class_def(vm, desc) &&
                       (art_vm_find_boot_class_def(vm, desc) || strncmp(desc, "Ljava/", 6) == 0 ||
                        strncmp(desc, "Landroid/", 9) == 0 || strncmp(desc, "Ldalvik/", 8) == 0);
            if (out_ret) *out_ret = art_val_obj(boot ? vm->boot_loader : vm->app_loader);
            return 1;
        }
        if (strcmp(method_name, "getResourceAsStream") == 0 ||
            strcmp(method_name, "getResource") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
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
        if (strcmp(method_name, "isArray") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            const char *raw = nv.v.l ? art_obj_get_string(nv.v.l) : NULL;
            if (out_ret) *out_ret = art_val_int((raw && raw[0] == '[') ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "getComponentType") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            const char *raw = nv.v.l ? art_obj_get_string(nv.v.l) : NULL;
            if (raw && raw[0] == '[' && raw[1] != '\0') {
                art_object_t *co = art_vm_new_object(vm, "Ljava/lang/Class;");
                if (co) {
                    co->kind = ART_OBJ_CLASS;
                    art_obj_set_field(co, "name", art_val_obj(art_vm_new_string(vm, raw + 1)));
                }
                if (out_ret) *out_ret = art_val_obj(co);
            } else {
                if (out_ret) *out_ret = art_val_obj(NULL);
            }
            return 1;
        }
        if (strcmp(method_name, "isInterface") == 0 || strcmp(method_name, "isPrimitive") == 0 ||
            strcmp(method_name, "desiredAssertionStatus") == 0 ||
            strcmp(method_name, "isLocalClass") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "isAnonymousClass") == 0 && this_obj) {
            art_value_t nv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "name", &nv);
            const char *raw = nv.v.l ? art_obj_get_string(nv.v.l) : "";
            int anon = 0;
            for (const char *p = raw; p && *p; p++) {
                if (p[0] == '$' && p[1] >= '0' && p[1] <= '9') {
                    anon = 1;
                    break;
                }
            }
            if (out_ret) *out_ret = art_val_int(anon);
            return 1;
        }
        if (strcmp(method_name, "getConstructor") == 0 ||
            strcmp(method_name, "getDeclaredConstructor") == 0) {
            art_value_t nv = art_val_obj(NULL);
            if (this_obj) art_obj_get_field(this_obj, "name", &nv);
            const char *cname = art_obj_get_string(nv.v.l);
            char sig[512];
            size_t pos = 0;
            sig[pos++] = '(';
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT &&
                args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *parr = args[0].v.l;
                for (int32_t i = 0; i < parr->array_len; i++) {
                    const char *pdesc = "Ljava/lang/Object;";
                    if (parr->array_data[i].kind == ART_VAL_OBJECT && parr->array_data[i].v.l) {
                        art_value_t pnv = art_val_obj(NULL);
                        if (art_obj_get_field(parr->array_data[i].v.l, "name", &pnv) == 0 && pnv.v.l) {
                            const char *s = art_obj_get_string(pnv.v.l);
                            if (s && *s) pdesc = s;
                        }
                    }
                    size_t plen = strlen(pdesc);
                    if (pos + plen + 3 >= sizeof(sig)) break;
                    memcpy(sig + pos, pdesc, plen);
                    pos += plen;
                }
            }
            sig[pos++] = ')';
            sig[pos++] = 'V';
            sig[pos] = '\0';
            art_object_t *ctor = art_vm_new_object(vm, "Ljava/lang/reflect/Constructor;");
            if (ctor) {
                art_obj_set_field(ctor, "__class",
                                  art_val_obj(art_vm_new_string(vm, (cname && *cname) ? cname : "Ljava/lang/Object;")));
                art_obj_set_field(ctor, "__sig", art_val_obj(art_vm_new_string(vm, sig)));
            }
            if (out_ret) *out_ret = art_val_obj(ctor);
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
            char norm[192] = {0};
            if (cname) art_normalize_class_desc(cname, norm, sizeof(norm));
            int is_known_builtin = cname &&
                (strcmp(cname, "com.android.org.conscrypt.SSLParametersImpl") == 0 ||
                 strcmp(cname, "dalvik.system.BaseDexClassLoader") == 0 ||
                 strcmp(cname, "dalvik.system.DexPathList") == 0 ||
                 strcmp(cname, "dalvik.system.DexPathList$Element") == 0 ||
                 strcmp(cname, "android.net.Network") == 0 ||
                 strcmp(cname, "android.os.SystemProperties") == 0 ||
                 strcmp(cname, "android.os.Build") == 0 ||
                 strcmp(cname, "android.os.Build$VERSION") == 0 ||
                 strcmp(cname, "android.os.ext.SdkExtensions") == 0);
            if (cname && (art_vm_has_class(vm, cname) ||
                          (norm[0] && art_vm_find_boot_class_def(vm, norm) != NULL) ||
                          is_known_builtin)) {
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

    if (strcmp(class_desc, "Ljava/lang/reflect/Constructor;") == 0) {
        if (strcmp(method_name, "setAccessible") == 0) return 1;
        if (strcmp(method_name, "newInstance") == 0 && this_obj) {
            art_value_t cv = art_val_obj(NULL), sv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__class", &cv);
            art_obj_get_field(this_obj, "__sig", &sv);
            const char *cname = art_obj_get_string(cv.v.l);
            const char *sig = art_obj_get_string(sv.v.l);
            art_object_t *inst = art_vm_new_object(vm, (cname && *cname) ? cname : "Ljava/lang/Object;");
            art_value_t iargs[16];
            int iargc = 0;
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT &&
                args[0].v.l && args[0].v.l->kind == ART_OBJ_ARRAY) {
                art_object_t *aarr = args[0].v.l;
                iargc = aarr->array_len < 16 ? aarr->array_len : 16;
                for (int i = 0; i < iargc; i++) iargs[i] = aarr->array_data[i];
            }
            if (sig && sig[0] == '(') {
                const char *sp = sig + 1;
                for (int k = 0; k < iargc && *sp && *sp != ')'; k++) {
                    char pt = *sp;
                    if (pt == 'L') {
                        const char *semi = strchr(sp, ';');
                        sp = semi ? (semi + 1) : (sp + strlen(sp));
                    } else if (pt == '[') {
                        while (*sp == '[') sp++;
                        if (*sp == 'L') {
                            const char *semi = strchr(sp, ';');
                            sp = semi ? (semi + 1) : (sp + strlen(sp));
                        } else if (*sp) {
                            sp++;
                        }
                    } else {
                        if (iargs[k].kind == ART_VAL_OBJECT && iargs[k].v.l) {
                            art_value_t fv = art_val_int(0);
                            if (art_obj_get_field(iargs[k].v.l, "value", &fv) == 0) {
                                iargs[k] = fv;
                            }
                        }
                        sp++;
                    }
                }
            }
            art_value_t ret = art_val_void();
            if (inst) {
                (void)art_vm_call_method(vm, inst, "<init>",
                                         (sig && *sig) ? sig : NULL, iargs, iargc, &ret);
            }
            if (out_ret) *out_ret = art_val_obj(inst);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/lang/reflect/AccessibleObject;") == 0) {
        if (strcmp(method_name, "setAccessible") == 0) return 1;
        if (strcmp(method_name, "isAccessible") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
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
    return 0;
}

static __attribute__((noinline)) int libcore_invoke_tail(art_vm_t *vm,
                                                         const char *class_desc,
                                                         const char *method_name,
                                                         const char *method_sig,
                                                         art_object_t *this_obj,
                                                         const art_value_t *args,
                                                         int arg_count,
                                                         art_value_t *out_ret) {
    char tmp[128];
    (void)method_sig;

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
            static const char k_sp_null_sentinel[] = "\x01__ART_SP_NULL__\x01";
            const char *k = art_obj_get_string(args[0].v.l);
            const char *d = art_obj_get_string(args[1].v.l);
            const char *res = d;
            if (vm->has_bridge && vm->bridge.prefs_get_string && k) {
                const char *got = vm->bridge.prefs_get_string(vm->bridge.user_data, pname, k,
                                                              d ? d : k_sp_null_sentinel);
                if (!d && got && strcmp(got, k_sp_null_sentinel) == 0) {
                    res = NULL;
                } else {
                    res = got;
                }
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
            const char *v = (args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                            ? art_obj_get_string(args[1].v.l) : NULL;
            if (vm->has_bridge && vm->bridge.prefs_put_string && k) {
                /* Passing NULL removes the key so getString(k, null) returns null */
                vm->bridge.prefs_put_string(vm->bridge.user_data, pname, k, v);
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
        if (strcmp(method_name, "remove") == 0 && arg_count >= 1) {
            const char *k = (args[0].kind == ART_VAL_OBJECT && args[0].v.l)
                            ? art_obj_get_string(args[0].v.l) : NULL;
            if (k) {
                if (vm->has_bridge && vm->bridge.prefs_put_string) {
                    vm->bridge.prefs_put_string(vm->bridge.user_data, pname, k, NULL);
                } else {
                    char pkey[192];
                    snprintf(pkey, sizeof(pkey), "__sp_%.80s_%.80s", pname, k);
                    art_vm_set_static_field(vm, "Landroid/content/SharedPreferences;", pkey, art_val_obj(NULL));
                }
            }
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
        if (strcmp(method_name, "clear") == 0) {
            if (vm->has_bridge && vm->bridge.prefs_put_string) {
                vm->bridge.prefs_put_string(vm->bridge.user_data, pname, NULL, NULL);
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

    if (strcmp(class_desc, "Ljava/util/Date;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int64_t ms = (arg_count >= 1) ? args[0].v.j : ((int64_t)time(NULL) * 1000LL);
            art_obj_set_field(this_obj, "__millis", art_val_long(ms));
            return 1;
        }
        if (strcmp(method_name, "getTime") == 0 && this_obj) {
            art_value_t mv = art_val_long(0);
            art_obj_get_field(this_obj, "__millis", &mv);
            if (out_ret) *out_ret = art_val_long(mv.v.j);
            return 1;
        }
        if (strcmp(method_name, "setTime") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__millis", art_val_long(args[0].v.j));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/Calendar;") == 0 ||
        strcmp(class_desc, "Ljava/util/GregorianCalendar;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Ljava/util/Calendar;"))) {
        if (strcmp(method_name, "getInstance") == 0) {
            art_object_t *cal = art_vm_new_object(vm, "Ljava/util/GregorianCalendar;");
            if (cal) {
                art_obj_set_field(cal, "__millis", art_val_long((int64_t)time(NULL) * 1000LL));
                if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                    strcmp(args[0].v.l->class_desc, "Ljava/util/TimeZone;") == 0) {
                    art_obj_set_field(cal, "__tz", args[0]);
                } else {
                    art_object_t *tz = art_vm_new_object(vm, "Ljava/util/TimeZone;");
                    if (tz) art_obj_set_field(tz, "__id", art_val_obj(art_vm_new_string(vm, "UTC")));
                    art_obj_set_field(cal, "__tz", art_val_obj(tz));
                }
            }
            if (out_ret) *out_ret = art_val_obj(cal);
            return 1;
        }
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            int64_t ms = (int64_t)time(NULL) * 1000LL;
            if (arg_count >= 3 && args[0].kind == ART_VAL_INT && args[1].kind == ART_VAL_INT &&
                args[2].kind == ART_VAL_INT) {
                int hh = (arg_count >= 4) ? args[3].v.i : 0;
                int mm = (arg_count >= 5) ? args[4].v.i : 0;
                int ss = (arg_count >= 6) ? args[5].v.i : 0;
                ms = cal_fields_to_millis(args[0].v.i, args[1].v.i, args[2].v.i, hh, mm, ss, 0);
            }
            art_obj_set_field(this_obj, "__millis", art_val_long(ms));
            if (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT && args[0].v.l &&
                strcmp(args[0].v.l->class_desc, "Ljava/util/TimeZone;") == 0) {
                art_obj_set_field(this_obj, "__tz", args[0]);
            }
            return 1;
        }
        if (strcmp(method_name, "getTimeInMillis") == 0 && this_obj) {
            art_value_t mv = art_val_long((int64_t)time(NULL) * 1000LL);
            art_obj_get_field(this_obj, "__millis", &mv);
            if (out_ret) *out_ret = art_val_long(mv.v.j);
            return 1;
        }
        if (strcmp(method_name, "setTimeInMillis") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__millis", art_val_long(args[0].v.j));
            return 1;
        }
        if (strcmp(method_name, "getTime") == 0 && this_obj) {
            art_value_t mv = art_val_long((int64_t)time(NULL) * 1000LL);
            art_obj_get_field(this_obj, "__millis", &mv);
            art_object_t *d = art_vm_new_object(vm, "Ljava/util/Date;");
            if (d) art_obj_set_field(d, "__millis", art_val_long(mv.v.j));
            if (out_ret) *out_ret = art_val_obj(d);
            return 1;
        }
        if (strcmp(method_name, "setTime") == 0 && this_obj && arg_count >= 1 &&
            args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
            art_value_t mv = art_val_long(0);
            art_obj_get_field(args[0].v.l, "__millis", &mv);
            art_obj_set_field(this_obj, "__millis", art_val_long(mv.v.j));
            return 1;
        }
        if (strcmp(method_name, "get") == 0 && this_obj && arg_count >= 1) {
            art_value_t mv = art_val_long((int64_t)time(NULL) * 1000LL);
            art_obj_get_field(this_obj, "__millis", &mv);
            struct tm t;
            int32_t ms = 0;
            cal_millis_to_tm(mv.v.j, &t, &ms);
            int32_t val = 0;
            switch (args[0].v.i) {
                case 1: val = t.tm_year + 1900; break;  /* YEAR */
                case 2: val = t.tm_mon; break;          /* MONTH (0-based) */
                case 5: val = t.tm_mday; break;         /* DAY_OF_MONTH */
                case 6: val = t.tm_yday + 1; break;     /* DAY_OF_YEAR */
                case 7: val = t.tm_wday + 1; break;     /* DAY_OF_WEEK (1=Sun) */
                case 9: val = t.tm_hour >= 12 ? 1 : 0; break; /* AM_PM */
                case 10: val = t.tm_hour % 12; break;   /* HOUR */
                case 11: val = t.tm_hour; break;        /* HOUR_OF_DAY */
                case 12: val = t.tm_min; break;         /* MINUTE */
                case 13: val = t.tm_sec; break;         /* SECOND */
                case 14: val = ms; break;               /* MILLISECOND */
                case 15: val = 0; break;                /* ZONE_OFFSET */
                case 16: val = 0; break;                /* DST_OFFSET */
                default: val = 0; break;
            }
            if (out_ret) *out_ret = art_val_int(val);
            return 1;
        }
        if (strcmp(method_name, "set") == 0 && this_obj) {
            art_value_t mv = art_val_long((int64_t)time(NULL) * 1000LL);
            art_obj_get_field(this_obj, "__millis", &mv);
            struct tm t;
            int32_t ms = 0;
            cal_millis_to_tm(mv.v.j, &t, &ms);
            int year = t.tm_year + 1900, mon = t.tm_mon, day = t.tm_mday;
            int hour = t.tm_hour, min = t.tm_min, sec = t.tm_sec;
            if (arg_count == 2) {
                int f = args[0].v.i, v = args[1].v.i;
                if (f == 1) year = v;
                else if (f == 2) mon = v;
                else if (f == 5) day = v;
                else if (f == 10) hour = (hour >= 12 ? 12 : 0) + (v % 12);
                else if (f == 11) hour = v;
                else if (f == 12) min = v;
                else if (f == 13) sec = v;
                else if (f == 14) ms = v;
            } else if (arg_count >= 3) {
                year = args[0].v.i;
                mon = args[1].v.i;
                day = args[2].v.i;
                if (arg_count >= 5) { hour = args[3].v.i; min = args[4].v.i; }
                if (arg_count >= 6) { sec = args[5].v.i; }
            }
            int64_t nms = cal_fields_to_millis(year, mon, day, hour, min, sec, ms);
            art_obj_set_field(this_obj, "__millis", art_val_long(nms));
            return 1;
        }
        if (strcmp(method_name, "add") == 0 && this_obj && arg_count >= 2) {
            art_value_t mv = art_val_long((int64_t)time(NULL) * 1000LL);
            art_obj_get_field(this_obj, "__millis", &mv);
            int64_t cur = mv.v.j;
            int f = args[0].v.i, amt = args[1].v.i;
            if (f == 1 || f == 2) {
                struct tm t;
                int32_t ms = 0;
                cal_millis_to_tm(cur, &t, &ms);
                int year = t.tm_year + 1900 + (f == 1 ? amt : 0);
                int mon = t.tm_mon + (f == 2 ? amt : 0);
                cur = cal_fields_to_millis(year, mon, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, ms);
            } else if (f == 5 || f == 6 || f == 7) {
                cur += (int64_t)amt * 86400000LL;
            } else if (f == 10 || f == 11) {
                cur += (int64_t)amt * 3600000LL;
            } else if (f == 12) {
                cur += (int64_t)amt * 60000LL;
            } else if (f == 13) {
                cur += (int64_t)amt * 1000LL;
            } else if (f == 14) {
                cur += (int64_t)amt;
            }
            art_obj_set_field(this_obj, "__millis", art_val_long(cur));
            return 1;
        }
        if (strcmp(method_name, "clear") == 0 && this_obj) {
            art_obj_set_field(this_obj, "__millis", art_val_long(0));
            return 1;
        }
        if (strcmp(method_name, "getTimeZone") == 0 && this_obj) {
            art_value_t tzv = art_val_obj(NULL);
            if (art_obj_get_field(this_obj, "__tz", &tzv) != 0 || !tzv.v.l) {
                art_object_t *tz = art_vm_new_object(vm, "Ljava/util/TimeZone;");
                if (tz) art_obj_set_field(tz, "__id", art_val_obj(art_vm_new_string(vm, "UTC")));
                tzv = art_val_obj(tz);
            }
            if (out_ret) *out_ret = tzv;
            return 1;
        }
        if (strcmp(method_name, "setTimeZone") == 0 && this_obj && arg_count >= 1) {
            art_obj_set_field(this_obj, "__tz", args[0]);
            return 1;
        }
        if (strcmp(method_name, "clone") == 0 && this_obj) {
            art_object_t *cp = art_vm_new_object(vm, this_obj->class_desc);
            if (cp) {
                art_value_t mv = art_val_long(0), tzv = art_val_obj(NULL);
                if (art_obj_get_field(this_obj, "__millis", &mv) == 0) art_obj_set_field(cp, "__millis", mv);
                if (art_obj_get_field(this_obj, "__tz", &tzv) == 0) art_obj_set_field(cp, "__tz", tzv);
            }
            if (out_ret) *out_ret = art_val_obj(cp);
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

    /* 16. java.lang.Object & Throwable defaults (yield when a non-peer AOSP boot class overrides) */
    const char *tail_cls = (this_obj && this_obj->class_desc[0]) ? this_obj->class_desc : class_desc;
    int tail_boot_ov = art_vm_has_non_peer_boot_override(vm, tail_cls, method_name, method_sig);
    if (!tail_boot_ov && strcmp(method_name, "toString") == 0 && this_obj) {
        art_value_t tv = art_val_obj(this_obj);
        const char *sv = val_to_cstr(vm, &tv, tmp, sizeof(tmp));
        if (out_ret) *out_ret = art_val_obj(art_vm_new_string(vm, sv ? sv : ""));
        return 1;
    }
    if (!tail_boot_ov && strcmp(method_name, "getMessage") == 0 && this_obj) {
        art_value_t mv = art_val_obj(NULL);
        art_obj_get_field(this_obj, "detailMessage", &mv);
        if (out_ret) *out_ret = mv;
        return 1;
    }
    if (!tail_boot_ov && strcmp(method_name, "getCause") == 0 && this_obj) {
        art_value_t cv = art_val_obj(NULL);
        art_obj_get_field(this_obj, "__cause", &cv);
        if (out_ret) *out_ret = cv;
        return 1;
    }
    if (!tail_boot_ov && strcmp(method_name, "initCause") == 0 && this_obj && arg_count >= 1) {
        art_obj_set_field(this_obj, "__cause", args[0]);
        if (out_ret) *out_ret = art_val_obj(this_obj);
        return 1;
    }
    if (!tail_boot_ov && (strcmp(method_name, "printStackTrace") == 0 || strcmp(method_name, "fillInStackTrace") == 0)) {
        if (out_ret) *out_ret = art_val_obj(this_obj);
        return 1;
    }
    if (!tail_boot_ov && strcmp(method_name, "getStackTrace") == 0 && this_obj) {
        if (out_ret) *out_ret = art_val_obj(art_vm_new_array(vm, "Ljava/lang/StackTraceElement;", 0));
        return 1;
    }
    if (!tail_boot_ov && strcmp(method_name, "setStackTrace") == 0) {
        return 1;
    }
    if (!tail_boot_ov && strcmp(method_name, "equals") == 0 && this_obj && arg_count >= 1) {
        if (out_ret) *out_ret = art_val_int(this_obj == args[0].v.l ? 1 : 0);
        return 1;
    }
    if (!tail_boot_ov && strcmp(method_name, "hashCode") == 0 && this_obj) {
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
    if (!tail_boot_ov && strcmp(method_name, "clone") == 0 && this_obj) {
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
    if (strcmp(class_desc, "Lcom/facebook/imagepipeline/memory/NativeMemoryChunk;") == 0) {
        if (strcmp(method_name, "nativeAllocate") == 0 && arg_count >= 1) {
            int32_t sz = args[0].v.i;
            void *p = calloc(1, (size_t)(sz > 0 ? sz : 1));
            if (out_ret) *out_ret = art_val_long((int64_t)(uintptr_t)p);
            return 1;
        }
        if (strcmp(method_name, "nativeFree") == 0 && arg_count >= 1) {
            void *p = (void *)(uintptr_t)args[0].v.j;
            if (p) free(p);
            return 1;
        }
        if (strcmp(method_name, "nativeCopyFromByteArray") == 0 && arg_count >= 4) {
            uint8_t *dst = (uint8_t *)(uintptr_t)args[0].v.j;
            art_object_t *arr = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            int32_t off = args[2].v.i, cnt = args[3].v.i;
            if (dst && arr && arr->kind == ART_OBJ_ARRAY && off >= 0 && cnt > 0 &&
                off + cnt <= arr->array_len) {
                for (int32_t i = 0; i < cnt; i++) dst[i] = (uint8_t)(arr->array_data[off + i].v.i & 0xFF);
            }
            return 1;
        }
        if (strcmp(method_name, "nativeCopyToByteArray") == 0 && arg_count >= 4) {
            const uint8_t *src = (const uint8_t *)(uintptr_t)args[0].v.j;
            art_object_t *arr = (args[1].kind == ART_VAL_OBJECT) ? args[1].v.l : NULL;
            int32_t off = args[2].v.i, cnt = args[3].v.i;
            if (src && arr && arr->kind == ART_OBJ_ARRAY && off >= 0 && cnt > 0 &&
                off + cnt <= arr->array_len) {
                for (int32_t i = 0; i < cnt; i++) arr->array_data[off + i] = art_val_int((int8_t)src[i]);
            }
            return 1;
        }
        if (strcmp(method_name, "nativeReadByte") == 0 && arg_count >= 1) {
            const uint8_t *p = (const uint8_t *)(uintptr_t)args[0].v.j;
            if (out_ret) *out_ret = art_val_int(p ? (int8_t)(*p) : 0);
            return 1;
        }
        if (strcmp(method_name, "nativeMemcpy") == 0 && arg_count >= 3) {
            void *dst = (void *)(uintptr_t)args[0].v.j;
            const void *src = (const void *)(uintptr_t)args[1].v.j;
            int32_t cnt = args[2].v.i;
            if (dst && src && cnt > 0) memcpy(dst, src, (size_t)cnt);
            return 1;
        }
    }

    if (strcmp(class_desc, "Landroid/os/Binder;") == 0 ||
        strcmp(class_desc, "Landroid/os/BinderProxy;") == 0 ||
        strcmp(class_desc, "Landroid/os/IBinder;") == 0) {
        if (strcmp(method_name, "<init>") == 0) return 1;
        if (strcmp(method_name, "transact") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "pingBinder") == 0 ||
            strcmp(method_name, "isBinderAlive") == 0 ||
            strcmp(method_name, "unlinkToDeath") == 0) {
            if (out_ret) *out_ret = art_val_int(1);
            return 1;
        }
        if (strcmp(method_name, "linkToDeath") == 0) return 1;
        if (strcmp(method_name, "attachInterface") == 0 && this_obj && arg_count >= 2) {
            art_obj_set_field(this_obj, "__iface", args[0]);
            art_obj_set_field(this_obj, "__desc", args[1]);
            return 1;
        }
        if (strcmp(method_name, "queryLocalInterface") == 0 && this_obj) {
            art_value_t iv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__iface", &iv);
            if (out_ret) *out_ret = iv;
            return 1;
        }
        if (strcmp(method_name, "getInterfaceDescriptor") == 0 && this_obj) {
            art_value_t dv = art_val_obj(NULL);
            art_obj_get_field(this_obj, "__desc", &dv);
            if (out_ret) *out_ret = dv;
            return 1;
        }
        if (strcmp(method_name, "asBinder") == 0) {
            if (out_ret) *out_ret = art_val_obj(this_obj);
            return 1;
        }
    }

    if (strcmp(class_desc, "Llibcore/util/NativeAllocationRegistry;") == 0) {
        if (strcmp(method_name, "createMalloced") == 0 ||
            strcmp(method_name, "createNonmalloced") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, class_desc));
            return 1;
        }
        if (strcmp(method_name, "<init>") == 0 || strcmp(method_name, "applyFreeFunction") == 0) {
            return 1;
        }
        if (strcmp(method_name, "registerNativeAllocation") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/lang/Object;"));
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/math/NativeBN;") == 0) {
        if (strcmp(method_name, "getNativeFinalizer") == 0) {
            if (out_ret) *out_ret = art_val_long(1);
            return 1;
        }
        if (strcmp(method_name, "BN_new") == 0) {
            BIGNUM *bn = BN_new();
            if (out_ret) *out_ret = art_val_long((int64_t)(uintptr_t)bn);
            return 1;
        }
        if (strcmp(method_name, "BN_free") == 0 && arg_count >= 1) {
            BIGNUM *a = (BIGNUM *)(uintptr_t)args[0].v.j;
            if (a) BN_free(a);
            return 1;
        }
        if (strcmp(method_name, "BN_cmp") == 0 && arg_count >= 2) {
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[0].v.j;
            const BIGNUM *b = (const BIGNUM *)(uintptr_t)args[1].v.j;
            if (out_ret) *out_ret = art_val_int((a && b) ? BN_cmp(a, b) : 0);
            return 1;
        }
        if (strcmp(method_name, "BN_copy") == 0 && arg_count >= 2) {
            BIGNUM *to = (BIGNUM *)(uintptr_t)args[0].v.j;
            const BIGNUM *from = (const BIGNUM *)(uintptr_t)args[1].v.j;
            if (to && from) (void)BN_copy(to, from);
            return 1;
        }
        if (strcmp(method_name, "putULongInt") == 0 && arg_count >= 3) {
            BIGNUM *a = (BIGNUM *)(uintptr_t)args[0].v.j;
            uint64_t v = (uint64_t)args[1].v.j;
            int neg = args[2].v.i ? 1 : 0;
            if (a) {
                uint8_t be[8];
                for (int i = 0; i < 8; i++) be[7 - i] = (uint8_t)((v >> (i * 8)) & 0xFFU);
                (void)BN_bin2bn(be, 8, a);
                if (neg && !BN_is_zero(a)) BN_set_negative(a, 1);
            }
            return 1;
        }
        if (strcmp(method_name, "putLongInt") == 0 && arg_count >= 2) {
            BIGNUM *a = (BIGNUM *)(uintptr_t)args[0].v.j;
            int64_t sv = args[1].v.j;
            int neg = (sv < 0);
            uint64_t uv = neg ? (0ULL - (uint64_t)sv) : (uint64_t)sv;
            if (a) {
                uint8_t be[8];
                for (int i = 0; i < 8; i++) be[7 - i] = (uint8_t)((uv >> (i * 8)) & 0xFFU);
                (void)BN_bin2bn(be, 8, a);
                if (neg && !BN_is_zero(a)) BN_set_negative(a, 1);
            }
            return 1;
        }
        if (strcmp(method_name, "BN_dec2bn") == 0 && arg_count >= 2) {
            BIGNUM *a = (BIGNUM *)(uintptr_t)args[0].v.j;
            const char *s = (args[1].kind == ART_VAL_OBJECT && args[1].v.l) ? art_obj_get_string(args[1].v.l) : NULL;
            int rc = (a && s) ? BN_dec2bn(&a, s) : 0;
            if (out_ret) *out_ret = art_val_int(rc);
            return 1;
        }
        if (strcmp(method_name, "BN_hex2bn") == 0 && arg_count >= 2) {
            BIGNUM *a = (BIGNUM *)(uintptr_t)args[0].v.j;
            const char *s = (args[1].kind == ART_VAL_OBJECT && args[1].v.l) ? art_obj_get_string(args[1].v.l) : NULL;
            int rc = (a && s) ? BN_hex2bn(&a, s) : 0;
            if (out_ret) *out_ret = art_val_int(rc);
            return 1;
        }
        if (strcmp(method_name, "BN_bin2bn") == 0 && arg_count >= 4) {
            art_object_t *arr = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            int32_t len = args[1].v.i;
            int neg = args[2].v.i ? 1 : 0;
            BIGNUM *ret = (BIGNUM *)(uintptr_t)args[3].v.j;
            if (ret && arr && arr->kind == ART_OBJ_ARRAY && len >= 0 && len <= arr->array_len) {
                if (len == 0) {
                    BN_zero(ret);
                } else {
                    uint8_t *buf = (uint8_t *)malloc((size_t)len);
                    if (buf) {
                        for (int32_t i = 0; i < len; i++) buf[i] = (uint8_t)(arr->array_data[i].v.i & 0xFF);
                        (void)BN_bin2bn(buf, len, ret);
                        if (neg && !BN_is_zero(ret)) BN_set_negative(ret, 1);
                        free(buf);
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "litEndInts2bn") == 0 && arg_count >= 4) {
            art_object_t *arr = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            int32_t len = args[1].v.i;
            int neg = args[2].v.i ? 1 : 0;
            BIGNUM *ret = (BIGNUM *)(uintptr_t)args[3].v.j;
            if (ret && arr && arr->kind == ART_OBJ_ARRAY && len >= 0 && len <= arr->array_len) {
                if (len == 0) {
                    BN_zero(ret);
                } else {
                    uint8_t *be = (uint8_t *)malloc((size_t)len * 4U);
                    if (be) {
                        for (int32_t i = 0; i < len; i++) {
                            uint32_t w = (uint32_t)arr->array_data[len - 1 - i].v.i;
                            be[i * 4 + 0] = (uint8_t)((w >> 24) & 0xFFU);
                            be[i * 4 + 1] = (uint8_t)((w >> 16) & 0xFFU);
                            be[i * 4 + 2] = (uint8_t)((w >> 8) & 0xFFU);
                            be[i * 4 + 3] = (uint8_t)(w & 0xFFU);
                        }
                        (void)BN_bin2bn(be, len * 4, ret);
                        if (neg && !BN_is_zero(ret)) BN_set_negative(ret, 1);
                        free(be);
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "twosComp2bn") == 0 && arg_count >= 3) {
            art_object_t *arr = (args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            int32_t len = args[1].v.i;
            BIGNUM *ret = (BIGNUM *)(uintptr_t)args[2].v.j;
            if (ret && arr && arr->kind == ART_OBJ_ARRAY && len >= 0 && len <= arr->array_len) {
                if (len == 0) {
                    BN_zero(ret);
                } else {
                    uint8_t *buf = (uint8_t *)malloc((size_t)len);
                    if (buf) {
                        for (int32_t i = 0; i < len; i++) buf[i] = (uint8_t)(arr->array_data[i].v.i & 0xFF);
                        int neg = (buf[0] & 0x80U) != 0;
                        if (neg) {
                            for (int32_t i = 0; i < len; i++) buf[i] = (uint8_t)(~buf[i]);
                            uint16_t carry = 1;
                            for (int32_t i = len - 1; i >= 0 && carry; i--) {
                                uint16_t s = (uint16_t)buf[i] + carry;
                                buf[i] = (uint8_t)(s & 0xFFU);
                                carry = (uint16_t)(s >> 8);
                            }
                            if (carry) {
                                /* All-0x80..00 -> -(2^(8*len-1)) */
                                uint8_t *ext = (uint8_t *)calloc((size_t)len + 1U, 1);
                                if (ext) {
                                    ext[0] = 1;
                                    (void)BN_bin2bn(ext, len + 1, ret);
                                    free(ext);
                                }
                            } else {
                                (void)BN_bin2bn(buf, len, ret);
                            }
                            if (!BN_is_zero(ret)) BN_set_negative(ret, 1);
                        } else {
                            (void)BN_bin2bn(buf, len, ret);
                        }
                        free(buf);
                    }
                }
            }
            return 1;
        }
        if (strcmp(method_name, "longInt") == 0 && arg_count >= 1) {
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[0].v.j;
            int64_t rv = 0;
            if (a && !BN_is_zero(a)) {
                int n = BN_num_bytes(a);
                uint8_t *buf = (n > 0) ? (uint8_t *)malloc((size_t)n) : NULL;
                if (buf) {
                    BN_bn2bin(a, buf);
                    int start = (n > 8) ? (n - 8) : 0;
                    uint64_t u = 0;
                    for (int i = start; i < n; i++) u = (u << 8) | buf[i];
                    rv = BN_is_negative(a) ? (int64_t)(0ULL - u) : (int64_t)u;
                    free(buf);
                }
            }
            if (out_ret) *out_ret = art_val_long(rv);
            return 1;
        }
        if ((strcmp(method_name, "BN_bn2dec") == 0 || strcmp(method_name, "BN_bn2hex") == 0) && arg_count >= 1) {
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[0].v.j;
            char *s = a ? (strcmp(method_name, "BN_bn2dec") == 0 ? BN_bn2dec(a) : BN_bn2hex(a)) : NULL;
            if (out_ret) *out_ret = art_val_obj(s ? art_vm_new_string(vm, s) : art_vm_new_string(vm, "0"));
            if (s) OPENSSL_free(s);
            return 1;
        }
        if (strcmp(method_name, "BN_bn2bin") == 0 && arg_count >= 1) {
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[0].v.j;
            int n = a ? BN_num_bytes(a) : 0;
            art_object_t *arr = art_vm_new_array(vm, "[B", n);
            if (arr && n > 0) {
                uint8_t *buf = (uint8_t *)malloc((size_t)n);
                if (buf) {
                    BN_bn2bin(a, buf);
                    for (int i = 0; i < n; i++) arr->array_data[i] = art_val_int((int8_t)buf[i]);
                    free(buf);
                }
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "bn2litEndInts") == 0 && arg_count >= 1) {
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[0].v.j;
            int n = (a && !BN_is_zero(a)) ? BN_num_bytes(a) : 0;
            int words = (n + 3) / 4;
            art_object_t *arr = art_vm_new_array(vm, "[I", words);
            if (arr && words > 0) {
                int pad = words * 4 - n;
                uint8_t *be = (uint8_t *)calloc((size_t)words * 4U, 1);
                if (be) {
                    BN_bn2bin(a, be + pad);
                    for (int i = 0; i < words; i++) {
                        int base = (words - 1 - i) * 4;
                        uint32_t w = ((uint32_t)be[base] << 24) | ((uint32_t)be[base + 1] << 16) |
                                     ((uint32_t)be[base + 2] << 8) | (uint32_t)be[base + 3];
                        arr->array_data[i] = art_val_int((int32_t)w);
                    }
                    free(be);
                }
            }
            if (out_ret) *out_ret = art_val_obj(arr);
            return 1;
        }
        if (strcmp(method_name, "sign") == 0 && arg_count >= 1) {
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[0].v.j;
            int s = (!a || BN_is_zero(a)) ? 0 : (BN_is_negative(a) ? -1 : 1);
            if (out_ret) *out_ret = art_val_int(s);
            return 1;
        }
        if (strcmp(method_name, "BN_set_negative") == 0 && arg_count >= 2) {
            BIGNUM *a = (BIGNUM *)(uintptr_t)args[0].v.j;
            if (a) BN_set_negative(a, args[1].v.i ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "bitLength") == 0 && arg_count >= 1) {
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[0].v.j;
            if (out_ret) *out_ret = art_val_int(a ? BN_num_bits(a) : 0);
            return 1;
        }
        if (strcmp(method_name, "BN_is_bit_set") == 0 && arg_count >= 2) {
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[0].v.j;
            if (out_ret) *out_ret = art_val_int((a && args[1].v.i >= 0 && BN_is_bit_set(a, args[1].v.i)) ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "BN_shift") == 0 && arg_count >= 3) {
            BIGNUM *r = (BIGNUM *)(uintptr_t)args[0].v.j;
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[1].v.j;
            int32_t n = args[2].v.i;
            if (r && a) {
                if (n >= 0) (void)BN_lshift(r, a, n);
                else (void)BN_rshift(r, a, -n);
            }
            return 1;
        }
        if (strcmp(method_name, "BN_add_word") == 0 && arg_count >= 2) {
            BIGNUM *a = (BIGNUM *)(uintptr_t)args[0].v.j;
            if (a) (void)BN_add_word(a, (BN_ULONG)(uint32_t)args[1].v.i);
            return 1;
        }
        if (strcmp(method_name, "BN_mul_word") == 0 && arg_count >= 2) {
            BIGNUM *a = (BIGNUM *)(uintptr_t)args[0].v.j;
            if (a) (void)BN_mul_word(a, (BN_ULONG)(uint32_t)args[1].v.i);
            return 1;
        }
        if (strcmp(method_name, "BN_mod_word") == 0 && arg_count >= 2) {
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[0].v.j;
            BN_ULONG w = (BN_ULONG)(uint32_t)args[1].v.i;
            BN_ULONG r = (a && w != 0) ? BN_mod_word(a, w) : 0;
            if (out_ret) *out_ret = art_val_int((int32_t)r);
            return 1;
        }
        if (strcmp(method_name, "BN_add") == 0 && arg_count >= 3) {
            BIGNUM *r = (BIGNUM *)(uintptr_t)args[0].v.j;
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[1].v.j;
            const BIGNUM *b = (const BIGNUM *)(uintptr_t)args[2].v.j;
            if (r && a && b) (void)BN_add(r, a, b);
            return 1;
        }
        if (strcmp(method_name, "BN_sub") == 0 && arg_count >= 3) {
            BIGNUM *r = (BIGNUM *)(uintptr_t)args[0].v.j;
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[1].v.j;
            const BIGNUM *b = (const BIGNUM *)(uintptr_t)args[2].v.j;
            if (r && a && b) (void)BN_sub(r, a, b);
            return 1;
        }
        if ((strcmp(method_name, "BN_gcd") == 0 || strcmp(method_name, "BN_mul") == 0 ||
             strcmp(method_name, "BN_exp") == 0 || strcmp(method_name, "BN_nnmod") == 0 ||
             strcmp(method_name, "BN_mod_inverse") == 0) && arg_count >= 3) {
            BIGNUM *r = (BIGNUM *)(uintptr_t)args[0].v.j;
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[1].v.j;
            const BIGNUM *b = (const BIGNUM *)(uintptr_t)args[2].v.j;
            BN_CTX *ctx = BN_CTX_new();
            if (ctx && r && a && b) {
                if (strcmp(method_name, "BN_gcd") == 0) (void)BN_gcd(r, a, b, ctx);
                else if (strcmp(method_name, "BN_mul") == 0) (void)BN_mul(r, a, b, ctx);
                else if (strcmp(method_name, "BN_exp") == 0) (void)BN_exp(r, a, b, ctx);
                else if (strcmp(method_name, "BN_nnmod") == 0) (void)BN_nnmod(r, a, b, ctx);
                else (void)BN_mod_inverse(r, a, b, ctx);
            }
            if (ctx) BN_CTX_free(ctx);
            return 1;
        }
        if (strcmp(method_name, "BN_div") == 0 && arg_count >= 4) {
            BIGNUM *dv = (BIGNUM *)(uintptr_t)args[0].v.j;
            BIGNUM *rem = (BIGNUM *)(uintptr_t)args[1].v.j;
            const BIGNUM *m = (const BIGNUM *)(uintptr_t)args[2].v.j;
            const BIGNUM *d = (const BIGNUM *)(uintptr_t)args[3].v.j;
            BN_CTX *ctx = BN_CTX_new();
            if (ctx && m && d) (void)BN_div(dv, rem, m, d, ctx);
            if (ctx) BN_CTX_free(ctx);
            return 1;
        }
        if (strcmp(method_name, "BN_mod_exp") == 0 && arg_count >= 4) {
            BIGNUM *r = (BIGNUM *)(uintptr_t)args[0].v.j;
            const BIGNUM *p = (const BIGNUM *)(uintptr_t)args[1].v.j;
            const BIGNUM *a = (const BIGNUM *)(uintptr_t)args[2].v.j;
            const BIGNUM *m = (const BIGNUM *)(uintptr_t)args[3].v.j;
            BN_CTX *ctx = BN_CTX_new();
            if (ctx && r && p && a && m) (void)BN_mod_exp(r, p, a, m, ctx);
            if (ctx) BN_CTX_free(ctx);
            return 1;
        }
        if (strcmp(method_name, "BN_generate_prime_ex") == 0 && arg_count >= 5) {
            BIGNUM *ret = (BIGNUM *)(uintptr_t)args[0].v.j;
            int bits = args[1].v.i;
            int safe = args[2].v.i ? 1 : 0;
            const BIGNUM *add = (const BIGNUM *)(uintptr_t)args[3].v.j;
            const BIGNUM *rem = (const BIGNUM *)(uintptr_t)args[4].v.j;
            if (ret && bits > 1) (void)BN_generate_prime_ex(ret, bits, safe, add, rem, NULL);
            return 1;
        }
        if (strcmp(method_name, "BN_primality_test") == 0 && arg_count >= 3) {
            const BIGNUM *p = (const BIGNUM *)(uintptr_t)args[0].v.j;
            int checks = args[1].v.i;
            int do_trial = args[2].v.i ? 1 : 0;
            BN_CTX *ctx = BN_CTX_new();
            int prime = 0;
            if (ctx && p) {
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
                (void)checks;
                (void)do_trial;
                prime = (BN_check_prime(p, ctx, NULL) == 1) ? 1 : 0;
#else
                prime = (BN_is_prime_fasttest_ex(p, checks, ctx, do_trial, NULL) == 1) ? 1 : 0;
#endif
            }
            if (ctx) BN_CTX_free(ctx);
            if (out_ret) *out_ret = art_val_int(prime);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/Objects;") == 0) {
        if (strcmp(method_name, "requireNonNull") == 0) {
            if (arg_count < 1 || args[0].kind != ART_VAL_OBJECT || args[0].v.l == NULL) {
                const char *msg = NULL;
                if (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l) {
                    msg = art_obj_get_string(args[1].v.l);
                }
                art_vm_throw(vm, "Ljava/lang/NullPointerException;", msg ? msg : "requireNonNull");
                return 1;
            }
            if (out_ret) *out_ret = args[0];
            return 1;
        }
        if (strcmp(method_name, "equals") == 0 && arg_count >= 2) {
            int eq = (args[0].v.l == args[1].v.l);
            if (!eq && args[0].v.l && args[1].v.l) {
                art_value_t er = art_val_int(0);
                if (art_vm_call_method(vm, args[0].v.l, "equals", "(Ljava/lang/Object;)Z",
                                       &args[1], 1, &er) == 0) {
                    eq = er.v.i ? 1 : 0;
                }
            }
            if (out_ret) *out_ret = art_val_int(eq);
            return 1;
        }
        if (strcmp(method_name, "isNull") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(args[0].v.l == NULL ? 1 : 0);
            return 1;
        }
        if (strcmp(method_name, "nonNull") == 0 && arg_count >= 1) {
            if (out_ret) *out_ret = art_val_int(args[0].v.l != NULL ? 1 : 0);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/StringTokenizer;") == 0) {
        if (strcmp(method_name, "<init>") == 0 && this_obj) {
            art_object_t *so = (arg_count >= 1 && args[0].kind == ART_VAL_OBJECT) ? args[0].v.l : NULL;
            art_object_t *dlo = (arg_count >= 2 && args[1].kind == ART_VAL_OBJECT && args[1].v.l)
                                ? args[1].v.l : art_vm_new_string(vm, " \t\n\r\f");
            int ret_del = (arg_count >= 3 && args[2].v.i != 0) ? 1 : 0;
            art_obj_set_field(this_obj, "__str", art_val_obj(so));
            art_obj_set_field(this_obj, "__delim", art_val_obj(dlo));
            art_obj_set_field(this_obj, "__retDelims", art_val_int(ret_del));
            art_obj_set_field(this_obj, "__pos", art_val_int(0));
            return 1;
        }
        if (this_obj && (strcmp(method_name, "hasMoreTokens") == 0 ||
                         strcmp(method_name, "hasMoreElements") == 0 ||
                         strcmp(method_name, "nextToken") == 0 ||
                         strcmp(method_name, "nextElement") == 0 ||
                         strcmp(method_name, "countTokens") == 0)) {
            art_value_t sv = art_val_obj(NULL), dv = art_val_obj(NULL), rdv = art_val_int(0), pv = art_val_int(0);
            art_obj_get_field(this_obj, "__str", &sv);
            art_obj_get_field(this_obj, "__delim", &dv);
            art_obj_get_field(this_obj, "__retDelims", &rdv);
            art_obj_get_field(this_obj, "__pos", &pv);
            const char *s = sv.v.l ? art_obj_get_string(sv.v.l) : "";
            const char *delim = (strcmp(method_name, "nextToken") == 0 && arg_count >= 1 && args[0].v.l)
                                ? art_obj_get_string(args[0].v.l)
                                : (dv.v.l ? art_obj_get_string(dv.v.l) : " \t\n\r\f");
            if (!s) s = "";
            if (!delim) delim = "";
            int slen = (int)strlen(s);
            int pos = pv.v.i;
            if (pos < 0) pos = 0;
            if (pos > slen) pos = slen;
            if (strcmp(method_name, "hasMoreTokens") == 0 || strcmp(method_name, "hasMoreElements") == 0) {
                int p2 = pos;
                if (!rdv.v.i) {
                    while (p2 < slen && strchr(delim, s[p2]) != NULL) p2++;
                }
                if (out_ret) *out_ret = art_val_int(p2 < slen ? 1 : 0);
                return 1;
            }
            if (strcmp(method_name, "countTokens") == 0) {
                int p2 = pos, cnt = 0;
                while (p2 < slen) {
                    if (!rdv.v.i) {
                        while (p2 < slen && strchr(delim, s[p2]) != NULL) p2++;
                        if (p2 >= slen) break;
                        cnt++;
                        while (p2 < slen && strchr(delim, s[p2]) == NULL) p2++;
                    } else {
                        cnt++;
                        if (strchr(delim, s[p2]) != NULL) p2++;
                        else while (p2 < slen && strchr(delim, s[p2]) == NULL) p2++;
                    }
                }
                if (out_ret) *out_ret = art_val_int(cnt);
                return 1;
            }
            if (!rdv.v.i) {
                while (pos < slen && strchr(delim, s[pos]) != NULL) pos++;
            }
            if (pos >= slen) {
                art_vm_throw(vm, "Ljava/util/NoSuchElementException;", "StringTokenizer");
                return 1;
            }
            int start = pos;
            if (rdv.v.i && strchr(delim, s[pos]) != NULL) {
                pos++;
            } else {
                while (pos < slen && strchr(delim, s[pos]) == NULL) pos++;
            }
            art_obj_set_field(this_obj, "__pos", art_val_int(pos));
            if (out_ret) {
                size_t tlen = (size_t)(pos - start);
                char *tbuf = (char *)malloc(tlen + 1);
                if (tbuf) {
                    memcpy(tbuf, s + start, tlen);
                    tbuf[tlen] = '\0';
                    *out_ret = art_val_obj(art_vm_new_string(vm, tbuf));
                    free(tbuf);
                } else {
                    *out_ret = art_val_obj(art_vm_new_string(vm, ""));
                }
            }
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/lang/ClassLoader;") == 0 ||
        (this_obj && art_obj_is_instance_of(vm, this_obj, "Ljava/lang/ClassLoader;"))) {
        if (strcmp(method_name, "getResources") == 0 || strcmp(method_name, "getSystemResources") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/Collections$EmptyEnumeration;"));
            return 1;
        }
        if (strcmp(method_name, "getResource") == 0 || strcmp(method_name, "getResourceAsStream") == 0) {
            if (out_ret) *out_ret = art_val_obj(NULL);
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/Collections$EmptyEnumeration;") == 0 ||
        strcmp(class_desc, "Ljava/util/Enumeration;") == 0) {
        if (strcmp(method_name, "hasMoreElements") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "nextElement") == 0) {
            art_vm_throw(vm, "Ljava/util/NoSuchElementException;", "empty");
            return 1;
        }
    }

    if (strcmp(class_desc, "Ljava/util/Collections$EmptyIterator;") == 0) {
        if (strcmp(method_name, "hasNext") == 0) {
            if (out_ret) *out_ret = art_val_int(0);
            return 1;
        }
        if (strcmp(method_name, "next") == 0) {
            art_vm_throw(vm, "Ljava/util/NoSuchElementException;", "empty");
            return 1;
        }
        if (strcmp(method_name, "remove") == 0) return 1;
    }

    if (strcmp(class_desc, "Ljava/util/ServiceLoader;") == 0) {
        if (strcmp(method_name, "load") == 0 || strcmp(method_name, "loadInstalled") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/ServiceLoader;"));
            return 1;
        }
        if (strcmp(method_name, "iterator") == 0) {
            if (out_ret) *out_ret = art_val_obj(art_vm_new_object(vm, "Ljava/util/Collections$EmptyIterator;"));
            return 1;
        }
        if (strcmp(method_name, "reload") == 0) return 1;
    }

    if (strcmp(method_name, "notify") == 0 || strcmp(method_name, "notifyAll") == 0) {
        art_vm_notify_cond(vm);
        return 1;
    }
    if (strcmp(method_name, "wait") == 0) {
        int64_t ms = 250;
        if (arg_count >= 1) {
            int64_t req = args[0].v.j;
            if (req > 0) {
                ms = (req > 500) ? 500 : req;
            } else if (arg_count >= 2 && args[1].v.i > 0) {
                ms = 1;
            }
        }
        pthread_t self = pthread_self();
        int saved_mon = 0;
        if (this_obj && this_obj->mon_count > 0 && pthread_equal(this_obj->mon_owner, self)) {
            saved_mon = this_obj->mon_count;
            this_obj->mon_count = 0;
            art_vm_notify_cond(vm);
        }
        art_vm_wait_cond(vm, ms);
        if (saved_mon > 0 && this_obj) {
            while (this_obj->mon_count > 0 && !pthread_equal(this_obj->mon_owner, self) && !vm->shutting_down) {
                art_vm_wait_cond(vm, 10);
            }
            this_obj->mon_owner = self;
            this_obj->mon_count = saved_mon;
        }
        return 1;
    }

    return 0;
}

/* Superpack has already registered these DEX files in the VM. Expose
 * matching archives to Java without registering their classes a second time. */
static int archive_already_loaded(art_vm_t *vm, const char *path) {
    apk_archive_t *zip = path ? apk_open(path, NULL, 0) : NULL;
    if (!zip) return 0;
    int count = apk_count_dex_files(zip);
    int ok = count > 0 && (size_t)count <= vm->dex_count;
    for (int i = 0; ok && i < count; ++i) {
        uint8_t *bytes = NULL;
        size_t size = 0;
        ok = 0;
        if (apk_read_dex_index(zip, i, &bytes, &size) == 0) {
            for (size_t k = 0; k < vm->dex_count; ++k) {
                dex_file_t *d = vm->dex_files[k];
                if (d->raw_size == size && memcmp(d->raw, bytes, size) == 0) {
                    ok = 1;
                    break;
                }
            }
        }
        free(bytes);
    }
    apk_close(zip);
    return ok;
}

int art_libcore_invoke(art_vm_t *vm,
                       const char *class_desc,
                       const char *method_name,
                       const char *method_sig,
                       art_object_t *this_obj,
                       const art_value_t *args,
                       int arg_count,
                       art_value_t *out_ret) {
    if (strcmp(class_desc, "Ljava/lang/ClassLoader;") == 0 &&
        strcmp(method_name, "getSystemClassLoader") == 0) {
        if (out_ret) *out_ret = art_val_obj(vm->system_loader);
        return 1;
    }
    if (this_obj && strcmp(method_name, "getParent") == 0 &&
        art_obj_is_instance_of(vm, this_obj, "Ljava/lang/ClassLoader;")) {
        art_value_t parent = art_val_obj(NULL);
        art_obj_get_field(this_obj, "parent", &parent);
        if (out_ret) *out_ret = parent;
        return 1;
    }
    if (strcmp(class_desc, "Ldalvik/system/DexPathList;") == 0 &&
        strcmp(method_name, "makeDexElements") == 0 && arg_count >= 1 &&
        args[0].kind == ART_VAL_OBJECT && args[0].v.l) {
        art_object_t *files = args[0].v.l;
        const char *type = "Ldalvik/system/DexPathList$Element;";
        art_object_t *elements = art_vm_new_array(vm, type, (int32_t)files->map_count);
        int used = 0;
        for (size_t i = 0; elements && i < files->map_count; i++) {
            art_value_t file = files->map_vals[i], path = art_val_obj(NULL);
            if (file.kind != ART_VAL_OBJECT || !file.v.l ||
                art_obj_get_field(file.v.l, "path", &path) != 0 || path.kind != ART_VAL_OBJECT ||
                !archive_already_loaded(vm, art_obj_get_string(path.v.l))) continue;
            art_object_t *element = art_vm_new_object(vm, type);
            art_obj_set_field(element, "path", file);
            elements->array_data[used++] = art_val_obj(element);
        }
        if (elements) elements->array_len = used;
        if (out_ret) *out_ret = art_val_obj(elements);
        return 1;
    }
    if (libcore_invoke_lang(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    if (libcore_invoke_collections(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    if (libcore_invoke_bundle_views(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    if (libcore_invoke_context_res(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    if (libcore_invoke_uri(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    if (libcore_invoke_android_os(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    if (libcore_invoke_json(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    if (libcore_invoke_unsafe(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    if (libcore_invoke_runtime_reflect(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    if (libcore_invoke_tail(vm, class_desc, method_name, method_sig, this_obj, args, arg_count, out_ret)) return 1;
    return 0;
}
