#include "art_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint32_t fnv1a_cstr(const char *s) {
    uint32_t h = 2166136261U;
    if (!s) return h;
    while (*s) {
        h ^= (uint8_t)(*s++);
        h *= 16777619U;
    }
    return h;
}

static uint32_t read_uleb128(const uint8_t **pp, const uint8_t *end) {
    uint32_t result = 0;
    int shift = 0;
    while (*pp < end && shift < 35) {
        uint8_t b = *(*pp)++;
        result |= (uint32_t)(b & 0x7FU) << shift;
        if ((b & 0x80U) == 0) break;
        shift += 7;
    }
    return result;
}

static int32_t read_sleb128(const uint8_t **pp, const uint8_t *end) {
    int32_t result = 0;
    int shift = 0;
    uint8_t b = 0;
    while (*pp < end && shift < 35) {
        b = *(*pp)++;
        result |= (int32_t)(b & 0x7FU) << shift;
        shift += 7;
        if ((b & 0x80U) == 0) break;
    }
    if (shift < 32 && (b & 0x40U)) {
        result |= -(1 << shift);
    }
    return result;
}

static void set_err(char *errbuf, size_t errbuf_sz, const char *msg) {
    if (errbuf && errbuf_sz > 0) {
        snprintf(errbuf, errbuf_sz, "%s", msg ? msg : "dex parse error");
    }
}

static int parse_code_item(dex_file_t *dex, uint32_t code_off, dex_code_item_t *out) {
    memset(out, 0, sizeof(*out));
    if (code_off == 0 || (size_t)code_off + 16 > dex->raw_size) {
        return -1;
    }
    const uint8_t *p = dex->raw + code_off;
    out->registers_size = rd16(p + 0);
    out->ins_size = rd16(p + 2);
    out->outs_size = rd16(p + 4);
    out->tries_size = rd16(p + 6);
    out->insns_size = rd32(p + 12);

    size_t insns_bytes = (size_t)out->insns_size * 2;
    if ((size_t)code_off + 16 + insns_bytes > dex->raw_size) {
        return -1;
    }
    out->insns = (const uint16_t *)(p + 16);

    if (out->tries_size > 0) {
        size_t tries_off = (size_t)code_off + 16 + insns_bytes;
        if (out->insns_size & 1U) {
            tries_off += 2; /* 4-byte alignment padding */
        }
        size_t tries_bytes = (size_t)out->tries_size * 8;
        if (tries_off + tries_bytes > dex->raw_size) {
            return -1;
        }
        out->tries = (dex_try_item_t *)calloc(out->tries_size, sizeof(dex_try_item_t));
        if (!out->tries) return -1;
        for (uint16_t i = 0; i < out->tries_size; i++) {
            const uint8_t *tp = dex->raw + tries_off + i * 8;
            out->tries[i].start_addr = rd32(tp);
            out->tries[i].insn_count = rd16(tp + 4);
            out->tries[i].handler_off = rd16(tp + 6);
        }

        const uint8_t *list_start = dex->raw + tries_off + tries_bytes;
        const uint8_t *end = dex->raw + dex->raw_size;
        const uint8_t *cur = list_start;
        uint32_t list_sz = read_uleb128(&cur, end);
        if (list_sz > 0 && list_sz < 4096) {
            out->handlers = (dex_catch_handler_t *)calloc(list_sz, sizeof(dex_catch_handler_t));
            if (!out->handlers) return -1;
            out->handler_count = list_sz;
            for (uint32_t h = 0; h < list_sz && cur < end; h++) {
                dex_catch_handler_t *ch = &out->handlers[h];
                ch->offset = (uint32_t)(cur - list_start);
                int32_t sz = read_sleb128(&cur, end);
                int32_t abs_sz = sz < 0 ? -sz : sz;
                if (abs_sz > 0 && abs_sz < 1024) {
                    ch->pairs = (dex_catch_pair_t *)calloc((size_t)abs_sz, sizeof(dex_catch_pair_t));
                    if (ch->pairs) {
                        ch->pair_count = (size_t)abs_sz;
                        for (int32_t k = 0; k < abs_sz && cur < end; k++) {
                            ch->pairs[k].type_idx = read_uleb128(&cur, end);
                            ch->pairs[k].addr = read_uleb128(&cur, end);
                        }
                    }
                }
                if (sz <= 0 && cur < end) {
                    ch->has_catch_all = 1;
                    ch->catch_all_addr = read_uleb128(&cur, end);
                }
            }
        }
    }
    return 0;
}

