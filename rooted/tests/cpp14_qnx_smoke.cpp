#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <string>
#include <sys/ioctl.h>
#include <unistd.h>
#include <vector>

namespace {

constexpr int32_t kExpectedBinderVer = 7;
constexpr unsigned long kBinderVersionCmd = 0xC0046209UL;

struct BinderSession {
    int fd;
    explicit BinderSession(const char *path) : fd(open(path, O_RDWR | O_CLOEXEC)) {}
    ~BinderSession() {
        if (fd >= 0) close(fd);
    }
};

} // namespace

int main() {
    auto add_generic = [](auto a, auto b) { return a + b; };
    std::unique_ptr<BinderSession> session(new BinderSession("/dev/binder"));
    std::vector<std::string> tags{"clang21", "c++14", "qnx8-armv7"};
    std::atomic<int> counter{add_generic(3, 4)};

    int32_t ver = -1;
    if (session->fd >= 0) {
        (void)ioctl(session->fd, kBinderVersionCmd, &ver);
    }

    std::printf("CPP14_OK sum=%d tags=%s/%s/%s expected=%d binder_fd=%d binder_ver=%d\n",
                counter.load(),
                tags[0].c_str(), tags[1].c_str(), tags[2].c_str(),
                kExpectedBinderVer, session->fd, ver);
    return (session->fd >= 0 && ver == kExpectedBinderVer) ? 0 : 1;
}
