#ifndef BB10_APK_READER_H
#define BB10_APK_READER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APK_MAX_PERMISSIONS 64
#define APK_MAX_ACTIVITIES  32

typedef struct apk_archive apk_archive_t;
typedef struct apk_resources apk_resources_t;

typedef struct {
    char name[256];
    uint32_t compressed_size;
    uint32_t uncompressed_size;
    uint16_t method; /* 0 = stored, 8 = deflate */
    uint32_t crc32;
    uint32_t local_header_offset;
} apk_entry_t;

typedef struct {
    char name[256];
    char label[128];
    int is_launcher;
    int is_main;
    char target_activity[256];
    int is_alias;
    int enabled;
} apk_activity_info_t;

typedef struct {
    char package_name[256];
    char version_name[64];
    int32_t version_code;
    int32_t min_sdk_version;
    int32_t target_sdk_version;
    char app_label[128];
    uint32_t app_label_res_id;
    char main_activity[256]; /* fully qualified class name e.g. com.bb10.android7.demo.MainActivity */
    size_t activity_count;
    apk_activity_info_t activities[APK_MAX_ACTIVITIES];
    size_t permission_count;
    char permissions[APK_MAX_PERMISSIONS][128];
    uint32_t icon_res_id;
    char icon_path[256];
    /* Extended real-world APK metadata (AndroidManifest <application> & <activity-alias>) */
    char application_class[256];
    char main_activity_alias[256];
    size_t total_activity_count;
    size_t total_permission_count;
} apk_manifest_t;

/* --- ZIP / APK Archive API --- */

apk_archive_t *apk_open(const char *apk_path, char *errbuf, size_t errbuf_sz);
void apk_close(apk_archive_t *apk);
const char *apk_get_path(const apk_archive_t *apk);

size_t apk_entry_count(const apk_archive_t *apk);
const apk_entry_t *apk_entry_at(const apk_archive_t *apk, size_t idx);
const apk_entry_t *apk_find_entry(const apk_archive_t *apk, const char *name);

/* Reads an entry into a newly malloc'd buffer (extra NUL byte appended). Caller frees *out_data. */
int apk_read_entry(const apk_archive_t *apk, const char *name,
                   uint8_t **out_data, size_t *out_size);
int apk_extract_entry(const apk_archive_t *apk, const char *name, const char *dest_path);

/* --- resources.arsc Resolver --- */

apk_resources_t *apk_resources_parse(const uint8_t *data, size_t size);
apk_resources_t *apk_open_resources(const apk_archive_t *apk);
void apk_resources_free(apk_resources_t *res);
const char *apk_resources_get_string(const apk_resources_t *res, uint32_t res_id);
const char *apk_resources_get_by_name(const apk_resources_t *res,
                                      const char *type_name,
                                      const char *entry_name);
int apk_resources_get_raw(const apk_resources_t *res, uint32_t res_id,
                          uint8_t *out_type, uint32_t *out_data);
int apk_resources_get_color(const apk_resources_t *res, uint32_t res_id, uint32_t *out_argb);
float apk_resources_get_dimension(const apk_resources_t *res, uint32_t res_id, float density);
int apk_resources_find_id(const apk_resources_t *res,
                          const char *type_name,
                          const char *entry_name,
                          uint32_t *out_res_id);

/* Resolves the highest-resolution .png entry path for a resource ID directly from
 * resources.arsc (preferring xxxhdpi > xxhdpi > xhdpi > hdpi > mdpi > ldpi > any .png,
 * skipping .xml adaptive icons). Returns 0 on success, -1 if no .png found. */
int apk_resources_find_best_png(const uint8_t *arsc_data, size_t arsc_size,
                                uint32_t res_id,
                                char *out_path, size_t out_path_sz);

/* Extracts the highest-resolution launcher PNG icon from an APK into a newly malloc'd
 * buffer (caller frees *out_png). Resolves manifest->icon_res_id via resources.arsc first,
 * then falls back to scanning res/mipmap* and res/drawable* launcher/icon PNGs.
 * If out_entry_name is non-NULL, receives the chosen APK entry path.
 * Returns 0 on success, -1 if no valid PNG icon is present in the APK. */
int apk_extract_icon_png_mem(const apk_archive_t *apk,
                             const apk_manifest_t *manifest,
                             uint8_t **out_png,
                             size_t *out_size,
                             char *out_entry_name,
                             size_t out_entry_name_sz);