const char *dex_proto_get_sig(dex_file_t *dex, uint32_t proto_idx) {
    if (!dex || proto_idx >= dex->proto_count) return "()V";
    dex_proto_t *pr = &dex->protos[proto_idx];
    if (pr->sig) return pr->sig;

    const char *ret_desc = pr->ret_desc ? pr->ret_desc : "V";
    size_t sig_len = 2 + strlen(ret_desc);

    if (pr->params_off > 0 && (size_t)pr->params_off + 4 <= dex->raw_size) {
        uint32_t pcnt = rd32(dex->raw + pr->params_off);
        if ((size_t)pr->params_off + 4 + (size_t)pcnt * 2 <= dex->raw_size) {
            pr->param_count = pcnt;
            pr->param_descs = (const char **)calloc(pcnt ? pcnt : 1, sizeof(const char *));
            for (uint32_t k = 0; k < pcnt; k++) {
                uint16_t tidx = rd16(dex->raw + pr->params_off + 4 + k * 2);
                const char *td = (tidx < dex->type_count) ? dex->types[tidx] : "Ljava/lang/Object;";
                if (pr->param_descs) pr->param_descs[k] = td;
                sig_len += strlen(td);
            }
        }
    }

    pr->sig = (char *)malloc(sig_len + 1);
    if (!pr->sig) return "()V";

    char *w = pr->sig;
    *w++ = '(';
    if (pr->param_descs) {
        for (uint32_t k = 0; k < pr->param_count; k++) {
            size_t l = strlen(pr->param_descs[k]);
            memcpy(w, pr->param_descs[k], l);
            w += l;
        }
    }
    *w++ = ')';
    size_t rl = strlen(ret_desc);
    memcpy(w, ret_desc, rl);
    w[rl] = '\0';
    return pr->sig;
}

const char *dex_method_get_sig(dex_file_t *dex, uint32_t method_idx) {
    if (!dex || method_idx >= dex->method_count) return "()V";
    dex_method_id_t *m = &dex->methods[method_idx];
    if (!m->sig) {
        m->sig = dex_proto_get_sig(dex, m->proto_idx);
    }
    return m->sig ? m->sig : "()V";
}

dex_class_def_t *dex_find_class(dex_file_t *dex, const char *class_desc) {
    if (!dex || !class_desc || dex->class_count == 0) return NULL;
    if (dex->class_hash && dex->class_hash_cap > 0) {
        size_t mask = dex->class_hash_cap - 1;
        size_t slot = fnv1a_cstr(class_desc) & mask;
        while (dex->class_hash[slot] != 0) {
            uint32_t idx = dex->class_hash[slot] - 1;
            if (strcmp(dex->classes[idx].class_desc, class_desc) == 0) {
                return &dex->classes[idx];
            }
            slot = (slot + 1) & mask;
        }
        return NULL;
    }
    for (uint32_t c = 0; c < dex->class_count; c++) {
        if (strcmp(dex->classes[c].class_desc, class_desc) == 0) {
            return &dex->classes[c];
        }
    }
    return NULL;
}

