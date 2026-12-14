#ifndef BIONIC_LOADER_H
#define BIONIC_LOADER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct bionic_handle bionic_handle_t;

typedef void (*bionic_log_sink_fn)(int prio, const char *tag, const char *msg);

/**
 * Register a sink to receive __android_log_* messages from loaded Android libraries.
 */
void bionic_set_log_sink(bionic_log_sink_fn sink);

/**
 * Load an Android armeabi-v7a shared object (.so) into QNX userspace, relocate it,
 * resolve Bionic symbols to QNX shims, flush icache, and run ELF constructors.
 */
bionic_handle_t *bionic_dlopen(const char *path, char *errbuf, size_t errbuf_sz);

/**
 * Look up an exported symbol in a loaded Android shared object.
 */
void *bionic_dlsym(bionic_handle_t *h, const char *symbol);

/**
 * Run ELF destructors and unmap the loaded shared object.
 */
int bionic_dlclose(bionic_handle_t *h);

/**
 * Resolve an Android Bionic / NDK symbol name to a QNX-backed shim address.
 * Returns NULL if no shim is registered.
 */
void *bionic_resolve_shim(const char *symbol);

/**
 * Return the number of registered Bionic->QNX shim symbols.
 */
size_t bionic_shim_count(void);

/* --- Host/Offline ELF Inspection API (portable across x86_64 and ARM) --- */

typedef struct {
    char name[128];
    uint8_t bind;
    uint8_t type;
    int resolved;
} bionic_import_sym_t;

typedef struct {
    int valid;
    uint16_t machine;
    uint16_t type;
    uint32_t load_segments;
    uint32_t span;
    int has_dynamic;
    int has_hash;
    int has_gnu_hash;
    size_t needed_count;
    char needed[16][64];
    size_t import_count;
    bionic_import_sym_t imports[256];
    size_t unresolved_required;
    char error[256];
} bionic_elf_info_t;

/**
 * Inspect an ARM32 ET_DYN ELF file from disk and verify relocation/shim coverage.
 * Returns 0 on structural validity (check info->unresolved_required for missing shims).
 */
int bionic_elf_inspect_file(const char *path, bionic_elf_info_t *info);

/**
 * Check whether an exported symbol exists in an ELF file via DT_HASH / DT_GNU_HASH.
 * Returns 1 if found and defined, 0 otherwise.
 */
int bionic_elf_has_export(const char *path, const char *symbol);

#ifdef __cplusplus
}
#endif

#endif /* BIONIC_LOADER_H */
