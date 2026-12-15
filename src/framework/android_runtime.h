#ifndef BB10_ANDROID_RUNTIME_H
#define BB10_ANDROID_RUNTIME_H

#include "../render/gl_canvas.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct android_runtime android_runtime_t;

/* Touch event types accepted by android_runtime_on_touch().
 * QNX SCREEN_EVENT_MTOUCH_TOUCH (100), MOVE (101), RELEASE (102) are also accepted directly. */
typedef enum {
    ANDROID_TOUCH_DOWN = 0,
    ANDROID_TOUCH_MOVE = 1,
    ANDROID_TOUCH_UP   = 2
} android_touch_type_t;

/* Key flags matching QNX SCREEN_PROPERTY_KEY_FLAGS */
#define ANDROID_KEY_FLAG_DOWN   0x00000001
#define ANDROID_KEY_FLAG_REPEAT 0x00000002

/* Optional external log sink callback */
typedef void (*android_runtime_log_fn)(const char *line, void *user_data);

/* Optional platform hook to pin an Android app icon to the BB10 OS Home Screen.
 * Return 0 on success, non-zero on error (writing a short reason into errbuf). */
typedef int (*android_pin_homescreen_fn)(const char *icon_path,
                                         const char *app_label,
                                         const char *pkg_name,
                                         const char *apk_path,
                                         char *errbuf,
                                         size_t errsz,
                                         void *user_data);

typedef struct {
    int headless; /* Non-zero disables GLES2 gl_presenter_t (for headless unit tests) */
    int m2a_ok;
    int m2b_ok;
    size_t shim_count;
    const char *m2a_detail;
    const char *prefs_dir;       /* NULL -> defaults to "data/prefs" */
    const char *native_cache_dir;/* NULL -> defaults to "data/native_cache" */
    const char *installed_dir;   /* NULL -> defaults to "data/installed" */
    const char *icons_dir;       /* NULL -> QNX shared/misc/bb10a7_icons or "data/icons" */
    const char *extra_apk_dirs[4];
    size_t extra_apk_dir_count;
    android_runtime_log_fn log_fn;
    void *log_user_data;
    android_pin_homescreen_fn pin_to_homescreen;
    void *pin_user_data;
} android_runtime_config_t;

/* --- Top-Level Runtime API (consumed by src/shell/main.c) --- */

/**
 * Create the in-process Android 7.1.2 (API 25) runtime, scan APK directories,
 * initialize the 2D canvas and (unless cfg->headless) GLES2 gl_presenter_t.
 * Call after EGL context is current when headless == 0.
 */
android_runtime_t *android_runtime_create(int width, int height,
                                          const android_runtime_config_t *cfg);

/**
 * Destroy all active Activities, ART VMs, canvas, and GL presenter resources.
 */
void android_runtime_destroy(android_runtime_t *rt);

/**
 * Resize the canvas and re-layout active UI if window size changes.
 */
int android_runtime_resize(android_runtime_t *rt, int width, int height);

/**
 * Dispatch a touch event (down/move/up or QNX SCREEN_EVENT_MTOUCH_*).
 */
void android_runtime_on_touch(android_runtime_t *rt, int type, int x, int y);

/**
 * Toggle the BB10 Right ActionSet overlay when user swipes down from the top bezel.
 */
void android_runtime_on_swipe_down(android_runtime_t *rt);

/**
 * Returns 1 if the runtime is running a direct-launched app in borderless standalone mode.
 */
int android_runtime_is_standalone_mode(const android_runtime_t *rt);

/**
 * Dispatch a keyboard event (QNX SCREEN_PROPERTY_KEY_FLAGS & KEY_SYM).
 * Returns 1 if consumed by a focused EditText or UI action, 0 if unhandled
 * (allowing host shell to treat 'Q' as exit when not editing text).
 */
int android_runtime_on_key(android_runtime_t *rt, int flags, int sym);

