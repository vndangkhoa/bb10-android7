#ifndef __QNXNTO__
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#ifdef __QNXNTO__
#include <devctl.h>
#if defined(BB10_PROBE_SCREEN)
#include <screen/screen.h>
#endif
#endif

#define BINDER_VERSION_LINUX_CMD 0xC0046209UL /* _IOWR('b', 9, int32_t) */

typedef struct {
    const char *path;
    int exists;
    int is_symlink;
    int readable;
    int rw_open;
    int open_errno;
    unsigned int mode;
    long uid;
    long gid;
    char link_target[256];
} path_probe_t;

static void probe_path(const char *path, path_probe_t *out) {
    struct stat st;
    memset(out, 0, sizeof(*out));
    out->path = path;
    if (lstat(path, &st) != 0) {
        out->open_errno = errno;
        return;
    }
    out->exists = 1;
    out->mode = (unsigned int)(st.st_mode & 07777U);
    out->uid = (long)st.st_uid;
    out->gid = (long)st.st_gid;
    if (S_ISLNK(st.st_mode)) {
        out->is_symlink = 1;
        ssize_t n = readlink(path, out->link_target, sizeof(out->link_target) - 1);
        if (n >= 0) {
            out->link_target[n] = '\0';
        }
    }
    out->readable = (access(path, R_OK) == 0);
    if (!S_ISDIR(st.st_mode)) {
        int fd = open(path, O_RDWR | O_NONBLOCK);
        if (fd >= 0) {
            out->rw_open = 1;
            close(fd);
        } else {
            out->open_errno = errno;
        }
    }
}

static int count_dir_entries(const char *path) {
    DIR *d = opendir(path);
    if (!d) {
        return -1;
    }
    int count = 0;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
            continue;
        }
        count++;
    }
    closedir(d);
    return count;
}

static void probe_binder(int *opened, int *linux_ver, int *linux_err,
                         int *qnx_ver, int *qnx_err) {
    *opened = 0;
    *linux_ver = -1;
    *linux_err = 0;
    *qnx_ver = -1;
    *qnx_err = 0;

    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        *linux_err = errno;
        *qnx_err = errno;
        return;
    }
    *opened = 1;

    int32_t ver = 0;
    if (ioctl(fd, (unsigned long)BINDER_VERSION_LINUX_CMD, &ver) == 0) {
        *linux_ver = (int)ver;
    } else {
        *linux_err = errno;
    }

#ifdef __QNXNTO__
    int32_t dver = 0;
    int info = 0;
    int dcmd = (int)__DIOTF('b', 9, int32_t);
    int rc = devctl(fd, dcmd, &dver, sizeof(dver), &info);
    if (rc == EOK) {
        *qnx_ver = (int)dver;
    } else {
        *qnx_err = rc;
    }
#endif

    close(fd);
}

static void probe_screen(int *supported, int *ctx_ok, int *displays, int *scr_err) {
    *supported = 0;
    *ctx_ok = 0;
    *displays = -1;
    *scr_err = 0;
#if defined(__QNXNTO__) && defined(BB10_PROBE_SCREEN)
    *supported = 1;
    screen_context_t ctx = NULL;
    if (screen_create_context(&ctx, SCREEN_APPLICATION_CONTEXT) == 0 && ctx != NULL) {
        *ctx_ok = 1;
        int cnt = 0;
        if (screen_get_context_property_iv(ctx, SCREEN_PROPERTY_DISPLAY_COUNT, &cnt) == 0) {
            *displays = cnt;
        }
        screen_destroy_context(ctx);
    } else {
        *scr_err = errno;
    }
#endif
}

static void json_escape_print(const char *s) {
    putchar('"');
    for (; s && *s; s++) {
        if (*s == '"' || *s == '\\') {
            putchar('\\');
        }
        putchar(*s);
    }
    putchar('"');
}

