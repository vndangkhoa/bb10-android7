#include <utils/CallStack.h>
#include <utils/Printer.h>
#include <utils/ProcessCallStack.h>

#include <string.h>

namespace android {

CallStack::CallStack() {}

CallStack::CallStack(const char* logtag, int32_t ignoreDepth) {
    this->update(ignoreDepth + 1);
    this->log(logtag);
}

CallStack::~CallStack() {}

void CallStack::update(int32_t /*ignoreDepth*/, pid_t /*tid*/) {
    mFrameLines.clear();
}

void CallStack::log(const char* logtag, android_LogPriority priority, const char* prefix) const {
    LogPrinter printer(logtag, priority, prefix, false);
    print(printer);
}

void CallStack::dump(int fd, int indent, const char* prefix) const {
    FdPrinter printer(fd, indent, prefix);
    print(printer);
}

String8 CallStack::toString(const char* prefix) const {
    String8 str;
    String8Printer printer(&str, prefix);
    print(printer);
    return str;
}

void CallStack::print(Printer& printer) const {
    for (size_t i = 0; i < mFrameLines.size(); i++) {
        printer.printLine(mFrameLines[i]);
    }
}

ProcessCallStack::ProcessCallStack() {
    memset(&mTimeUpdated, 0, sizeof(mTimeUpdated));
}

ProcessCallStack::ProcessCallStack(const ProcessCallStack& rhs)
    : mThreadMap(rhs.mThreadMap), mTimeUpdated(rhs.mTimeUpdated) {}

ProcessCallStack::~ProcessCallStack() {}

void ProcessCallStack::update() {
    clear();
}

void ProcessCallStack::log(const char* logtag, android_LogPriority priority, const char* prefix) const {
    LogPrinter printer(logtag, priority, prefix, false);
    printer.printLine("ProcessCallStack: unavailable on QNX");
}

void ProcessCallStack::dump(int fd, int indent, const char* prefix) const {
    FdPrinter printer(fd, indent, prefix);
    printer.printLine("ProcessCallStack: unavailable on QNX");
}

String8 ProcessCallStack::toString(const char* prefix) const {
    String8 str;
    if (prefix) str.append(prefix);
    str.append("ProcessCallStack: unavailable on QNX\n");
    return str;
}

void ProcessCallStack::print(Printer& printer) const {
    printer.printLine("ProcessCallStack: unavailable on QNX");
}

size_t ProcessCallStack::size() const {
    return mThreadMap.size();
}

void ProcessCallStack::clear() {
    mThreadMap.clear();
}

}  // namespace android
