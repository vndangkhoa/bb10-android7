#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__QNXNTO__) && !defined(_QNX_SOURCE)
#define _QNX_SOURCE
#endif

#include "bionic_loader.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__QNXNTO__) || defined(__linux__)
#include <sys/mman.h>
#endif

#if defined(__QNXNTO__) || (defined(__linux__) && (defined(__arm__) || defined(__i386__)))
#define BIONIC_CAN_LOAD_NATIVE 1
#else
#define BIONIC_CAN_LOAD_NATIVE 0
#endif

/* Minimal portable ELF32 definitions for ARMv7 and x86 */
#define EI_NIDENT 16
#define ELFMAG0 0x7f
#define ELFMAG1 'E'
#define ELFMAG2 'L'
#define ELFMAG3 'F'
#define ELFCLASS32 1
#define ELFDATA2LSB 1
#define ET_DYN 3
#define EM_386 3
#define EM_ARM 40

#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_TLS 7
#define PT_ARM_EXIDX 0x70000001U

#define SHN_UNDEF 0
#define SHN_ABS 0xfff1U
#define STB_LOCAL 0
#define STB_GLOBAL 1
#define STB_WEAK 2
#define STT_GNU_IFUNC 10
#define ELF32_ST_BIND(i) ((uint8_t)((i) >> 4))
#define ELF32_ST_TYPE(i) ((uint8_t)((i) & 0xf))

#define ELF32_R_SYM(i) ((i) >> 8)
#define ELF32_R_TYPE(i) ((uint8_t)(i))

/* ARM relocation types */
#define R_ARM_NONE 0
#define R_ARM_ABS32 2
#define R_ARM_REL32 3
#define R_ARM_TLS_DTPMOD32 17
#define R_ARM_TLS_DTPOFF32 18
#define R_ARM_TLS_TPOFF32 19
#define R_ARM_COPY 20
#define R_ARM_GLOB_DAT 21
#define R_ARM_JUMP_SLOT 22
#define R_ARM_RELATIVE 23
#define R_ARM_IRELATIVE 160

/* x86 relocation types */
#define R_386_NONE 0
#define R_386_32 1
#define R_386_PC32 2
#define R_386_COPY 5
#define R_386_GLOB_DAT 6
#define R_386_JMP_SLOT 7
#define R_386_RELATIVE 8
#define R_386_TLS_TPOFF 14
#define R_386_TLS_DTPMOD32 35
#define R_386_TLS_DTPOFF32 36
#define R_386_IRELATIVE 42

#define DT_NULL 0
#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_INIT 12
#define DT_FINI 13
#define DT_SONAME 14
#define DT_REL 17
#define DT_RELSZ 18
#define DT_PLTREL 20
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_PREINIT_ARRAY 32
#define DT_PREINIT_ARRAYSZ 33
#define DT_ANDROID_REL 0x6000000fU
#define DT_ANDROID_RELSZ 0x60000010U
#define DT_ANDROID_RELA 0x60000011U
#define DT_ANDROID_RELASZ 0x60000012U
#define DT_GNU_HASH 0x6ffffef5U

#define ANDROID_RELOC_GROUPED_BY_INFO_FLAG 1
#define ANDROID_RELOC_GROUPED_BY_OFFSET_DELTA_FLAG 2
#define ANDROID_RELOC_GROUPED_BY_ADDEND_FLAG 4
#define ANDROID_RELOC_GROUP_HAS_ADDEND_FLAG 8

#define PAGE_SIZE_ARM 4096U
#define PAGE_ALIGN_DOWN(x) ((x) & ~(PAGE_SIZE_ARM - 1U))
#define PAGE_ALIGN_UP(x) (((x) + PAGE_SIZE_ARM - 1U) & ~(PAGE_SIZE_ARM - 1U))

#define MAX_SEARCH_PATHS   32
#define MAX_LOADED_MODULES 128
#define MAX_MODULE_DEPS    32

#define MOD_STATE_LOADING  1
#define MOD_STATE_READY    2

typedef struct {
    uint8_t e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf32_Ehdr_t;

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} Elf32_Phdr_t;

typedef struct {
    int32_t d_tag;
    union {
        uint32_t d_val;
        uint32_t d_ptr;
    } d_un;
} Elf32_Dyn_t;

typedef struct {
    uint32_t st_name;
    uint32_t st_value;
    uint32_t st_size;
    uint8_t st_info;
    uint8_t st_other;
    uint16_t st_shndx;
} Elf32_Sym_t;

typedef struct {
    uint32_t r_offset;
    uint32_t r_info;
} Elf32_Rel_t;

struct bionic_handle {
    char path[512];
    char soname[128];
    int refcount;
    int state;
    int is_shim_pseudo;
    int ctors_ran;
    uint8_t *base;
    uintptr_t load_bias;
    size_t map_size;
    uint16_t machine;
    Elf32_Phdr_t *phdrs;
    uint16_t phnum;
    const char *strtab;
    size_t strsz;
    const Elf32_Sym_t *symtab;
    size_t sym_count;
    const uint32_t *sysv_hash;
    const uint32_t *gnu_hash;
    uint32_t fini_fn;
    uint32_t fini_array;
    uint32_t fini_arraysz;
    bionic_handle_t *deps[MAX_MODULE_DEPS];
    size_t dep_count;
};

/* --- Search Path & Error State & Loaded Module Registry --- */

static char g_search_paths[MAX_SEARCH_PATHS][256];
static size_t g_search_path_count = 0;

static bionic_handle_t *g_loaded_modules[MAX_LOADED_MODULES];
static size_t g_loaded_count = 0;

static char g_last_dlerror[256] = "";
static int g_has_dlerror = 0;

static pthread_mutex_t g_loader_lock = PTHREAD_MUTEX_INITIALIZER;

static void set_err(char *errbuf, size_t errbuf_sz, const char *msg) {
    if (msg && msg[0] != '\0') {
        snprintf(g_last_dlerror, sizeof(g_last_dlerror), "%s", msg);
        g_has_dlerror = 1;
    }
    if (errbuf && errbuf_sz > 0) {
        snprintf(errbuf, errbuf_sz, "%s", msg ? msg : "");
    }
}

const char *bionic_dlerror(void) {
    if (!g_has_dlerror) return NULL;
    g_has_dlerror = 0;
    return g_last_dlerror;
}

void bionic_add_search_path(const char *dir) {
    if (!dir || !dir[0]) return;
    char norm[256];
    snprintf(norm, sizeof(norm), "%s", dir);
    size_t len = strlen(norm);
    while (len > 1 && norm[len - 1] == '/') {
        norm[--len] = '\0';
    }

    pthread_mutex_lock(&g_loader_lock);
    for (size_t i = 0; i < g_search_path_count; i++) {
        if (strcmp(g_search_paths[i], norm) == 0) {
            pthread_mutex_unlock(&g_loader_lock);
            return;
        }
    }
    if (g_search_path_count < MAX_SEARCH_PATHS) {
        snprintf(g_search_paths[g_search_path_count],
                 sizeof(g_search_paths[0]), "%s", norm);
        g_search_path_count++;
    }
    pthread_mutex_unlock(&g_loader_lock);
}

void bionic_clear_search_paths(void) {
    pthread_mutex_lock(&g_loader_lock);
    g_search_path_count = 0;
    pthread_mutex_unlock(&g_loader_lock);
}

size_t bionic_loaded_count(void) {
    pthread_mutex_lock(&g_loader_lock);
    size_t c = g_loaded_count;
    pthread_mutex_unlock(&g_loader_lock);
    return c;
}

const char *bionic_loaded_name(size_t index) {
    pthread_mutex_lock(&g_loader_lock);
    const char *res = NULL;
    if (index < g_loaded_count && g_loaded_modules[index]) {
        res = g_loaded_modules[index]->soname;
    }
    pthread_mutex_unlock(&g_loader_lock);
    return res;
}

static const char *path_basename(const char *path) {
    if (!path) return "";
    const char *slash = strrchr(path, '/');
    return slash ? (slash + 1) : path;
}

static void path_dirname(const char *path, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!path) return;
    const char *slash = strrchr(path, '/');
    if (!slash) return;
    size_t len = (size_t)(slash - path);
    if (len == 0) {
        snprintf(out, out_sz, "/");
    } else {
        if (len >= out_sz) len = out_sz - 1;
        memcpy(out, path, len);
        out[len] = '\0';
    }
}

void bionic_init_x86_tls_gs(void) {
#if defined(__QNXNTO__) && (defined(__i386__) || defined(__X86__))
    uint16_t gs_val = 0;
    __asm__ volatile("mov %%gs, %0" : "=r"(gs_val));
    if (gs_val == 0) {
        uint16_t fs_val = 0;
        __asm__ volatile("mov %%fs, %0" : "=r"(fs_val));
        if (fs_val != 0) {
            __asm__ volatile("mov %0, %%gs" :: "r"(fs_val));
        }
    }
#endif
}

int bionic_get_ld_library_path(char *buf, size_t buf_sz) {
    if (!buf || buf_sz == 0) return -1;
    buf[0] = '\0';
    pthread_mutex_lock(&g_loader_lock);
    size_t off = 0;
    for (size_t i = 0; i < g_search_path_count; i++) {
        int n = snprintf(buf + off, buf_sz - off, "%s%s",
                         (i > 0) ? ":" : "", g_search_paths[i]);
        if (n < 0) break;
        if ((size_t)n >= buf_sz - off) {
            off = buf_sz - 1;
            break;
        }
        off += (size_t)n;
    }
    pthread_mutex_unlock(&g_loader_lock);
    return (int)off;
}

