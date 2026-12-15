#include "panel/tr_panel_internal.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <xcb/xcb.h>

enum {
    X_KEYCODE_OFFSET      = 8,
    CURSOR_GLYPH_HAND     = 60, /* XC_hand2 */
    CURSOR_GLYPH_ARROW    = 68, /* XC_left_ptr */
    MOVERESIZE_MOVE       = 8,  /* _NET_WM_MOVERESIZE_MOVE */
    WHEEL_STEP_PX         = 40,
    SIZE_HINT_FLAGS       = (1 << 2) | (1 << 4) | (1 << 5), /* PPosition, PMinSize, PMaxSize */
    MOTIF_HINT_DECORATION = 1 << 1,
};

typedef enum {
    ATOM_WM_PROTOCOLS,
    ATOM_WM_DELETE_WINDOW,
    ATOM_NET_WM_NAME,
    ATOM_UTF8_STRING,
    ATOM_NET_WM_ICON,
    ATOM_NET_WM_MOVERESIZE,
    ATOM_NET_ACTIVE_WINDOW,
    ATOM_MOTIF_WM_HINTS,
    ATOM_HUB_OWNER,
    ATOM_COUNT,
} atom_id_t;

static const char *const k_atom_names[ATOM_COUNT] = {
    "WM_PROTOCOLS", "WM_DELETE_WINDOW", "_NET_WM_NAME", "UTF8_STRING", "_NET_WM_ICON",
    "_NET_WM_MOVERESIZE", "_NET_ACTIVE_WINDOW", "_MOTIF_WM_HINTS", "_TAILREMOTE_HUB",
};

struct tr_x11_panel {
    xcb_connection_t *conn;
    xcb_screen_t     *screen;
    xcb_window_t      win;
    xcb_gcontext_t    gc;
    xcb_cursor_t      cursor_arrow;
    xcb_cursor_t      cursor_hand;
    xcb_atom_t        atoms[ATOM_COUNT];
    uint8_t          *pixels;
    size_t            pixels_size;
};

static void intern_atoms(struct tr_x11_panel *x) {
    xcb_intern_atom_cookie_t cookies[ATOM_COUNT];
    for (int i = 0; i < ATOM_COUNT; ++i) {
        cookies[i] = xcb_intern_atom(x->conn, 0, (uint16_t)strlen(k_atom_names[i]), k_atom_names[i]);
    }
    for (int i = 0; i < ATOM_COUNT; ++i) {
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(x->conn, cookies[i], NULL);
        x->atoms[i] = r ? r->atom : (xcb_atom_t)XCB_ATOM_NONE;
        free(r);
    }
}

static void send_to_wm(struct tr_x11_panel *x, xcb_window_t win, xcb_atom_t type,
                       const uint32_t data[5]) {
    xcb_client_message_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = win;
    ev.type = type;
    memcpy(ev.data.data32, data, sizeof(ev.data.data32));
    xcb_send_event(x->conn, 0, x->screen->root,
                   XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   (const char *)&ev);
}

/* One Hub per display: the window owning this selection is the live one. */
static bool raise_existing(struct tr_x11_panel *x) {
    xcb_get_selection_owner_reply_t *r = xcb_get_selection_owner_reply(
        x->conn, xcb_get_selection_owner(x->conn, x->atoms[ATOM_HUB_OWNER]), NULL);
    xcb_window_t owner = r ? r->owner : (xcb_window_t)XCB_NONE;
    free(r);
    if (owner == XCB_NONE) {
        return false;
    }
    const uint32_t data[5] = {2 /* user action */, XCB_CURRENT_TIME, 0, 0, 0};
    xcb_map_window(x->conn, owner);
    send_to_wm(x, owner, x->atoms[ATOM_NET_ACTIVE_WINDOW], data);
    /* Wait for the server so disconnecting does not drop the request. */
    free(xcb_get_input_focus_reply(x->conn, xcb_get_input_focus(x->conn), NULL));
    return true;
}

