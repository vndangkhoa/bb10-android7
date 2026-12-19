#ifndef QNX_COMPAT_BACKTRACE_MAP_H_
#define QNX_COMPAT_BACKTRACE_MAP_H_

#include <stdint.h>
#include <sys/types.h>
#include <string>
#include <vector>

struct backtrace_map_t {
    uintptr_t start = 0;
    uintptr_t end = 0;
    uintptr_t offset = 0;
    uintptr_t load_base = 0;
    int flags = 0;
    std::string name;
};

class BacktraceMap {
public:
    typedef std::vector<backtrace_map_t>::const_iterator const_iterator;
    virtual ~BacktraceMap() {}
    static BacktraceMap* Create(pid_t /*pid*/, bool /*uncached*/ = false) {
        return new BacktraceMap();
    }
    const_iterator begin() const { return maps_.begin(); }
    const_iterator end() const { return maps_.end(); }
private:
    std::vector<backtrace_map_t> maps_;
};

class ScopedBacktraceMapIteratorLock {
public:
    explicit ScopedBacktraceMapIteratorLock(BacktraceMap* /*map*/) {}
};

#endif
