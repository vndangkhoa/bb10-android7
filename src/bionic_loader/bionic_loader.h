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
 * Register a directory to search when resolving relative paths or DT_NEEDED
 * shared-library dependencies (e.g., extracted APK lib/armeabi-v7a or lib/x86).
 */
void bionic_add_search_path(const char *dir);

/**
 * Clear all registered native library search paths.
 */
void bionic_clear_search_paths(void);

/**
 * Load an Android ELF32 (ARMv7 or x86) shared object (.so) into userspace,
 * recursively load its DT_NEEDED dependency graph (cycle-safe, refcounted),
 * relocate symbols across loaded DSOs and Bionic->QNX shims, flush icache,
 * and execute ELF constructors.
 */
bionic_handle_t *bionic_dlopen(const char *path, char *errbuf, size_t errbuf_sz);

/**
 * Look up an exported symbol in a loaded Android shared object (and its dependencies).
 */
void *bionic_dlsym(bionic_handle_t *h, const char *symbol);

/**
 * Look up a symbol across all currently loaded Android DSOs, then registered
 * dynamic shims, then built-in Bionic->QNX shims.
 */
void *bionic_dlsym_global(const char *symbol);

/**
 * Decrement the reference count of a loaded Android shared object.
 * Runs ELF destructors, unmaps memory, and releases dependencies when refcount hits 0.
 */
int bionic_dlclose(bionic_handle_t *h);

/**
 * Return the last loader error string (and clear the pending error), or NULL if none.
 */
const char *bionic_dlerror(void);

/**
 * Register (or override) a dynamic shim symbol so higher runtime layers
 * (ART/JNI/Framework) can expose host functions to loaded Android DSOs.
 * Returns 0 on success, -1 on failure.
 */
int bionic_register_symbol(const char *name, void *addr);

/**
 * Resolve an Android Bionic / NDK symbol name to a registered dynamic shim or
 * built-in QNX-backed shim address. Returns NULL if not registered.
 */
void *bionic_resolve_shim(const char *symbol);

/**
 * Return the total number of registered Bionic->QNX shim symbols (built-in + dynamic).
 */
size_t bionic_shim_count(void);

/**
 * Return the number of currently loaded Android DSOs in the module registry.
 */
size_t bionic_loaded_count(void);

/**
 * Return the soname/basename of the loaded Android DSO at index, or NULL if out of range.
 */
const char *bionic_loaded_name(size_t index);

/* --- Host/Offline ELF Inspection API (portable across x86_64 and ARM/x86) --- */

typedef struct {
    char name[96];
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
    int has_android_rel;
    uint32_t android_rel_count;
    size_t needed_count;
    char needed[32][64];
    size_t import_count;
    size_t total_imports;
    bionic_import_sym_t imports[512];
    size_t unresolved_required;
    char error[256];
} bionic_elf_info_t;

/**
 * Inspect an ELF32 (ARM32 or x86) ET_DYN file from disk and verify relocation/shim
 * coverage (also checking exports of non-system DT_NEEDED libraries found in
 * search paths or the same directory).
 * Returns 0 on structural validity (check info->unresolved_required for missing symbols).
 */
int bionic_elf_inspect_file(const char *path, bionic_elf_info_t *info);

/**
 * Check whether an exported symbol exists in an ELF file via DT_HASH / DT_GNU_HASH.
 * Returns 1 if found and defined, 0 otherwise.
 */
int bionic_elf_has_export(const char *path, const char *symbol);

/* --- Portable Linux/Bionic Compatibility Primitives (bionic_linux_compat.c) --- */

/* Linux epoll constants */
#define BIONIC_EPOLL_CTL_ADD 1
#define BIONIC_EPOLL_CTL_DEL 2
#define BIONIC_EPOLL_CTL_MOD 3

#define BIONIC_EPOLLIN      0x00000001U
#define BIONIC_EPOLLPRI     0x00000002U
#define BIONIC_EPOLLOUT     0x00000004U
#define BIONIC_EPOLLERR     0x00000008U
#define BIONIC_EPOLLHUP     0x00000010U
#define BIONIC_EPOLLRDHUP   0x00002000U
#define BIONIC_EPOLLONESHOT (1U << 30)
#define BIONIC_EPOLLET      (1U << 31)
#define BIONIC_EPOLL_CLOEXEC 02000000