int dex_ensure_class_loaded(dex_class_def_t *c) {
    if (!c || !c->dex) return -1;
    if (c->data_loaded) return 0;
    c->data_loaded = 1;

    dex_file_t *dex = c->dex;
    const uint8_t *end = dex->raw + dex->raw_size;
    dex->loaded_class_count++;

    /* Parse implemented interfaces type_list if present */
    if (c->interfaces_off > 0 && (size_t)c->interfaces_off + 4 <= dex->raw_size) {
        uint32_t icnt = rd32(dex->raw + c->interfaces_off);
        if (icnt > 0 && icnt < 1024 &&
            (size_t)c->interfaces_off + 4 + (size_t)icnt * 2 <= dex->raw_size) {
            c->interfaces = (const char **)calloc(icnt, sizeof(const char *));
            if (c->interfaces) {
                c->interface_count = icnt;
                for (uint32_t k = 0; k < icnt; k++) {
                    uint16_t tidx = rd16(dex->raw + c->interfaces_off + 4 + k * 2);
                    c->interfaces[k] = (tidx < dex->type_count) ? dex->types[tidx] : "";
                }
            }
        }
    }

    if (c->class_data_off == 0 || c->class_data_off >= dex->raw_size) {
        return 0;
    }

    const uint8_t *p = dex->raw + c->class_data_off;
    uint32_t sf_cnt = read_uleb128(&p, end);
    uint32_t if_cnt = read_uleb128(&p, end);
    uint32_t dm_cnt = read_uleb128(&p, end);
    uint32_t vm_cnt = read_uleb128(&p, end);

    /* Guard against corrupt huge counts */
    if (sf_cnt > 65535 || if_cnt > 65535 || dm_cnt > 65535 || vm_cnt > 65535) {
        return -1;
    }

    if (sf_cnt > 0) {
        c->static_fields = (dex_encoded_field_t *)calloc(sf_cnt, sizeof(dex_encoded_field_t));
        if (c->static_fields) c->static_field_count = sf_cnt;
        uint32_t fidx = 0;
        for (uint32_t k = 0; k < sf_cnt && p < end; k++) {
            fidx += read_uleb128(&p, end);
            uint32_t flags = read_uleb128(&p, end);
            if (c->static_fields) {
                c->static_fields[k].field_idx = fidx;
                c->static_fields[k].access_flags = flags;
                if (fidx < dex->field_count) {
                    c->static_fields[k].name = dex->fields[fidx].name;
                    c->static_fields[k].type_desc = dex->fields[fidx].type_desc;
                }
            }
        }
    }

    if (if_cnt > 0) {
        c->instance_fields = (dex_encoded_field_t *)calloc(if_cnt, sizeof(dex_encoded_field_t));
        if (c->instance_fields) c->instance_field_count = if_cnt;
        uint32_t fidx = 0;
        for (uint32_t k = 0; k < if_cnt && p < end; k++) {
            fidx += read_uleb128(&p, end);
            uint32_t flags = read_uleb128(&p, end);
            if (c->instance_fields) {
                c->instance_fields[k].field_idx = fidx;
                c->instance_fields[k].access_flags = flags;
                if (fidx < dex->field_count) {
                    c->instance_fields[k].name = dex->fields[fidx].name;
                    c->instance_fields[k].type_desc = dex->fields[fidx].type_desc;
                }
            }
        }
    }

    if (dm_cnt > 0) {
        c->direct_methods = (dex_encoded_method_t *)calloc(dm_cnt, sizeof(dex_encoded_method_t));
        if (c->direct_methods) c->direct_method_count = dm_cnt;
        uint32_t midx = 0;
        for (uint32_t k = 0; k < dm_cnt && p < end; k++) {
            midx += read_uleb128(&p, end);
            uint32_t flags = read_uleb128(&p, end);
            uint32_t coff = read_uleb128(&p, end);
            if (c->direct_methods) {
                dex_encoded_method_t *em = &c->direct_methods[k];
                em->method_idx = midx;
                em->access_flags = flags;
                em->code_off = coff;
                em->has_code = (coff != 0) ? 1 : 0;
                em->code_loaded = 0;
                em->dex = dex;
                if (midx < dex->method_count) {
                    em->class_desc = dex->methods[midx].class_desc;
                    em->name = dex->methods[midx].name;
                    em->sig = dex_method_get_sig(dex, midx);
                    em->ret_desc = dex->methods[midx].ret_desc;
                }
            }
        }
    }

    if (vm_cnt > 0) {
        c->virtual_methods = (dex_encoded_method_t *)calloc(vm_cnt, sizeof(dex_encoded_method_t));
        if (c->virtual_methods) c->virtual_method_count = vm_cnt;
        uint32_t midx = 0;
        for (uint32_t k = 0; k < vm_cnt && p < end; k++) {
            midx += read_uleb128(&p, end);
            uint32_t flags = read_uleb128(&p, end);
            uint32_t coff = read_uleb128(&p, end);
            if (c->virtual_methods) {
                dex_encoded_method_t *em = &c->virtual_methods[k];
                em->method_idx = midx;
                em->access_flags = flags;
                em->code_off = coff;
                em->has_code = (coff != 0) ? 1 : 0;
                em->code_loaded = 0;
                em->dex = dex;
                if (midx < dex->method_count) {
                    em->class_desc = dex->methods[midx].class_desc;
                    em->name = dex->methods[midx].name;
                    em->sig = dex_method_get_sig(dex, midx);
                    em->ret_desc = dex->methods[midx].ret_desc;
                }
            }
        }
    }

    return 0;
}