static int is_always_shimmed_core_lib(const char *name) {
    static const char *const k_core_libs[] = {
        "libc.so",
        "libm.so",
        "libdl.so",
        "liblog.so",
        "libz.so",
        "libstdc++.so",
        "libsigchain.so"
    };
    const char *base = path_basename(name);
    for (size_t i = 0; i < sizeof(k_core_libs) / sizeof(k_core_libs[0]); i++) {
        if (strcmp(base, k_core_libs[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

static int is_system_shimmed_lib(const char *name) {
    static const char *const k_system_libs[] = {
        "libc.so",
        "libm.so",
        "libdl.so",
        "liblog.so",
        "libz.so",
        "libandroid.so",
        "libGLESv2.so",
        "libEGL.so",
        "libOpenSLES.so",
        "libstdc++.so",
        "libc++_shared.so",
        "libGLESv1_CM.so",
        "libGLESv3.so",
        "libjnigraphics.so"
    };
    const char *base = path_basename(name);
    for (size_t i = 0; i < sizeof(k_system_libs) / sizeof(k_system_libs[0]); i++) {
        if (strcmp(base, k_system_libs[i]) == 0) {
            return 1;
        }
    }
    return 0;
}

/*
 * Resolve a library name to a filesystem path.
 * Returns:
 *   1 = found on disk (out_path populated)
 *   2 = system/shimmed library not overridden in search paths or parent dir (skip DT_NEEDED)
 *   0 = not found
 */
static int resolve_library_path(const char *name, const char *parent_dir,
                                int is_needed, char *out_path, size_t out_sz) {
    if (!name || !name[0]) return 0;

    /* 0. Core Bionic/kernel-interface libs ALWAYS map to our QNX shims even when
     *    a full AOSP /system/lib directory is registered in search paths. */
    if (is_always_shimmed_core_lib(name)) {
        return 2;
    }

    if (strchr(name, '/') != NULL) {
        if (access(name, R_OK) == 0) {
            snprintf(out_path, out_sz, "%s", name);
            return 1;
        }
        return 0;
    }

    /* 1. Check registered search paths first (allows APK overrides of system/C++ libs) */
    pthread_mutex_lock(&g_loader_lock);
    size_t sp_count = g_search_path_count;
    char sp_copy[MAX_SEARCH_PATHS][256];
    for (size_t i = 0; i < sp_count; i++) {
        snprintf(sp_copy[i], sizeof(sp_copy[i]), "%s", g_search_paths[i]);
    }
    pthread_mutex_unlock(&g_loader_lock);

    for (size_t i = 0; i < sp_count; i++) {
        char cand[512];
        int n = snprintf(cand, sizeof(cand), "%s/%s", sp_copy[i], name);
        if (n > 0 && (size_t)n < sizeof(cand) && access(cand, R_OK) == 0) {
            snprintf(out_path, out_sz, "%s", cand);
            return 1;
        }
    }

    /* 2. Check parent DSO's directory before system-shimmed skip so an APK's
     *    bundled libc++_shared.so sitting beside libeverythingmerged.so is loaded. */
    if (parent_dir && parent_dir[0]) {
        char cand[512];
        int n = snprintf(cand, sizeof(cand), "%s/%s", parent_dir, name);
        if (n > 0 && (size_t)n < sizeof(cand) && access(cand, R_OK) == 0) {
            snprintf(out_path, out_sz, "%s", cand);
            return 1;
        }
    }

    /* 3. Skip system/shimmed libraries unless found in search paths or parent dir */
    if (is_system_shimmed_lib(name)) {
        return 2;
    }

    /* 4. Check current directory */
    if (!is_needed || access(name, R_OK) == 0) {
        if (access(name, R_OK) == 0) {
            snprintf(out_path, out_sz, "%s", name);
            return 1;
        }
    }

    return 0;
}

/* --- ELF Hashing & Symbol Lookup --- */

static uint32_t elf_sysv_hash(const char *name) {
    const uint8_t *p = (const uint8_t *)name;
    uint32_t h = 0, g;
    while (*p) {
        h = (h << 4) + *p++;
        g = h & 0xf0000000U;
        h ^= g;
        h ^= g >> 24;
    }
    return h;
}

static uint32_t elf_gnu_hash(const char *name) {
    const uint8_t *p = (const uint8_t *)name;
    uint32_t h = 5381U;
    while (*p) {
        h += (h << 5) + *p++;
    }
    return h;
}

static const Elf32_Sym_t *lookup_sym_sysv(const uint32_t *hash_tbl,
                                          const Elf32_Sym_t *symtab,
                                          const char *strtab,
                                          const char *name) {
    if (!hash_tbl || !symtab || !strtab || !name) return NULL;
    uint32_t nbucket = hash_tbl[0];
    uint32_t nchain = hash_tbl[1];
    if (nbucket == 0 || nchain == 0) return NULL;
    const uint32_t *buckets = hash_tbl + 2;
    const uint32_t *chains = buckets + nbucket;
    uint32_t h = elf_sysv_hash(name);
    for (uint32_t idx = buckets[h % nbucket]; idx != 0 && idx < nchain; idx = chains[idx]) {
        const Elf32_Sym_t *sym = &symtab[idx];
        if (sym->st_shndx == SHN_UNDEF) continue;
        if (strcmp(strtab + sym->st_name, name) == 0) {
            return sym;
        }
    }
    return NULL;
}

static const Elf32_Sym_t *lookup_sym_gnu(const uint32_t *gnu_tbl,
                                         const Elf32_Sym_t *symtab,
                                         const char *strtab,
                                         const char *name) {
    if (!gnu_tbl || !symtab || !strtab || !name) return NULL;
    uint32_t nbuckets = gnu_tbl[0];
    uint32_t symoffset = gnu_tbl[1];
    uint32_t bloom_size = gnu_tbl[2];
    uint32_t bloom_shift = gnu_tbl[3];
    if (nbuckets == 0 || bloom_size == 0) return NULL;

    const uint32_t *bloom = gnu_tbl + 4;
    const uint32_t *buckets = bloom + bloom_size;
    const uint32_t *chains = buckets + nbuckets;

    uint32_t h = elf_gnu_hash(name);
    uint32_t word = bloom[(h / 32U) % bloom_size];
    uint32_t mask = (1U << (h & 31U)) | (1U << ((h >> bloom_shift) & 31U));
    if ((word & mask) != mask) return NULL;

    uint32_t idx = buckets[h % nbuckets];
    if (idx < symoffset) return NULL;

    for (;;) {
        const Elf32_Sym_t *sym = &symtab[idx];
        uint32_t hashval = chains[idx - symoffset];
        if (((hashval ^ h) >> 1) == 0) {
            if (sym->st_shndx != SHN_UNDEF && strcmp(strtab + sym->st_name, name) == 0) {
                return sym;
            }
        }
        if (hashval & 1U) break;
        idx++;
    }
    return NULL;
}

static uint8_t *read_entire_file(const char *path, size_t *out_len, char *errbuf, size_t errbuf_sz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "open(%s) failed: %s", path, strerror(errno));
        set_err(errbuf, errbuf_sz, msg);
        return NULL;
    }
    off_t end = lseek(fd, 0, SEEK_END);
    if (end <= 0) {
        close(fd);
        set_err(errbuf, errbuf_sz, "file is empty or unseekable");
        return NULL;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        set_err(errbuf, errbuf_sz, "lseek failed");
        return NULL;
    }
    size_t sz = (size_t)end;
    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) {
        close(fd);
        set_err(errbuf, errbuf_sz, "out of memory reading ELF");
        return NULL;
    }
    size_t off = 0;
    while (off < sz) {
        ssize_t n = read(fd, buf + off, sz - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            free(buf);
            close(fd);
            set_err(errbuf, errbuf_sz, "short read on ELF");
            return NULL;
        }
        off += (size_t)n;
    }
    close(fd);
    *out_len = sz;
    return buf;
}

static int validate_elf32_ehdr(const uint8_t *buf, size_t sz, uint16_t required_machine,
                               const Elf32_Ehdr_t **out_ehdr, const Elf32_Phdr_t **out_phdrs,
                               char *errbuf, size_t errbuf_sz) {
    if (sz < sizeof(Elf32_Ehdr_t)) {
        set_err(errbuf, errbuf_sz, "truncated ELF header");
        return -1;
    }
    const Elf32_Ehdr_t *eh = (const Elf32_Ehdr_t *)buf;
    if (eh->e_ident[0] != ELFMAG0 || eh->e_ident[1] != ELFMAG1 ||
        eh->e_ident[2] != ELFMAG2 || eh->e_ident[3] != ELFMAG3) {
        set_err(errbuf, errbuf_sz, "invalid ELF magic");
        return -1;
    }
    if (eh->e_ident[4] != ELFCLASS32 || eh->e_ident[5] != ELFDATA2LSB) {
        set_err(errbuf, errbuf_sz, "expected ELF32 little-endian");
        return -1;
    }
    if (eh->e_type != ET_DYN) {
        set_err(errbuf, errbuf_sz, "expected ET_DYN shared library");
        return -1;
    }
    if (required_machine != 0) {
        if (eh->e_machine != required_machine) {
            set_err(errbuf, errbuf_sz, "unexpected ELF machine architecture");
            return -1;
        }
    } else if (eh->e_machine != EM_ARM && eh->e_machine != EM_386) {
        set_err(errbuf, errbuf_sz, "expected EM_ARM or EM_386");
        return -1;
    }
    if (eh->e_phentsize != sizeof(Elf32_Phdr_t) || eh->e_phnum == 0) {
        set_err(errbuf, errbuf_sz, "missing program headers");
        return -1;
    }
    size_t ph_end = (size_t)eh->e_phoff + (size_t)eh->e_phnum * sizeof(Elf32_Phdr_t);
    if (ph_end > sz) {
        set_err(errbuf, errbuf_sz, "program headers exceed file size");
        return -1;
    }
    *out_ehdr = eh;
    *out_phdrs = (const Elf32_Phdr_t *)(buf + eh->e_phoff);
    return 0;
}

static int compute_span(const Elf32_Phdr_t *phdrs, uint16_t phnum,
                        uint32_t *out_min_va, uint32_t *out_span, uint32_t *out_load_cnt) {
    uint32_t min_va = 0xffffffffU;
    uint32_t max_va = 0U;
    uint32_t loads = 0U;

    for (uint16_t i = 0; i < phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        loads++;
        uint32_t seg_start = PAGE_ALIGN_DOWN(phdrs[i].p_vaddr);
        uint32_t seg_end = PAGE_ALIGN_UP(phdrs[i].p_vaddr + phdrs[i].p_memsz);
        if (seg_start < min_va) min_va = seg_start;
        if (seg_end > max_va) max_va = seg_end;
    }
    if (loads == 0 || max_va <= min_va) return -1;
    *out_min_va = min_va;
    *out_span = max_va - min_va;
    *out_load_cnt = loads;
    return 0;
}

static const uint8_t *vaddr_to_file_ptr(const uint8_t *file_buf, size_t file_sz,
                                        const Elf32_Phdr_t *phdrs, uint16_t phnum,
                                        uint32_t vaddr) {
    for (uint16_t i = 0; i < phnum; i++) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        uint32_t start = phdrs[i].p_vaddr;
        uint32_t end = phdrs[i].p_vaddr + phdrs[i].p_filesz;
        if (vaddr >= start && vaddr < end) {
            uint32_t foff = phdrs[i].p_offset + (vaddr - start);
            if (foff < file_sz) return file_buf + foff;
        }
    }
    return NULL;
}

static int read_sleb128(const uint8_t *data, size_t size, size_t *pos, int64_t *out) {
    uint64_t result = 0;
    unsigned shift = 0;
    while (*pos < size) {
        uint8_t byte = data[(*pos)++];
        result |= (uint64_t)(byte & 0x7fU) << shift;
        shift += 7U;
        if ((byte & 0x80U) == 0) {
            if ((byte & 0x40U) != 0 && shift < 64U) {
                result |= (~0ULL) << shift;
            }
            *out = (int64_t)result;
            return 0;
        }
        if (shift >= 64U) return -1;
    }
    return -1;
}

static int decode_android_rel(const uint8_t *data, size_t size,
                              Elf32_Rel_t **out_rels, size_t *out_count,
                              char *errbuf, size_t errbuf_sz) {
    *out_rels = NULL;
    *out_count = 0;
    if (!data || size == 0) return 0;
    if (size < 4 || data[0] != 'A' || data[1] != 'P' || data[2] != 'S' || data[3] != '2') {
        set_err(errbuf, errbuf_sz, "invalid DT_ANDROID_REL magic (expected APS2)");
        return -1;
    }

    size_t pos = 4;
    int64_t reloc_count = 0;
    int64_t r_offset = 0;
    if (read_sleb128(data, size, &pos, &reloc_count) != 0 ||
        read_sleb128(data, size, &pos, &r_offset) != 0 ||
        reloc_count < 0 || reloc_count > (1 << 24)) {
        set_err(errbuf, errbuf_sz, "corrupt DT_ANDROID_REL header");
        return -1;
    }

    if (reloc_count == 0) return 0;

    Elf32_Rel_t *rels = (Elf32_Rel_t *)malloc((size_t)reloc_count * sizeof(Elf32_Rel_t));
    if (!rels) {
        set_err(errbuf, errbuf_sz, "out of memory decoding DT_ANDROID_REL");
        return -1;
    }

    size_t emitted = 0;
    while (emitted < (size_t)reloc_count) {
        int64_t g_size = 0, g_flags = 0, g_delta = 0, g_info = 0, dummy = 0;
        if (read_sleb128(data, size, &pos, &g_size) != 0 ||
            read_sleb128(data, size, &pos, &g_flags) != 0 ||
            g_size <= 0 || emitted + (size_t)g_size > (size_t)reloc_count) {
            free(rels);
            set_err(errbuf, errbuf_sz, "corrupt DT_ANDROID_REL group header");
            return -1;
        }
        if (g_flags & ANDROID_RELOC_GROUPED_BY_OFFSET_DELTA_FLAG) {
            if (read_sleb128(data, size, &pos, &g_delta) != 0) {
                free(rels);
                set_err(errbuf, errbuf_sz, "truncated DT_ANDROID_REL offset delta");
                return -1;
            }
        }
        if (g_flags & ANDROID_RELOC_GROUPED_BY_INFO_FLAG) {
            if (read_sleb128(data, size, &pos, &g_info) != 0) {
                free(rels);
                set_err(errbuf, errbuf_sz, "truncated DT_ANDROID_REL info");
                return -1;
            }
        }
        if ((g_flags & ANDROID_RELOC_GROUP_HAS_ADDEND_FLAG) &&
            (g_flags & ANDROID_RELOC_GROUPED_BY_ADDEND_FLAG)) {
            if (read_sleb128(data, size, &pos, &dummy) != 0) {
                free(rels);
                set_err(errbuf, errbuf_sz, "truncated DT_ANDROID_REL addend");
                return -1;
            }
        }

        for (int64_t i = 0; i < g_size; i++) {
            int64_t r_info = g_info;
            if (g_flags & ANDROID_RELOC_GROUPED_BY_OFFSET_DELTA_FLAG) {
                r_offset += g_delta;
            } else {
                int64_t d = 0;
                if (read_sleb128(data, size, &pos, &d) != 0) {
                    free(rels);
                    set_err(errbuf, errbuf_sz, "truncated DT_ANDROID_REL offset");
                    return -1;
                }
                r_offset += d;
            }
            if (!(g_flags & ANDROID_RELOC_GROUPED_BY_INFO_FLAG)) {
                if (read_sleb128(data, size, &pos, &r_info) != 0) {
                    free(rels);
                    set_err(errbuf, errbuf_sz, "truncated DT_ANDROID_REL r_info");
                    return -1;
                }
            }
            if ((g_flags & ANDROID_RELOC_GROUP_HAS_ADDEND_FLAG) &&
                !(g_flags & ANDROID_RELOC_GROUPED_BY_ADDEND_FLAG)) {
                if (read_sleb128(data, size, &pos, &dummy) != 0) {
                    free(rels);
                    set_err(errbuf, errbuf_sz, "truncated DT_ANDROID_REL r_addend");
                    return -1;
                }
            }
            rels[emitted].r_offset = (uint32_t)r_offset;
            rels[emitted].r_info = (uint32_t)r_info;
            emitted++;
        }
    }

    *out_rels = rels;
    *out_count = emitted;
    return 0;
}

#if BIONIC_CAN_LOAD_NATIVE

static void flush_icache(void *base, size_t len) {
#ifdef __QNXNTO__
    msync(base, len, MS_INVALIDATE_ICACHE);
#elif defined(__GNUC__) || defined(__clang__)
    __builtin___clear_cache((char *)base, (char *)base + len);
#endif
}

static bionic_handle_t *find_loaded_module(const char *path, const char *soname) {
    const char *base = path ? path_basename(path) : NULL;
    for (size_t i = 0; i < g_loaded_count; i++) {
        bionic_handle_t *m = g_loaded_modules[i];
        if (!m) continue;
        if (path && m->path[0] && strcmp(m->path, path) == 0) return m;
        if (soname && soname[0] && strcmp(m->soname, soname) == 0) return m;
        if (base && base[0] && strcmp(m->soname, base) == 0) return m;
    }
    return NULL;
}

static int register_module(bionic_handle_t *h) {
    if (g_loaded_count >= MAX_LOADED_MODULES) return -1;
    g_loaded_modules[g_loaded_count++] = h;
    return 0;
}

static void unregister_module(bionic_handle_t *h) {
    for (size_t i = 0; i < g_loaded_count; i++) {
        if (g_loaded_modules[i] == h) {
            for (size_t j = i + 1; j < g_loaded_count; j++) {
                g_loaded_modules[j - 1] = g_loaded_modules[j];
            }
            g_loaded_count--;
            g_loaded_modules[g_loaded_count] = NULL;
            return;
        }
    }
}

static size_t estimate_sym_count(const uint32_t *sysv_hash, const uint32_t *gnu_hash) {
    if (sysv_hash && sysv_hash[1] > 0) {
        return (size_t)sysv_hash[1];
    }
    if (gnu_hash) {
        uint32_t nbuckets = gnu_hash[0];
        uint32_t symoffset = gnu_hash[1];
        uint32_t bloom_size = gnu_hash[2];
        if (nbuckets == 0 || bloom_size == 0) return 0;
        const uint32_t *buckets = gnu_hash + 4 + bloom_size;
        const uint32_t *chains = buckets + nbuckets;
        uint32_t max_idx = symoffset;
        for (uint32_t i = 0; i < nbuckets; i++) {
            if (buckets[i] > max_idx) max_idx = buckets[i];
        }
        if (max_idx < symoffset) return symoffset;
        while ((chains[max_idx - symoffset] & 1U) == 0U) {
            max_idx++;
        }
        return (size_t)max_idx + 1U;
    }
    return 0;
}

static void *lookup_own_symbol(bionic_handle_t *h, const char *symbol) {
    if (!h || !symbol || h->is_shim_pseudo) return NULL;
    const Elf32_Sym_t *sym = NULL;
    if (h->gnu_hash) {
        sym = lookup_sym_gnu(h->gnu_hash, h->symtab, h->strtab, symbol);
    }
    if (!sym && h->sysv_hash) {
        sym = lookup_sym_sysv(h->sysv_hash, h->symtab, h->strtab, symbol);
    }
    if (!sym || sym->st_shndx == SHN_UNDEF) return NULL;
    uintptr_t addr = (sym->st_shndx == SHN_ABS)
                         ? (uintptr_t)sym->st_value
                         : (h->load_bias + sym->st_value);
    if (ELF32_ST_TYPE(sym->st_info) == STT_GNU_IFUNC) {
        typedef void *(*ifunc_resolver_t)(void);
        return ((ifunc_resolver_t)addr)();
    }
    return (void *)addr;
}

static void *lookup_symbol_with_deps(bionic_handle_t *h, const char *symbol,
                                     bionic_handle_t **visited, size_t *visited_cnt) {
    if (!h || !symbol) return NULL;
    for (size_t i = 0; i < *visited_cnt; i++) {
        if (visited[i] == h) return NULL;
    }
    if (*visited_cnt < MAX_LOADED_MODULES) {
        visited[(*visited_cnt)++] = h;
    }

    if (h->is_shim_pseudo) {
        return bionic_resolve_shim(symbol);
    }

    void *addr = lookup_own_symbol(h, symbol);
    if (addr) return addr;

    for (size_t i = 0; i < h->dep_count; i++) {
        addr = lookup_symbol_with_deps(h->deps[i], symbol, visited, visited_cnt);
        if (addr) return addr;
    }
    return NULL;
}

void *bionic_dlsym_global(const char *symbol) {
    if (!symbol) return NULL;
    for (size_t i = 0; i < g_loaded_count; i++) {
        void *addr = lookup_own_symbol(g_loaded_modules[i], symbol);
        if (addr) return addr;
    }
    return bionic_resolve_shim(symbol);
}

static int resolve_reloc_symbol(bionic_handle_t *h, uint32_t sym_idx,
                                uint32_t *out_addr, size_t *out_size,
                                char *errbuf, size_t errbuf_sz) {
    if (sym_idx == 0) {
        *out_addr = 0;
        if (out_size) *out_size = 0;
        return 0;
    }
    const Elf32_Sym_t *sym = &h->symtab[sym_idx];
    const char *name = h->strtab + sym->st_name;
    if (out_size) *out_size = sym->st_size;

    /* 1. Defined in this module itself */
    if (sym->st_shndx != SHN_UNDEF) {
        uintptr_t addr = (sym->st_shndx == SHN_ABS)
                             ? (uintptr_t)sym->st_value
                             : (h->load_bias + sym->st_value);
        if (ELF32_ST_TYPE(sym->st_info) == STT_GNU_IFUNC) {
            typedef void *(*ifunc_resolver_t)(void);
            addr = (uintptr_t)((ifunc_resolver_t)addr)();
        }
        *out_addr = (uint32_t)addr;
        return 0;
    }

    /* 1b. Explicitly registered host overrides (e.g. __android_log_* sinks) take priority */
    if (strncmp(name, "__android_log_", 14) == 0) {
        void *log_shim = bionic_resolve_shim(name);
        if (log_shim) {
            *out_addr = (uint32_t)(uintptr_t)log_shim;
            return 0;
        }
    }

    /* 2. Defined in this module's loaded DT_NEEDED dependencies */
    bionic_handle_t *visited[MAX_LOADED_MODULES];
    size_t visited_cnt = 1;
    visited[0] = h;
    for (size_t i = 0; i < h->dep_count; i++) {
        void *dep_sym = lookup_symbol_with_deps(h->deps[i], name, visited, &visited_cnt);
        if (dep_sym) {
            *out_addr = (uint32_t)(uintptr_t)dep_sym;
            return 0;
        }
    }

    /* 3. Defined in any other loaded Android DSO */
    for (size_t i = 0; i < g_loaded_count; i++) {
        if (g_loaded_modules[i] == h) continue;
        void *other_sym = lookup_own_symbol(g_loaded_modules[i], name);
        if (other_sym) {
            *out_addr = (uint32_t)(uintptr_t)other_sym;
            return 0;
        }
    }

    /* 4. Dynamic registered symbols + built-in Bionic->QNX shims */
    void *shim = bionic_resolve_shim(name);
    if (shim) {
        *out_addr = (uint32_t)(uintptr_t)shim;
        return 0;
    }

    /* 5. Weak undefined symbols resolve to 0 */
    if (ELF32_ST_BIND(sym->st_info) == STB_WEAK) {
        *out_addr = 0;
        return 0;
    }

    if (strstr(h->path, "webview100") && h->sym_count) {
        static int reporting;
        if (!reporting) {
            reporting = 1;
            for (size_t i = 1; i < h->sym_count; ++i) {
                const Elf32_Sym_t *candidate = &h->symtab[i];
                if (candidate->st_shndx != SHN_UNDEF ||
                        ELF32_ST_BIND(candidate->st_info) != STB_GLOBAL) continue;
                uint32_t ignored;
                if (resolve_reloc_symbol(h, i, &ignored, NULL, NULL, 0) != 0)
                    fprintf(stderr, "WEBVIEW_MISSING %s\n", h->strtab + candidate->st_name);
            }
            reporting = 0;
        }
    }
    char msg[256];
    snprintf(msg, sizeof(msg), "unresolved Bionic symbol: %s", name);
    set_err(errbuf, errbuf_sz, msg);
    return -1;
}

static int apply_relocs(bionic_handle_t *h, const Elf32_Rel_t *rels, size_t rel_bytes,
                        char *errbuf, size_t errbuf_sz) {
    if (!rels || rel_bytes == 0) return 0;
    size_t count = rel_bytes / sizeof(Elf32_Rel_t);

    for (size_t i = 0; i < count; i++) {
        uint32_t type = ELF32_R_TYPE(rels[i].r_info);
        uint32_t sym_idx = ELF32_R_SYM(rels[i].r_info);
        uint32_t *loc = (uint32_t *)(h->load_bias + rels[i].r_offset);

        if (h->machine == EM_386) {
            switch (type) {
            case R_386_NONE:
                break;
            case R_386_RELATIVE:
                *loc += (uint32_t)h->load_bias;
                break;
            case R_386_GLOB_DAT:
            case R_386_JMP_SLOT:
            case R_386_32:
            case R_386_PC32: {
                uint32_t addr = 0;
                if (resolve_reloc_symbol(h, sym_idx, &addr, NULL, errbuf, errbuf_sz) != 0) {
                    return -1;
                }
                if (type == R_386_32) {
                    *loc += addr;
                } else if (type == R_386_PC32) {
                    *loc += addr - (uint32_t)(uintptr_t)loc;
                } else {
                    *loc = addr;
                }
                break;
            }
            case R_386_COPY: {
                uint32_t addr = 0;
                size_t sz = 0;
                if (resolve_reloc_symbol(h, sym_idx, &addr, &sz, errbuf, errbuf_sz) != 0) {
                    return -1;
                }
                if (addr && sz > 0) {
                    memcpy(loc, (const void *)(uintptr_t)addr, sz);
                }
                break;
            }
            case R_386_IRELATIVE: {
                typedef uint32_t (*irel_fn_t)(void);
                irel_fn_t fn = (irel_fn_t)(h->load_bias + *loc);
                *loc = fn();
                break;
            }
            case R_386_TLS_DTPMOD32:
                *loc = 1U;
                break;
            case R_386_TLS_DTPOFF32:
            case R_386_TLS_TPOFF: {
                if (sym_idx != 0) {
                    *loc += h->symtab[sym_idx].st_value;
                }
                break;
            }
            default: {
                char msg[128];
                snprintf(msg, sizeof(msg), "unsupported x86 relocation type: %u", type);
                set_err(errbuf, errbuf_sz, msg);
                return -1;
            }
            }
            continue;
        }

        switch (type) {
        case R_ARM_NONE:
            break;
        case R_ARM_RELATIVE:
            *loc += (uint32_t)h->load_bias;
            break;
        case R_ARM_GLOB_DAT:
        case R_ARM_JUMP_SLOT:
        case R_ARM_ABS32: {
            uint32_t addr = 0;
            if (resolve_reloc_symbol(h, sym_idx, &addr, NULL, errbuf, errbuf_sz) != 0) {
                return -1;
            }
            if (type == R_ARM_ABS32) {
                *loc += addr;
            } else {
                *loc = addr;
            }
            break;
        }
        case R_ARM_REL32: {
            uint32_t addr = 0;
            if (resolve_reloc_symbol(h, sym_idx, &addr, NULL, errbuf, errbuf_sz) != 0) {
                return -1;
            }
            *loc += addr - (uint32_t)(uintptr_t)loc;
            break;
        }
        case R_ARM_COPY: {
            uint32_t addr = 0;
            size_t sz = 0;
            if (resolve_reloc_symbol(h, sym_idx, &addr, &sz, errbuf, errbuf_sz) != 0) {
                return -1;
            }
            if (addr && sz > 0) {
                memcpy(loc, (const void *)(uintptr_t)addr, sz);
            }
            break;
        }
        case R_ARM_IRELATIVE: {
            typedef uint32_t (*irel_fn_t)(void);
            irel_fn_t fn = (irel_fn_t)(h->load_bias + *loc);
            *loc = fn();
            break;
        }
        case R_ARM_TLS_DTPMOD32:
            *loc = 1U;
            break;
        case R_ARM_TLS_DTPOFF32:
        case R_ARM_TLS_TPOFF32:
            if (sym_idx != 0) {
                *loc += h->symtab[sym_idx].st_value;
            }
            break;
        default: {
            char msg[128];
            snprintf(msg, sizeof(msg), "unsupported ARM relocation type: %u", type);
            set_err(errbuf, errbuf_sz, msg);
            return -1;
        }
        }
    }
    return 0;
}

static bionic_handle_t *bionic_dlopen_internal(const char *path, const char *parent_dir,
                                               char *errbuf, size_t errbuf_sz) {
    if (!path || !path[0]) {
        set_err(errbuf, errbuf_sz, "null path");
        return NULL;
    }

    /* Check if already loaded by requested path or soname */
    bionic_handle_t *existing = find_loaded_module(path, path_basename(path));
    if (existing) {
        existing->refcount++;
        set_err(errbuf, errbuf_sz, "");
        return existing;
    }

    char resolved_path[512];
    int rrc = resolve_library_path(path, parent_dir, 0, resolved_path, sizeof(resolved_path));
    if (rrc == 2) {
        /* Explicit dlopen of a system/shimmed library (e.g., dlopen("libc.so")) */
        bionic_handle_t *ph = (bionic_handle_t *)calloc(1, sizeof(bionic_handle_t));
        if (!ph) {
            set_err(errbuf, errbuf_sz, "out of memory allocating shim handle");
            return NULL;
        }
        snprintf(ph->path, sizeof(ph->path), "%s", path);
        snprintf(ph->soname, sizeof(ph->soname), "%s", path_basename(path));
        ph->refcount = 1;
        ph->state = MOD_STATE_READY;
        ph->is_shim_pseudo = 1;
        if (register_module(ph) != 0) {
            free(ph);
            set_err(errbuf, errbuf_sz, "loaded module registry full");
            return NULL;
        }
        set_err(errbuf, errbuf_sz, "");
        return ph;
    }
    if (rrc != 1) {
        char msg[256];
        snprintf(msg, sizeof(msg), "library not found: %s", path);
        set_err(errbuf, errbuf_sz, msg);
        return NULL;
    }

    /* Re-check registry using resolved path */
    existing = find_loaded_module(resolved_path, path_basename(resolved_path));
    if (existing) {
        existing->refcount++;
        set_err(errbuf, errbuf_sz, "");
        return existing;
    }

    size_t file_sz = 0;
    uint8_t *file_buf = read_entire_file(resolved_path, &file_sz, errbuf, errbuf_sz);
    if (!file_buf) return NULL;

#if defined(__i386__) || defined(__X86__)
    uint16_t expected_machine = EM_386;
#else
    uint16_t expected_machine = EM_ARM;
#endif

    const Elf32_Ehdr_t *eh = NULL;
    const Elf32_Phdr_t *phdrs = NULL;
    if (validate_elf32_ehdr(file_buf, file_sz, expected_machine, &eh, &phdrs, errbuf, errbuf_sz) != 0) {
        free(file_buf);
        return NULL;
    }

    uint32_t min_va = 0, span = 0, load_cnt = 0;
    if (compute_span(phdrs, eh->e_phnum, &min_va, &span, &load_cnt) != 0) {
        free(file_buf);
        set_err(errbuf, errbuf_sz, "no valid PT_LOAD segments");
        return NULL;
    }

#ifdef __QNXNTO__
    void *mapped = mmap(NULL, span, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANON, NOFD, 0);
#else
    void *mapped = mmap(NULL, span, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
#endif
    if (mapped == MAP_FAILED) {
        free(file_buf);
        set_err(errbuf, errbuf_sz, "mmap failed reserving guest span");
        return NULL;
    }
    memset(mapped, 0, span);

    uintptr_t load_bias = (uintptr_t)mapped - (uintptr_t)min_va;
    const Elf32_Phdr_t *dyn_phdr = NULL;

    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn_phdr = &phdrs[i];
        } else if (phdrs[i].p_type == PT_LOAD) {
            if ((size_t)phdrs[i].p_offset + (size_t)phdrs[i].p_filesz > file_sz) {
                munmap(mapped, span);
                free(file_buf);
                set_err(errbuf, errbuf_sz, "PT_LOAD segment exceeds file size");
                return NULL;
            }
            if (phdrs[i].p_filesz > 0) {
                memcpy((void *)(load_bias + phdrs[i].p_vaddr),
                       file_buf + phdrs[i].p_offset,
                       phdrs[i].p_filesz);
            }
        }
    }

    uint16_t elf_machine = eh->e_machine;
    uint32_t dyn_vaddr = dyn_phdr ? dyn_phdr->p_vaddr : 0;
    int has_dyn = (dyn_phdr != NULL);
    uint16_t saved_phnum = eh->e_phnum;
    Elf32_Phdr_t *saved_phdrs = (Elf32_Phdr_t *)malloc((size_t)saved_phnum * sizeof(Elf32_Phdr_t));
    if (saved_phdrs) {
        memcpy(saved_phdrs, phdrs, (size_t)saved_phnum * sizeof(Elf32_Phdr_t));
    }
    free(file_buf);

    if (!has_dyn) {
        free(saved_phdrs);
        munmap(mapped, span);
        set_err(errbuf, errbuf_sz, "missing PT_DYNAMIC");
        return NULL;
    }

    bionic_handle_t *h = (bionic_handle_t *)calloc(1, sizeof(bionic_handle_t));
    if (!h) {
        free(saved_phdrs);
        munmap(mapped, span);
        set_err(errbuf, errbuf_sz, "out of memory allocating handle");
        return NULL;
    }

    snprintf(h->path, sizeof(h->path), "%s", resolved_path);
    snprintf(h->soname, sizeof(h->soname), "%s", path_basename(resolved_path));
    h->refcount = 1;
    h->state = MOD_STATE_LOADING;
    h->base = (uint8_t *)mapped;
    h->load_bias = load_bias;
    h->map_size = span;
    h->machine = elf_machine;
    h->phdrs = saved_phdrs;
    h->phnum = saved_phdrs ? saved_phnum : 0;

    const Elf32_Dyn_t *dyn = (const Elf32_Dyn_t *)(load_bias + dyn_vaddr);
    const Elf32_Rel_t *rel = NULL;
    size_t relsz = 0;
    const uint8_t *android_rel = NULL;
    size_t android_relsz = 0;
    const Elf32_Rel_t *jmprel = NULL;
    size_t pltrelsz = 0;
    uint32_t preinit_array = 0;
    uint32_t preinit_arraysz = 0;
    uint32_t init_fn = 0;
    uint32_t init_array = 0;
    uint32_t init_arraysz = 0;
    uint32_t soname_off = 0;
    int has_soname = 0;

    for (const Elf32_Dyn_t *d = dyn; d->d_tag != DT_NULL; d++) {
        switch ((uint32_t)d->d_tag) {
        case DT_STRTAB:
            h->strtab = (const char *)(load_bias + d->d_un.d_ptr);
            break;
        case DT_STRSZ:
            h->strsz = d->d_un.d_val;
            break;
        case DT_SYMTAB:
            h->symtab = (const Elf32_Sym_t *)(load_bias + d->d_un.d_ptr);
            break;
        case DT_HASH:
            h->sysv_hash = (const uint32_t *)(load_bias + d->d_un.d_ptr);
            break;
        case DT_GNU_HASH:
            h->gnu_hash = (const uint32_t *)(load_bias + d->d_un.d_ptr);
            break;
        case DT_SONAME:
            soname_off = d->d_un.d_val;
            has_soname = 1;
            break;
        case DT_REL:
            rel = (const Elf32_Rel_t *)(load_bias + d->d_un.d_ptr);
            break;
        case DT_RELSZ:
            relsz = d->d_un.d_val;
            break;
        case DT_ANDROID_REL:
            android_rel = (const uint8_t *)(load_bias + d->d_un.d_ptr);
            break;
        case DT_ANDROID_RELSZ:
            android_relsz = d->d_un.d_val;
            break;
        case DT_JMPREL:
            jmprel = (const Elf32_Rel_t *)(load_bias + d->d_un.d_ptr);
            break;
        case DT_PLTRELSZ:
            pltrelsz = d->d_un.d_val;
            break;
        case DT_PREINIT_ARRAY:
            preinit_array = d->d_un.d_ptr;
            break;
        case DT_PREINIT_ARRAYSZ:
            preinit_arraysz = d->d_un.d_val;
            break;
        case DT_INIT:
            init_fn = d->d_un.d_ptr;
            break;
        case DT_INIT_ARRAY:
            init_array = d->d_un.d_ptr;
            break;
        case DT_INIT_ARRAYSZ:
            init_arraysz = d->d_un.d_val;
            break;
        case DT_FINI:
            h->fini_fn = d->d_un.d_ptr;
            break;
        case DT_FINI_ARRAY:
            h->fini_array = d->d_un.d_ptr;
            break;
        case DT_FINI_ARRAYSZ:
            h->fini_arraysz = d->d_un.d_val;
            break;
        case DT_RELA:
            set_err(errbuf, errbuf_sz, "DT_RELA unexpected for ELF32");
            free(h->phdrs);
            free(h);
            munmap(mapped, span);
            return NULL;
        default:
            break;
        }
    }

    if (!h->strtab || !h->symtab) {
        set_err(errbuf, errbuf_sz, "missing DT_STRTAB or DT_SYMTAB");
        free(h->phdrs);
        free(h);
        munmap(mapped, span);
        return NULL;
    }

    h->sym_count = estimate_sym_count(h->sysv_hash, h->gnu_hash);

    if (has_soname && h->strtab[soname_off] != '\0') {
        snprintf(h->soname, sizeof(h->soname), "%s", h->strtab + soname_off);
    }

    /* Register BEFORE loading DT_NEEDED so circular dependencies terminate cleanly */
    if (register_module(h) != 0) {
        set_err(errbuf, errbuf_sz, "loaded module registry full");
        free(h->phdrs);
        free(h);
        munmap(mapped, span);
        return NULL;
    }

    /* Recursively load DT_NEEDED dependencies */
    char this_dir[512];
    path_dirname(resolved_path, this_dir, sizeof(this_dir));

    for (const Elf32_Dyn_t *d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag != DT_NEEDED) continue;
        const char *needed = h->strtab + d->d_un.d_val;
        if (!needed || !needed[0]) continue;

        /* Already loaded (including self/cycle)? */
        bionic_handle_t *dep = find_loaded_module(NULL, needed);
        if (dep) {
            if (dep != h && h->dep_count < MAX_MODULE_DEPS) {
                dep->refcount++;
                h->deps[h->dep_count++] = dep;
            }
            continue;
        }

        char dep_path[512];
        int dr = resolve_library_path(needed, this_dir, 1, dep_path, sizeof(dep_path));
        if (dr == 2) {
            /* System/shimmed library not overridden in search paths -> skip */
            continue;
        }
        if (dr != 1) {
            char msg[256];
            snprintf(msg, sizeof(msg), "DT_NEEDED library not found: %s", needed);
            set_err(errbuf, errbuf_sz, msg);
            goto fail_rollback;
        }

        dep = bionic_dlopen_internal(dep_path, this_dir, errbuf, errbuf_sz);
        if (!dep) {
            goto fail_rollback;
        }
        if (dep != h && h->dep_count < MAX_MODULE_DEPS) {
            h->deps[h->dep_count++] = dep;
        }
    }

    /* Apply relocations (normal DT_REL, Android APS2 DT_ANDROID_REL, and DT_JMPREL) */
    if (apply_relocs(h, rel, relsz, errbuf, errbuf_sz) != 0) {
        goto fail_rollback;
    }
    if (android_rel && android_relsz > 0) {
        Elf32_Rel_t *decoded = NULL;
        size_t decoded_cnt = 0;
        if (decode_android_rel(android_rel, android_relsz, &decoded, &decoded_cnt,
                               errbuf, errbuf_sz) != 0) {
            goto fail_rollback;
        }
        int arc = apply_relocs(h, decoded, decoded_cnt * sizeof(Elf32_Rel_t),
                               errbuf, errbuf_sz);
        free(decoded);
        if (arc != 0) {
            goto fail_rollback;
        }
    }
    if (apply_relocs(h, jmprel, pltrelsz, errbuf, errbuf_sz) != 0) {
        goto fail_rollback;
    }

    flush_icache(mapped, span);
    h->state = MOD_STATE_READY;
    fprintf(stderr, "BIONIC_MAP base=0x%08lx end=0x%08lx bias=0x%08lx path=%s\n",
            (unsigned long)(uintptr_t)h->base,
            (unsigned long)((uintptr_t)h->base + h->map_size),
            (unsigned long)h->load_bias,
            h->path);
    fflush(stderr);

    /* Ensure %gs is initialized on QNX x86 before running guest constructors */
    bionic_init_x86_tls_gs();

    /* Run ELF constructors once */
    if (!h->ctors_ran) {
        h->ctors_ran = 1;
        if (preinit_array != 0 && preinit_arraysz > 0) {
            typedef void (*ctor_fn_t)(void);
            const uint32_t *arr = (const uint32_t *)(load_bias + preinit_array);
            size_t n = preinit_arraysz / sizeof(uint32_t);
            for (size_t i = 0; i < n; i++) {
                if (arr[i] != 0 && arr[i] != 0xffffffffU) {
                    ctor_fn_t fn = (ctor_fn_t)(uintptr_t)arr[i];
                    fn();
                }
            }
        }
        if (init_fn != 0) {
            typedef void (*ctor_fn_t)(void);
            ctor_fn_t fn = (ctor_fn_t)(load_bias + init_fn);
            fn();
        }
        if (init_array != 0 && init_arraysz > 0) {
            typedef void (*ctor_fn_t)(void);
            const uint32_t *arr = (const uint32_t *)(load_bias + init_array);
            size_t n = init_arraysz / sizeof(uint32_t);
            for (size_t i = 0; i < n; i++) {
                if (arr[i] != 0 && arr[i] != 0xffffffffU) {
                    ctor_fn_t fn = (ctor_fn_t)(uintptr_t)arr[i];
                    fn();
                }
            }
        }
    }

    set_err(errbuf, errbuf_sz, "");
    return h;

