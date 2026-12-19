#ifndef QNX_COMPAT_LINK_H_
#define QNX_COMPAT_LINK_H_

#include <stddef.h>
#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

typedef struct {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
} qnx_compat_dl_phdr_t;

struct dl_phdr_info {
    uint32_t dlpi_addr;
    const char* dlpi_name;
    const qnx_compat_dl_phdr_t* dlpi_phdr;
    uint16_t dlpi_phnum;
};

static inline int dl_iterate_phdr(
    int (*/*callback*/)(struct dl_phdr_info*, size_t, void*), void* /*data*/) {
    return 0;
}

__END_DECLS

#endif
