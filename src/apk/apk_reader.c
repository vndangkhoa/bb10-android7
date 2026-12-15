#include "apk_reader.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <zlib.h>

#define ZIP_SIG_LOCAL   0x04034b50U
#define ZIP_SIG_CENTRAL 0x02014b50U
#define ZIP_SIG_EOCD    0x06054b50U

struct apk_archive {
    char path[512];
    apk_entry_t *entries;
    size_t entry_count;
};

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void set_err(char *errbuf, size_t errbuf_sz, const char *msg) {
    if (errbuf && errbuf_sz > 0) {
        snprintf(errbuf, errbuf_sz, "%s", msg ? msg : "unknown error");
    }
}

static int ensure_dir_recursive(const char *dir) {
    char tmp[512];
    size_t len;
    if (!dir || !*dir) return -1;
    len = strlen(dir);
    if (len >= sizeof(tmp)) return -1;
    memcpy(tmp, dir, len + 1);
    while (len > 1 && tmp[len - 1] == '/') {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

apk_archive_t *apk_open(const char *apk_path, char *errbuf, size_t errbuf_sz) {
    if (!apk_path || !*apk_path) {
        set_err(errbuf, errbuf_sz, "apk_open: empty path");
        return NULL;
    }

    FILE *fp = fopen(apk_path, "rb");
    if (!fp) {
        if (errbuf && errbuf_sz > 0) {
            snprintf(errbuf, errbuf_sz, "apk_open: cannot open '%s': %s",
                     apk_path, strerror(errno));
        }
        return NULL;
    }

    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        set_err(errbuf, errbuf_sz, "apk_open: fseek failed");
        return NULL;
    }
    long file_sz_l = ftell(fp);
    if (file_sz_l < 22) {
        fclose(fp);
        set_err(errbuf, errbuf_sz, "apk_open: file too small to be ZIP/APK");
        return NULL;
    }
    size_t file_sz = (size_t)file_sz_l;

    /* Locate End of Central Directory (EOCD) within last 65557 bytes */
    size_t scan_sz = file_sz < 65557 ? file_sz : 65557;
    uint8_t *tail = (uint8_t *)malloc(scan_sz);
    if (!tail) {
        fclose(fp);
        set_err(errbuf, errbuf_sz, "apk_open: OOM");
        return NULL;
    }
    if (fseek(fp, (long)(file_sz - scan_sz), SEEK_SET) != 0 ||
        fread(tail, 1, scan_sz, fp) != scan_sz) {
        free(tail);
        fclose(fp);
        set_err(errbuf, errbuf_sz, "apk_open: read tail failed");
        return NULL;
    }

    long eocd_pos = -1;
    for (long i = (long)scan_sz - 22; i >= 0; i--) {
        if (rd_u32(tail + i) == ZIP_SIG_EOCD) {
            uint16_t comment_len = rd_u16(tail + i + 20);
            if ((size_t)i + 22 + comment_len == scan_sz) {
                eocd_pos = i;
                break;
            }
        }
    }
    if (eocd_pos < 0) {
        free(tail);
        fclose(fp);
        set_err(errbuf, errbuf_sz, "apk_open: EOCD signature not found");
        return NULL;
    }

    uint16_t total_entries = rd_u16(tail + eocd_pos + 10);
    uint32_t cd_size = rd_u32(tail + eocd_pos + 12);
    uint32_t cd_offset = rd_u32(tail + eocd_pos + 16);
    free(tail);

    if ((size_t)cd_offset + (size_t)cd_size > file_sz) {
        fclose(fp);
        set_err(errbuf, errbuf_sz, "apk_open: central directory out of bounds");
        return NULL;
    }

    uint8_t *cd = (uint8_t *)malloc(cd_size > 0 ? cd_size : 1);
    if (!cd) {
        fclose(fp);
        set_err(errbuf, errbuf_sz, "apk_open: OOM reading CD");
        return NULL;
    }
    if (cd_size > 0) {
        if (fseek(fp, (long)cd_offset, SEEK_SET) != 0 ||
            fread(cd, 1, cd_size, fp) != cd_size) {
            free(cd);
            fclose(fp);
            set_err(errbuf, errbuf_sz, "apk_open: failed to read central directory");
            return NULL;
        }
    }
    fclose(fp);

    apk_archive_t *apk = (apk_archive_t *)calloc(1, sizeof(apk_archive_t));
    if (!apk) {
        free(cd);
        set_err(errbuf, errbuf_sz, "apk_open: OOM allocating archive");
        return NULL;
    }
    snprintf(apk->path, sizeof(apk->path), "%s", apk_path);

    if (total_entries > 0) {
        apk->entries = (apk_entry_t *)calloc(total_entries, sizeof(apk_entry_t));
        if (!apk->entries) {
            free(cd);
            free(apk);
            set_err(errbuf, errbuf_sz, "apk_open: OOM allocating entries");
            return NULL;
        }
    }

    size_t pos = 0;
    size_t parsed = 0;
    while (pos + 46 <= cd_size && parsed < total_entries) {
        if (rd_u32(cd + pos) != ZIP_SIG_CENTRAL) {
            break;
        }
        uint16_t method = rd_u16(cd + pos + 10);
        uint32_t crc = rd_u32(cd + pos + 16);
        uint32_t comp_sz = rd_u32(cd + pos + 20);
        uint32_t uncomp_sz = rd_u32(cd + pos + 24);
        uint16_t name_len = rd_u16(cd + pos + 28);
        uint16_t extra_len = rd_u16(cd + pos + 30);
        uint16_t comment_len = rd_u16(cd + pos + 32);
        uint32_t local_off = rd_u32(cd + pos + 42);

        if (pos + 46 + name_len + extra_len + comment_len > cd_size) {
            break;
        }

        apk_entry_t *e = &apk->entries[parsed];
        size_t copy_len = name_len < (sizeof(e->name) - 1) ? name_len : (sizeof(e->name) - 1);
        memcpy(e->name, cd + pos + 46, copy_len);
        e->name[copy_len] = '\0';
        e->method = method;
        e->crc32 = crc;
        e->compressed_size = comp_sz;
        e->uncompressed_size = uncomp_sz;
        e->local_header_offset = local_off;
        parsed++;

        pos += 46 + name_len + extra_len + comment_len;
    }

    apk->entry_count = parsed;
    free(cd);
    return apk;
}

void apk_close(apk_archive_t *apk) {
    if (!apk) return;
    free(apk->entries);
    free(apk);
}

const char *apk_get_path(const apk_archive_t *apk) {
    return apk ? apk->path : NULL;
}

size_t apk_entry_count(const apk_archive_t *apk) {
    return apk ? apk->entry_count : 0;
}

const apk_entry_t *apk_entry_at(const apk_archive_t *apk, size_t idx) {
    if (!apk || idx >= apk->entry_count) return NULL;
    return &apk->entries[idx];
}

const apk_entry_t *apk_find_entry(const apk_archive_t *apk, const char *name) {
    if (!apk || !name) return NULL;
    for (size_t i = 0; i < apk->entry_count; i++) {
        if (strcmp(apk->entries[i].name, name) == 0) {
            return &apk->entries[i];
        }
    }
    return NULL;
}

int apk_read_entry(const apk_archive_t *apk, const char *name,
                   uint8_t **out_data, size_t *out_size) {
    if (!apk || !name || !out_data || !out_size) return -1;
    *out_data = NULL;
    *out_size = 0;

    const apk_entry_t *e = apk_find_entry(apk, name);
    if (!e) return -1;

    FILE *fp = fopen(apk->path, "rb");
    if (!fp) return -1;

    uint8_t lhdr[30];
    if (fseek(fp, (long)e->local_header_offset, SEEK_SET) != 0 ||
        fread(lhdr, 1, sizeof(lhdr), fp) != sizeof(lhdr) ||
        rd_u32(lhdr) != ZIP_SIG_LOCAL) {
        fclose(fp);
        return -1;
    }

    uint16_t l_name_len = rd_u16(lhdr + 26);
    uint16_t l_extra_len = rd_u16(lhdr + 28);
    if (fseek(fp, (long)(l_name_len + l_extra_len), SEEK_CUR) != 0) {
        fclose(fp);
        return -1;
    }

    uint8_t *out = (uint8_t *)malloc((size_t)e->uncompressed_size + 1);
    if (!out) {
        fclose(fp);
        return -1;
    }

    if (e->method == 0) {
        /* Stored */
        if (e->uncompressed_size > 0 &&
            fread(out, 1, e->uncompressed_size, fp) != e->uncompressed_size) {
            free(out);
            fclose(fp);
            return -1;
        }
        out[e->uncompressed_size] = '\0';
        fclose(fp);
        *out_data = out;
        *out_size = e->uncompressed_size;
        return 0;
    } else if (e->method == 8) {
        /* Deflate (raw RFC 1951 stream, windowBits = -MAX_WBITS) */
        uint8_t *comp = (uint8_t *)malloc(e->compressed_size > 0 ? e->compressed_size : 1);
        if (!comp) {
            free(out);
            fclose(fp);
            return -1;
        }
        if (e->compressed_size > 0 &&
            fread(comp, 1, e->compressed_size, fp) != e->compressed_size) {
            free(comp);
            free(out);
            fclose(fp);
            return -1;
        }
        fclose(fp);

        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        zs.next_in = comp;
        zs.avail_in = (uInt)e->compressed_size;
        zs.next_out = out;
        zs.avail_out = (uInt)e->uncompressed_size;

        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
            free(comp);
            free(out);
            return -1;
        }
        int zrc = inflate(&zs, Z_FINISH);
        size_t total_out = (size_t)zs.total_out;
        inflateEnd(&zs);
        free(comp);

        if (zrc != Z_STREAM_END && !(zrc == Z_OK && total_out == e->uncompressed_size)) {
            free(out);
            return -1;
        }
        out[total_out] = '\0';
        *out_data = out;
        *out_size = total_out;
        return 0;
    }

    free(out);
    fclose(fp);
    return -1;
}