fail_rollback:
    unregister_module(h);
    for (size_t i = 0; i < h->dep_count; i++) {
        if (h->deps[i]) {
            bionic_dlclose(h->deps[i]);
        }
    }
    munmap(mapped, span);
    free(h->phdrs);
    free(h);
    return NULL;
}

bionic_handle_t *bionic_dlopen(const char *path, char *errbuf, size_t errbuf_sz) {
    return bionic_dlopen_internal(path, NULL, errbuf, errbuf_sz);
}

void *bionic_dlsym(bionic_handle_t *h, const char *symbol) {
    if (!symbol) {
        set_err(NULL, 0, "null symbol");
        return NULL;
    }
    if (!h) {
        void *addr = bionic_dlsym_global(symbol);
        if (!addr) {
            char msg[192];
            snprintf(msg, sizeof(msg), "symbol not found: %s", symbol);
            set_err(NULL, 0, msg);
        }
        return addr;
    }
    bionic_handle_t *visited[MAX_LOADED_MODULES];
    size_t visited_cnt = 0;
    void *addr = lookup_symbol_with_deps(h, symbol, visited, &visited_cnt);
    if (!addr) {
        char msg[192];
        snprintf(msg, sizeof(msg), "symbol not found: %s", symbol);
        set_err(NULL, 0, msg);
    }
    return addr;
}

