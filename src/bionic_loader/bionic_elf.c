#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "bionic_loader.h"

#include <errno.h>
#include <fcntl.h>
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

#define SHN_UNDEF 0
#define STB_LOCAL 0
#define STB_GLOBAL 1
#define STB_WEAK 2
#define ELF32_ST_BIND(i) ((uint8_t)((i) >> 4))
#define ELF32_ST_TYPE(i) ((uint8_t)((i) & 0xf))

#define ELF32_R_SYM(i) ((i) >> 8)
#define ELF32_R_TYPE(i) ((uint8_t)(i))

/* ARM relocation types */
#define R_ARM_NONE 0
#define R_ARM_ABS32 2
#define R_ARM_REL32 3
#define R_ARM_COPY 20
#define R_ARM_GLOB_DAT 21
#define R_ARM_JUMP_SLOT 22
#define R_ARM_RELATIVE 23

/* x86 relocation types */
#define R_386_NONE 0
#define R_386_32 1
#define R_386_PC32 2
#define R_386_COPY 5
#define R_386_GLOB_DAT 6
#define R_386_JMP_SLOT 7
#define R_386_RELATIVE 8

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
#define DT_REL 17
#define DT_RELSZ 18
#define DT_PLTREL 20
#define DT_JMPREL 23
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_GNU_HASH 0x6ffffef5U

#define PAGE_SIZE_ARM 4096U
#define PAGE_ALIGN_DOWN(x) ((x) & ~(PAGE_SIZE_ARM - 1U))
#define PAGE_ALIGN_UP(x) (((x) + PAGE_SIZE_ARM - 1U) & ~(PAGE_SIZE_ARM - 1U))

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
    uint8_t *base;
    uintptr_t load_bias;
    size_t map_size;
    uint16_t machine;
    const char *strtab;
    size_t strsz;
    const Elf32_Sym_t *symtab;
    const uint32_t *sysv_hash;
    const uint32_t *gnu_hash;
    uint32_t fini_fn;
    uint32_t fini_array;
    uint32_t fini_arraysz;
};

static void set_err(char *errbuf, size_t errbuf_sz, const char *msg) {
    if (errbuf && errbuf_sz > 0) {
        snprintf(errbuf, errbuf_sz, "%s", msg ? msg : "unknown error");
    }
}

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

#if BIONIC_CAN_LOAD_NATIVE

static void flush_icache(void *base, size_t len) {
#ifdef __QNXNTO__
    msync(base, len, MS_INVALIDATE_ICACHE);
#endif
#if defined(__GNUC__) || defined(__clang__)
    __builtin___clear_cache((char *)base, (char *)base + len);
#endif
}