typedef union bionic_epoll_data {
    void *ptr;
    int fd;
    uint32_t u32;
    uint64_t u64;
} bionic_epoll_data_t;

typedef struct bionic_epoll_event {
    uint32_t events;
    bionic_epoll_data_t data;
} bionic_epoll_event_t;

int bionic_epoll_create(int size);
int bionic_epoll_create1(int flags);
int bionic_epoll_ctl(int epfd, int op, int fd, bionic_epoll_event_t *event);
int bionic_epoll_wait(int epfd, bionic_epoll_event_t *events, int maxevents, int timeout_ms);
int bionic_epoll_pwait(int epfd, bionic_epoll_event_t *events, int maxevents,
                       int timeout_ms, const void *sigmask);

/* Linux eventfd constants & API */
#define BIONIC_EFD_SEMAPHORE 1
#define BIONIC_EFD_NONBLOCK  04000
#define BIONIC_EFD_CLOEXEC   02000000

int bionic_eventfd(unsigned int initval, int flags);
int bionic_eventfd_read(int fd, uint64_t *value);
int bionic_eventfd_write(int fd, uint64_t value);

/* Android ashmem emulation */
#define BIONIC_ASHMEM_NAME_LEN 256
#define BIONIC_ASHMEM_SET_NAME       0x41007701UL
#define BIONIC_ASHMEM_GET_NAME       0x81007702UL
#define BIONIC_ASHMEM_SET_SIZE       0x40047703UL
#define BIONIC_ASHMEM_GET_SIZE       0x00007704UL
#define BIONIC_ASHMEM_SET_PROT_MASK  0x40047705UL
#define BIONIC_ASHMEM_GET_PROT_MASK  0x00007706UL
#define BIONIC_ASHMEM_PIN            0x40087707UL
#define BIONIC_ASHMEM_UNPIN          0x40087708UL
#define BIONIC_ASHMEM_GET_PIN_STATUS 0x00007709UL
#define BIONIC_ASHMEM_PURGE_ALL      0x0000770AUL

int bionic_ashmem_create_region(const char *name, size_t size);
int bionic_ashmem_set_prot(int fd, int prot);
int bionic_ashmem_get_size(int fd);
int bionic_ashmem_open_dev(void);
int bionic_ashmem_ioctl(int fd, unsigned long req, unsigned long arg);

/* Unified virtual FD dispatch (epoll / eventfd / ashmem / real POSIX fd) */
int bionic_compat_is_ashmem_fd(int fd);
int bionic_compat_is_eventfd(int fd);
int bionic_compat_is_epoll_fd(int fd);
int bionic_compat_close(int fd);
long bionic_compat_read(int fd, void *buf, size_t count);
long bionic_compat_write(int fd, const void *buf, size_t count);
void *bionic_compat_mmap_ashmem(int fd, size_t len, int prot, int flags, long offset);

/* ABI-safe pthread_rwlock_* handle table (Android 32-bit -> host/QNX pthread_rwlock_t) */
int bionic_pthread_rwlock_init(void *rwlock, const void *attr);
int bionic_pthread_rwlock_destroy(void *rwlock);
int bionic_pthread_rwlock_rdlock(void *rwlock);
int bionic_pthread_rwlock_tryrdlock(void *rwlock);
int bionic_pthread_rwlock_wrlock(void *rwlock);
int bionic_pthread_rwlock_trywrlock(void *rwlock);
int bionic_pthread_rwlock_unlock(void *rwlock);

/* Linux futex wait/wake emulation */
#define BIONIC_FUTEX_WAIT         0
#define BIONIC_FUTEX_WAKE         1
#define BIONIC_FUTEX_PRIVATE_FLAG 128

int bionic_futex(volatile int32_t *uaddr, int op, int32_t val, const void *timeout_ts);

