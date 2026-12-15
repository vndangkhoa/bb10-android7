#include "apk_reader.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Android ResourceTypes.h chunk types */
#define RES_STRING_POOL_TYPE         0x0001
#define RES_XML_TYPE                 0x0003
#define RES_XML_START_ELEMENT_TYPE   0x0102
#define RES_XML_END_ELEMENT_TYPE     0x0103
#define RES_XML_RESOURCE_MAP_TYPE    0x0180

/* Res_value data types */
#define RES_TYPE_REFERENCE       0x01
#define RES_TYPE_ATTRIBUTE       0x02
#define RES_TYPE_STRING          0x03
#define RES_TYPE_FLOAT           0x04
#define RES_TYPE_DIMENSION       0x05
#define RES_TYPE_INT_DEC         0x10
#define RES_TYPE_INT_HEX         0x11
#define RES_TYPE_INT_BOOLEAN     0x12
#define RES_TYPE_INT_COLOR_ARGB8 0x1c
#define RES_TYPE_INT_COLOR_RGB8  0x1d
#define RES_TYPE_INT_COLOR_ARGB4 0x1e
#define RES_TYPE_INT_COLOR_RGB4  0x1f

/* Standard Android view / layout attribute IDs (android.R.attr.*) */
#define ATTR_ID_ENABLED         0x0101000eU
#define ATTR_ID_TEXT_SIZE       0x01010095U
#define ATTR_ID_TEXT_COLOR      0x01010098U
#define ATTR_ID_ORIENTATION     0x010100c4U
#define ATTR_ID_ID              0x010100d0U
#define ATTR_ID_BACKGROUND      0x010100d4U
#define ATTR_ID_PADDING         0x010100d5U
#define ATTR_ID_PADDING_LEFT    0x010100d6U
#define ATTR_ID_PADDING_TOP     0x010100d7U
#define ATTR_ID_PADDING_RIGHT   0x010100d8U
#define ATTR_ID_PADDING_BOTTOM  0x010100d9U
#define ATTR_ID_VISIBILITY      0x010100dcU
#define ATTR_ID_LAYOUT_WIDTH    0x010100f4U
#define ATTR_ID_LAYOUT_HEIGHT   0x010100f5U
#define ATTR_ID_CHECKED         0x01010106U
#define ATTR_ID_TEXT            0x0101014fU
#define ATTR_ID_HINT            0x01010150U
#define ATTR_ID_LAYOUT_WEIGHT   0x01010181U
#define ATTR_ID_ON_CLICK        0x0101026fU
#define ATTR_ID_PADDING_START   0x010103b3U
#define ATTR_ID_PADDING_END     0x010103b4U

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

typedef struct {
    char **strings;
    uint32_t count;
} layout_str_pool_t;

static void lpool_free(layout_str_pool_t *pool) {
    if (!pool) return;
    if (pool->strings) {
        for (uint32_t i = 0; i < pool->count; i++) free(pool->strings[i]);
        free(pool->strings);
    }
    pool->strings = NULL;
    pool->count = 0;
}

static const char *lpool_get(const layout_str_pool_t *pool, int32_t idx) {
    if (!pool || idx < 0 || (uint32_t)idx >= pool->count) return NULL;
    return pool->strings[idx];
}