int bionic_dlclose(bionic_handle_t *h) {
    if (!h) {
        set_err(NULL, 0, "null handle in dlclose");
        return -1;
    }
    if (h->refcount > 1) {
        h->refcount--;
        return 0;
    }

    unregister_module(h);

    if (!h->is_shim_pseudo) {
        if (h->fini_array != 0 && h->fini_arraysz > 0) {
            typedef void (*dtor_fn_t)(void);
            const uint32_t *arr = (const uint32_t *)(h->load_bias + h->fini_array);
            size_t n = h->fini_arraysz / sizeof(uint32_t);
            for (size_t i = n; i > 0; i--) {
                uint32_t ptr = arr[i - 1];
                if (ptr != 0 && ptr != 0xffffffffU) {
                    dtor_fn_t fn = (dtor_fn_t)(uintptr_t)ptr;
                    fn();
                }
            }
        }
        if (h->fini_fn != 0) {
            typedef void (*dtor_fn_t)(void);
            dtor_fn_t fn = (dtor_fn_t)(h->load_bias + h->fini_fn);
            fn();
        }
        if (h->base && h->map_size > 0) {
            munmap(h->base, h->map_size);
        }
    }

    bionic_handle_t *deps_copy[MAX_MODULE_DEPS];
    size_t dep_cnt = h->dep_count;
    for (size_t i = 0; i < dep_cnt; i++) {
        deps_copy[i] = h->deps[i];
    }
    free(h->phdrs);
    free(h);

    for (size_t i = 0; i < dep_cnt; i++) {
        if (deps_copy[i]) {
            bionic_dlclose(deps_copy[i]);
        }
    }
    return 0;
}