/**
 * Pump Looper messages, update Toasts/animations, render the active Android
 * screen (Launcher, running Activity, or Diagnostics panel) to canvas, and
 * present via GLES2 gl_presenter_t (unless headless).
 */
void android_runtime_tick_and_render(android_runtime_t *rt);

/**
 * Launch an .apk file directly by path, pushing its main Activity onto the back-stack.
 * Returns 0 on success, negative on error (error shown via Toast and logged).
 */
int android_runtime_launch_apk(android_runtime_t *rt, const char *apk_path);

/**
 * Install an APK into persistent storage, extract/generate its PNG icon,
 * pin it to the BB10 Home Screen (via cfg->pin_to_homescreen), refresh the catalog,
 * and optionally launch it full-screen when launch_after != 0.
 * Returns 0 on success, negative on error.
 */
int android_runtime_install_apk(android_runtime_t *rt, const char *apk_path, int launch_after);

/**
 * Extract/generate the PNG icon for a package (or APK path) and pin it to the
 * BB10 Home Screen via cfg->pin_to_homescreen.
 * Returns 0 on success, negative on error.
 */
int android_runtime_pin_package(android_runtime_t *rt, const char *pkg_or_apk_path);

/**
 * Parse a BB10 invocation URI ("bb10a7://launch/<pkg>", "http://bb10a7.local/launch/<pkg>",
 * "?pkg=<pkg>") or plain package name into out_pkg.
 * Returns 0 on success, -1 if invalid/empty.
 */
int android_runtime_parse_launch_uri(const char *pkg_or_uri, char *out_pkg, size_t out_sz);

/**
 * Launch an installed/discovered Android app directly full-screen by package name
 * or BB10 invocation URI (skipping the launcher menu on both cold start and warm resume).
 * Returns 0 on success, negative on error.
 */
int android_runtime_launch_package(android_runtime_t *rt, const char *pkg_or_uri);

/**
 * Rescan configured APK directories and refresh the Launcher app catalog.
 * Returns the number of discovered APKs.
 */
size_t android_runtime_scan_apks(android_runtime_t *rt);

/* --- Diagnostics, Logging & State Queries --- */

void android_runtime_set_diag(android_runtime_t *rt,
                              int m2a_ok,
                              int m2b_ok,
                              size_t shim_count,
                              const char *m2a_detail);

void android_runtime_add_loaded_dso(android_runtime_t *rt, const char *dso_name);
void android_runtime_log_line(android_runtime_t *rt, const char *line);
void android_runtime_log(android_runtime_t *rt, const char *fmt, ...);

/**
 * Returns 1 if an EditText currently holds input focus (typing active), 0 otherwise.
 */
int android_runtime_is_text_input_active(const android_runtime_t *rt);

/**
 * Returns 1 if the user requested app exit from UI, 0 otherwise.
 */
int android_runtime_wants_exit(const android_runtime_t *rt);

/**
 * Returns number of installed/discovered APKs in PackageManager.
 */
size_t android_runtime_apk_count(const android_runtime_t *rt);

/**
 * Returns the current Activity stack depth (0 = Launcher Home).
 */
size_t android_runtime_activity_depth(const android_runtime_t *rt);

/**
 * Access the internal RGBA8888 canvas (for headless tests / PNG export).
 */
const canvas_t *android_runtime_get_canvas(const android_runtime_t *rt);

/**
 * Query the center coordinates of Launcher app card `index` for reliable testing.
 * Returns 0 on success, -1 if index is out of range.
 */
int android_runtime_get_app_card_center(const android_runtime_t *rt,
                                        size_t index,
                                        int *out_x,
                                        int *out_y);

/**
 * Query the center coordinates of the per-row "PIN" button on installed Launcher card `index`.
 * Returns 0 on success, -1 if index is out of range or not an installed row.
 */
int android_runtime_get_app_pin_center(const android_runtime_t *rt,
                                       size_t index,
                                       int *out_x,
                                       int *out_y);

#ifdef __cplusplus
}
#endif

#endif /* BB10_ANDROID_RUNTIME_H */