static char *lpool_decode_utf16(const uint8_t *p, size_t avail, size_t char_count) {
    if (char_count * 2 > avail) char_count = avail / 2;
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

static int lpool_parse(const uint8_t *chunk, size_t chunk_size, layout_str_pool_t *out) {
    memset(out, 0, sizeof(*out));
    if (chunk_size < 28) return -1;
    uint16_t type = rd16(chunk);
    uint16_t hdr_sz = rd16(chunk + 2);
    uint32_t total_sz = rd32(chunk + 4);
    if (type != RES_STRING_POOL_TYPE || hdr_sz < 28 || total_sz > chunk_size) return -1;

    uint32_t str_count = rd32(chunk + 8);
    uint32_t flags = rd32(chunk + 16);
    uint32_t strings_start = rd32(chunk + 20);
    int is_utf8 = (flags & 0x0100U) != 0;

    if (str_count == 0) return 0;
    if ((size_t)hdr_sz + (size_t)str_count * 4 > total_sz || strings_start > total_sz) return -1;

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
            if (rem < 2) { out->strings[i] = (char *)calloc(1, 1); continue; }
            if (p[0] & 0x80) {
                if (rem < 3) { out->strings[i] = (char *)calloc(1, 1); continue; }
                p += 2; rem -= 2;
            } else {
                p += 1; rem -= 1;
            }
            size_t blen = 0;
            if (p[0] & 0x80) {
                if (rem < 2) { out->strings[i] = (char *)calloc(1, 1); continue; }
                blen = ((size_t)(p[0] & 0x7F) << 8) | p[1];
                p += 2; rem -= 2;
            } else {
                blen = p[0];
                p += 1; rem -= 1;
            }
            if (blen > rem) blen = rem;
            char *s = (char *)malloc(blen + 1);
            if (s) { memcpy(s, p, blen); s[blen] = '\0'; }
            out->strings[i] = s;
        } else {
            if (rem < 2) { out->strings[i] = (char *)calloc(1, 1); continue; }
            size_t ulen = rd16(p);
            p += 2; rem -= 2;
            if (ulen & 0x8000U) {
                if (rem < 2) { out->strings[i] = (char *)calloc(1, 1); continue; }
                ulen = ((ulen & 0x7FFFU) << 16) | rd16(p);
                p += 2; rem -= 2;
            }
            out->strings[i] = lpool_decode_utf16(p, rem, ulen);
        }
    }
    return 0;
}

static axml_node_t *axml_node_new(const char *tag) {
    axml_node_t *n = (axml_node_t *)calloc(1, sizeof(axml_node_t));
    if (!n) return NULL;
    snprintf(n->tag, sizeof(n->tag), "%s", tag ? tag : "View");
    n->orientation = -1;
    n->visibility = 0;
    n->layout_width = -2;
    n->layout_height = -2;
    n->enabled = 1;
    return n;
}

static int axml_node_add_child(axml_node_t *parent, axml_node_t *child) {
    if (!parent || !child) return -1;
    if (parent->child_count >= parent->child_cap) {
        size_t ncap = parent->child_cap ? parent->child_cap * 2 : 8;
        axml_node_t **nc = (axml_node_t **)realloc(parent->children, ncap * sizeof(*nc));
        if (!nc) return -1;
        parent->children = nc;
        parent->child_cap = ncap;
    }
    child->parent = parent;
    parent->children[parent->child_count++] = child;
    return 0;
}

void apk_axml_node_free(axml_node_t *root) {
    if (!root) return;
    for (size_t i = 0; i < root->child_count; i++) {
        apk_axml_node_free(root->children[i]);
    }
    free(root->children);
    free(root);
}

static int attr_is(const char *aname, uint32_t ares_id, const char *expected, uint32_t expected_id) {
    if (expected_id != 0 && ares_id == expected_id) return 1;
    if (aname && expected && strcmp(aname, expected) == 0) return 1;
    return 0;
}