typedef struct {
    uint32_t dlpi_addr;
    const char *dlpi_name;
    const void *dlpi_phdr;
    uint16_t dlpi_phnum;
    uint16_t __pad;
} bionic_dl_phdr_info_t;

typedef struct {
    const char *dli_fname;
    void *dli_fbase;
    const char *dli_sname;
    void *dli_saddr;
} bionic_dl_info_t;

int bionic_dl_iterate_phdr(int (*callback)(void *info, size_t size, void *data), void *data) {
    if (!callback) return 0;
    for (size_t i = 0; i < g_loaded_count; i++) {
        bionic_handle_t *m = g_loaded_modules[i];
        if (!m || m->is_shim_pseudo || !m->phdrs || m->phnum == 0) continue;
        bionic_dl_phdr_info_t info;
        memset(&info, 0, sizeof(info));
        info.dlpi_addr = (uint32_t)m->load_bias;
        info.dlpi_name = m->path[0] ? m->path : m->soname;
        info.dlpi_phdr = m->phdrs;
        info.dlpi_phnum = m->phnum;
        int rc = callback(&info, sizeof(info), data);
        if (rc != 0) return rc;
    }
    return 0;
}

#ifdef __QNXNTO__
uintptr_t bionic_guest_exidx(uintptr_t pc, int *count) {
    *count = 0;
    for (size_t i = 0; i < g_loaded_count; i++) {
        bionic_handle_t *m = g_loaded_modules[i];
        if (!m || !m->phdrs || pc < (uintptr_t)m->base ||
                pc - (uintptr_t)m->base >= m->map_size) continue;
        for (uint16_t j = 0; j < m->phnum; ++j) {
            Elf32_Phdr_t *ph = m->phdrs + j;
            if (ph->p_type != 0x70000001U) continue; /* PT_ARM_EXIDX */
            uintptr_t start = m->load_bias + ph->p_vaddr;
            if (start < (uintptr_t)m->base || ph->p_memsz > m->map_size ||
                    start - (uintptr_t)m->base > m->map_size - ph->p_memsz) return 0;
            *count = ph->p_memsz / 8;
            return start;
        }
    }
    return 0;
}
#endif