int dex_ensure_method_code(dex_encoded_method_t *em) {
    if (!em || !em->dex || em->code_off == 0) return -1;
    if (em->code_loaded) return em->has_code ? 0 : -1;
    em->code_loaded = 1;
    if (parse_code_item(em->dex, em->code_off, &em->code) == 0) {
        em->has_code = 1;
        return 0;
    }
    em->has_code = 0;
    return -1;
}

dex_file_t *dex_parse_buffer(const uint8_t *data, size_t size, char *errbuf, size_t errbuf_sz) {
    if (!data || size < 112) {
        set_err(errbuf, errbuf_sz, "dex: buffer too small (< 112 bytes)");
        return NULL;
    }

    if (memcmp(data, "dex\n", 4) != 0 || data[7] != '\0') {
        set_err(errbuf, errbuf_sz, "dex: invalid magic header");
        return NULL;
    }
    /* Accept DEX v035, v037 (Android 7.1.2 API 25), v038, v039, v040 */
    int ver_ok = (data[4] == '0' &&
                  ((data[5] == '3' && (data[6] == '5' || data[6] == '7' ||
                                       data[6] == '8' || data[6] == '9')) ||
                   (data[5] == '4' && data[6] == '0')));
    if (!ver_ok) {
        if (errbuf && errbuf_sz > 0) {
            snprintf(errbuf, errbuf_sz, "dex: unsupported version '%.3s'", (const char *)(data + 4));
        }
        return NULL;
    }

    uint32_t file_size = rd32(data + 32);
    uint32_t header_size = rd32(data + 36);
    uint32_t endian_tag = rd32(data + 40);
    if (header_size != 0x70 || endian_tag != 0x12345678U || file_size > size) {
        set_err(errbuf, errbuf_sz, "dex: invalid header_size / endian_tag / file_size");
        return NULL;
    }

    dex_file_t *dex = (dex_file_t *)calloc(1, sizeof(dex_file_t));
    if (!dex) {
        set_err(errbuf, errbuf_sz, "dex: OOM");
        return NULL;
    }
    dex->raw = (uint8_t *)malloc((size_t)file_size + 1);
    if (!dex->raw) {
        free(dex);
        set_err(errbuf, errbuf_sz, "dex: OOM copying buffer");
        return NULL;
    }
    memcpy(dex->raw, data, file_size);
    dex->raw[file_size] = '\0'; /* safety sentinel for zero-copy MUTF-8 strings */
    dex->raw_size = file_size;
    snprintf(dex->version, sizeof(dex->version), "%.3s", (const char *)(data + 4));

    uint32_t string_ids_size = rd32(data + 56);
    uint32_t string_ids_off  = rd32(data + 60);
    uint32_t type_ids_size   = rd32(data + 64);
    uint32_t type_ids_off    = rd32(data + 68);
    uint32_t proto_ids_size  = rd32(data + 72);
    uint32_t proto_ids_off   = rd32(data + 76);
    uint32_t field_ids_size  = rd32(data + 80);
    uint32_t field_ids_off   = rd32(data + 84);
    uint32_t method_ids_size = rd32(data + 88);
    uint32_t method_ids_off  = rd32(data + 92);
    uint32_t class_defs_size = rd32(data + 96);
    uint32_t class_defs_off  = rd32(data + 100);

    const uint8_t *end = dex->raw + dex->raw_size;

    /* 1. string_ids (zero-copy pointers into dex->raw) */
    if (string_ids_size > 0) {
        if ((size_t)string_ids_off + (size_t)string_ids_size * 4 > dex->raw_size) {
            dex_file_free(dex);
            set_err(errbuf, errbuf_sz, "dex: string_ids out of bounds");
            return NULL;
        }
        dex->strings = (const char **)calloc(string_ids_size, sizeof(const char *));
        if (!dex->strings) { dex_file_free(dex); return NULL; }
        dex->string_count = string_ids_size;

        for (uint32_t i = 0; i < string_ids_size; i++) {
            uint32_t sdata_off = rd32(dex->raw + string_ids_off + i * 4);
            if (sdata_off >= dex->raw_size) {
                dex->strings[i] = "";
                continue;
            }
            const uint8_t *p = dex->raw + sdata_off;
            (void)read_uleb128(&p, end); /* utf16_size */
            dex->strings[i] = (p < end) ? (const char *)p : "";
        }
    }

    /* 2. type_ids */
    if (type_ids_size > 0) {
        if ((size_t)type_ids_off + (size_t)type_ids_size * 4 > dex->raw_size) {
            dex_file_free(dex);
            set_err(errbuf, errbuf_sz, "dex: type_ids out of bounds");
            return NULL;
        }
        dex->types = (const char **)calloc(type_ids_size, sizeof(const char *));
        if (!dex->types) { dex_file_free(dex); return NULL; }
        dex->type_count = type_ids_size;
        for (uint32_t i = 0; i < type_ids_size; i++) {
            uint32_t sidx = rd32(dex->raw + type_ids_off + i * 4);
            dex->types[i] = (sidx < dex->string_count && dex->strings[sidx])
                            ? dex->strings[sidx] : "";
        }
    }

    /* 3. proto_ids (lazy signature formatting) */
    if (proto_ids_size > 0) {
        if ((size_t)proto_ids_off + (size_t)proto_ids_size * 12 > dex->raw_size) {
            dex_file_free(dex);
            set_err(errbuf, errbuf_sz, "dex: proto_ids out of bounds");
            return NULL;
        }
        dex->protos = (dex_proto_t *)calloc(proto_ids_size, sizeof(dex_proto_t));
        if (!dex->protos) { dex_file_free(dex); return NULL; }
        dex->proto_count = proto_ids_size;

        for (uint32_t i = 0; i < proto_ids_size; i++) {
            const uint8_t *pp = dex->raw + proto_ids_off + i * 12;
            uint32_t shorty_idx = rd32(pp + 0);
            uint32_t ret_idx = rd32(pp + 4);
            uint32_t params_off = rd32(pp + 8);
            dex_proto_t *pr = &dex->protos[i];
            pr->shorty = (shorty_idx < dex->string_count) ? dex->strings[shorty_idx] : "";
            pr->ret_desc = (ret_idx < dex->type_count) ? dex->types[ret_idx] : "V";
            pr->params_off = params_off;
        }
    }

    /* 4. field_ids */
    if (field_ids_size > 0) {
        if ((size_t)field_ids_off + (size_t)field_ids_size * 8 > dex->raw_size) {
            dex_file_free(dex);
            set_err(errbuf, errbuf_sz, "dex: field_ids out of bounds");
            return NULL;
        }
        dex->fields = (dex_field_id_t *)calloc(field_ids_size, sizeof(dex_field_id_t));
        if (!dex->fields) { dex_file_free(dex); return NULL; }
        dex->field_count = field_ids_size;
        for (uint32_t i = 0; i < field_ids_size; i++) {
            const uint8_t *fp = dex->raw + field_ids_off + i * 8;
            dex_field_id_t *f = &dex->fields[i];
            f->class_idx = rd16(fp + 0);
            f->type_idx = rd16(fp + 2);
            f->name_idx = rd32(fp + 4);
            f->class_desc = (f->class_idx < dex->type_count) ? dex->types[f->class_idx] : "";
            f->type_desc  = (f->type_idx < dex->type_count) ? dex->types[f->type_idx] : "";
            f->name       = (f->name_idx < dex->string_count) ? dex->strings[f->name_idx] : "";
        }
    }

    /* 5. method_ids (sig resolved lazily via dex_method_get_sig) */
    if (method_ids_size > 0) {
        if ((size_t)method_ids_off + (size_t)method_ids_size * 8 > dex->raw_size) {
            dex_file_free(dex);
            set_err(errbuf, errbuf_sz, "dex: method_ids out of bounds");
            return NULL;
        }
        dex->methods = (dex_method_id_t *)calloc(method_ids_size, sizeof(dex_method_id_t));
        if (!dex->methods) { dex_file_free(dex); return NULL; }
        dex->method_count = method_ids_size;
        for (uint32_t i = 0; i < method_ids_size; i++) {
            const uint8_t *mp = dex->raw + method_ids_off + i * 8;
            dex_method_id_t *m = &dex->methods[i];
            m->class_idx = rd16(mp + 0);
            m->proto_idx = rd16(mp + 2);
            m->name_idx = rd32(mp + 4);
            m->class_desc = (m->class_idx < dex->type_count) ? dex->types[m->class_idx] : "";
            m->name       = (m->name_idx < dex->string_count) ? dex->strings[m->name_idx] : "";
            m->sig        = NULL;
            m->ret_desc   = (m->proto_idx < dex->proto_count)
                            ? dex->protos[m->proto_idx].ret_desc : "V";
        }
    }

    /* 6. class_defs headers ONLY (class_data_item & code_item parsed lazily on demand) */
    if (class_defs_size > 0) {
        if ((size_t)class_defs_off + (size_t)class_defs_size * 32 > dex->raw_size) {
            dex_file_free(dex);
            set_err(errbuf, errbuf_sz, "dex: class_defs out of bounds");
            return NULL;
        }
        dex->classes = (dex_class_def_t *)calloc(class_defs_size, sizeof(dex_class_def_t));
        if (!dex->classes) { dex_file_free(dex); return NULL; }
        dex->class_count = class_defs_size;

        size_t hcap = 16;
        while (hcap < (size_t)class_defs_size * 2) hcap <<= 1;
        dex->class_hash = (uint32_t *)calloc(hcap, sizeof(uint32_t));
        if (dex->class_hash) dex->class_hash_cap = hcap;
        size_t mask = hcap - 1;

        for (uint32_t i = 0; i < class_defs_size; i++) {
            const uint8_t *cp = dex->raw + class_defs_off + i * 32;
            dex_class_def_t *c = &dex->classes[i];
            c->dex = dex;
            c->class_idx = rd32(cp + 0);
            c->access_flags = rd32(cp + 4);
            c->superclass_idx = rd32(cp + 8);
            c->interfaces_off = rd32(cp + 12);
            c->class_data_off = rd32(cp + 24);
            c->static_values_off = rd32(cp + 28);

            c->class_desc = (c->class_idx < dex->type_count) ? dex->types[c->class_idx] : "";
            c->super_desc = (c->superclass_idx != 0xFFFFFFFFU && c->superclass_idx < dex->type_count)
                            ? dex->types[c->superclass_idx] : "Ljava/lang/Object;";

            if (dex->class_hash && c->class_desc[0] != '\0') {
                size_t slot = fnv1a_cstr(c->class_desc) & mask;
                while (dex->class_hash[slot] != 0) slot = (slot + 1) & mask;
                dex->class_hash[slot] = i + 1;
            }
        }
    }

    return dex;
}

