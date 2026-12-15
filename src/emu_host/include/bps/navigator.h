#ifndef BB10_EMU_BPS_NAVIGATOR_H
#define BB10_EMU_BPS_NAVIGATOR_H

#include <bps/bps.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NAVIGATOR_EXIT 0x01
#define NAVIGATOR_WINDOW_ACTIVE 0x02
#define NAVIGATOR_WINDOW_INACTIVE 0x03

int navigator_get_domain(void);
int navigator_request_events(int flags);

#ifdef __cplusplus
}
#endif

#endif /* BB10_EMU_BPS_NAVIGATOR_H */