static int resolve_reloc_symbol(bionic_handle_t *h, uint32_t sym_idx,
                                uint32_t *out_addr, size_t *out_size,
                                char *errbuf, size_t errbuf_sz) {
    const Elf32_Sym_t *sym = &h->symtab[sym_idx];
    const char *name = h->strtab + sym->st_name;
    if (out_size) *out_size = sym->st_size;

    if (sym->st_shndx != SHN_UNDEF) {
        *out_addr = (uint32_t)(h->load_bias + sym->st_value);
        return 0;
    }
    void *shim = bionic_resolve_shim(name);
    if (shim) {
        *out_addr = (uint32_t)(uintptr_t)shim;
        return 0;
    }
    if (ELF32_ST_BIND(sym->st_info) == STB_WEAK) {
        *out_addr = 0;
        return 0;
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

bionic_handle_t *bionic_dlopen(const char *path, char *errbuf, size_t errbuf_sz) {
    if (!path) {
        set_err(errbuf, errbuf_sz, "null path");
        return NULL;
    }

    size_t file_sz = 0;
    uint8_t *file_buf = read_entire_file(path, &file_sz, errbuf, errbuf_sz);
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

    free(file_buf);

    if (!dyn_phdr) {
        munmap(mapped, span);
        set_err(errbuf, errbuf_sz, "missing PT_DYNAMIC");
        return NULL;
    }

    bionic_handle_t *h = (bionic_handle_t *)calloc(1, sizeof(bionic_handle_t));
    if (!h) {
        munmap(mapped, span);
        set_err(errbuf, errbuf_sz, "out of memory allocating handle");
        return NULL;
    }

    h->base = (uint8_t *)mapped;
    h->load_bias = load_bias;
    h->map_size = span;
    h->machine = eh->e_machine;

    const Elf32_Dyn_t *dyn = (const Elf32_Dyn_t *)(load_bias + dyn_phdr->p_vaddr);
    const Elf32_Rel_t *rel = NULL;
    size_t relsz = 0;
    const Elf32_Rel_t *jmprel = NULL;
    size_t pltrelsz = 0;
    uint32_t init_fn = 0;
    uint32_t init_array = 0;
    uint32_t init_arraysz = 0;

    for (const Elf32_Dyn_t *d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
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
        case DT_REL:
            rel = (const Elf32_Rel_t *)(load_bias + d->d_un.d_ptr);
            break;
        case DT_RELSZ:
            relsz = d->d_un.d_val;
            break;
        case DT_JMPREL:
            jmprel = (const Elf32_Rel_t *)(load_bias + d->d_un.d_ptr);
            break;
        case DT_PLTRELSZ:
            pltrelsz = d->d_un.d_val;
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
            set_err(errbuf, errbuf_sz, "DT_RELA unexpected for ARM32");
            free(h);
            munmap(mapped, span);
            return NULL;
        default:
            break;
        }
    }

    if (!h->strtab || !h->symtab) {
        set_err(errbuf, errbuf_sz, "missing DT_STRTAB or DT_SYMTAB");
        free(h);
        munmap(mapped, span);
        return NULL;
    }

    if (apply_relocs(h, rel, relsz, errbuf, errbuf_sz) != 0 ||
        apply_relocs(h, jmprel, pltrelsz, errbuf, errbuf_sz) != 0) {
        free(h);
        munmap(mapped, span);
        return NULL;
    }

    flush_icache(mapped, span);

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

    set_err(errbuf, errbuf_sz, "");
    return h;
}

void *bionic_dlsym(bionic_handle_t *h, const char *symbol) {
    if (!h || !symbol) return NULL;
    const Elf32_Sym_t *sym = NULL;
    if (h->gnu_hash) {
        sym = lookup_sym_gnu(h->gnu_hash, h->symtab, h->strtab, symbol);
    }
    if (!sym && h->sysv_hash) {
        sym = lookup_sym_sysv(h->sysv_hash, h->symtab, h->strtab, symbol);
    }
    if (!sym || sym->st_shndx == SHN_UNDEF) return NULL;
    return (void *)(h->load_bias + sym->st_value);
}

int bionic_dlclose(bionic_handle_t *h) {
    if (!h) return -1;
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
    free(h);
    return 0;
}

#else /* Host x86_64 inspection-only stubs */

bionic_handle_t *bionic_dlopen(const char *path, char *errbuf, size_t errbuf_sz) {
    (void)path;
    set_err(errbuf, errbuf_sz, "bionic_dlopen requires QNX or ARM/x86 Linux 32-bit target");
    return NULL;
}

void *bionic_dlsym(bionic_handle_t *h, const char *symbol) {
    (void)h;
    (void)symbol;
    return NULL;
}

int bionic_dlclose(bionic_handle_t *h) {
    (void)h;
    return -1;
}

#endif /* BIONIC_CAN_LOAD_NATIVE */

static void inspect_reloc_table(const Elf32_Rel_t *rels, size_t rel_bytes,
                                uint16_t machine,
                                const Elf32_Sym_t *symtab, const char *strtab,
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
        if (!is_sym_reloc) continue;
        const Elf32_Sym_t *sym = &symtab[sym_idx];
        if (sym->st_shndx != SHN_UNDEF) continue;

        const char *name = strtab + sym->st_name;
        int duplicate = 0;
        for (size_t j = 0; j < info->import_count; j++) {
            if (strcmp(info->imports[j].name, name) == 0) {
                duplicate = 1;
                break;
            }
        }
        if (duplicate) continue;

        int resolved = (bionic_resolve_shim(name) != NULL);
        uint8_t bind = ELF32_ST_BIND(sym->st_info);
        if (!resolved && bind != STB_WEAK) {
            info->unresolved_required++;
        }
        if (info->import_count < 256) {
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
    uint32_t strtab_va = 0, symtab_va = 0, rel_va = 0, relsz = 0, jmprel_va = 0, pltrelsz = 0;

    for (const Elf32_Dyn_t *d = dyn; d->d_tag != DT_NULL; d++) {
        switch (d->d_tag) {
        case DT_STRTAB: strtab_va = d->d_un.d_ptr; break;
        case DT_SYMTAB: symtab_va = d->d_un.d_ptr; break;
        case DT_HASH: info->has_hash = 1; break;
        case DT_GNU_HASH: info->has_gnu_hash = 1; break;
        case DT_REL: rel_va = d->d_un.d_ptr; break;
        case DT_RELSZ: relsz = d->d_un.d_val; break;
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

    for (const Elf32_Dyn_t *d = dyn; d->d_tag != DT_NULL; d++) {
        if (d->d_tag == DT_NEEDED && info->needed_count < 16) {
            snprintf(info->needed[info->needed_count++], 64, "%s", strtab + d->d_un.d_val);
        }
    }

    const Elf32_Rel_t *rels = rel_va ? (const Elf32_Rel_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, rel_va) : NULL;
    const Elf32_Rel_t *jmprels = jmprel_va ? (const Elf32_Rel_t *)vaddr_to_file_ptr(buf, file_sz, phdrs, eh->e_phnum, jmprel_va) : NULL;

    inspect_reloc_table(rels, relsz, eh->e_machine, symtab, strtab, info);
    inspect_reloc_table(jmprels, pltrelsz, eh->e_machine, symtab, strtab, info);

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

    free(buf);
    return (found != NULL && found->st_shndx != SHN_UNDEF) ? 1 : 0;
}
