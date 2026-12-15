#include "x11/tr_x11.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/randr.h>
#include <xcb/xtest.h>

enum {
    /* X servers with evdev rules (Xorg, Xvnc, Xvfb on Linux) offset evdev codes by 8. */
    X_KEYCODE_OFFSET = 8,
    X_KEYCODE_MAX    = 255,
    EVDEV_LEFTCTRL   = 29,
    EVDEV_LEFTSHIFT  = 42,
    EVDEV_RIGHTSHIFT = 54,
    EVDEV_LEFTALT    = 56,
    EVDEV_RIGHTCTRL  = 97,
    EVDEV_RIGHTALT   = 100,
    EVDEV_LEFTMETA   = 125,
    EVDEV_RIGHTMETA  = 126,
};

/* Browser wheel deltas are pixels; X11 scrolls in clicks, which toolkits treat as ~3 lines. */
static const double k_wheel_px_per_click = 50.0;
static const int k_wheel_max_clicks = 20;

static const struct {
    uint8_t mod;
    uint8_t left;
    uint8_t right;
} k_mods[] = {
    {TR_MOD_SHIFT, EVDEV_LEFTSHIFT, EVDEV_RIGHTSHIFT},
    {TR_MOD_CTRL,  EVDEV_LEFTCTRL,  EVDEV_RIGHTCTRL},
    {TR_MOD_ALT,   EVDEV_LEFTALT,   EVDEV_RIGHTALT},
    {TR_MOD_META,  EVDEV_LEFTMETA,  EVDEV_RIGHTMETA},
};
#define MOD_COUNT (sizeof(k_mods) / sizeof(k_mods[0]))

typedef struct {
    pthread_mutex_t   lock;
    xcb_connection_t *conn;
    xcb_screen_t     *screen;
    char              display_id[64];
    tr_display_t      mon;
    bool              mon_valid;
    uint32_t          held_buttons; /* bitmask by DOM button index */
    bool              keys[X_KEYCODE_MAX + 1];
    double            wheel_x;
    double            wheel_y;
} x11_input_t;

static x11_input_t *self(tr_input_t *in) {
    return (x11_input_t *)in;
}

/* Open the connection on first use and replace it if the X server went away. */
static bool ensure_conn(x11_input_t *x) {
    if (x->conn && xcb_connection_has_error(x->conn)) {
        xcb_disconnect(x->conn);
        x->conn = NULL;
        x->held_buttons = 0;
        memset(x->keys, 0, sizeof(x->keys));
    }
    if (!x->conn) {
        xcb_connection_t *c = tr_x11_connect(&x->screen);
        if (!c) {
            return false;
        }
        const xcb_query_extension_reply_t *xtest = xcb_get_extension_data(c, &xcb_test_id);
        if (!xtest || !xtest->present) {
            fprintf(stderr, "[input] X server has no XTEST extension; input is disabled\n");
            xcb_disconnect(c);
            return false;
        }
        const xcb_query_extension_reply_t *randr = xcb_get_extension_data(c, &xcb_randr_id);
        if (randr && randr->present) {
            xcb_randr_select_input(c, x->screen->root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);
        }
        x->conn = c;
        x->mon_valid = false;
    }

    /* The only events selected are layout changes (MappingNotify is harmless here). */
    xcb_generic_event_t *ev;
    while ((ev = xcb_poll_for_event(x->conn)) != NULL) {
        x->mon_valid = false;
        free(ev);
    }
    if (!x->mon_valid) {
        x->mon_valid = tr_x11_find_monitor(x->conn, x->screen, x->display_id, &x->mon);
    }
    return true;
}

static void fake(x11_input_t *x, uint8_t type, uint8_t detail, int16_t px, int16_t py) {
    xcb_test_fake_input(x->conn, type, detail, XCB_CURRENT_TIME, x->screen->root, px, py, 0);
}

static uint8_t dom_button_to_x11(uint32_t index) {
    static const uint8_t k_buttons[5] = {1, 2, 3, 8, 9};
    return index < 5 ? k_buttons[index] : 0;
}

tr_input_t *tr_x11_input_create(const char *display_id) {
    x11_input_t *x = (x11_input_t *)calloc(1, sizeof(*x));
    if (!x) {
        return NULL;
    }
    pthread_mutex_init(&x->lock, NULL);
    if (display_id) {
        snprintf(x->display_id, sizeof(x->display_id), "%s", display_id);
    }
    return (tr_input_t *)x;
}

void tr_x11_input_set_output(tr_input_t *in, const char *display_id) {
    if (!in) {
        return;
    }
    x11_input_t *x = self(in);
    pthread_mutex_lock(&x->lock);
    snprintf(x->display_id, sizeof(x->display_id), "%s", display_id ? display_id : "");
    x->mon_valid = false;
    pthread_mutex_unlock(&x->lock);
}

void tr_x11_input_destroy(tr_input_t *in) {
    if (!in) {
        return;
    }
    tr_x11_input_release_all(in);
    x11_input_t *x = self(in);
    if (x->conn) {
        xcb_disconnect(x->conn);
    }
    pthread_mutex_destroy(&x->lock);
    free(x);
}

static int16_t map_axis(double norm, int32_t origin, int32_t size) {
    if (!isfinite(norm) || norm < 0.0) norm = 0.0;
    if (norm > 1.0) norm = 1.0;
    return (int16_t)(origin + (int32_t)lround(norm * (double)(size - 1)));
}

