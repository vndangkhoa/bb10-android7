#ifndef QNX_COMPAT_LANGINFO_H
#define QNX_COMPAT_LANGINFO_H

typedef int nl_item;

#ifndef CODESET
#define CODESET 14
#endif

#ifdef __cplusplus
extern "C" {
#endif
char *nl_langinfo(nl_item item);
#ifdef __cplusplus
}
#endif

#endif