int main(int argc, char **argv) {
    int json_mode = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0) {
            json_mode = 1;
        }
    }

    static const char *k_paths[] = {
        "/dev/binder",
        "/dev/android",
        "/dev/alarm",
        "/dev/log/main",
        "/dev/log",
        "/dev/shmem",
        "/dev/screen",
        "/pps/services/android",
        "/system",
        "/system/bin",
        "/system/lib",
        "/data"
    };
    const size_t n_paths = sizeof(k_paths) / sizeof(k_paths[0]);
    path_probe_t probes[sizeof(k_paths) / sizeof(k_paths[0])];
    for (size_t i = 0; i < n_paths; i++) {
        probe_path(k_paths[i], &probes[i]);
    }

    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);

    int b_open = 0, b_lver = -1, b_lerr = 0, b_qver = -1, b_qerr = 0;
    probe_binder(&b_open, &b_lver, &b_lerr, &b_qver, &b_qerr);

    int s_sup = 0, s_ok = 0, s_disp = -1, s_err = 0;
    probe_screen(&s_sup, &s_ok, &s_disp, &s_err);

    int bin_count = count_dir_entries("/system/bin");
    int lib_count = count_dir_entries("/system/lib");

    if (json_mode) {
        printf("{\n");
        printf("  \"uid\": %ld,\n", (long)getuid());
        printf("  \"euid\": %ld,\n", (long)geteuid());
        printf("  \"is_root\": %s,\n", geteuid() == 0 ? "true" : "false");
        printf("  \"sysname\": "); json_escape_print(u.sysname); printf(",\n");
        printf("  \"release\": "); json_escape_print(u.release); printf(",\n");
        printf("  \"machine\": "); json_escape_print(u.machine); printf(",\n");
        printf("  \"system_bin_count\": %d,\n", bin_count);
        printf("  \"system_lib_count\": %d,\n", lib_count);
        printf("  \"binder\": {\"opened\": %s, \"linux_ioctl_ver\": %d, \"linux_ioctl_errno\": %d, "
               "\"qnx_devctl_ver\": %d, \"qnx_devctl_errno\": %d},\n",
               b_open ? "true" : "false", b_lver, b_lerr, b_qver, b_qerr);
        printf("  \"screen\": {\"compiled\": %s, \"ctx_ok\": %s, \"display_count\": %d, \"errno\": %d},\n",
               s_sup ? "true" : "false", s_ok ? "true" : "false", s_disp, s_err);
        printf("  \"paths\": [\n");
        for (size_t i = 0; i < n_paths; i++) {
            const path_probe_t *p = &probes[i];
            printf("    {\"path\": "); json_escape_print(p->path);
            printf(", \"exists\": %s, \"symlink\": %s, \"target\": ",
                   p->exists ? "true" : "false",
                   p->is_symlink ? "true" : "false");
            json_escape_print(p->link_target);
            printf(", \"readable\": %s, \"rw_open\": %s, \"mode\": \"0%o\", \"errno\": %d}%s\n",
                   p->readable ? "true" : "false",
                   p->rw_open ? "true" : "false",
                   p->mode,
                   p->open_errno,
                   (i + 1 < n_paths) ? "," : "");
        }
        printf("  ]\n");
        printf("}\n");
        return 0;
    }

    printf("=== BB10 Rooted Android ABI Probe ===\n");
    printf("Identity : uid=%ld euid=%ld (%s)\n",
           (long)getuid(), (long)geteuid(),
           geteuid() == 0 ? "ROOT" : "unprivileged");
    printf("Kernel   : %s %s (%s)\n", u.sysname, u.release, u.machine);
    printf("System   : /system/bin entries=%d, /system/lib entries=%d\n", bin_count, lib_count);
    printf("Binder   : opened=%s linux_ioctl_ver=%d (%s) qnx_devctl_ver=%d (%s)\n",
           b_open ? "yes" : "no",
           b_lver, b_lerr ? strerror(b_lerr) : "ok",
           b_qver, b_qerr ? strerror(b_qerr) : "ok");
    printf("Screen   : compiled=%s ctx_ok=%s displays=%d (%s)\n",
           s_sup ? "yes" : "no",
           s_ok ? "yes" : "no",
           s_disp,
           s_err ? strerror(s_err) : "ok");
    printf("Paths:\n");
    for (size_t i = 0; i < n_paths; i++) {
        const path_probe_t *p = &probes[i];
        if (!p->exists) {
            printf("  %-22s missing (%s)\n", p->path, strerror(p->open_errno));
        } else {
            printf("  %-22s mode=0%03o uid=%ld gid=%ld read=%s rw=%s%s%s%s\n",
                   p->path, p->mode, p->uid, p->gid,
                   p->readable ? "yes" : "no",
                   p->rw_open ? "yes" : "no",
                   p->is_symlink ? " -> " : "",
                   p->is_symlink ? p->link_target : "",
                   (!p->rw_open && p->open_errno) ? "" : "");
        }
    }
    return 0;
}