void tr_x11_input_mouse_move(tr_input_t *in, double norm_x, double norm_y) {
    if (!in) {
        return;
    }
    x11_input_t *x = self(in);
    pthread_mutex_lock(&x->lock);
    if (ensure_conn(x) && x->mon_valid) {
        fake(x, XCB_MOTION_NOTIFY, 0,
             map_axis(norm_x, x->mon.x, x->mon.width),
             map_axis(norm_y, x->mon.y, x->mon.height));
        xcb_flush(x->conn);
    }
    pthread_mutex_unlock(&x->lock);
}

void tr_x11_input_mouse_button(tr_input_t *in, uint32_t button_index, bool down) {
    const uint8_t button = dom_button_to_x11(button_index);
    if (!in || button == 0) {
        return;
    }
    x11_input_t *x = self(in);
    pthread_mutex_lock(&x->lock);
    if (ensure_conn(x)) {
        if (down) {
            x->held_buttons |= 1u << button_index;
        } else {
            x->held_buttons &= ~(1u << button_index);
        }
        fake(x, down ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE, button, 0, 0);
        xcb_flush(x->conn);
    }
    pthread_mutex_unlock(&x->lock);
}

/* Add delta to the accumulator and click once per whole step, keeping the remainder. */
static void wheel_axis(x11_input_t *x, double *acc, double delta, uint8_t neg, uint8_t pos) {
    if (!isfinite(delta) || delta == 0.0) {
        return;
    }
    if ((*acc > 0.0) != (delta > 0.0)) {
        *acc = 0.0; /* direction change: do not make the user undo the old remainder */
    }
    *acc += delta;
    double steps = trunc(*acc / k_wheel_px_per_click);
    *acc -= steps * k_wheel_px_per_click;
    int clicks = (int)fmin(fabs(steps), (double)k_wheel_max_clicks);
    for (int i = 0; i < clicks; ++i) {
        const uint8_t button = steps > 0.0 ? pos : neg;
        fake(x, XCB_BUTTON_PRESS, button, 0, 0);
        fake(x, XCB_BUTTON_RELEASE, button, 0, 0);
    }
}

void tr_x11_input_mouse_wheel(tr_input_t *in, double dx, double dy) {
    if (!in) {
        return;
    }
    x11_input_t *x = self(in);
    pthread_mutex_lock(&x->lock);
    if (ensure_conn(x)) {
        wheel_axis(x, &x->wheel_y, dy, 4, 5);
        wheel_axis(x, &x->wheel_x, dx, 6, 7);
        xcb_flush(x->conn);
    }
    pthread_mutex_unlock(&x->lock);
}

void tr_x11_input_key(tr_input_t *in, const char *dom_code, bool down, uint8_t mods) {
    const uint32_t evdev = tr_input_dom_code_to_evdev(dom_code);
    if (!in || evdev == 0 || evdev + X_KEYCODE_OFFSET > X_KEYCODE_MAX) {
        return;
    }
    const uint8_t keycode = (uint8_t)(evdev + X_KEYCODE_OFFSET);
    x11_input_t *x = self(in);
    pthread_mutex_lock(&x->lock);
    /* The X server generates its own auto-repeat, so browser repeats are dropped. */
    if (ensure_conn(x) && x->keys[keycode] != down) {
        bool is_mod = false;
        for (size_t i = 0; i < MOD_COUNT; ++i) {
            is_mod |= evdev == k_mods[i].left || evdev == k_mods[i].right;
        }

        /* Touch toolbars report modifiers only as flags; hold those around the key press. */
        uint8_t borrowed[MOD_COUNT];
        size_t borrowed_n = 0;
        if (down && !is_mod) {
            for (size_t i = 0; i < MOD_COUNT; ++i) {
                const uint8_t l = (uint8_t)(k_mods[i].left + X_KEYCODE_OFFSET);
                const uint8_t r = (uint8_t)(k_mods[i].right + X_KEYCODE_OFFSET);
                if ((mods & k_mods[i].mod) && !x->keys[l] && !x->keys[r]) {
                    borrowed[borrowed_n++] = l;
                    fake(x, XCB_KEY_PRESS, l, 0, 0);
                }
            }
        }
        x->keys[keycode] = down;
        fake(x, down ? XCB_KEY_PRESS : XCB_KEY_RELEASE, keycode, 0, 0);
        while (borrowed_n > 0) {
            fake(x, XCB_KEY_RELEASE, borrowed[--borrowed_n], 0, 0);
        }
        xcb_flush(x->conn);
    }
    pthread_mutex_unlock(&x->lock);
}

void tr_x11_input_release_all(tr_input_t *in) {
    if (!in) {
        return;
    }
    x11_input_t *x = self(in);
    pthread_mutex_lock(&x->lock);
    if (x->conn && !xcb_connection_has_error(x->conn)) {
        for (uint32_t i = 0; i < 5; ++i) {
            if (x->held_buttons & (1u << i)) {
                fake(x, XCB_BUTTON_RELEASE, dom_button_to_x11(i), 0, 0);
            }
        }
        for (int k = 0; k <= X_KEYCODE_MAX; ++k) {
            if (x->keys[k]) {
                fake(x, XCB_KEY_RELEASE, (uint8_t)k, 0, 0);
            }
        }
        xcb_flush(x->conn);
    }
    x->held_buttons = 0;
    memset(x->keys, 0, sizeof(x->keys));
    x->wheel_x = 0.0;
    x->wheel_y = 0.0;
    pthread_mutex_unlock(&x->lock);
}