static int decode_color_attr(uint8_t vtype, uint32_t vdata, const char *sval,
                             const apk_resources_t *res, uint32_t *out_argb) {
    if (!out_argb) return 0;
    if (vtype == RES_TYPE_INT_COLOR_ARGB8) {
        *out_argb = vdata;
        return 1;
    }
    if (vtype == RES_TYPE_INT_COLOR_RGB8) {
        *out_argb = 0xFF000000U | (vdata & 0x00FFFFFFU);
        return 1;
    }
    if (vtype == RES_TYPE_INT_COLOR_ARGB4) {
        uint32_t a = ((vdata >> 12) & 0xFU) * 17U;
        uint32_t r = ((vdata >> 8) & 0xFU) * 17U;
        uint32_t g = ((vdata >> 4) & 0xFU) * 17U;
        uint32_t b = (vdata & 0xFU) * 17U;
        *out_argb = (a << 24) | (r << 16) | (g << 8) | b;
        return 1;
    }
    if (vtype == RES_TYPE_INT_COLOR_RGB4) {
        uint32_t r = ((vdata >> 8) & 0xFU) * 17U;
        uint32_t g = ((vdata >> 4) & 0xFU) * 17U;
        uint32_t b = (vdata & 0xFU) * 17U;
        *out_argb = 0xFF000000U | (r << 16) | (g << 8) | b;
        return 1;
    }
    if (vtype == RES_TYPE_REFERENCE && res && vdata != 0) {
        if (apk_resources_get_color(res, vdata, out_argb) == 0) {
            return 1;
        }
    }
    if (sval && sval[0] == '#') {
        size_t len = strlen(sval + 1);
        unsigned long raw = strtoul(sval + 1, NULL, 16);
        if (len == 6) {
            *out_argb = 0xFF000000U | (uint32_t)raw;
            return 1;
        }
        if (len == 8) {
            *out_argb = (uint32_t)raw;
            return 1;
        }
    }
    return 0;
}

static float decode_dimen_dp(uint8_t vtype, uint32_t vdata, const char *sval,
                             const apk_resources_t *res) {
    if (vtype == RES_TYPE_DIMENSION) {
        return apk_decode_complex_dimen(vdata, NULL);
    }
    if (vtype == RES_TYPE_REFERENCE && res && vdata != 0) {
        return apk_resources_get_dimension(res, vdata, 1.0f);
    }
    if (vtype == RES_TYPE_FLOAT) {
        float f = 0.0f;
        memcpy(&f, &vdata, sizeof(f));
        return f;
    }
    if (vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
        return (float)(int32_t)vdata;
    }
    if (sval && *sval) {
        return (float)strtod(sval, NULL);
    }
    return 0.0f;
}

static const char *resolve_string_attr(uint8_t vtype, uint32_t vdata,
                                       int32_t raw_val_idx,
                                       const layout_str_pool_t *pool,
                                       const apk_resources_t *res) {
    const char *sval = NULL;
    if (vtype == RES_TYPE_STRING) {
        sval = lpool_get(pool, (int32_t)vdata);
    } else if (vtype == RES_TYPE_REFERENCE && res && vdata != 0) {
        sval = apk_resources_get_string(res, vdata);
    }
    if (!sval && raw_val_idx >= 0) {
        sval = lpool_get(pool, raw_val_idx);
    }
    if (sval && strncmp(sval, "@string/", 8) == 0 && res) {
        const char *resolved = apk_resources_get_by_name(res, "string", sval + 8);
        if (resolved) sval = resolved;
    }
    return sval;
}

