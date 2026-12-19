#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sync/sync.h>

int sync_wait(int fd, int timeout) {
    (void)fd;
    (void)timeout;
    return 0;
}

int sync_merge(const char* name, int fd1, int fd2) {
    (void)name;
    (void)fd1;
    (void)fd2;
    errno = ENOSYS;
    return -1;
}

struct sync_fence_info_data* sync_fence_info(int fd) {
    (void)fd;
    errno = ENOSYS;
    return NULL;
}

struct sync_pt_info* sync_pt_info(struct sync_fence_info_data* info,
                                  struct sync_pt_info* itr) {
    (void)info;
    (void)itr;
    return NULL;
}

void sync_fence_info_free(struct sync_fence_info_data* info) {
    free(info);
}

int sw_sync_timeline_create(void) {
    errno = ENOSYS;
    return -1;
}

int sw_sync_timeline_inc(int fd, unsigned count) {
    (void)fd;
    (void)count;
    errno = ENOSYS;
    return -1;
}

int sw_sync_fence_create(int fd, const char* name, unsigned value) {
    (void)fd;
    (void)name;
    (void)value;
    errno = ENOSYS;
    return -1;
}
