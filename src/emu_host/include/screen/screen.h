#ifndef BB10_EMU_SCREEN_H
#define BB10_EMU_SCREEN_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct screen_context_emu *screen_context_t;
typedef void *screen_window_t;
typedef struct screen_event_emu *screen_event_t;

#define SCREEN_APPLICATION_CONTEXT 0

#define SCREEN_FORMAT_RGBA8888 8
#define SCREEN_USAGE_OPENGL_ES2 (1 << 5)
#define SCREEN_USAGE_ROTATION (1 << 9)

#define SCREEN_PROPERTY_BUTTONS 6
#define SCREEN_PROPERTY_FORMAT 14
#define SCREEN_PROPERTY_POSITION 35
#define SCREEN_PROPERTY_TYPE 38
#define SCREEN_PROPERTY_SIZE 40
#define SCREEN_PROPERTY_SOURCE_POSITION 41
#define SCREEN_PROPERTY_USAGE 48
#define SCREEN_PROPERTY_KEY_CAP 24
#define SCREEN_PROPERTY_KEY_FLAGS 25
#define SCREEN_PROPERTY_KEY_SCAN 27
#define SCREEN_PROPERTY_KEY_SYM 28

#define SCREEN_LEFT_MOUSE_BUTTON (1 << 0)

#define SCREEN_EVENT_POINTER 6
#define SCREEN_EVENT_KEYBOARD 7
#define SCREEN_EVENT_MTOUCH_PRETOUCH 99
#define SCREEN_EVENT_MTOUCH_TOUCH 100
#define SCREEN_EVENT_MTOUCH_MOVE 101
#define SCREEN_EVENT_MTOUCH_RELEASE 102

int screen_create_context(screen_context_t *pctx, int flags);
int screen_destroy_context(screen_context_t ctx);
int screen_create_window(screen_window_t *pwin, screen_context_t ctx);
int screen_destroy_window(screen_window_t win);
int screen_set_window_property_iv(screen_window_t win, int pname, const int *param);
int screen_get_window_property_iv(screen_window_t win, int pname, int *param);
int screen_create_window_buffers(screen_window_t win, int count);
int screen_request_events(screen_context_t ctx);
int screen_stop_events(screen_context_t ctx);
int screen_get_event_property_iv(screen_event_t ev, int pname, int *param);

#ifdef __cplusplus
}
#endif

#endif /* BB10_EMU_SCREEN_H */