static void set_icon(tr_wl_panel_t *p, struct tr_x11_panel *x) {
    cairo_surface_t *(*from_png)(const char *) = NULL;
    unsigned char *(*get_data)(cairo_surface_t *) = NULL;
    int (*get_width)(cairo_surface_t *) = NULL;
    int (*get_height)(cairo_surface_t *) = NULL;
    int (*get_stride)(cairo_surface_t *) = NULL;
    int (*get_format)(cairo_surface_t *) = NULL;
    *(void **)&from_png   = dlsym(p->gfx.h_cairo, "cairo_image_surface_create_from_png");
    *(void **)&get_data   = dlsym(p->gfx.h_cairo, "cairo_image_surface_get_data");
    *(void **)&get_width  = dlsym(p->gfx.h_cairo, "cairo_image_surface_get_width");
    *(void **)&get_height = dlsym(p->gfx.h_cairo, "cairo_image_surface_get_height");
    *(void **)&get_stride = dlsym(p->gfx.h_cairo, "cairo_image_surface_get_stride");
    *(void **)&get_format = dlsym(p->gfx.h_cairo, "cairo_image_surface_get_format");
    if (!from_png || !get_data || !get_width || !get_height || !get_stride || !get_format) {
        return;
    }
    static const char *const k_paths[] = {
        "/usr/local/share/tailremote/web/icon-180.png",
        "/usr/share/tailremote/web/icon-180.png",
    };
    for (size_t i = 0; i < sizeof(k_paths) / sizeof(k_paths[0]); ++i) {
        cairo_surface_t *s = from_png(k_paths[i]);
        const unsigned char *data = s ? get_data(s) : NULL;
        const int w = data ? get_width(s) : 0;
        const int h = data ? get_height(s) : 0;
        uint32_t *icon = NULL;
        if (w > 0 && h > 0 && w <= 256 && h <= 256 &&
            (icon = (uint32_t *)malloc(((size_t)w * (size_t)h + 2u) * 4u)) != NULL) {
            const uint32_t opaque = get_format(s) == TR_CAIRO_FORMAT_ARGB32 ? 0u : 0xff000000u;
            icon[0] = (uint32_t)w;
            icon[1] = (uint32_t)h;
            for (int y = 0; y < h; ++y) {
                const uint32_t *row = (const uint32_t *)(const void *)(data + (size_t)y * (size_t)get_stride(s));
                for (int c = 0; c < w; ++c) {
                    icon[2 + y * w + c] = row[c] | opaque;
                }
            }
            xcb_change_property(x->conn, XCB_PROP_MODE_REPLACE, x->win, x->atoms[ATOM_NET_WM_ICON],
                                XCB_ATOM_CARDINAL, 32, (uint32_t)(w * h + 2), icon);
            free(icon);
        }
        if (s) {
            p->gfx.surface_destroy(s);
        }
        if (w > 0) {
            return;
        }
    }
}

static void set_properties(struct tr_x11_panel *x) {
    static const char k_title[] = "TailRemote";
    static const char k_class[] = "tailremote\0tailremote"; /* instance, class */
    xcb_connection_t *c = x->conn;
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, x->win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                        sizeof(k_title) - 1, k_title);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, x->win, x->atoms[ATOM_NET_WM_NAME],
                        x->atoms[ATOM_UTF8_STRING], 8, sizeof(k_title) - 1, k_title);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, x->win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
                        sizeof(k_class), k_class);
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, x->win, x->atoms[ATOM_WM_PROTOCOLS],
                        XCB_ATOM_ATOM, 32, 1, &x->atoms[ATOM_WM_DELETE_WINDOW]);

    /* WM_SIZE_HINTS: flags, 4 obsolete fields, min w/h, max w/h, then unused fields */
    uint32_t size_hints[18] = {0};
    size_hints[0] = SIZE_HINT_FLAGS;
    size_hints[5] = TR_PANEL_MIN_W;
    size_hints[6] = TR_PANEL_MIN_H;
    size_hints[7] = TR_PANEL_MAX_W;
    size_hints[8] = TR_PANEL_MAX_H;
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, x->win, XCB_ATOM_WM_NORMAL_HINTS,
                        XCB_ATOM_WM_SIZE_HINTS, 32, 18, size_hints);

    /* The Hub draws its own header with a close button, so drop the title bar. */
    const uint32_t motif[5] = {MOTIF_HINT_DECORATION, 0, 0, 0, 0};
    xcb_change_property(c, XCB_PROP_MODE_REPLACE, x->win, x->atoms[ATOM_MOTIF_WM_HINTS],
                        x->atoms[ATOM_MOTIF_WM_HINTS], 32, 5, motif);
}

static xcb_cursor_t glyph_cursor(xcb_connection_t *c, xcb_font_t font, uint16_t glyph) {
    xcb_cursor_t cur = xcb_generate_id(c);
    xcb_create_glyph_cursor(c, cur, font, font, glyph, (uint16_t)(glyph + 1),
                            0, 0, 0, 0xffff, 0xffff, 0xffff);
    return cur;
}

