#ifndef __QNXNTO__
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifdef __QNXNTO__
#include <sys/pathmgr.h>
#endif

static void usage(const char *prog) {
    fprintf(stderr, "Usage: %s set <target> <linkpath> | unset <linkpath>\n", prog);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        usage(argv[0]);
        return 2;
    }

    if (strcmp(argv[1], "set") == 0) {
        if (argc != 4) {
            usage(argv[0]);
            return 2;
        }
        const char *target = argv[2];
        const char *linkpath = argv[3];
#ifdef __QNXNTO__
        (void)pathmgr_unlink(linkpath);
        if (pathmgr_symlink(target, linkpath) != 0) {
            fprintf(stderr, "pathmgr_symlink(%s -> %s) failed: %s\n",
                    linkpath, target, strerror(errno));
            return 1;
        }
#else
        (void)unlink(linkpath);
        if (symlink(target, linkpath) != 0) {
            fprintf(stderr, "symlink(%s -> %s) failed: %s\n",
                    linkpath, target, strerror(errno));
            return 1;
        }
#endif
        printf("PATHMGR_SET %s -> %s\n", linkpath, target);
        return 0;
    }

    if (strcmp(argv[1], "unset") == 0) {
        if (argc != 3) {
            usage(argv[0]);
            return 2;
        }
        const char *linkpath = argv[2];
#ifdef __QNXNTO__
        if (pathmgr_unlink(linkpath) != 0 && errno != ENOENT) {
            fprintf(stderr, "pathmgr_unlink(%s) failed: %s\n",
                    linkpath, strerror(errno));
            return 1;
        }
#else
        if (unlink(linkpath) != 0 && errno != ENOENT) {
            fprintf(stderr, "unlink(%s) failed: %s\n",
                    linkpath, strerror(errno));
            return 1;
        }
#endif
        printf("PATHMGR_UNSET %s\n", linkpath);
        return 0;
    }

    usage(argv[0]);
    return 2;
}
