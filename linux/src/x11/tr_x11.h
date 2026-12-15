#pragma once

#include "tr_capture.h"
#include "tr_input.h"

#include <stdbool.h>
#include <stdint.h>

/*
 * X11 backend (XCB + MIT-SHM + DAMAGE + XTEST) for desktops without Wayland, such as
 * Xfce under TigerVNC or Xvfb on a server. The public tr_capture_* / tr_input_* entry points
 * forward here when tr_x11_active() is true. The choice is fixed for the life of the process,
 * so opaque handles never cross between backends.
 */
#ifdef TAILREMOTE_HAS_X11

#include <xcb/xcb.h>

/* True when this process should drive X11: DISPLAY is set and no Wayland session is in the
 * environment. TAILREMOTE_BACKEND=x11|wayland overrides detection. */
bool tr_x11_active(void);

/* Forward to the X11 implementation and return its result from the enclosing function. */
#define TR_X11_DISPATCH(call)  \
    do {                       \
        if (tr_x11_active()) { \
            return call;       \
        }                      \
    } while (0)

/* Connect to $DISPLAY. Returns NULL on failure. */
xcb_connection_t *tr_x11_connect(xcb_screen_t **screen_out);

/* Enumerate monitors on an open connection. Returns count written (<= max_out). */
int tr_x11_list_monitors(xcb_connection_t *c, const xcb_screen_t *screen,
                         tr_display_t *out, int max_out);

/* Find display_id, falling back to the primary monitor. */
bool tr_x11_find_monitor(xcb_connection_t *c, const xcb_screen_t *screen,
                         const char *display_id, tr_display_t *out);

int tr_x11_capture_list_displays(tr_display_t *out, int max_out);
tr_capture_t *tr_x11_capture_create(const char *display_id, int target_fps,
                                    tr_frame_cb on_frame, void *userdata);
int tr_x11_capture_start(tr_capture_t *cap);
void tr_x11_capture_stop(tr_capture_t *cap);
void tr_x11_capture_set_show_cursor(tr_capture_t *cap, bool show);
void tr_x11_capture_request_settle(tr_capture_t *cap);
void tr_x11_capture_destroy(tr_capture_t *cap);

tr_input_t *tr_x11_input_create(const char *display_id);
void tr_x11_input_set_output(tr_input_t *in, const char *display_id);
void tr_x11_input_destroy(tr_input_t *in);
void tr_x11_input_mouse_move(tr_input_t *in, double norm_x, double norm_y);
void tr_x11_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down);
void tr_x11_input_mouse_wheel(tr_input_t *in, double dx, double dy);
void tr_x11_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods);
void tr_x11_input_release_all(tr_input_t *in);

/* Shared with the Wayland keyboard (tr_input_keyboard.c). Returns 0 for unknown codes. */
uint32_t tr_input_dom_code_to_evdev(const char *code);

#else

#define TR_X11_DISPATCH(call) do { } while (0)
static inline bool tr_x11_active(void) { return false; }

#endif