tr_x11_panel_open_t tr_x11_panel_open(tr_wl_panel_t *p) {
    struct tr_x11_panel *x = (struct tr_x11_panel *)calloc(1, sizeof(*x));
    if (!x) {
        return TR_X11_PANEL_FAILED;
    }
    x->conn = tr_x11_connect(&x->screen);
    if (!x->conn) {
        fprintf(stderr, "Could not connect to the X display (is DISPLAY set?).\n");
        free(x);
        return TR_X11_PANEL_FAILED;
    }
    if (x->screen->root_depth != 24 ||
        xcb_get_setup(x->conn)->image_byte_order != XCB_IMAGE_ORDER_LSB_FIRST) {
        fprintf(stderr, "The Hub UI needs a 24-bit color X display.\n");
        xcb_disconnect(x->conn);
        free(x);
        return TR_X11_PANEL_FAILED;
    }
    intern_atoms(x);
    if (raise_existing(x)) {
        xcb_disconnect(x->conn);
        free(x);
        return TR_X11_PANEL_ALREADY_RUNNING;
    }

    x->win = xcb_generate_id(x->conn);
    const int wx = (x->screen->width_in_pixels - p->width) / 2;
    const int wy = (x->screen->height_in_pixels - p->height) / 2;
    const uint32_t events = XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY |
                            XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_BUTTON_PRESS |
                            XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION |
                            XCB_EVENT_MASK_LEAVE_WINDOW;
    /* No background: the server would flash it between resize and redraw. */
    xcb_create_window(x->conn, XCB_COPY_FROM_PARENT, x->win, x->screen->root,
                      (int16_t)(wx > 0 ? wx : 0), (int16_t)(wy > 0 ? wy : 0),
                      (uint16_t)p->width, (uint16_t)p->height, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, x->screen->root_visual,
                      XCB_CW_EVENT_MASK, &events);
    x->gc = xcb_generate_id(x->conn);
    xcb_create_gc(x->conn, x->gc, x->win, 0, NULL);

    xcb_font_t font = xcb_generate_id(x->conn);
    xcb_open_font(x->conn, font, 6, "cursor");
    x->cursor_arrow = glyph_cursor(x->conn, font, CURSOR_GLYPH_ARROW);
    x->cursor_hand = glyph_cursor(x->conn, font, CURSOR_GLYPH_HAND);
    xcb_close_font(x->conn, font);

    set_properties(x);
    set_icon(p, x);
    xcb_set_selection_owner(x->conn, x->win, x->atoms[ATOM_HUB_OWNER], XCB_CURRENT_TIME);
    p->x11 = x;
    p->cursor_is_pointer = true; /* force the first update */
    tr_x11_panel_set_cursor(p, false);
    xcb_map_window(x->conn, x->win);
    xcb_flush(x->conn);
    p->configured = true;
    p->dirty = true;
    return TR_X11_PANEL_OPENED;
}

int tr_x11_panel_fd(const tr_wl_panel_t *p) {
    return xcb_get_file_descriptor(p->x11->conn);
}

void tr_x11_panel_set_cursor(tr_wl_panel_t *p, bool pointer_hand) {
    struct tr_x11_panel *x = p->x11;
    if (p->cursor_is_pointer == pointer_hand) {
        return;
    }
    p->cursor_is_pointer = pointer_hand;
    const uint32_t cur = pointer_hand ? x->cursor_hand : x->cursor_arrow;
    xcb_change_window_attributes(x->conn, x->win, XCB_CW_CURSOR, &cur);
}

void tr_x11_panel_present(tr_wl_panel_t *p) {
    struct tr_x11_panel *x = p->x11;
    const size_t stride = (size_t)p->width * 4u;
    const size_t size = stride * (size_t)p->height;
    if (x->pixels_size < size) {
        uint8_t *grown = (uint8_t *)realloc(x->pixels, size);
        if (!grown) {
            return;
        }
        x->pixels = grown;
        x->pixels_size = size;
    }
    memset(x->pixels, 0, size);

    cairo_surface_t *surf = p->gfx.image_surface_create_for_data(
        x->pixels, TR_CAIRO_FORMAT_ARGB32, p->width, p->height, (int)stride);
    cairo_t *cr = surf ? p->gfx.create(surf) : NULL;
    if (cr) {
        tr_panel_render(&p->gfx, cr, 1, &p->layout, &p->pal, &p->state,
                        p->scroll_y, p->hovered, p->pressed, tr_panel_monotonic_ms());
        p->gfx.surface_flush(surf);
        p->gfx.destroy(cr);
    }
    if (surf) {
        p->gfx.surface_destroy(surf);
    }
    if (!cr) {
        return;
    }

    /* Split the upload so it fits the server's request size limit (256 KiB at minimum). */
    const int rows_max = (int)((128u * 1024u) / stride) > 0 ? (int)((128u * 1024u) / stride) : 1;
    for (int y = 0; y < p->height; y += rows_max) {
        const int rows = p->height - y < rows_max ? p->height - y : rows_max;
        xcb_put_image(x->conn, XCB_IMAGE_FORMAT_Z_PIXMAP, x->win, x->gc,
                      (uint16_t)p->width, (uint16_t)rows, 0, (int16_t)y, 0,
                      x->screen->root_depth, (uint32_t)(stride * (size_t)rows),
                      x->pixels + (size_t)y * stride);
    }
    xcb_flush(x->conn);
    p->dirty = false;
}

