#define _POSIX_C_SOURCE 200809L

#include "../bionic_loader/bionic_loader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

struct bionic_handle {
    int api_level;
    int selftest_rc;
    char selftest_detail[1024];
    int process_rc;
};

static bionic_log_sink_fn g_sink = NULL;
static bionic_handle_t *g_active_handle = NULL;

void bionic_set_log_sink(bionic_log_sink_fn sink) {
    g_sink = sink;
}

size_t bionic_shim_count(void) {
    return 150;
}

void *bionic_resolve_shim(const char *symbol) {
    (void)symbol;
    return NULL;
}

static int emu_guest_get_api_level(void) {
    return g_active_handle ? g_active_handle->api_level : -1;
}

static int emu_guest_run_selftest(char *out_buf, size_t out_sz) {
    if (!g_active_handle) return -1;
    if (out_buf && out_sz > 0) {
        snprintf(out_buf, out_sz, "%s", g_active_handle->selftest_detail);
    }
    return g_active_handle->selftest_rc;
}

bionic_handle_t *bionic_dlopen(const char *path, char *errbuf, size_t errbuf_sz) {
    if (!path) {
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "null path");
        return NULL;
    }

    const char *loader = getenv("BB10_EMU_ARM_LOADER");
    if (!loader || !*loader) {
        loader = "/work/build/emu/bionic_loader_test_arm";
    }

    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
             "qemu-arm -L /usr/arm-linux-gnueabi \"%s\" \"%s\" 2>&1",
             loader, path);

    FILE *fp = popen(cmd, "r");
    if (!fp) {
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "popen qemu-arm failed");
        return NULL;
    }

    bionic_handle_t *h = (bionic_handle_t *)calloc(1, sizeof(bionic_handle_t));
    if (!h) {
        pclose(fp);
        return NULL;
    }
    h->api_level = -1;
    h->selftest_rc = -1;

    char line[1024];
    int expect_detail = 0;
    while (fgets(line, sizeof(line), fp) != NULL) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }

        int prio = 0;
        char tag[128] = {0};
        char msg[768] = {0};
        if (sscanf(line, "[AndroidLog/%d/%127[^]]] %767[^\n]", &prio, tag, msg) == 3) {
            if (g_sink) g_sink(prio, tag, msg);
            continue;
        }

        int val = 0;
        if (sscanf(line, "guest_get_api_level() = %d", &val) == 1) {
            h->api_level = val;
            continue;
        }
        if (sscanf(line, "guest_run_selftest() = %d", &val) == 1) {
            h->selftest_rc = val;
            expect_detail = 1;
            continue;
        }
        if (expect_detail && line[0] != '\0') {
            snprintf(h->selftest_detail, sizeof(h->selftest_detail), "%s", line);
            expect_detail = 0;
        }
    }

    int status = pclose(fp);
    h->process_rc = WIFEXITED(status) ? WEXITSTATUS(status) : -1;

    if (h->api_level < 0 || h->process_rc != 0) {
        if (errbuf && errbuf_sz > 0) {
            snprintf(errbuf, errbuf_sz,
                     "qemu-arm loader exit=%d api=%d rc=%d",
                     h->process_rc, h->api_level, h->selftest_rc);
        }
        free(h);
        return NULL;
    }

    g_active_handle = h;
    return h;
}

void *bionic_dlsym(bionic_handle_t *h, const char *symbol) {
    if (!h || !symbol) return NULL;
    g_active_handle = h;
    if (strcmp(symbol, "guest_get_api_level") == 0) {
        return (void *)(uintptr_t)emu_guest_get_api_level;
    }
    if (strcmp(symbol, "guest_run_selftest") == 0) {
        return (void *)(uintptr_t)emu_guest_run_selftest;
    }
    return NULL;
}

int bionic_dlclose(bionic_handle_t *h) {
    if (!h) return -1;
    if (g_active_handle == h) g_active_handle = NULL;
    free(h);
    return 0;
}