int bionic_dladdr(const void *addr, void *dl_info) {
    if (!addr || !dl_info) return 0;
    bionic_dl_info_t *out = (bionic_dl_info_t *)dl_info;
    memset(out, 0, sizeof(*out));

    uintptr_t target = (uintptr_t)addr;
    for (size_t i = 0; i < g_loaded_count; i++) {
        bionic_handle_t *m = g_loaded_modules[i];
        if (!m || m->is_shim_pseudo || !m->base) continue;
        uintptr_t lo = (uintptr_t)m->base;
        uintptr_t hi = lo + m->map_size;
        if (target < lo || target >= hi) continue;

        out->dli_fname = m->path[0] ? m->path : m->soname;
        out->dli_fbase = m->base;

        const Elf32_Sym_t *best = NULL;
        uintptr_t best_addr = 0;
        if (m->symtab && m->strtab && m->sym_count > 0) {
            for (size_t s = 0; s < m->sym_count; s++) {
                const Elf32_Sym_t *sym = &m->symtab[s];
                if (sym->st_shndx == SHN_UNDEF || sym->st_value == 0) continue;
                uintptr_t saddr = m->load_bias + sym->st_value;
                if (saddr <= target && saddr >= best_addr) {
                    if (sym->st_size == 0 || target < saddr + sym->st_size) {
                        best = sym;
                        best_addr = saddr;
                    }
                }
            }
        }
        if (best) {
            out->dli_sname = m->strtab + best->st_name;
            out->dli_saddr = (void *)best_addr;
        }
        return 1;
    }
    return 0;
}

