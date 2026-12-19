#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/utsname.h>
#include <unistd.h>

#define BINDER_VERSION_CMD 0xC0046209UL

int main(void) {
    struct utsname u;
    memset(&u, 0, sizeof(u));
    (void)uname(&u);
    int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
    int32_t ver = -1;
    int ioctl_rc = -1;
    int ioctl_err = 0;
    if (fd >= 0) {
        ioctl_rc = ioctl(fd, BINDER_VERSION_CMD, &ver);
        if (ioctl_rc != 0) ioctl_err = errno;
        close(fd);
    }
    printf("BIONIC_ELF_OK pid=%ld uid=%ld sys=%s/%s binder_fd=%d ioctl_rc=%d ver=%d err=%s\n",
           (long)getpid(), (long)getuid(), u.sysname, u.machine,
           fd, ioctl_rc, (int)ver, ioctl_err ? strerror(ioctl_err) : "ok");
    return (fd >= 0 && ver == 7) ? 0 : 1;
}
