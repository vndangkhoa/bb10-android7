#ifndef QNX_COMPAT_LINUX_ANDROID_ALARM_H_
#define QNX_COMPAT_LINUX_ANDROID_ALARM_H_

#include <sys/ioctl.h>
#include <time.h>

enum android_alarm_type {
    ANDROID_ALARM_RTC_WAKEUP,
    ANDROID_ALARM_RTC,
    ANDROID_ALARM_ELAPSED_REALTIME_WAKEUP,
    ANDROID_ALARM_ELAPSED_REALTIME,
    ANDROID_ALARM_SYSTEMTIME,
    ANDROID_ALARM_TYPE_COUNT,
};

#define ANDROID_ALARM_GET_TIME(type) _IOW('a', (4 | ((type) << 4)), struct timespec)
#define ANDROID_ALARM_SET(type)      _IOW('a', (2 | ((type) << 4)), struct timespec)
#define ANDROID_ALARM_SET_RTC        _IOW('a', 5, struct timespec)

#endif
