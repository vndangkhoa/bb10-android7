#ifndef QNX_COMPAT_BACKTRACE_H_
#define QNX_COMPAT_BACKTRACE_H_

#include <backtrace/BacktraceMap.h>
#include <backtrace/backtrace_constants.h>
#include <stdint.h>
#include <sys/types.h>
#include <ucontext.h>
#include <string>
#include <vector>

struct backtrace_frame_data_t {
    size_t num = 0;
    uintptr_t pc = 0;
    uintptr_t sp = 0;
    size_t stack_size = 0;
    backtrace_map_t map;
    std::string func_name;
    uintptr_t func_offset = 0;
};

class Backtrace {
public:
    typedef std::vector<backtrace_frame_data_t>::const_iterator const_iterator;
    virtual ~Backtrace() {}

    static Backtrace* Create(pid_t /*pid*/, pid_t /*tid*/, BacktraceMap* /*map*/ = nullptr) {
        return new Backtrace();
    }

    virtual bool Unwind(size_t /*num_ignore_frames*/, ucontext_t* /*context*/ = nullptr) {
        return false;
    }

    size_t NumFrames() const { return frames_.size(); }
    const_iterator begin() const { return frames_.begin(); }
    const_iterator end() const { return frames_.end(); }
    int GetError() const { return 0; }
    std::string GetErrorString(int /*err*/) const { return "unavailable on QNX"; }
    std::string FormatFrameData(size_t /*frame_num*/) const { return ""; }
    std::string FormatFrameData(const backtrace_frame_data_t* /*frame*/) const { return ""; }

private:
    std::vector<backtrace_frame_data_t> frames_;
};

#endif