axml_node_t *apk_parse_axml_layout(const uint8_t *axml_data, size_t axml_size,
                                   const apk_resources_t *res,
                                   char *errbuf, size_t errbuf_sz) {
    if (!axml_data || axml_size < 8) {
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "axml_layout: invalid input");
        return NULL;
    }

    uint16_t root_type = rd16(axml_data);
    uint16_t root_hdr = rd16(axml_data + 2);
    uint32_t root_sz = rd32(axml_data + 4);
    if (root_type != RES_XML_TYPE || root_hdr < 8 || root_sz > axml_size) {
        if (errbuf && errbuf_sz > 0) {
            snprintf(errbuf, errbuf_sz, "axml_layout: invalid magic 0x%04x", root_type);
        }
        return NULL;
    }

    layout_str_pool_t pool;
    memset(&pool, 0, sizeof(pool));
    uint32_t *res_map = NULL;
    size_t res_map_count = 0;

    axml_node_t *root = NULL;
    axml_node_t *cur = NULL;

    size_t pos = root_hdr;
    while (pos + 8 <= root_sz) {
        uint16_t ctype = rd16(axml_data + pos);
        uint16_t chdr = rd16(axml_data + pos + 2);
        uint32_t csize = rd32(axml_data + pos + 4);
        if (csize < 8 || pos + csize > root_sz) break;

        const uint8_t *chunk = axml_data + pos;

        if (ctype == RES_STRING_POOL_TYPE) {
            lpool_free(&pool);
            if (lpool_parse(chunk, csize, &pool) != 0) {
                free(res_map);
                apk_axml_node_free(root);
                if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "axml_layout: bad string pool");
                return NULL;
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
            const char *elem_name = lpool_get(&pool, elem_name_idx);
            if (!elem_name || !*elem_name) elem_name = "View";

            axml_node_t *node = axml_node_new(elem_name);
            if (!node) break;

            if (!root) {
                root = node;
            } else if (cur) {
                axml_node_add_child(cur, node);
            } else {
                axml_node_add_child(root, node);
            }
            cur = node;

            for (uint16_t a = 0; a < attr_count; a++) {
                size_t aoff = (size_t)chdr + (size_t)attr_start + (size_t)a * (size_t)attr_size;
                if (aoff + 20 > csize) break;
                const uint8_t *ap = chunk + aoff;
                int32_t aname_idx = rds32(ap + 4);
                int32_t raw_val_idx = rds32(ap + 8);
                uint8_t vtype = ap[15];
                uint32_t vdata = rd32(ap + 16);

                const char *aname = lpool_get(&pool, aname_idx);
                uint32_t ares_id = (aname_idx >= 0 && (size_t)aname_idx < res_map_count)
                                   ? res_map[aname_idx] : 0;

                if (strcmp(elem_name, "include") == 0 && attr_is(aname, ares_id, "layout", 0)) {
                    if (vtype == RES_TYPE_REFERENCE && vdata != 0) {
                        node->include_layout_id = vdata;
                    }
                    continue;
                }

                if (attr_is(aname, ares_id, "id", ATTR_ID_ID)) {
                    if (vtype == RES_TYPE_REFERENCE || vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                        node->id = (int32_t)vdata;
                    }
                } else if (attr_is(aname, ares_id, "text", ATTR_ID_TEXT)) {
                    const char *sv = resolve_string_attr(vtype, vdata, raw_val_idx, &pool, res);
                    if (sv) {
                        snprintf(node->text, sizeof(node->text), "%s", sv);
                        node->has_text = 1;
                    }
                } else if (attr_is(aname, ares_id, "hint", ATTR_ID_HINT)) {
                    const char *sv = resolve_string_attr(vtype, vdata, raw_val_idx, &pool, res);
                    if (sv) {
                        snprintf(node->hint, sizeof(node->hint), "%s", sv);
                        node->has_hint = 1;
                    }
                } else if (attr_is(aname, ares_id, "onClick", ATTR_ID_ON_CLICK)) {
                    const char *sv = resolve_string_attr(vtype, vdata, raw_val_idx, &pool, res);
                    if (sv) {
                        snprintf(node->on_click, sizeof(node->on_click), "%s", sv);
                    }
                } else if (attr_is(aname, ares_id, "orientation", ATTR_ID_ORIENTATION)) {
                    if (vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                        node->orientation = (vdata == 0) ? 0 : 1;
                    } else {
                        const char *sv = resolve_string_attr(vtype, vdata, raw_val_idx, &pool, res);
                        if (sv && strcmp(sv, "horizontal") == 0) node->orientation = 0;
                        else if (sv && strcmp(sv, "vertical") == 0) node->orientation = 1;
                    }
                } else if (attr_is(aname, ares_id, "visibility", ATTR_ID_VISIBILITY)) {
                    node->has_visibility = 1;
                    if (vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                        /* Android AXML enum: 0=visible, 1=invisible, 2=gone (also tolerate 4/8) */
                        if (vdata == 0) node->visibility = 0;
                        else if (vdata == 1 || vdata == 4) node->visibility = 4;
                        else node->visibility = 8;
                    } else {
                        const char *sv = resolve_string_attr(vtype, vdata, raw_val_idx, &pool, res);
                        if (sv && strcmp(sv, "invisible") == 0) node->visibility = 4;
                        else if (sv && strcmp(sv, "gone") == 0) node->visibility = 8;
                        else node->visibility = 0;
                    }
                } else if (attr_is(aname, ares_id, "background", ATTR_ID_BACKGROUND) ||
                           (aname && strcmp(aname, "backgroundTint") == 0 && !node->has_bg_color)) {
                    const char *sv = (raw_val_idx >= 0) ? lpool_get(&pool, raw_val_idx) : NULL;
                    uint32_t col = 0;
                    if (decode_color_attr(vtype, vdata, sv, res, &col)) {
                        /* Ignore fully transparent 0x00000000 background overrides */
                        if ((col & 0xFF000000U) != 0) {
                            node->bg_color = col;
                            node->has_bg_color = 1;
                        }
                    }
                } else if (attr_is(aname, ares_id, "textColor", ATTR_ID_TEXT_COLOR)) {
                    const char *sv = (raw_val_idx >= 0) ? lpool_get(&pool, raw_val_idx) : NULL;
                    uint32_t col = 0;
                    if (decode_color_attr(vtype, vdata, sv, res, &col)) {
                        node->text_color = col;
                        node->has_text_color = 1;
                    }
                } else if (attr_is(aname, ares_id, "textSize", ATTR_ID_TEXT_SIZE)) {
                    const char *sv = (raw_val_idx >= 0) ? lpool_get(&pool, raw_val_idx) : NULL;
                    float sp = decode_dimen_dp(vtype, vdata, sv, res);
                    if (sp > 4.0f && sp < 128.0f) {
                        node->text_size_sp = sp;
                    }
                } else if (attr_is(aname, ares_id, "padding", ATTR_ID_PADDING)) {
                    const char *sv = (raw_val_idx >= 0) ? lpool_get(&pool, raw_val_idx) : NULL;
                    int dp = (int)decode_dimen_dp(vtype, vdata, sv, res);
                    if (dp >= 0) {
                        node->pad_l = node->pad_t = node->pad_r = node->pad_b = dp;
                        node->has_padding = 1;
                    }
                } else if (attr_is(aname, ares_id, "paddingLeft", ATTR_ID_PADDING_LEFT) ||
                           attr_is(aname, ares_id, "paddingStart", ATTR_ID_PADDING_START)) {
                    const char *sv = (raw_val_idx >= 0) ? lpool_get(&pool, raw_val_idx) : NULL;
                    int dp = (int)decode_dimen_dp(vtype, vdata, sv, res);
                    if (dp >= 0) { node->pad_l = dp; node->has_padding = 1; }
                } else if (attr_is(aname, ares_id, "paddingTop", ATTR_ID_PADDING_TOP)) {
                    const char *sv = (raw_val_idx >= 0) ? lpool_get(&pool, raw_val_idx) : NULL;
                    int dp = (int)decode_dimen_dp(vtype, vdata, sv, res);
                    if (dp >= 0) { node->pad_t = dp; node->has_padding = 1; }
                } else if (attr_is(aname, ares_id, "paddingRight", ATTR_ID_PADDING_RIGHT) ||
                           attr_is(aname, ares_id, "paddingEnd", ATTR_ID_PADDING_END)) {
                    const char *sv = (raw_val_idx >= 0) ? lpool_get(&pool, raw_val_idx) : NULL;
                    int dp = (int)decode_dimen_dp(vtype, vdata, sv, res);
                    if (dp >= 0) { node->pad_r = dp; node->has_padding = 1; }
                } else if (attr_is(aname, ares_id, "paddingBottom", ATTR_ID_PADDING_BOTTOM)) {
                    const char *sv = (raw_val_idx >= 0) ? lpool_get(&pool, raw_val_idx) : NULL;
                    int dp = (int)decode_dimen_dp(vtype, vdata, sv, res);
                    if (dp >= 0) { node->pad_b = dp; node->has_padding = 1; }
                } else if (attr_is(aname, ares_id, "layout_weight", ATTR_ID_LAYOUT_WEIGHT)) {
                    if (vtype == RES_TYPE_FLOAT) {
                        float w = 0.0f;
                        memcpy(&w, &vdata, sizeof(w));
                        node->layout_weight = w;
                    } else if (vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                        node->layout_weight = (float)(int32_t)vdata;
                    }
                } else if (attr_is(aname, ares_id, "layout_width", ATTR_ID_LAYOUT_WIDTH)) {
                    if (vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                        node->layout_width = (int32_t)vdata;
                    } else if (vtype == RES_TYPE_DIMENSION) {
                        node->layout_width = (int32_t)apk_decode_complex_dimen(vdata, NULL);
                    }
                } else if (attr_is(aname, ares_id, "layout_height", ATTR_ID_LAYOUT_HEIGHT)) {
                    if (vtype == RES_TYPE_INT_DEC || vtype == RES_TYPE_INT_HEX) {
                        node->layout_height = (int32_t)vdata;
                    } else if (vtype == RES_TYPE_DIMENSION) {
                        node->layout_height = (int32_t)apk_decode_complex_dimen(vdata, NULL);
                    }
                } else if (attr_is(aname, ares_id, "checked", ATTR_ID_CHECKED)) {
                    node->has_checked = 1;
                    node->checked = (vdata != 0) ? 1 : 0;
                } else if (attr_is(aname, ares_id, "enabled", ATTR_ID_ENABLED)) {
                    node->enabled = (vdata != 0) ? 1 : 0;
                }
            }
        } else if (ctype == RES_XML_END_ELEMENT_TYPE) {
            if (cur) {
                cur = cur->parent;
            }
        }

        pos += csize;
    }

    free(res_map);
    lpool_free(&pool);

    if (!root && errbuf && errbuf_sz > 0) {
        snprintf(errbuf, errbuf_sz, "axml_layout: empty XML tree");
    }
    return root;
}

