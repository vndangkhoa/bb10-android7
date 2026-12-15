#include "apk_reader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Android ResourceTypes.h chunk types */
#define RES_STRING_POOL_TYPE         0x0001
#define RES_TABLE_TYPE               0x0002
#define RES_XML_TYPE                 0x0003
#define RES_XML_START_NAMESPACE_TYPE 0x0100
#define RES_XML_END_NAMESPACE_TYPE   0x0101
#define RES_XML_START_ELEMENT_TYPE   0x0102
#define RES_XML_END_ELEMENT_TYPE     0x0103
#define RES_XML_RESOURCE_MAP_TYPE    0x0180
#define RES_TABLE_PACKAGE_TYPE       0x0200
#define RES_TABLE_TYPE_TYPE          0x0201
#define RES_TABLE_TYPE_SPEC_TYPE     0x0202

/* Res_value data types */
#define RES_TYPE_REFERENCE      0x01
#define RES_TYPE_STRING         0x03
#define RES_TYPE_FLOAT          0x04
#define RES_TYPE_DIMENSION      0x05
#define RES_TYPE_FRACTION       0x06
#define RES_TYPE_INT_DEC        0x10
#define RES_TYPE_INT_HEX        0x11
#define RES_TYPE_INT_BOOLEAN    0x12
#define RES_TYPE_INT_COLOR_ARGB8 0x1c
#define RES_TYPE_INT_COLOR_RGB8  0x1d
#define RES_TYPE_INT_COLOR_ARGB4 0x1e
#define RES_TYPE_INT_COLOR_RGB4  0x1f

/* Standard Android framework attribute resource IDs */
#define ATTR_ID_LABEL            0x01010001U
#define ATTR_ID_ICON             0x01010002U
#define ATTR_ID_NAME             0x01010003U
#define ATTR_ID_ENABLED          0x0101000eU
#define ATTR_ID_MIN_SDK_VERSION  0x0101020cU
#define ATTR_ID_VERSION_CODE     0x0101021bU
#define ATTR_ID_VERSION_NAME     0x0101021cU
#define ATTR_ID_TARGET_SDK_VER   0x01010270U
#define ATTR_ID_TARGET_ACTIVITY  0x01010402U

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int32_t rds32(const uint8_t *p) {
    return (int32_t)rd32(p);
}

/* --- Reusable Android ResStringPool parser --- */

typedef struct {
    char **strings;
    uint32_t count;
} res_string_pool_t;

static void res_pool_free(res_string_pool_t *pool) {
    if (!pool) return;
    if (pool->strings) {
        for (uint32_t i = 0; i < pool->count; i++) {
            free(pool->strings[i]);
        }
        free(pool->strings);
    }
    pool->strings = NULL;
    pool->count = 0;
}

static const char *res_pool_get(const res_string_pool_t *pool, int32_t idx) {
    if (!pool || idx < 0 || (uint32_t)idx >= pool->count) return NULL;
    return pool->strings[idx];
}

