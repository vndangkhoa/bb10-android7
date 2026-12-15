#ifndef BB10_EMU_BPS_NAVIGATOR_INVOKE_H
#define BB10_EMU_BPS_NAVIGATOR_INVOKE_H

#include <bps/bps.h>
#include <bps/navigator.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct navigator_invoke_invocation navigator_invoke_invocation_t;

const navigator_invoke_invocation_t *navigator_invoke_event_get_invocation(bps_event_t *event);
const char *navigator_invoke_invocation_get_action(const navigator_invoke_invocation_t *invocation);
const char *navigator_invoke_invocation_get_uri(const navigator_invoke_invocation_t *invocation);
const char *navigator_invoke_invocation_get_target(const navigator_invoke_invocation_t *invocation);
const char *navigator_invoke_invocation_get_type(const navigator_invoke_invocation_t *invocation);

#ifdef __cplusplus
}
#endif

#endif /* BB10_EMU_BPS_NAVIGATOR_INVOKE_H */