/* Extracts the highest-resolution launcher PNG icon from an APK and writes it to
 * out_png_path (creating parent directories if needed and setting mode 0644).
 * Returns 0 on success, -1 if no PNG icon exists or writing fails. */
int apk_extract_icon_png(const apk_archive_t *apk,
                         const apk_manifest_t *manifest,
                         const char *out_png_path);

/* --- Binary AXML Layout Tree Parser (src/apk/axml_layout.c) --- */

typedef struct axml_node {
    char tag[128];
    int32_t id;
    char text[256];
    int has_text;
    char hint[256];
    int has_hint;
    char on_click[96];
    int orientation; /* 0=horizontal, 1=vertical, -1=unset */
    int visibility;  /* 0=VISIBLE, 4=INVISIBLE, 8=GONE */
    int has_visibility;
    uint32_t bg_color;
    int has_bg_color;
    uint32_t text_color;
    int has_text_color;
    float text_size_sp;
    int pad_l;
    int pad_t;
    int pad_r;
    int pad_b;
    int has_padding;
    float layout_weight;
    int32_t layout_width;  /* -1=match_parent, -2=wrap_content, >0 dp */
    int32_t layout_height;
    int checked;
    int has_checked;
    int enabled;
    uint32_t include_layout_id;
    struct axml_node *parent;
    struct axml_node **children;
    size_t child_count;
    size_t child_cap;
} axml_node_t;

float apk_decode_complex_dimen(uint32_t data, int *out_unit);

axml_node_t *apk_parse_axml_layout(const uint8_t *axml_data, size_t axml_size,
                                   const apk_resources_t *res,
                                   char *errbuf, size_t errbuf_sz);

axml_node_t *apk_load_layout_by_id(const apk_archive_t *apk,
                                   const apk_resources_t *res,
                                   uint32_t layout_res_id,
                                   char *errbuf, size_t errbuf_sz);

void apk_axml_node_free(axml_node_t *root);

/* --- Binary AXML AndroidManifest.xml Parser --- */

int apk_parse_axml_manifest(const uint8_t *axml_data, size_t axml_size,
                            const apk_resources_t *res,
                            apk_manifest_t *out_manifest,
                            char *errbuf, size_t errbuf_sz);

/* Reads resources.arsc (if present) + AndroidManifest.xml and populates out_manifest. */
int apk_parse_manifest(const apk_archive_t *apk,
                       apk_manifest_t *out_manifest,
                       char *errbuf, size_t errbuf_sz);

/* Convenience one-shot helper for PackageManager scanning. */
int apk_inspect_file(const char *apk_path,
                     apk_manifest_t *out_manifest,
                     char *errbuf, size_t errbuf_sz);

/* --- Native Libs, Multi-DEX & Assets Helpers --- */

/* Returns "armeabi-v7a" on ARM targets and "x86" on x86/x86_64 targets. */
const char *apk_host_abi(void);

/* Extracts native .so libraries under lib/<abi>/ into dest_dir (creates dest_dir if needed).
 * If abi is NULL, uses apk_host_abi(). */
int apk_extract_native_libs(const apk_archive_t *apk,
                            const char *abi,
                            const char *dest_dir,
                            char (*out_paths)[512],
                            size_t max_paths,
                            size_t *out_count);

/* Lists unique native ABIs present under lib/<abi>/ in the APK. */
int apk_list_native_abis(const apk_archive_t *apk,
                         char (*out_abis)[32],
                         size_t max_abis,
                         size_t *out_count);

/* Counts native .so files under lib/<abi>/ (or across all ABIs if abi is NULL). */
size_t apk_count_native_libs(const apk_archive_t *apk, const char *abi);

/* Returns 1 if APK contains compressed/secondary DEX asset containers (e.g. Meta Superpack/XZ). */
int apk_has_secondary_dex_assets(const apk_archive_t *apk);

/* Returns count of classes.dex, classes2.dex, ... in the APK. */
int apk_count_dex_files(const apk_archive_t *apk);

/* Reads DEX index 0 (classes.dex), 1 (classes2.dex), ... Caller frees *out_data. */
int apk_read_dex_index(const apk_archive_t *apk, int dex_index,
                       uint8_t **out_data, size_t *out_size);

/* Reads assets/<asset_rel_path>. Caller frees *out_data. */
int apk_read_asset(const apk_archive_t *apk, const char *asset_rel_path,
                   uint8_t **out_data, size_t *out_size);

#ifdef __cplusplus
}
#endif

#endif /* BB10_APK_READER_H */