void *bionic_dl_unwind_find_exidx(const void *pc, int *pcount) {
    if (pcount) {
        *pcount = 0;
    }
    if (!pc || !pcount) {
        return NULL;
    }
    uintptr_t target = (uintptr_t)pc;
    for (size_t i = 0; i < g_loaded_count; i++) {
        bionic_handle_t *m = g_loaded_modules[i];
        if (!m || m->is_shim_pseudo || !m->base || !m->phdrs || m->phnum == 0) {
            continue;
        }
        uintptr_t lo = (uintptr_t)m->base;
        uintptr_t hi = lo + m->map_size;
        if (target < lo || target >= hi) {
            continue;
        }
        for (uint16_t j = 0; j < m->phnum; j++) {
            if (m->phdrs[j].p_type == PT_ARM_EXIDX) {
                *pcount = (int)(m->phdrs[j].p_memsz / 8U);
                return (void *)(m->load_bias + m->phdrs[j].p_vaddr);
            }
        }
        return NULL;
    }
    return NULL;
}

#else /* Host x86_64 inspection-only stubs */

bionic_handle_t *bionic_dlopen(const char *path, char *errbuf, size_t errbuf_sz) {
    (void)path;
    set_err(errbuf, errbuf_sz, "bionic_dlopen requires QNX or ARM/x86 Linux 32-bit target");
    return NULL;
}

void *bionic_dlsym(bionic_handle_t *h, const char *symbol) {
    (void)h;
    if (!symbol) {
        set_err(NULL, 0, "null symbol");
        return NULL;
    }
    set_err(NULL, 0, "bionic_dlsym unavailable on 64-bit host");
    return NULL;
}

void *bionic_dlsym_global(const char *symbol) {
    return bionic_resolve_shim(symbol);
}

int bionic_dlclose(bionic_handle_t *h) {
    (void)h;
    set_err(NULL, 0, "invalid handle");
    return -1;
}

int bionic_dl_iterate_phdr(int (*callback)(void *info, size_t size, void *data), void *data) {
    (void)callback;
    (void)data;
    return 0;
}

int bionic_dladdr(const void *addr, void *dl_info) {
    (void)addr;
    (void)dl_info;
    return 0;
}

void *bionic_dl_unwind_find_exidx(const void *pc, int *pcount) {
    (void)pc;
    if (pcount) {
        *pcount = 0;
    }
    return NULL;
}

#endif /* BIONIC_CAN_LOAD_NATIVE */

/* --- Offline / Multi-DSO ELF Inspection --- */

typedef struct {
    char path[512];
    uint8_t *buf;
    const char *strtab;
    const Elf32_Sym_t *symtab;
    const uint32_t *sysv_hash;
    const uint32_t *gnu_hash;
} cached_dep_elf_t;

static int load_cached_dep(const char *path, cached_dep_elf_t *out) {
    memset(out, 0, sizeof(*out));
    size_t file_sz = 0;
    char err[128];
    uint8_t *buf = read_entire_file(path, &file_sz, err, sizeof(err));
    if (!buf) return -1;

    const Elf32_Ehdr_t *eh = NULL;
    const Elf32_Phdr_t *phdrs = NULL;
    if (validate_elf32_ehdr(buf, file_sz, 0, &eh, &phdrs, err, sizeof(err)) != 0) {
        free(buf);
        return -1;
    }

    const Elf32_Phdr_t *dyn_phdr = NULL;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn_phdr = &phdrs[i];
            break;
        }
    }
    if (!dyn_phdr || (size_t)dyn_phdr->p_offset + (size_t)dyn_phdr->p_filesz > file_sz) {
        free(buf);
        return -1;
    }

    const Elf32_Dyn_t *dyn = (const Elf32_Dyn_t *)(buf + dyn_phdr->p_offset);
    uint32_t strtab_va = 0, symtab_va = 0, hash_va = 0, gnu_hash_va = 0;
    for (const Elf32_Dyn_t *d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_STRTAB) strtab_va = d->d_un.d_ptr;
        else if (d->d_tag == DT_SYMTAB) symtab_va = d->d_un.d_ptr;
        else if (d->d_tag == DT_HASH) hash_va = d->d_un.d_ptr;
        else if (d->d_tag == DT_GNU_HASH) gnu_hash_va = d->d_un.d_ptr;
    }

    out->buf = buf;
    snprintf(out->path, sizeof(out->path), "%s", path);
    out->strtab = (const char *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, strtab_va);
    out->symtab = (const Elf32_Sym_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, symtab_va);
    out->sysv_hash = hash_va ? (const uint32_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, hash_va) : NULL;
    out->gnu_hash = gnu_hash_va ? (const uint32_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, gnu_hash_va) : NULL;
    return 0;
}

static int cached_dep_has_export(const cached_dep_elf_t *dep, const char *symbol) {
    if (!dep || !dep->strtab || !dep->symtab) return 0;
    const Elf32_Sym_t *found = NULL;
    if (dep->gnu_hash) found = lookup_sym_gnu(dep->gnu_hash, dep->symtab, dep->strtab, symbol);
    if (!found && dep->sysv_hash) found = lookup_sym_sysv(dep->sysv_hash, dep->symtab, dep->strtab, symbol);
    return (found != NULL && found->st_shndx != SHN_UNDEF) ? 1 : 0;
}

static void collect_transitive_deps(const uint8_t *buf, size_t file_sz,
                                    const Elf32_Ehdr_t *eh, const Elf32_Phdr_t *phdrs,
                                    const Elf32_Dyn_t *dyn, const char *strtab,
                                    const char *this_dir,
                                    cached_dep_elf_t *deps, size_t *dep_count, size_t max_deps,
                                    bionic_elf_info_t *record_needed_into) {
    (void)buf;
    (void)file_sz;
    (void)eh;
    (void)phdrs;
    for (const Elf32_Dyn_t *d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag != DT_NEEDED) continue;
        const char *needed = strtab + d->d_un.d_val;
        if (record_needed_into && record_needed_into->needed_count < 32) {
            snprintf(record_needed_into->needed[record_needed_into->needed_count++], 64, "%s", needed);
        }
        if (*dep_count >= max_deps) continue;

        char dp[512];
        int rc = resolve_library_path(needed, this_dir, 1, dp, sizeof(dp));
        if (rc != 1) continue;

        int already = 0;
        for (size_t k = 0; k < *dep_count; k++) {
            if (strcmp(deps[k].path, dp) == 0) {
                already = 1;
                break;
            }
        }
        if (already) continue;

        size_t idx = *dep_count;
        if (load_cached_dep(dp, &deps[idx]) != 0) continue;
        (*dep_count)++;

        /* Walk this dep's own DT_NEEDED transitively */
        const Elf32_Ehdr_t *deh = (const Elf32_Ehdr_t *)deps[idx].buf;
        const Elf32_Phdr_t *dph = (const Elf32_Phdr_t *)(deps[idx].buf + deh->e_phoff);
        const Elf32_Phdr_t *ddyn_p = NULL;
        for (uint16_t i = 0; i < deh->e_phnum; i++) {
            if (dph[i].p_type == PT_DYNAMIC) {
                ddyn_p = &dph[i];
                break;
            }
        }
        if (ddyn_p && deps[idx].strtab) {
            const Elf32_Dyn_t *ddyn = (const Elf32_Dyn_t *)(deps[idx].buf + ddyn_p->p_offset);
            char dep_dir[512];
            path_dirname(dp, dep_dir, sizeof(dep_dir));
            collect_transitive_deps(deps[idx].buf, 0, deh, dph, ddyn, deps[idx].strtab,
                                    dep_dir[0] ? dep_dir : this_dir,
                                    deps, dep_count, max_deps, NULL);
        }
    }
}