static char *decode_utf16le_to_utf8(const uint8_t *p, size_t avail, size_t char_count) {
    if (char_count * 2 > avail) {
        char_count = avail / 2;
    }
    char *out = (char *)malloc(char_count * 3 + 1);
    if (!out) return NULL;
    size_t o = 0;
    for (size_t i = 0; i < char_count; i++) {
        uint16_t c = rd16(p + i * 2);
        if (c < 0x80) {
            out[o++] = (char)c;
        } else if (c < 0x800) {
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = '\0';
    return out;
}

static int res_pool_parse(const uint8_t *chunk, size_t chunk_size, res_string_pool_t *out) {
    memset(out, 0, sizeof(*out));
    if (chunk_size < 28) return -1;
    uint16_t type = rd16(chunk);
    uint16_t hdr_sz = rd16(chunk + 2);
    uint32_t total_sz = rd32(chunk + 4);
    if (type != RES_STRING_POOL_TYPE || hdr_sz < 28 || total_sz > chunk_size) {
        return -1;
    }

    uint32_t str_count = rd32(chunk + 8);
    uint32_t flags = rd32(chunk + 16);
    uint32_t strings_start = rd32(chunk + 20);
    int is_utf8 = (flags & 0x0100U) != 0;

    if (str_count == 0) {
        return 0;
    }
    if ((size_t)hdr_sz + (size_t)str_count * 4 > total_sz || strings_start > total_sz) {
        return -1;
    }

    out->strings = (char **)calloc(str_count, sizeof(char *));
    if (!out->strings) return -1;
    out->count = str_count;

    for (uint32_t i = 0; i < str_count; i++) {
        uint32_t off = rd32(chunk + hdr_sz + i * 4);
        size_t pos = (size_t)strings_start + (size_t)off;
        if (pos >= total_sz) {
            out->strings[i] = (char *)calloc(1, 1);
            continue;
        }
        const uint8_t *p = chunk + pos;
        size_t rem = total_sz - pos;

        if (is_utf8) {
            /* Skip UTF-16 length (1-2 bytes) */
            if (rem < 2) {
                out->strings[i] = (char *)calloc(1, 1);
                continue;
            }
            if (p[0] & 0x80) {
                if (rem < 3) { out->strings[i] = (char *)calloc(1, 1); continue; }
                p += 2;
                rem -= 2;
            } else {
                p += 1;
                rem -= 1;
            }
            /* Read UTF-8 byte length (1-2 bytes) */
            size_t blen = 0;
            if (p[0] & 0x80) {
                if (rem < 2) { out->strings[i] = (char *)calloc(1, 1); continue; }
                blen = ((size_t)(p[0] & 0x7F) << 8) | p[1];
                p += 2;
                rem -= 2;
            } else {
                blen = p[0];
                p += 1;
                rem -= 1;
            }
            if (blen > rem) blen = rem;
            char *s = (char *)malloc(blen + 1);
            if (s) {
                memcpy(s, p, blen);
                s[blen] = '\0';
            }
            out->strings[i] = s;
        } else {
            /* UTF-16LE */
            if (rem < 2) {
                out->strings[i] = (char *)calloc(1, 1);
                continue;
            }
            size_t ulen = rd16(p);
            p += 2;
            rem -= 2;
            if (ulen & 0x8000U) {
                if (rem < 2) { out->strings[i] = (char *)calloc(1, 1); continue; }
                ulen = ((ulen & 0x7FFFU) << 16) | rd16(p);
                p += 2;
                rem -= 2;
            }
            out->strings[i] = decode_utf16le_to_utf8(p, rem, ulen);
        }
    }
    return 0;
}

/* --- resources.arsc Parser --- */

typedef struct {
    uint32_t res_id;
    uint32_t ref_id;
    uint8_t val_type;
    uint32_t val_data;
    uint8_t is_default_cfg; /* 2=pure default config, 1=default locale, 0=localized/qualified */
    char type_name[32];
    char entry_name[64];
    char *value;
} res_kv_t;

struct apk_resources {
    res_kv_t *items;
    size_t count;
    size_t capacity;
    size_t *id_hash;    /* open-addressing hash table storing (idx + 1), 0 = empty */
    size_t id_hash_cap; /* power of 2 */
};

static uint32_t hash_u32(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

static int res_rehash(apk_resources_t *res, size_t new_cap) {
    size_t *nh = (size_t *)calloc(new_cap, sizeof(size_t));
    if (!nh) return -1;
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < res->count; i++) {
        size_t slot = hash_u32(res->items[i].res_id) & mask;
        while (nh[slot] != 0) slot = (slot + 1) & mask;
        nh[slot] = i + 1;
    }
    free(res->id_hash);
    res->id_hash = nh;
    res->id_hash_cap = new_cap;
    return 0;
}

static res_kv_t *res_find_by_id(const apk_resources_t *res, uint32_t res_id) {
    if (!res || res_id == 0 || !res->id_hash || res->id_hash_cap == 0) return NULL;
    size_t mask = res->id_hash_cap - 1;
    size_t slot = hash_u32(res_id) & mask;
    while (res->id_hash[slot] != 0) {
        size_t idx = res->id_hash[slot] - 1;
        if (res->items[idx].res_id == res_id) {
            return &res->items[idx];
        }
        slot = (slot + 1) & mask;
    }
    return NULL;
}

static void res_add_item(apk_resources_t *res, uint32_t res_id,
                         const char *type_name, const char *entry_name,
                         const char *value, uint32_t ref_id,
                         uint8_t val_type, uint32_t val_data,
                         uint8_t is_default_cfg) {
    if (!res || (!value && ref_id == 0 && val_type == 0)) return;

    res_kv_t *existing = res_find_by_id(res, res_id);
    if (existing) {
        /* Prefer higher defaultness (pure default > default locale > localized) */
        if (is_default_cfg > existing->is_default_cfg) {
            free(existing->value);
            existing->value = NULL;
            existing->ref_id = ref_id;
            existing->val_type = val_type;
            existing->val_data = val_data;
            existing->is_default_cfg = is_default_cfg;
            if (value) {
                size_t vlen = strlen(value);
                existing->value = (char *)malloc(vlen + 1);
                if (existing->value) memcpy(existing->value, value, vlen + 1);
            }
        }
        return;
    }

    if (res->count >= res->capacity) {
        size_t ncap = res->capacity ? res->capacity * 2 : 256;
        res_kv_t *ni = (res_kv_t *)realloc(res->items, ncap * sizeof(res_kv_t));
        if (!ni) return;
        res->items = ni;
        res->capacity = ncap;
    }
    if (res->id_hash_cap == 0 || (res->count + 1) * 2 >= res->id_hash_cap) {
        size_t hcap = res->id_hash_cap ? res->id_hash_cap * 2 : 512;
        if (res_rehash(res, hcap) != 0) return;
    }

    size_t idx = res->count++;
    res_kv_t *it = &res->items[idx];
    it->res_id = res_id;
    it->ref_id = ref_id;
    it->val_type = val_type;
    it->val_data = val_data;
    it->is_default_cfg = is_default_cfg;
    snprintf(it->type_name, sizeof(it->type_name), "%s", type_name ? type_name : "");
    snprintf(it->entry_name, sizeof(it->entry_name), "%s", entry_name ? entry_name : "");
    it->value = NULL;
    if (value) {
        size_t vlen = strlen(value);
        it->value = (char *)malloc(vlen + 1);
        if (it->value) {
            memcpy(it->value, value, vlen + 1);
        }
    }

    size_t mask = res->id_hash_cap - 1;
    size_t slot = hash_u32(res_id) & mask;
    while (res->id_hash[slot] != 0) slot = (slot + 1) & mask;
    res->id_hash[slot] = idx + 1;
}

apk_resources_t *apk_resources_parse(const uint8_t *data, size_t size) {
    if (!data || size < 12) return NULL;
    uint16_t type = rd16(data);
    uint16_t hdr_sz = rd16(data + 2);
    uint32_t total_sz = rd32(data + 4);
    if (type != RES_TABLE_TYPE || hdr_sz < 12 || total_sz > size) {
        return NULL;
    }

    apk_resources_t *res = (apk_resources_t *)calloc(1, sizeof(apk_resources_t));
    if (!res) return NULL;

    res_string_pool_t global_pool;
    memset(&global_pool, 0, sizeof(global_pool));

    size_t pos = hdr_sz;
    while (pos + 8 <= total_sz) {
        uint16_t ctype = rd16(data + pos);
        uint16_t chdr = rd16(data + pos + 2);
        uint32_t csize = rd32(data + pos + 4);
        if (csize < 8 || pos + csize > total_sz) break;

        if (ctype == RES_STRING_POOL_TYPE && global_pool.count == 0) {
            res_pool_parse(data + pos, csize, &global_pool);
        } else if (ctype == RES_TABLE_PACKAGE_TYPE && chdr >= 284) {
            const uint8_t *pkg = data + pos;
            uint32_t pkg_id = rd32(pkg + 8);
            uint32_t type_strings_off = rd32(pkg + 268);
            uint32_t key_strings_off = rd32(pkg + 276);

            res_string_pool_t type_pool;
            res_string_pool_t key_pool;
            memset(&type_pool, 0, sizeof(type_pool));
            memset(&key_pool, 0, sizeof(key_pool));

            if (type_strings_off > 0 && type_strings_off + 28 <= csize) {
                res_pool_parse(pkg + type_strings_off, csize - type_strings_off, &type_pool);
            }
            if (key_strings_off > 0 && key_strings_off + 28 <= csize) {
                res_pool_parse(pkg + key_strings_off, csize - key_strings_off, &key_pool);
            }

            size_t ppos = chdr;
            while (ppos + 8 <= csize) {
                uint16_t s_type = rd16(pkg + ppos);
                uint16_t s_hdr = rd16(pkg + ppos + 2);
                uint32_t s_size = rd32(pkg + ppos + 4);
                if (s_size < 8 || ppos + s_size > csize) break;

                if (s_type == RES_TABLE_TYPE_TYPE && s_hdr >= 20) {
                    const uint8_t *tc = pkg + ppos;
                    uint8_t type_id = tc[8];
                    uint8_t tflags = tc[9];
                    uint32_t entry_count = rd32(tc + 12);
                    uint32_t entries_start = rd32(tc + 16);
                    const char *tname = (type_id >= 1)
                        ? res_pool_get(&type_pool, (int32_t)(type_id - 1))
                        : "";

                    /* Check ResTable_config at tc + 20 for default config/locale */
                    uint8_t is_default_cfg = 2;
                    if (s_hdr >= 32) {
                        uint32_t cfg_sz = rd32(tc + 20);
                        if (cfg_sz >= 12) {
                            if (tc[28] != 0 || tc[29] != 0 || tc[30] != 0 || tc[31] != 0) {
                                is_default_cfg = 0; /* non-default locale */
                            } else {
                                /* Check orientation / screen / sdk qualifiers */
                                size_t chk_end = 20u + (size_t)cfg_sz;
                                if (chk_end > (size_t)s_hdr) chk_end = (size_t)s_hdr;
                                if (chk_end > 52u) chk_end = 52u;
                                for (size_t k = 24u; k < chk_end; k++) {
                                    if (tc[k] != 0) {
                                        is_default_cfg = 1;
                                        break;
                                    }
                                }
                            }
                        }
                    }

                    int is_sparse = (tflags & 0x01U) != 0;
                    int is_off16  = (tflags & 0x02U) != 0;
                    size_t off_elem_sz = is_off16 ? 2 : 4;

                    if ((size_t)s_hdr + (size_t)entry_count * off_elem_sz <= s_size &&
                        entries_start <= s_size) {
                        for (uint32_t e = 0; e < entry_count; e++) {
                            uint32_t entry_id = e;
                            uint32_t eoff = 0xFFFFFFFFU;
                            if (is_sparse) {
                                entry_id = rd16(tc + s_hdr + e * 4);
                                eoff = (uint32_t)rd16(tc + s_hdr + e * 4 + 2) * 4U;
                            } else if (is_off16) {
                                uint16_t raw16 = rd16(tc + s_hdr + e * 2);
                                if (raw16 != 0xFFFFU) eoff = (uint32_t)raw16 * 4U;
                            } else {
                                eoff = rd32(tc + s_hdr + e * 4);
                            }
                            if (eoff == 0xFFFFFFFFU) continue;
                            size_t ep = (size_t)entries_start + (size_t)eoff;
                            if (ep + 8 > s_size) continue;

                            uint16_t esize = rd16(tc + ep);
                            uint16_t eflags = rd16(tc + ep + 2);
                            uint8_t vtype = 0;
                            uint32_t vdata = 0;
                            const char *ename = NULL;

                            if (eflags & 0x0008U) {
                                /* FLAG_COMPACT (aapt2 compact 8-byte entry) */
                                int32_t key_idx = (int32_t)esize;
                                ename = res_pool_get(&key_pool, key_idx);
                                vtype = (uint8_t)((eflags >> 8) & 0xFFU);
                                vdata = rd32(tc + ep + 4);
                            } else if ((eflags & 0x0001U) == 0 && ep + esize + 8 <= s_size) {
                                int32_t key_idx = rds32(tc + ep + 4);
                                ename = res_pool_get(&key_pool, key_idx);
                                const uint8_t *val = tc + ep + esize;
                                vtype = val[3];
                                vdata = rd32(val + 4);
                            } else {
                                continue;
                            }

                            uint32_t res_id = ((pkg_id & 0xFFU) << 24) |
                                              ((uint32_t)type_id << 16) |
                                              (entry_id & 0xFFFFU);
                            if (vtype == RES_TYPE_STRING) {
                                const char *sv = res_pool_get(&global_pool, (int32_t)vdata);
                                if (sv) {
                                    res_add_item(res, res_id, tname, ename, sv, 0,
                                                 vtype, vdata, is_default_cfg);
                                }
                            } else if (vtype == RES_TYPE_REFERENCE && vdata != 0 && vdata != res_id) {
                                res_add_item(res, res_id, tname, ename, NULL, vdata,
                                             vtype, vdata, is_default_cfg);
                            } else if (vtype == RES_TYPE_FLOAT ||
                                       vtype == RES_TYPE_DIMENSION ||
                                       vtype == RES_TYPE_INT_DEC ||
                                       vtype == RES_TYPE_INT_HEX ||
                                       vtype == RES_TYPE_INT_BOOLEAN ||
                                       (vtype >= RES_TYPE_INT_COLOR_ARGB8 && vtype <= RES_TYPE_INT_COLOR_RGB4)) {
                                res_add_item(res, res_id, tname, ename, NULL, 0,
                                             vtype, vdata, is_default_cfg);
                            }
                        }
                    }
                }
                ppos += s_size;
            }

            res_pool_free(&type_pool);
            res_pool_free(&key_pool);
        }

        pos += csize;
    }

    res_pool_free(&global_pool);
    return res;
}

void apk_resources_free(apk_resources_t *res) {
    if (!res) return;
    for (size_t i = 0; i < res->count; i++) {
        free(res->items[i].value);
    }
    free(res->items);
    free(res->id_hash);
    free(res);
}

const char *apk_resources_get_string(const apk_resources_t *res, uint32_t res_id) {
    if (!res || res_id == 0) return NULL;
    uint32_t cur = res_id;
    for (int hop = 0; hop < 8 && cur != 0; hop++) {
        const res_kv_t *it = res_find_by_id(res, cur);
        if (!it) return NULL;
        if (it->value) return it->value;
        if (it->ref_id == 0 || it->ref_id == cur) return NULL;
        cur = it->ref_id;
    }
    return NULL;
}

const char *apk_resources_get_by_name(const apk_resources_t *res,
                                      const char *type_name,
                                      const char *entry_name) {
    if (!res || !entry_name) return NULL;
    for (size_t i = 0; i < res->count; i++) {
        if (type_name && strcmp(res->items[i].type_name, type_name) != 0) continue;
        if (strcmp(res->items[i].entry_name, entry_name) == 0) {
            if (res->items[i].value) return res->items[i].value;
            if (res->items[i].ref_id) return apk_resources_get_string(res, res->items[i].ref_id);
        }
    }
    return NULL;
}

apk_resources_t *apk_open_resources(const apk_archive_t *apk) {
    if (!apk) return NULL;
    uint8_t *buf = NULL;
    size_t sz = 0;
    if (apk_read_entry(apk, "resources.arsc", &buf, &sz) != 0 || !buf) {
        return NULL;
    }
    apk_resources_t *res = apk_resources_parse(buf, sz);
    free(buf);
    return res;
}

int apk_resources_get_raw(const apk_resources_t *res, uint32_t res_id,
                          uint8_t *out_type, uint32_t *out_data) {
    if (!res || res_id == 0) return -1;
    uint32_t cur = res_id;
    for (int hop = 0; hop < 8 && cur != 0; hop++) {
        const res_kv_t *it = res_find_by_id(res, cur);
        if (!it) return -1;
        if (it->ref_id != 0 && it->ref_id != cur && it->val_type == RES_TYPE_REFERENCE) {
            cur = it->ref_id;
            continue;
        }
        if (out_type) *out_type = it->val_type;
        if (out_data) *out_data = it->val_data;
        return 0;
    }
    return -1;
}

static uint32_t expand_color_value(uint8_t vtype, uint32_t vdata) {
    if (vtype == RES_TYPE_INT_COLOR_ARGB8) return vdata;
    if (vtype == RES_TYPE_INT_COLOR_RGB8) return 0xFF000000U | (vdata & 0x00FFFFFFU);
    if (vtype == RES_TYPE_INT_COLOR_ARGB4) {
        uint32_t a = ((vdata >> 12) & 0xFU) * 17U;
        uint32_t r = ((vdata >> 8) & 0xFU) * 17U;
        uint32_t g = ((vdata >> 4) & 0xFU) * 17U;
        uint32_t b = (vdata & 0xFU) * 17U;
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    if (vtype == RES_TYPE_INT_COLOR_RGB4) {
        uint32_t r = ((vdata >> 8) & 0xFU) * 17U;
        uint32_t g = ((vdata >> 4) & 0xFU) * 17U;
        uint32_t b = (vdata & 0xFU) * 17U;
        return 0xFF000000U | (r << 16) | (g << 8) | b;
    }
    return vdata;
}

int apk_resources_get_color(const apk_resources_t *res, uint32_t res_id, uint32_t *out_argb) {
    if (!res || res_id == 0 || !out_argb) return -1;
    uint8_t vt = 0;
    uint32_t vd = 0;
    if (apk_resources_get_raw(res, res_id, &vt, &vd) != 0) return -1;
    if (vt >= RES_TYPE_INT_COLOR_ARGB8 && vt <= RES_TYPE_INT_COLOR_RGB4) {
        *out_argb = expand_color_value(vt, vd);
        return 0;
    }
    if (vt == RES_TYPE_INT_DEC || vt == RES_TYPE_INT_HEX) {
        *out_argb = vd;
        return 0;
    }
    return -1;
}

float apk_decode_complex_dimen(uint32_t data, int *out_unit) {
    static const float k_radix_mults[4] = {
        1.0f,
        1.0f / 128.0f,
        1.0f / 32768.0f,
        1.0f / 8388608.0f
    };
    int32_t signed_val = (int32_t)(data & 0xFFFFFF00U);
    int32_t mantissa = signed_val / 256;
    int radix = (int)((data >> 4) & 0x3U);
    int unit = (int)(data & 0xFU);
    if (out_unit) *out_unit = unit;
    return (float)mantissa * k_radix_mults[radix];
}

float apk_resources_get_dimension(const apk_resources_t *res, uint32_t res_id, float density) {
    if (!res || res_id == 0) return 0.0f;
    if (density <= 0.0f) density = 1.0f;
    uint8_t vt = 0;
    uint32_t vd = 0;
    if (apk_resources_get_raw(res, res_id, &vt, &vd) != 0) return 0.0f;
    if (vt == RES_TYPE_DIMENSION) {
        int unit = 0;
        float val = apk_decode_complex_dimen(vd, &unit);
        if (unit == 1 || unit == 2) return val * density; /* dp / sp */
        return val;
    }
    if (vt == RES_TYPE_FLOAT) {
        float f = 0.0f;
        memcpy(&f, &vd, sizeof(f));
        return f;
    }
    if (vt == RES_TYPE_INT_DEC || vt == RES_TYPE_INT_HEX) {
        return (float)(int32_t)vd;
    }
    return 0.0f;
}

int apk_resources_find_id(const apk_resources_t *res,
                          const char *type_name,
                          const char *entry_name,
                          uint32_t *out_res_id) {
    if (!res || !entry_name || !out_res_id) return -1;
    for (size_t i = 0; i < res->count; i++) {
        if (type_name && strcmp(res->items[i].type_name, type_name) != 0) continue;
        if (strcmp(res->items[i].entry_name, entry_name) == 0) {
            *out_res_id = res->items[i].res_id;
            return 0;
        }
    }
    return -1;
}

static int str_contains_ci_local(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i]) {
            char a = p[i];
            char b = needle[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) break;
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static int str_ends_with_ci_local(const char *s, const char *suffix) {
    if (!s || !suffix) return 0;
    size_t slen = strlen(s);
    size_t suflen = strlen(suffix);
    if (slen < suflen) return 0;
    const char *p = s + (slen - suflen);
    for (size_t i = 0; i < suflen; i++) {
        char a = p[i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

static int score_icon_png_candidate(const char *path, uint16_t cfg_density) {
    if (!path || !*path) return -1;
    if (!str_ends_with_ci_local(path, ".png")) return -1;

    int density_score = 100;
    if (str_contains_ci_local(path, "xxxhdpi")) {
        density_score = 640;
    } else if (str_contains_ci_local(path, "xxhdpi")) {
        density_score = 480;
    } else if (str_contains_ci_local(path, "xhdpi")) {
        density_score = 320;
    } else if (str_contains_ci_local(path, "hdpi")) {
        density_score = 240;
    } else if (str_contains_ci_local(path, "tvdpi")) {
        density_score = 213;
    } else if (str_contains_ci_local(path, "mdpi")) {
        density_score = 160;
    } else if (str_contains_ci_local(path, "ldpi")) {
        density_score = 120;
    } else if (cfg_density >= 120u && cfg_density <= 640u) {
        density_score = (int)cfg_density;
    }

    int score = density_score * 10;
    if (!str_ends_with_ci_local(path, ".9.png")) score += 50;
    if (str_contains_ci_local(path, "mipmap")) score += 20;
    if (!str_contains_ci_local(path, "night")) score += 5;
    return score;
}

int apk_resources_find_best_png(const uint8_t *arsc_data, size_t arsc_size,
                                uint32_t res_id,
                                char *out_path, size_t out_path_sz) {
    if (!arsc_data || arsc_size < 12 || res_id == 0 || !out_path || out_path_sz == 0) {
        return -1;
    }
    out_path[0] = '\0';

    uint16_t type = rd16(arsc_data);
    uint16_t hdr_sz = rd16(arsc_data + 2);
    uint32_t total_sz = rd32(arsc_data + 4);
    if (type != RES_TABLE_TYPE || hdr_sz < 12 || total_sz > arsc_size) {
        return -1;
    }

    res_string_pool_t global_pool;
    memset(&global_pool, 0, sizeof(global_pool));

    size_t pos = hdr_sz;
    while (pos + 8 <= total_sz) {
        uint16_t ctype = rd16(arsc_data + pos);
        uint32_t csize = rd32(arsc_data + pos + 4);
        if (csize < 8 || pos + csize > total_sz) break;
        if (ctype == RES_STRING_POOL_TYPE) {
            res_pool_parse(arsc_data + pos, csize, &global_pool);
            break;
        }
        pos += csize;
    }
    if (global_pool.count == 0) {
        res_pool_free(&global_pool);
        return -1;
    }

    int found = 0;
    uint32_t cur_id = res_id;
    for (int hop = 0; hop < 8 && cur_id != 0; hop++) {
        uint32_t want_pkg = (cur_id >> 24) & 0xFFU;
        uint8_t want_type = (uint8_t)((cur_id >> 16) & 0xFFU);
        uint32_t want_entry = cur_id & 0xFFFFU;

        int best_score = -1;
        char best_path[256];
        best_path[0] = '\0';
        uint32_t next_ref_id = 0;

        pos = hdr_sz;
        while (pos + 8 <= total_sz) {
            uint16_t ctype = rd16(arsc_data + pos);
            uint16_t chdr = rd16(arsc_data + pos + 2);
            uint32_t csize = rd32(arsc_data + pos + 4);
            if (csize < 8 || pos + csize > total_sz) break;

            if (ctype == RES_TABLE_PACKAGE_TYPE && chdr >= 284) {
                const uint8_t *pkg = arsc_data + pos;
                uint32_t pkg_id = rd32(pkg + 8) & 0xFFU;
                if (pkg_id == want_pkg) {
                    size_t ppos = chdr;
                    while (ppos + 8 <= csize) {
                        uint16_t s_type = rd16(pkg + ppos);
                        uint16_t s_hdr = rd16(pkg + ppos + 2);
                        uint32_t s_size = rd32(pkg + ppos + 4);
                        if (s_size < 8 || ppos + s_size > csize) break;

                        if (s_type == RES_TABLE_TYPE_TYPE && s_hdr >= 20) {
                            const uint8_t *tc = pkg + ppos;
                            uint8_t type_id = tc[8];
                            if (type_id == want_type) {
                                uint8_t tflags = tc[9];
                                uint32_t entry_count = rd32(tc + 12);
                                uint32_t entries_start = rd32(tc + 16);
                                uint16_t cfg_density = 0;
                                if (s_hdr >= 36 && rd32(tc + 20) >= 16) {
                                    cfg_density = rd16(tc + 34);
                                }

                                int is_sparse = (tflags & 0x01U) != 0;
                                int is_off16  = (tflags & 0x02U) != 0;
                                size_t off_elem_sz = is_off16 ? 2 : 4;

                                if ((size_t)s_hdr + (size_t)entry_count * off_elem_sz <= s_size &&
                                    entries_start <= s_size) {
                                    uint32_t eoff = 0xFFFFFFFFU;
                                    if (is_sparse) {
                                        for (uint32_t e = 0; e < entry_count; e++) {
                                            uint32_t eid = rd16(tc + s_hdr + e * 4);
                                            if (eid == want_entry) {
                                                eoff = (uint32_t)rd16(tc + s_hdr + e * 4 + 2) * 4U;
                                                break;
                                            }
                                        }
                                    } else if (want_entry < entry_count) {
                                        if (is_off16) {
                                            uint16_t raw16 = rd16(tc + s_hdr + want_entry * 2);
                                            if (raw16 != 0xFFFFU) eoff = (uint32_t)raw16 * 4U;
                                        } else {
                                            eoff = rd32(tc + s_hdr + want_entry * 4);
                                        }
                                    }

                                    if (eoff != 0xFFFFFFFFU) {
                                        size_t ep = (size_t)entries_start + (size_t)eoff;
                                        if (ep + 8 <= s_size) {
                                            uint16_t esize = rd16(tc + ep);
                                            uint16_t eflags = rd16(tc + ep + 2);
                                            uint8_t vtype = 0;
                                            uint32_t vdata = 0;
                                            int valid = 0;

                                            if (eflags & 0x0008U) {
                                                vtype = (uint8_t)((eflags >> 8) & 0xFFU);
                                                vdata = rd32(tc + ep + 4);
                                                valid = 1;
                                            } else if ((eflags & 0x0001U) == 0 && ep + esize + 8 <= s_size) {
                                                const uint8_t *val = tc + ep + esize;
                                                vtype = val[3];
                                                vdata = rd32(val + 4);
                                                valid = 1;
                                            }

                                            if (valid && vtype == RES_TYPE_STRING) {
                                                const char *sv = res_pool_get(&global_pool, (int32_t)vdata);
                                                int sc = score_icon_png_candidate(sv, cfg_density);
                                                if (sc > best_score) {
                                                    best_score = sc;
                                                    snprintf(best_path, sizeof(best_path), "%s", sv);
                                                }
                                            } else if (valid && vtype == RES_TYPE_REFERENCE &&
                                                       vdata != 0 && vdata != cur_id && next_ref_id == 0) {
                                                next_ref_id = vdata;
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        ppos += s_size;
                    }
                }
            }
            pos += csize;
        }

        if (best_score >= 0 && best_path[0]) {
            snprintf(out_path, out_path_sz, "%s", best_path);
            found = 1;
            break;
        }
        if (next_ref_id != 0) {
            cur_id = next_ref_id;
        } else {
            break;
        }
    }

    res_pool_free(&global_pool);
    return found ? 0 : -1;
}

/* --- Binary AXML AndroidManifest.xml Parser --- */

static void normalize_class_name(const char *pkg, const char *raw, char *out, size_t out_sz) {
    if (!raw || !*raw || out_sz == 0) {
        if (out && out_sz > 0) out[0] = '\0';
        return;
    }
    if (raw[0] == '.') {
        snprintf(out, out_sz, "%.127s%.127s", pkg ? pkg : "", raw);
    } else if (strchr(raw, '.') == NULL && pkg && *pkg) {
        snprintf(out, out_sz, "%.127s.%.126s", pkg, raw);
    } else {
        snprintf(out, out_sz, "%.*s", (int)(out_sz - 1), raw);
    }
}

static int attr_matches(const char *attr_name, uint32_t attr_res_id,
                        const char *expected_name, uint32_t expected_res_id) {
    if (expected_res_id != 0 && attr_res_id == expected_res_id) return 1;
    if (attr_name && expected_name && strcmp(attr_name, expected_name) == 0) return 1;
    return 0;
}

int apk_parse_axml_manifest(const uint8_t *axml_data, size_t axml_size,
                            const apk_resources_t *res,
                            apk_manifest_t *out_manifest,
                            char *errbuf, size_t errbuf_sz) {
    if (!axml_data || axml_size < 8 || !out_manifest) {
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "axml: invalid input");
        return -1;
    }
    memset(out_manifest, 0, sizeof(*out_manifest));

    uint16_t root_type = rd16(axml_data);
    uint16_t root_hdr = rd16(axml_data + 2);
    uint32_t root_sz = rd32(axml_data + 4);
    if (root_type != RES_XML_TYPE || root_hdr < 8 || root_sz > axml_size) {
        if (errbuf && errbuf_sz > 0) {
            snprintf(errbuf, errbuf_sz, "axml: invalid header magic 0x%04x%04x",
                     root_hdr, root_type);
        }
        return -1;
    }

    res_string_pool_t pool;
    memset(&pool, 0, sizeof(pool));
    uint32_t *res_map = NULL;
    size_t res_map_count = 0;

    int in_activity = 0;
    int in_intent_filter = 0;
    int filter_has_main = 0;
    int filter_has_launcher = 0;
    int main_act_priority = 0; /* 3=enabled MAIN+LAUNCHER, 2=disabled MAIN+LAUNCHER, 1=enabled LAUNCHER */
    apk_activity_info_t cur_act;
    memset(&cur_act, 0, sizeof(cur_act));

    size_t pos = root_hdr;
    while (pos + 8 <= root_sz) {
        uint16_t ctype = rd16(axml_data + pos);
        uint16_t chdr = rd16(axml_data + pos + 2);
        uint32_t csize = rd32(axml_data + pos + 4);
        if (csize < 8 || pos + csize > root_sz) break;

        const uint8_t *chunk = axml_data + pos;

        if (ctype == RES_STRING_POOL_TYPE) {
            res_pool_free(&pool);
            if (res_pool_parse(chunk, csize, &pool) != 0) {
                free(res_map);
                if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "axml: bad string pool");
                return -1;
            }
        } else if (ctype == RES_XML_RESOURCE_MAP_TYPE) {
            if (csize >= chdr) {
                size_t cnt = (csize - chdr) / 4;
                free(res_map);
                res_map = (uint32_t *)malloc((cnt ? cnt : 1) * sizeof(uint32_t));
                if (res_map) {
                    res_map_count = cnt;
                    for (size_t i = 0; i < cnt; i++) {
                        res_map[i] = rd32(chunk + chdr + i * 4);
                    }
                }
            }
        } else if (ctype == RES_XML_START_ELEMENT_TYPE && (size_t)chdr + 20 <= csize) {
            const uint8_t *ext = chunk + chdr;
            int32_t elem_name_idx = rds32(ext + 4);
            uint16_t attr_start = rd16(ext + 8);
            uint16_t attr_size = rd16(ext + 10);
            uint16_t attr_count = rd16(ext + 12);
            const char *elem_name = res_pool_get(&pool, elem_name_idx);
            if (!elem_name) elem_name = "";

            if (strcmp(elem_name, "activity") == 0 || strcmp(elem_name, "activity-alias") == 0) {
                in_activity = 1;
                in_intent_filter = 0;
                filter_has_main = 0;
                filter_has_launcher = 0;
                memset(&cur_act, 0, sizeof(cur_act));
                cur_act.enabled = 1;
                cur_act.is_alias = (strcmp(elem_name, "activity-alias") == 0) ? 1 : 0;
            } else if (in_activity && strcmp(elem_name, "intent-filter") == 0) {
                in_intent_filter = 1;
                filter_has_main = 0;
                filter_has_launcher = 0;
            }

            for (uint16_t a = 0; a < attr_count; a++) {
                size_t aoff = (size_t)chdr + (size_t)attr_start + (size_t)a * (size_t)attr_size;
                if (aoff + 20 > csize) break;
                const uint8_t *ap = chunk + aoff;
                int32_t aname_idx = rds32(ap + 4);
                int32_t raw_val_idx = rds32(ap + 8);
                uint8_t vtype = ap[15];
                uint32_t vdata = rd32(ap + 16);

                const char *aname = res_pool_get(&pool, aname_idx);
                uint32_t ares_id = (aname_idx >= 0 && (size_t)aname_idx < res_map_count)
                                   ? res_map[aname_idx] : 0;

                const char *sval = NULL;
                if (vtype == RES_TYPE_STRING) {
                    sval = res_pool_get(&pool, (int32_t)vdata);
                } else if (vtype == RES_TYPE_REFERENCE && res) {
                    sval = apk_resources_get_string(res, vdata);
                }
                if (!sval && raw_val_idx >= 0) {
                    sval = res_pool_get(&pool, raw_val_idx);
                }

                if (strcmp(elem_name, "manifest") == 0) {
                    if (attr_matches(aname, ares_id, "package", 0) && sval) {
                        snprintf(out_manifest->package_name, sizeof(out_manifest->package_name), "%s", sval);
                    } else if (attr_matches(aname, ares_id, "versionName", ATTR_ID_VERSION_NAME) && sval) {
                        snprintf(out_manifest->version_name, sizeof(out_manifest->version_name), "%s", sval);
                    } else if (attr_matches(aname, ares_id, "versionCode", ATTR_ID_VERSION_CODE)) {
                        if (vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                            out_manifest->version_code = (int32_t)vdata;
                        } else if (sval) {
                            out_manifest->version_code = (int32_t)strtol(sval, NULL, 10);
                        }
                    }
                } else if (strcmp(elem_name, "uses-sdk") == 0) {
                    if (attr_matches(aname, ares_id, "minSdkVersion", ATTR_ID_MIN_SDK_VERSION)) {
                        if (vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                            out_manifest->min_sdk_version = (int32_t)vdata;
                        } else if (sval) {
                            out_manifest->min_sdk_version = (int32_t)strtol(sval, NULL, 10);
                        }
                    } else if (attr_matches(aname, ares_id, "targetSdkVersion", ATTR_ID_TARGET_SDK_VER)) {
                        if (vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                            out_manifest->target_sdk_version = (int32_t)vdata;
                        } else if (sval) {
                            out_manifest->target_sdk_version = (int32_t)strtol(sval, NULL, 10);
                        }
                    }
                } else if (strcmp(elem_name, "uses-permission") == 0) {
                    if (attr_matches(aname, ares_id, "name", ATTR_ID_NAME) && sval) {
                        out_manifest->total_permission_count++;
                        if (out_manifest->permission_count < APK_MAX_PERMISSIONS) {
                            snprintf(out_manifest->permissions[out_manifest->permission_count++],
                                     128, "%s", sval);
                        }
                    }
                } else if (strcmp(elem_name, "application") == 0) {
                    if (attr_matches(aname, ares_id, "name", ATTR_ID_NAME) && sval) {
                        normalize_class_name(out_manifest->package_name, sval,
                                             out_manifest->application_class,
                                             sizeof(out_manifest->application_class));
                    } else if (attr_matches(aname, ares_id, "label", ATTR_ID_LABEL)) {
                        if (vtype == RES_TYPE_REFERENCE) {
                            out_manifest->app_label_res_id = vdata;
                        }
                        if (sval) {
                            if (strncmp(sval, "@string/", 8) == 0 && res) {
                                const char *resolved = apk_resources_get_by_name(res, "string", sval + 8);
                                snprintf(out_manifest->app_label, sizeof(out_manifest->app_label),
                                         "%s", resolved ? resolved : sval);
                            } else {
                                snprintf(out_manifest->app_label, sizeof(out_manifest->app_label), "%s", sval);
                            }
                        }
                    } else if (attr_matches(aname, ares_id, "icon", ATTR_ID_ICON)) {
                        if (vtype == RES_TYPE_REFERENCE) {
                            out_manifest->icon_res_id = vdata;
                        }
                        if (sval) {
                            snprintf(out_manifest->icon_path, sizeof(out_manifest->icon_path), "%s", sval);
                        }
                    }
                } else if (in_activity &&
                           (strcmp(elem_name, "activity") == 0 || strcmp(elem_name, "activity-alias") == 0)) {
                    if (attr_matches(aname, ares_id, "name", ATTR_ID_NAME) && sval) {
                        normalize_class_name(out_manifest->package_name, sval,
                                             cur_act.name, sizeof(cur_act.name));
                    } else if (attr_matches(aname, ares_id, "targetActivity", ATTR_ID_TARGET_ACTIVITY) && sval) {
                        normalize_class_name(out_manifest->package_name, sval,
                                             cur_act.target_activity, sizeof(cur_act.target_activity));
                    } else if (attr_matches(aname, ares_id, "enabled", ATTR_ID_ENABLED)) {
                        if (vtype == RES_TYPE_INT_BOOLEAN || vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                            cur_act.enabled = (vdata != 0) ? 1 : 0;
                        } else if (sval && strcmp(sval, "false") == 0) {
                            cur_act.enabled = 0;
                        }
                    } else if (attr_matches(aname, ares_id, "label", ATTR_ID_LABEL) && sval) {
                        if (strncmp(sval, "@string/", 8) == 0 && res) {
                            const char *resolved = apk_resources_get_by_name(res, "string", sval + 8);
                            snprintf(cur_act.label, sizeof(cur_act.label),
                                     "%s", resolved ? resolved : sval);
                        } else {
                            snprintf(cur_act.label, sizeof(cur_act.label), "%s", sval);
                        }
                    }
                } else if (in_activity && in_intent_filter && strcmp(elem_name, "action") == 0) {
                    if (attr_matches(aname, ares_id, "name", ATTR_ID_NAME) && sval &&
                        strcmp(sval, "android.intent.action.MAIN") == 0) {
                        filter_has_main = 1;
                    }
                } else if (in_activity && in_intent_filter && strcmp(elem_name, "category") == 0) {
                    if (attr_matches(aname, ares_id, "name", ATTR_ID_NAME) && sval &&
                        strcmp(sval, "android.intent.category.LAUNCHER") == 0) {
                        filter_has_launcher = 1;
                    }
                }
            }
        } else if (ctype == RES_XML_END_ELEMENT_TYPE && (size_t)chdr + 8 <= csize) {
            int32_t elem_name_idx = rds32(chunk + chdr + 4);
            const char *elem_name = res_pool_get(&pool, elem_name_idx);
            if (!elem_name) elem_name = "";

            if (in_activity && strcmp(elem_name, "intent-filter") == 0) {
                if (filter_has_main && filter_has_launcher) {
                    cur_act.is_main = 1;
                    cur_act.is_launcher = 1;
                } else if (filter_has_launcher) {
                    cur_act.is_launcher = 1;
                } else if (filter_has_main) {
                    cur_act.is_main = 1;
                }
                in_intent_filter = 0;
                filter_has_main = 0;
                filter_has_launcher = 0;
            } else if (in_activity &&
                       (strcmp(elem_name, "activity") == 0 || strcmp(elem_name, "activity-alias") == 0)) {
                if (cur_act.name[0] != '\0') {
                    out_manifest->total_activity_count++;
                    if (out_manifest->activity_count < APK_MAX_ACTIVITIES) {
                        out_manifest->activities[out_manifest->activity_count++] = cur_act;
                    }
                    int prio = 0;
                    if (cur_act.is_main && cur_act.is_launcher) {
                        prio = cur_act.enabled ? 3 : 2;
                    } else if (cur_act.is_launcher && cur_act.enabled) {
                        prio = 1;
                    }
                    if (prio > main_act_priority) {
                        main_act_priority = prio;
                        if (cur_act.is_alias && cur_act.target_activity[0] != '\0') {
                            snprintf(out_manifest->main_activity, sizeof(out_manifest->main_activity),
                                     "%s", cur_act.target_activity);
                            snprintf(out_manifest->main_activity_alias, sizeof(out_manifest->main_activity_alias),
                                     "%s", cur_act.name);
                        } else {
                            snprintf(out_manifest->main_activity, sizeof(out_manifest->main_activity),
                                     "%s", cur_act.name);
                            out_manifest->main_activity_alias[0] = '\0';
                        }
                        if (out_manifest->app_label[0] == '\0' && cur_act.label[0] != '\0') {
                            snprintf(out_manifest->app_label, sizeof(out_manifest->app_label),
                                     "%s", cur_act.label);
                        }
                    }
                }
                in_activity = 0;
                in_intent_filter = 0;
                filter_has_main = 0;
                filter_has_launcher = 0;
            }
        }

        pos += csize;
    }

    /* Fallbacks if manifest omitted explicit launcher or label */
    if (out_manifest->main_activity[0] == '\0' && out_manifest->activity_count > 0) {
        snprintf(out_manifest->main_activity, sizeof(out_manifest->main_activity),
                 "%s", out_manifest->activities[0].name);
    }
    if (out_manifest->app_label[0] == '\0' && out_manifest->package_name[0] != '\0') {
        snprintf(out_manifest->app_label, sizeof(out_manifest->app_label),
                 "%.127s", out_manifest->package_name);
    }
    if (out_manifest->target_sdk_version == 0 && out_manifest->min_sdk_version > 0) {
        out_manifest->target_sdk_version = out_manifest->min_sdk_version;
    }

    free(res_map);
    res_pool_free(&pool);

    if (out_manifest->package_name[0] == '\0') {
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "axml: package name not found");
        return -1;
    }
    return 0;
}