/* Android 32-bit (ARMv7 / i686) struct stat / struct stat64 translation */
typedef struct {
    int32_t tv_sec;
    int32_t tv_nsec;
} bionic_timespec32_t;

typedef struct
#if defined(__i386__) || defined(__X86__)
__attribute__((packed, aligned(4)))
#endif
{
    uint64_t st_dev;
    uint8_t  __pad0[4];
    uint32_t __st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint8_t  __pad3[4];
    int64_t  st_size;
    uint32_t st_blksize;
    uint64_t st_blocks;
    bionic_timespec32_t st_atim;
    bionic_timespec32_t st_mtim;
    bionic_timespec32_t st_ctim;
    uint64_t st_ino;
} bionic_stat32_t;

int bionic_stat_path(const char *path, bionic_stat32_t *out);
int bionic_lstat_path(const char *path, bionic_stat32_t *out);
int bionic_fstat_fd(int fd, bionic_stat32_t *out);
int bionic_fstatat_path(int dirfd, const char *path, bionic_stat32_t *out, int flags);

/* Dynamic linker introspection & x86 QNX TLS setup */
int bionic_dl_iterate_phdr(int (*callback)(void *info, size_t size, void *data), void *data);
#ifdef __QNXNTO__
uintptr_t bionic_guest_exidx(uintptr_t pc, int *count);
#endif
int bionic_dladdr(const void *addr, void *dl_info);
void *bionic_dl_unwind_find_exidx(const void *pc, int *pcount);
int bionic_get_ld_library_path(char *buf, size_t buf_sz);
void bionic_init_x86_tls_gs(void);

/* In-memory Android system property service (__system_property_*) */
int bionic_set_system_property(const char *key, const char *value);
int bionic_get_system_property(const char *key, char *value, size_t value_sz);
const void *bionic_system_property_find(const char *key);
int bionic_system_property_read(const void *pi, char *name, char *value);
int bionic_system_property_foreach(void (*cb)(const void *, void *), void *cookie);
uint32_t bionic_system_property_serial(const void *pi);
uint32_t bionic_system_property_area_serial(void);

/* Android 32-bit dirent / DIR* translation */
void *bionic_opendir(const char *path);
int bionic_dirfd(void *dirp);
void *bionic_readdir(void *dirp);
int bionic_readdir_r(void *dirp, void *entry, void **result);
int bionic_closedir(void *dirp);

/* Android 32-bit signal / statvfs / uname translation */
int bionic_sigemptyset(void *set);
int bionic_sigfillset(void *set);
int bionic_sigaddset(void *set, int signum);
int bionic_sigaction(int signum, const void *act, void *oldact);
int bionic_sigprocmask(int how, const void *set, void *oldset);
int bionic_sigwait(const void *set, int *sig);
int bionic_statvfs_path(const char *path, void *out);
int bionic_fstatvfs_fd(int fd, void *out);
int bionic_uname(void *uts);

/* Linux <-> QNX errno & networking ABI translation (bionic_net_compat.c) */
int bionic_errno_to_linux(int e);
int bionic_errno_from_linux(int e);
int *bionic_linux_errno_cell(void);
int bionic_af_to_host(int af);
int bionic_af_to_linux(int af);
int bionic_host_sol_socket(void);
uint32_t bionic_sa_to_host(const void *lin, uint32_t len, void *out);
void bionic_sa_to_linux(const void *host, uint32_t hostlen, void *lin, uint32_t *linlen);
int bionic_msgflags_to_host(int f);
int bionic_msgflags_to_linux(int f);
int bionic_sockopt_to_host(int lvl, int opt, int *hlvl, int *hopt, int *errconv);
int bionic_oflags_to_host(int lf, int cur_host);
int bionic_oflags_to_linux(int hf);
short bionic_poll_to_host(short l);
short bionic_poll_to_linux(short h);
int bionic_eai_to_linux(int r);
int bionic_getaddrinfo_linux(const char *node, const char *svc, const void *lhints, void **lres);
void bionic_freeaddrinfo_linux(void *p);
int bionic_ni_flags_to_host(int lf);

#ifdef __cplusplus
}
#endif

#endif /* BIONIC_LOADER_H */
