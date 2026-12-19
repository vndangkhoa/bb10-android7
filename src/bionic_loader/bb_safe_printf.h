#ifndef BB_SAFE_PRINTF_H
#define BB_SAFE_PRINTF_H

#include <stdarg.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

int bb_safe_vsnprintf(char *buf, size_t n, const char *fmt, va_list ap);
int bb_safe_snprintf(char *buf, size_t n, const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* BB_SAFE_PRINTF_H */
