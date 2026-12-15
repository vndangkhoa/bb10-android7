#ifndef BB10_EMU_BPS_SCREEN_H
#define BB10_EMU_BPS_SCREEN_H

#include <bps/bps.h>
#include <screen/screen.h>

#ifdef __cplusplus
extern "C" {
#endif

int screen_get_domain(void);
screen_event_t screen_event_get_event(bps_event_t *event);

#ifdef __cplusplus
}
#endif

#endif /* BB10_EMU_BPS_SCREEN_H */