int apk_extract_entry(const apk_archive_t *apk, const char *name, const char *dest_path) {
    uint8_t *buf = NULL;
    size_t sz = 0;
    if (!dest_path || apk_read_entry(apk, name, &buf, &sz) != 0) {
        return -1;
    }

    FILE *fp = fopen(dest_path, "wb");
    if (!fp) {
        free(buf);
        return -1;
    }
    int ok = (sz == 0 || fwrite(buf, 1, sz, fp) == sz);
    fclose(fp);
    free(buf);
    return ok ? 0 : -1;
}

const char *apk_host_abi(void) {
#if defined(__arm__) || defined(__ARM_ARCH)
    return "armeabi-v7a";
#elif defined(__i386__) || defined(__X86__) || defined(__x86_64__)
    return "x86";
#else
    return "armeabi-v7a";
#endif
}

int apk_extract_native_libs(const apk_archive_t *apk,
                            const char *abi,
                            const char *dest_dir,
                            char (*out_paths)[512],
                            size_t max_paths,
                            size_t *out_count) {
    if (out_count) *out_count = 0;
    if (!apk || !dest_dir || !*dest_dir) return -1;

    if (!abi || !*abi) {
        abi = apk_host_abi();
    }

    if (ensure_dir_recursive(dest_dir) != 0) {
        return -1;
    }

    char prefix[128];
    snprintf(prefix, sizeof(prefix), "lib/%s/", abi);
    size_t prefix_len = strlen(prefix);

    size_t extracted = 0;
    for (size_t i = 0; i < apk->entry_count; i++) {
        const char *ename = apk->entries[i].name;
        if (strncmp(ename, prefix, prefix_len) != 0) continue;
        const char *base = ename + prefix_len;
        if (!*base || strchr(base, '/') != NULL) continue;
        size_t blen = strlen(base);
        if (blen < 4 || strcmp(base + blen - 3, ".so") != 0) continue;

        char dst[512];
        snprintf(dst, sizeof(dst), "%s/%s", dest_dir, base);
        if (apk_extract_entry(apk, ename, dst) != 0) {
            return -1;
        }
        chmod(dst, 0755);
        if (out_paths && extracted < max_paths) {
            snprintf(out_paths[extracted], 512, "%s", dst);
        }
        extracted++;
    }

    if (out_count) *out_count = extracted;
    return 0;
}

