#include "../src/bionic_loader/bionic_loader.h"

#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    const char *so_path = (argc > 1) ? argv[1] : "dist/libguest_android7.so";
    bionic_elf_info_t info;

    printf("=== Host ELF & Shim Coverage Test ===\n");
    printf("Inspecting: %s\n", so_path);

    if (bionic_elf_inspect_file(so_path, &info) != 0 || !info.valid) {
        fprintf(stderr, "FAIL: ELF inspect error: %s\n", info.error);
        return 1;
    }

    printf("ELF32 ARM ET_DYN: load_segments=%u span=0x%x sysv_hash=%d gnu_hash=%d\n",
           info.load_segments, info.span, info.has_hash, info.has_gnu_hash);

    printf("DT_NEEDED (%zu):", info.needed_count);
    for (size_t i = 0; i < info.needed_count; i++) {
        printf(" %s", info.needed[i]);
    }
    printf("\n");

    int has_api = bionic_elf_has_export(so_path, "guest_get_api_level");
    int has_self = bionic_elf_has_export(so_path, "guest_run_selftest");
    printf("Exports: guest_get_api_level=%d guest_run_selftest=%d\n", has_api, has_self);

    if (!has_api || !has_self) {
        fprintf(stderr, "FAIL: missing expected guest exports\n");
        return 2;
    }

    printf("Imported undefined symbols (%zu total, shim registry=%zu):\n",
           info.import_count, bionic_shim_count());
    for (size_t i = 0; i < info.import_count; i++) {
        printf("  [%s] %-30s (bind=%u type=%u)\n",
               info.imports[i].resolved ? "OK  " : "MISS",
               info.imports[i].name,
               info.imports[i].bind,
               info.imports[i].type);
    }

    if (info.unresolved_required > 0) {
        fprintf(stderr, "FAIL: %zu required Bionic symbols lack QNX shims!\n",
                info.unresolved_required);
        return 3;
    }

    printf("PASS: 100%% of required Bionic symbols resolved to QNX shims.\n");
    return 0;
}