static void expand_includes_rec(const apk_archive_t *apk, const apk_resources_t *res,
                                axml_node_t *node, int depth) {
    if (!apk || !res || !node || depth > 4) return;
    for (size_t i = 0; i < node->child_count; i++) {
        axml_node_t *ch = node->children[i];
        if (!ch) continue;
        if (strcmp(ch->tag, "include") == 0 && ch->include_layout_id != 0) {
            const char *inc_path = apk_resources_get_string(res, ch->include_layout_id);
            if (inc_path) {
                uint8_t *buf = NULL;
                size_t sz = 0;
                if (apk_read_entry(apk, inc_path, &buf, &sz) == 0 && buf) {
                    axml_node_t *sub = apk_parse_axml_layout(buf, sz, res, NULL, 0);
                    free(buf);
                    if (sub) {
                        if (ch->id != 0 && sub->id == 0) sub->id = ch->id;
                        sub->parent = node;
                        apk_axml_node_free(ch);
                        node->children[i] = sub;
                        ch = sub;
                    }
                }
            }
        }
        expand_includes_rec(apk, res, ch, depth + 1);
    }
}

axml_node_t *apk_load_layout_by_id(const apk_archive_t *apk,
                                   const apk_resources_t *res,
                                   uint32_t layout_res_id,
                                   char *errbuf, size_t errbuf_sz) {
    if (!apk || !res || layout_res_id == 0) {
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "axml_layout: missing apk/res/id");
        return NULL;
    }
    const char *path = apk_resources_get_string(res, layout_res_id);
    if (!path || !*path) {
        if (errbuf && errbuf_sz > 0) {
            snprintf(errbuf, errbuf_sz, "axml_layout: layout res 0x%08x not found in resources.arsc",
                     layout_res_id);
        }
        return NULL;
    }
    uint8_t *buf = NULL;
    size_t sz = 0;
    if (apk_read_entry(apk, path, &buf, &sz) != 0 || !buf) {
        if (errbuf && errbuf_sz > 0) {
            snprintf(errbuf, errbuf_sz, "axml_layout: failed to read %s", path);
        }
        return NULL;
    }
    axml_node_t *root = apk_parse_axml_layout(buf, sz, res, errbuf, errbuf_sz);
    free(buf);
    if (root) {
        expand_includes_rec(apk, res, root, 0);
    }
    return root;
}
