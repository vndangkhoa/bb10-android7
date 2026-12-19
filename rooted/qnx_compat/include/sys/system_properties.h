#ifndef QNX_COMPAT_SYS_SYSTEM_PROPERTIES_H_
#define QNX_COMPAT_SYS_SYSTEM_PROPERTIES_H_

#include <stdint.h>
#include <sys/cdefs.h>

__BEGIN_DECLS

#define PROP_NAME_MAX   32
#define PROP_VALUE_MAX  92

typedef struct prop_info prop_info;

/* Implemented in BB10 /system/lib/libbionic.so */
extern const prop_info *__system_property_find(const char *name);
extern int __system_property_read(const prop_info *pi, char *name, char *value);
extern const prop_info *__system_property_find_nth(unsigned n);
extern int __system_property_get(const char *name, char *value);
extern int __system_property_set(const char *key, const char *value);
extern unsigned int __system_property_wait_serial(unsigned int oldserial);
extern unsigned int __system_property_serial(const prop_info *pi);
extern unsigned int __system_property_area_serial(void);

/* Provided by libqnx_aosp_compat using __system_property_find_nth */
extern int __system_property_foreach(
    void (*propfn)(const prop_info *pi, void *cookie),
    void *cookie);

__END_DECLS

#endif
