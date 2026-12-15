#ifndef BB10_EMU_BPS_H
#define BB10_EMU_BPS_H

#ifdef __cplusplus
extern "C" {
#endif

#define BPS_SUCCESS 0
#define BPS_FAILURE -1

typedef struct bps_event_emu bps_event_t;

int bps_initialize(void);
void bps_shutdown(void);
int bps_get_event(bps_event_t **event, int timeout_ms);
int bps_event_get_domain(bps_event_t *event);
unsigned int bps_event_get_code(bps_event_t *event);
void bps_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif /* BB10_EMU_BPS_H */