static uint64_t read_le_uint_var(const uint8_t **pp, const uint8_t *end, int nbytes) {
    uint64_t v = 0;
    for (int i = 0; i < nbytes && *pp < end; i++) {
        v |= (uint64_t)(*(*pp)++) << (i * 8);
    }
    return v;
}

static int64_t read_le_sint_var(const uint8_t **pp, const uint8_t *end, int nbytes) {
    uint64_t v = read_le_uint_var(pp, end, nbytes);
    if (nbytes > 0 && nbytes < 8) {
        uint64_t sign_bit = 1ULL << (nbytes * 8 - 1);
        if (v & sign_bit) {
            v |= (~0ULL << (nbytes * 8));
        }
    }
    return (int64_t)v;
}

void dex_init_static_values(art_vm_t *vm, dex_class_def_t *cls) {
    if (!vm || !cls || cls->static_values_off == 0 || !cls->dex) return;
    if (cls->static_values_off >= cls->dex->raw_size) return;
    if (dex_ensure_class_loaded(cls) != 0) return;

    const uint8_t *p = cls->dex->raw + cls->static_values_off;
    const uint8_t *end = cls->dex->raw + cls->dex->raw_size;
    uint32_t count = read_uleb128(&p, end);

    for (uint32_t i = 0; i < count && i < cls->static_field_count && p < end; i++) {
        uint8_t hdr = *p++;
        uint8_t vtype = hdr & 0x1FU;
        int varg = (hdr >> 5) & 0x07;
        art_value_t val = art_val_void();

        switch (vtype) {
            case 0x00: /* VALUE_BYTE */
                val = art_val_int((int8_t)(p < end ? *p++ : 0));
                break;
            case 0x02: /* VALUE_SHORT */
            case 0x04: /* VALUE_INT */
                val = art_val_int((int32_t)read_le_sint_var(&p, end, varg + 1));
                break;
            case 0x03: /* VALUE_CHAR */
                val = art_val_int((int32_t)read_le_uint_var(&p, end, varg + 1));
                break;
            case 0x06: /* VALUE_LONG */
                val = art_val_long(read_le_sint_var(&p, end, varg + 1));
                break;
            case 0x10: { /* VALUE_FLOAT */
                uint32_t raw = 0;
                int nb = varg + 1;
                for (int b = 0; b < nb && p < end; b++) {
                    raw |= (uint32_t)(*p++) << ((4 - nb + b) * 8);
                }
                float f = 0.0f;
                memcpy(&f, &raw, sizeof(f));
                val = art_val_float(f);
                break;
            }
            case 0x11: { /* VALUE_DOUBLE */
                uint64_t raw = 0;
                int nb = varg + 1;
                for (int b = 0; b < nb && p < end; b++) {
                    raw |= (uint64_t)(*p++) << ((8 - nb + b) * 8);
                }
                double d = 0.0;
                memcpy(&d, &raw, sizeof(d));
                val = art_val_double(d);
                break;
            }
            case 0x17: { /* VALUE_STRING */
                uint32_t sidx = (uint32_t)read_le_uint_var(&p, end, varg + 1);
                const char *s = (sidx < cls->dex->string_count) ? cls->dex->strings[sidx] : "";
                val = art_val_obj(art_vm_new_string(vm, s));
                break;
            }
            case 0x1e: /* VALUE_NULL */
                val = art_val_obj(NULL);
                break;
            case 0x1f: /* VALUE_BOOLEAN */
                val = art_val_int(varg ? 1 : 0);
                break;
            default:
                /* Skip unsupported encoded value cleanly by stopping */
                return;
        }
        if (cls->static_fields[i].name) {
            art_vm_set_static_field(vm, cls->class_desc, cls->static_fields[i].name, val);
        }
    }
}