int apk_count_dex_files(const apk_archive_t *apk) {
    if (!apk) return 0;
    int count = 0;
    for (int idx = 0; idx < 64; idx++) {
        char name[32];
        if (idx == 0) {
            snprintf(name, sizeof(name), "classes.dex");
        } else {
            snprintf(name, sizeof(name), "classes%d.dex", idx + 1);
        }
        if (apk_find_entry(apk, name) != NULL) {
            count++;
        } else {
            break;
        }
    }
    return count;
}

int apk_read_dex_index(const apk_archive_t *apk, int dex_index,
                       uint8_t **out_data, size_t *out_size) {
    if (!apk || dex_index < 0) return -1;
    char name[32];
    if (dex_index == 0) {
        snprintf(name, sizeof(name), "classes.dex");
    } else {
        snprintf(name, sizeof(name), "classes%d.dex", dex_index + 1);
    }
    return apk_read_entry(apk, name, out_data, out_size);
}

int apk_read_asset(const apk_archive_t *apk, const char *asset_rel_path,
                   uint8_t **out_data, size_t *out_size) {
    if (!apk || !asset_rel_path) return -1;
    char full[300];
    if (strncmp(asset_rel_path, "assets/", 7) == 0) {
        snprintf(full, sizeof(full), "%s", asset_rel_path);
    } else {
        snprintf(full, sizeof(full), "assets/%s", asset_rel_path);
    }
    return apk_read_entry(apk, full, out_data, out_size);
}