static void inspect_reloc_table(const Elf32_Rel_t *rels, size_t rel_bytes,
                                uint16_t machine,
                                const Elf32_Sym_t *symtab, const char *strtab,
                                const cached_dep_elf_t *deps, size_t dep_count,
                                char seen_names[][96], size_t *seen_count, size_t max_seen,
                                bionic_elf_info_t *info) {
    if (!rels || rel_bytes == 0 || !symtab || !strtab) return;
    size_t count = rel_bytes / sizeof(Elf32_Rel_t);

    for (size_t i = 0; i < count; i++) {
        uint32_t type = ELF32_R_TYPE(rels[i].r_info);
        uint32_t sym_idx = ELF32_R_SYM(rels[i].r_info);
        int is_sym_reloc = 0;
        if (machine == EM_386) {
            is_sym_reloc = (type == R_386_GLOB_DAT || type == R_386_JMP_SLOT ||
                            type == R_386_32 || type == R_386_PC32 || type == R_386_COPY);
        } else {
            is_sym_reloc = (type == R_ARM_GLOB_DAT || type == R_ARM_JUMP_SLOT ||
                            type == R_ARM_ABS32 || type == R_ARM_REL32 || type == R_ARM_COPY);
        }
        if (!is_sym_reloc || sym_idx == 0) continue;
        const Elf32_Sym_t *sym = &symtab[sym_idx];
        if (sym->st_shndx != SHN_UNDEF) continue;

        const char *name = strtab + sym->st_name;
        int duplicate = 0;
        for (size_t j = 0; j < *seen_count; j++) {
            if (strcmp(seen_names[j], name) == 0) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) continue;
        if (*seen_count < max_seen) {
            snprintf(seen_names[(*seen_count)++], 96, "%s", name);
        }

        int resolved = 0;
        for (size_t k = 0; k < dep_count; k++) {
            if (cached_dep_has_export(&deps[k], name)) {
                resolved = 1;
                break;
            }
        }
        if (!resolved) {
            resolved = (bionic_resolve_shim(name) != NULL);
        }

        uint8_t bind = ELF32_ST_BIND(sym->st_info);
        info->total_imports++;
        if (!resolved && bind != STB_WEAK) {
            info->unresolved_required++;
        }
        if (info->import_count < 512) {
            bionic_import_sym_t *imp = &info->imports[info->import_count++];
            snprintf(imp->name, sizeof(imp->name), "%s", name);
            imp->bind = bind;
            imp->type = ELF32_ST_TYPE(sym->st_info);
            imp->resolved = resolved;
        }
    }
}

int bionic_elf_inspect_file(const char *path, bionic_elf_info_t *info) {
    if (!info) return -1;
    memset(info, 0, sizeof(*info));
    if (!path) {
        snprintf(info->error, sizeof(info->error), "null path");
        return -1;
    }

    size_t file_sz = 0;
    uint8_t *buf = read_entire_file(path, &file_sz, info->error, sizeof(info->error));
    if (!buf) return -1;

    const Elf32_Ehdr_t *eh = NULL;
    const Elf32_Phdr_t *phdrs = NULL;
    if (validate_elf32_ehdr(buf, file_sz, 0, &eh, &phdrs, info->error, sizeof(info->error)) != 0) {
        free(buf);
        return -1;
    }

    info->machine = eh->e_machine;
    info->type = eh->e_type;

    uint32_t min_va = 0;
    if (compute_span(phdrs, eh->e_phnum, &min_va, &info->span, &info->load_segments) != 0) {
        free(buf);
        snprintf(info->error, sizeof(info->error), "invalid PT_LOAD segments");
        return -1;
    }

    const Elf32_Phdr_t *dyn_phdr = NULL;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn_phdr = &phdrs[i];
            break;
        }
    }
    if (!dyn_phdr || (size_t)dyn_phdr->p_offset + (size_t)dyn_phdr->p_filesz > file_sz) {
        free(buf);
        snprintf(info->error, sizeof(info->error), "missing or invalid PT_DYNAMIC");
        return -1;
    }
    info->has_dynamic = 1;

    const Elf32_Dyn_t *dyn = (const Elf32_Dyn_t *)(buf + dyn_phdr->p_offset);
    uint32_t strtab_va = 0, symtab_va = 0, rel_va = 0, relsz = 0;
    uint32_t android_rel_va = 0, android_relsz = 0;
    uint32_t jmprel_va = 0, pltrelsz = 0;

    for (const Elf32_Dyn_t *d = dyn; d->d_tag != DT_NULL; d++) {
        switch ((uint32_t)d->d_tag) {
        case DT_STRTAB: strtab_va = d->d_un.d_ptr; break;
        case DT_SYMTAB: symtab_va = d->d_un.d_ptr; break;
        case DT_HASH: info->has_hash = 1; break;
        case DT_GNU_HASH: info->has_gnu_hash = 1; break;
        case DT_REL: rel_va = d->d_un.d_ptr; break;
        case DT_RELSZ: relsz = d->d_un.d_val; break;
        case DT_ANDROID_REL:
            android_rel_va = d->d_un.d_ptr;
            info->has_android_rel = 1;
            break;
        case DT_ANDROID_RELSZ: android_relsz = d->d_un.d_val; break;
        case DT_JMPREL: jmprel_va = d->d_un.d_ptr; break;
        case DT_PLTRELSZ: pltrelsz = d->d_un.d_val; break;
        default: break;
        }
    }

    const char *strtab = (const char *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, strtab_va);
    const Elf32_Sym_t *symtab = (const Elf32_Sym_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, symtab_va);
    if (!strtab || !symtab) {
        free(buf);
        snprintf(info->error, sizeof(info->error), "failed resolving DT_STRTAB/DT_SYMTAB");
        return -1;
    }

    char this_dir[512];
    path_dirname(path, this_dir, sizeof(this_dir));

    cached_dep_elf_t *deps = (cached_dep_elf_t *)calloc(32, sizeof(cached_dep_elf_t));
    size_t dep_count = 0;
    if (deps) {
        collect_transitive_deps(buf, file_sz, eh, phdrs, dyn, strtab, this_dir,
                                deps, &dep_count, 32, info);
    }

    char (*seen_names)[96] = (char (*)[96])calloc(2048, 96);
    size_t seen_count = 0;

    const Elf32_Rel_t *rels = rel_va ? (const Elf32_Rel_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, rel_va) : NULL;
    const Elf32_Rel_t *jmprels = jmprel_va ? (const Elf32_Rel_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, jmprel_va) : NULL;

    if (seen_names && deps) {
        inspect_reloc_table(rels, relsz, eh->e_machine, symtab, strtab, deps, dep_count,
                            seen_names, &seen_count, 2048, info);
        if (android_rel_va && android_relsz > 0) {
            const uint8_t *ap = vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, android_rel_va);
            Elf32_Rel_t *decoded = NULL;
            size_t decoded_cnt = 0;
            if (ap && decode_android_rel(ap, android_relsz, &decoded, &decoded_cnt,
                                         info->error, sizeof(info->error)) == 0) {
                info->android_rel_count = (uint32_t)decoded_cnt;
                inspect_reloc_table(decoded, decoded_cnt * sizeof(Elf32_Rel_t),
                                    eh->e_machine, symtab, strtab, deps, dep_count,
                                    seen_names, &seen_count, 2048, info);
                free(decoded);
            }
        }
        inspect_reloc_table(jmprels, pltrelsz, eh->e_machine, symtab, strtab, deps, dep_count,
                            seen_names, &seen_count, 2048, info);
    }
    free(seen_names);

    if (deps) {
        for (size_t k = 0; k < dep_count; k++) {
            free(deps[k].buf);
        }
        free(deps);
    }

    info->valid = 1;
    free(buf);
    return 0;
}

int bionic_elf_has_export(const char *path, const char *symbol) {
    if (!path || !symbol) return 0;
    size_t file_sz = 0;
    char err[128];
    uint8_t *buf = read_entire_file(path, &file_sz, err, sizeof(err));
    if (!buf) return 0;

    const Elf32_Ehdr_t *eh = NULL;
    const Elf32_Phdr_t *phdrs = NULL;
    if (validate_elf32_ehdr(buf, file_sz, 0, &eh, &phdrs, err, sizeof(err)) != 0) {
        free(buf);
        return 0;
    }

    const Elf32_Phdr_t *dyn_phdr = NULL;
    for (uint16_t i = 0; i < eh->e_phnum; i++) {
        if (phdrs[i].p_type == PT_DYNAMIC) {
            dyn_phdr = &phdrs[i];
            break;
        }
    }
    if (!dyn_phdr) {
        free(buf);
        return 0;
    }

    const Elf32_Dyn_t *dyn = (const Elf32_Dyn_t *)(buf + dyn_phdr->p_offset);
    uint32_t strtab_va = 0, symtab_va = 0, hash_va = 0, gnu_hash_va = 0;
    for (const Elf32_Dyn_t *d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_STRTAB) strtab_va = d->d_un.d_ptr;
        else if (d->d_tag == DT_SYMTAB) symtab_va = d->d_un.d_ptr;
        else if (d->d_tag == DT_HASH) hash_va = d->d_un.d_ptr;
        else if (d->d_tag == DT_GNU_HASH) gnu_hash_va = d->d_un.d_ptr;
    }

    const char *strtab = (const char *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, strtab_va);
    const Elf32_Sym_t *symtab = (const Elf32_Sym_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, symtab_va);
    const uint32_t *sysv_hash = hash_va ? (const uint32_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, hash_va) : NULL;
    const uint32_t *gnu_hash = gnu_hash_va ? (const uint32_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, gnu_hash_va) : NULL;

    const Elf32_Sym_t *found = NULL;
    if (gnu_hash) found = lookup_sym_gnu(gnu_hash, symtab, strtab, symbol);
    if (!found && sysv_hash) found = lookup_sym_sysv(sysv_hash, symtab, strtab, symbol);

    int result = (found != NULL && found->st_shndx != SHN_UNDEF) ? 1 : 0;
    free(buf);
    return result;
}