static void begin_move(struct tr_x11_panel *x, const xcb_button_press_event_t *b) {
    /* The press grabbed the pointer for us; the window manager needs it to drag. */
    xcb_ungrab_pointer(x->conn, b->time);
    const uint32_t data[5] = {
        (uint32_t)(int32_t)b->root_x, (uint32_t)(int32_t)b->root_y, MOVERESIZE_MOVE, 1, 1,
    };
    send_to_wm(x, x->win, x->atoms[ATOM_NET_WM_MOVERESIZE], data);
}

static void handle_event(tr_wl_panel_t *p, const xcb_generic_event_t *ev) {
    struct tr_x11_panel *x = p->x11;
    switch (ev->response_type & 0x7f) {
    case XCB_EXPOSE:
        p->dirty = true;
        break;
    case XCB_CONFIGURE_NOTIFY: {
        const xcb_configure_notify_event_t *e = (const xcb_configure_notify_event_t *)ev;
        tr_panel_input_resize(p, e->width, e->height);
        break;
    }
    case XCB_MOTION_NOTIFY: {
        const xcb_motion_notify_event_t *e = (const xcb_motion_notify_event_t *)ev;
        tr_panel_input_motion(p, e->event_x, e->event_y);
        break;
    }
    case XCB_LEAVE_NOTIFY:
        /* Button presses also produce grab-mode leaves; only a real exit counts. */
        if (((const xcb_leave_notify_event_t *)ev)->mode == XCB_NOTIFY_MODE_NORMAL) {
            tr_panel_input_leave(p);
        }
        break;
    case XCB_BUTTON_PRESS: {
        const xcb_button_press_event_t *e = (const xcb_button_press_event_t *)ev;
        tr_panel_input_motion(p, e->event_x, e->event_y);
        if (e->detail == 1) {
            if (!tr_panel_input_press(p)) {
                begin_move(x, e);
            }
        } else if (e->detail == 4 || e->detail == 5) {
            tr_panel_input_scroll(p, e->detail == 5 ? WHEEL_STEP_PX : -WHEEL_STEP_PX);
        }
        break;
    }
    case XCB_BUTTON_RELEASE: {
        const xcb_button_release_event_t *e = (const xcb_button_release_event_t *)ev;
        if (e->detail == 1) {
            tr_panel_input_motion(p, e->event_x, e->event_y);
            tr_panel_input_release(p);
        }
        break;
    }
    case XCB_KEY_PRESS: {
        const xcb_key_press_event_t *e = (const xcb_key_press_event_t *)ev;
        if (e->detail >= X_KEYCODE_OFFSET) {
            p->kbd_mods = e->state & 0xffu; /* core modifier bits match the XKB masks */
            tr_panel_input_key(p, (uint32_t)e->detail - X_KEYCODE_OFFSET);
        }
        break;
    }
    case XCB_CLIENT_MESSAGE: {
        const xcb_client_message_event_t *e = (const xcb_client_message_event_t *)ev;
        if (e->type == x->atoms[ATOM_WM_PROTOCOLS] &&
            e->data.data32[0] == x->atoms[ATOM_WM_DELETE_WINDOW]) {
            p->running = false;
        }
        break;
    }
    default:
        break;
    }
}

bool tr_x11_panel_dispatch(tr_wl_panel_t *p) {
    xcb_generic_event_t *ev;
    while ((ev = xcb_poll_for_event(p->x11->conn)) != NULL) {
        handle_event(p, ev);
        free(ev);
    }
    xcb_flush(p->x11->conn);
    return xcb_connection_has_error(p->x11->conn) == 0;
}

void tr_x11_panel_close(tr_wl_panel_t *p) {
    struct tr_x11_panel *x = p->x11;
    xcb_disconnect(x->conn); /* frees the window, cursors and selection */
    free(x->pixels);
    free(x);
    p->x11 = NULL;
}