int apk_parse_manifest(const apk_archive_t *apk,
                       apk_manifest_t *out_manifest,
                       char *errbuf, size_t errbuf_sz) {
    if (!apk || !out_manifest) {
        set_err(errbuf, errbuf_sz, "apk_parse_manifest: invalid arguments");
        return -1;
    }

    uint8_t *arsc_buf = NULL;
    size_t arsc_sz = 0;
    apk_resources_t *res = NULL;
    if (apk_read_entry(apk, "resources.arsc", &arsc_buf, &arsc_sz) == 0) {
        res = apk_resources_parse(arsc_buf, arsc_sz);
        free(arsc_buf);
    }

    uint8_t *axml_buf = NULL;
    size_t axml_sz = 0;
    if (apk_read_entry(apk, "AndroidManifest.xml", &axml_buf, &axml_sz) != 0) {
        apk_resources_free(res);
        set_err(errbuf, errbuf_sz, "apk_parse_manifest: AndroidManifest.xml missing");
        return -1;
    }

    int rc = apk_parse_axml_manifest(axml_buf, axml_sz, res, out_manifest, errbuf, errbuf_sz);
    free(axml_buf);
    apk_resources_free(res);
    return rc;
}

int apk_inspect_file(const char *apk_path,
                     apk_manifest_t *out_manifest,
                     char *errbuf, size_t errbuf_sz) {
    apk_archive_t *apk = apk_open(apk_path, errbuf, errbuf_sz);
    if (!apk) return -1;
    int rc = apk_parse_manifest(apk, out_manifest, errbuf, errbuf_sz);
    apk_close(apk);
    return rc;
}
