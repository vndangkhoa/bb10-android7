#include "bionic_loader.h"

#include <stdio.h>
#include <stdlib.h>

static void cli_log_sink(int prio, const char *tag, const char *msg) {
    printf("[AndroidLog/%d/%s] %s\n", prio, tag, msg);
}

typedef int (*guest_get_api_level_fn)(void);
typedef int (*guest_run_selftest_fn)(char *out_buf, size_t out_sz);

int main(int argc, char **argv) {
    const char *so_path = (argc > 1) ? argv[1] : "libguest_android7.so";
    char errbuf[256] = {0};

    bionic_set_log_sink(cli_log_sink);

    printf("bb10-android7 Bionic ELF Loader CLI (shims=%zu)\n", bionic_shim_count());
    printf("Loading: %s\n", so_path);

    bionic_handle_t *h = bionic_dlopen(so_path, errbuf, sizeof(errbuf));
    if (!h) {
        fprintf(stderr, "FAIL: bionic_dlopen error: %s\n", errbuf);
        return 1;
    }

    guest_get_api_level_fn get_api = (guest_get_api_level_fn)bionic_dlsym(h, "guest_get_api_level");
    guest_run_selftest_fn run_test = (guest_run_selftest_fn)bionic_dlsym(h, "guest_run_selftest");

    if (!get_api || !run_test) {
        fprintf(stderr, "FAIL: missing expected guest symbols (get_api=%p, run_test=%p)\n",
                (void *)get_api, (void *)run_test);
        bionic_dlclose(h);
        return 2;
    }

    int api = get_api();
    printf("guest_get_api_level() = %d\n", api);

    char out[1024] = {0};
    int rc = run_test(out, sizeof(out));
    printf("guest_run_selftest() = %d\n%s\n", rc, out);

    bionic_dlclose(h);
    return (rc == 0 && api >= 24) ? 0 : 3;
}