static void free_code_item(dex_code_item_t *ci) {
    if (!ci) return;
    free(ci->tries);
    if (ci->handlers) {
        for (size_t i = 0; i < ci->handler_count; i++) {
            free(ci->handlers[i].pairs);
        }
        free(ci->handlers);
    }
}

void dex_file_free(dex_file_t *dex) {
    if (!dex) return;
    free((void *)dex->strings);
    free(dex->types);
    if (dex->protos) {
        for (uint32_t i = 0; i < dex->proto_count; i++) {
            free(dex->protos[i].sig);
            free(dex->protos[i].param_descs);
        }
        free(dex->protos);
    }
    free(dex->fields);
    free(dex->methods);
    free(dex->class_hash);
    if (dex->classes) {
        for (uint32_t i = 0; i < dex->class_count; i++) {
            dex_class_def_t *c = &dex->classes[i];
            if (!c->data_loaded) continue;
            free((void *)c->interfaces);
            free(c->static_fields);
            free(c->instance_fields);
            for (size_t k = 0; k < c->direct_method_count; k++) {
                if (c->direct_methods[k].code_loaded) {
                    free_code_item(&c->direct_methods[k].code);
                }
            }
            free(c->direct_methods);
            for (size_t k = 0; k < c->virtual_method_count; k++) {
                if (c->virtual_methods[k].code_loaded) {
                    free_code_item(&c->virtual_methods[k].code);
                }
            }
            free(c->virtual_methods);
        }
        free(dex->classes);
    }
    free(dex->raw);
    free(dex);
}
