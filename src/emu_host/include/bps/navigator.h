#ifndef BB10_EMU_BPS_NAVIGATOR_H
#define BB10_EMU_BPS_NAVIGATOR_H

#include <bps/bps.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAVIGATOR_EXIT 0x01
#define NAVIGATOR_WINDOW_ACTIVE 0x02
#define NAVIGATOR_WINDOW_INACTIVE 0x03
#define NAVIGATOR_SWIPE_DOWN 0x04
#define NAVIGATOR_INVOKE_TARGET 0x10

int navigator_get_domain(void);
int navigator_request_events(int flags);
int navigator_add_uri(const char *icon_path,
                      const char *icon_label,
                      const char *default_category,
                      const char *url,
                      char **err);

#ifdef __cplusplus
}
#endif

#endif /* BB10_EMU_BPS_NAVIGATOR_H */
