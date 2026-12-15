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
    char name[256];
};

typedef struct {
    char name[128];
    void *addr;
} emu_dyn_sym_t;

static bionic_log_sink_fn g_sink = NULL;
static bionic_handle_t *g_active_handle = NULL;
static char g_last_err[256] = {0};
static int g_has_err = 0;
static char g_search_paths[16][256];
static size_t g_search_path_count = 0;
static emu_dyn_sym_t g_dyn_syms[128];
static size_t g_dyn_sym_count = 0;

static void set_err(const char *msg) {
    if (msg && *msg) {
        snprintf(g_last_err, sizeof(g_last_err), "%s", msg);
        g_has_err = 1;
    } else {
        g_last_err[0] = '\0';
        g_has_err = 0;
    }
}

void bionic_set_log_sink(bionic_log_sink_fn sink) {
    g_sink = sink;
}

void bionic_add_search_path(const char *dir) {
    if (!dir || !*dir || g_search_path_count >= 16) return;
    for (size_t i = 0; i < g_search_path_count; i++) {
        if (strcmp(g_search_paths[i], dir) == 0) return;
    }
    snprintf(g_search_paths[g_search_path_count++], 256, "%s", dir);
}

void bionic_clear_search_paths(void) {
    g_search_path_count = 0;
}

int bionic_register_symbol(const char *name, void *addr) {
    if (!name || !*name) return -1;
    for (size_t i = 0; i < g_dyn_sym_count; i++) {
        if (strcmp(g_dyn_syms[i].name, name) == 0) {
            g_dyn_syms[i].addr = addr;
            return 0;
        }
    }
    if (g_dyn_sym_count >= 128) return -1;
    snprintf(g_dyn_syms[g_dyn_sym_count].name, sizeof(g_dyn_syms[0].name), "%s", name);
    g_dyn_syms[g_dyn_sym_count].addr = addr;
    g_dyn_sym_count++;
    return 0;
}

size_t bionic_shim_count(void) {
    return 296 + g_dyn_sym_count;
}

void *bionic_resolve_shim(const char *symbol) {
    if (!symbol) return NULL;
    for (size_t i = 0; i < g_dyn_sym_count; i++) {
        if (strcmp(g_dyn_syms[i].name, symbol) == 0) {
            return g_dyn_syms[i].addr;
        }
    }
    return NULL;
}

const char *bionic_dlerror(void) {
    if (!g_has_err) return NULL;
    g_has_err = 0;
    return g_last_err;
}

size_t bionic_loaded_count(void) {
    return g_active_handle ? 1 : 0;
}

const char *bionic_loaded_name(size_t index) {
    if (index == 0 && g_active_handle) return g_active_handle->name;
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
        set_err("null path");
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "%s", g_last_err);
        return NULL;
    }

    if (strstr(path, "libguest_android7") == NULL) {
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "x86_64 emu bridge: in-process 32-bit guest DSO (%s) runs on QNX ARMv7/x86",
                 path);
        set_err(msg);
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "%s", msg);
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
        set_err("popen qemu-arm failed");
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "%s", g_last_err);
        return NULL;
    }

    bionic_handle_t *h = (bionic_handle_t *)calloc(1, sizeof(bionic_handle_t));
    if (!h) {
        pclose(fp);
        return NULL;
    }
    h->api_level = -1;
    h->selftest_rc = -1;
    const char *slash = strrchr(path, '/');
    snprintf(h->name, sizeof(h->name), "%s", slash ? slash + 1 : path);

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
        char msg[256];
        snprintf(msg, sizeof(msg),
                 "qemu-arm loader exit=%d api=%d rc=%d",
                 h->process_rc, h->api_level, h->selftest_rc);
        set_err(msg);
        if (errbuf && errbuf_sz > 0) snprintf(errbuf, errbuf_sz, "%s", msg);
        free(h);
        return NULL;
    }

    set_err(NULL);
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
    return bionic_resolve_shim(symbol);
}

void *bionic_dlsym_global(const char *symbol) {
    if (!symbol) return NULL;
    if (g_active_handle) {
        void *p = bionic_dlsym(g_active_handle, symbol);
        if (p) return p;
    }
    return bionic_resolve_shim(symbol);
}

int bionic_dlclose(bionic_handle_t *h) {
    if (!h) return -1;
    if (g_active_handle == h) g_active_handle = NULL;
    free(h);
    return 0;
}
