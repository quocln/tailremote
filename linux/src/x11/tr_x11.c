#include "x11/tr_x11.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <xcb/randr.h>

static pthread_once_t g_detect_once = PTHREAD_ONCE_INIT;
static bool g_active;

static bool env_set(const char *name) {
    const char *v = getenv(name);
    return v && v[0] != '\0';
}

static void detect_once(void) {
    const char *forced = getenv("TAILREMOTE_BACKEND");
    if (forced && strcasecmp(forced, "x11") == 0) {
        g_active = true;
        return;
    }
    if (forced && strcasecmp(forced, "wayland") == 0) {
        return;
    }
    /* Xwayland also exports DISPLAY, so any sign of a Wayland session wins. */
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    if (env_set("WAYLAND_DISPLAY") || env_set("HYPRLAND_INSTANCE_SIGNATURE") ||
        (desktop && strcasestr(desktop, "hyprland"))) {
        return;
    }
    g_active = env_set("DISPLAY");
}

bool tr_x11_active(void) {
    pthread_once(&g_detect_once, detect_once);
    return g_active;
}

xcb_connection_t *tr_x11_connect(xcb_screen_t **screen_out) {
    int screen_num = 0;
    xcb_connection_t *c = xcb_connect(NULL, &screen_num);
    if (xcb_connection_has_error(c)) {
        xcb_disconnect(c);
        return NULL;
    }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(c));
    for (int i = 0; i < screen_num && it.rem > 1; ++i) {
        xcb_screen_next(&it);
    }
    *screen_out = it.data;
    return c;
}

static int refresh_hz(xcb_connection_t *c, xcb_window_t root) {
    int hz = 0;
    xcb_randr_get_screen_info_reply_t *info =
        xcb_randr_get_screen_info_reply(c, xcb_randr_get_screen_info(c, root), NULL);
    if (info) {
        hz = info->rate;
        free(info);
    }
    return hz > 0 ? hz : 60;
}

int tr_x11_list_monitors(xcb_connection_t *c, const xcb_screen_t *screen,
                         tr_display_t *out, int max_out) {
    int count = 0;
    bool any_primary = false;
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(c, &xcb_randr_id);
    xcb_randr_get_monitors_reply_t *mons = NULL;
    int hz = 60;

    if (ext && ext->present) {
        free(xcb_randr_query_version_reply(c, xcb_randr_query_version(c, 1, 5), NULL));
        hz = refresh_hz(c, screen->root);
        mons = xcb_randr_get_monitors_reply(c, xcb_randr_get_monitors(c, screen->root, 1), NULL);
    }
    if (mons) {
        xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(mons);
        for (; it.rem > 0 && count < max_out; xcb_randr_monitor_info_next(&it)) {
            const xcb_randr_monitor_info_t *m = it.data;
            if (m->width == 0 || m->height == 0) {
                continue;
            }
            tr_display_t *d = &out[count];
            memset(d, 0, sizeof(*d));
            xcb_get_atom_name_reply_t *name =
                xcb_get_atom_name_reply(c, xcb_get_atom_name(c, m->name), NULL);
            if (name && xcb_get_atom_name_name_length(name) > 0) {
                snprintf(d->id, sizeof(d->id), "%.*s",
                         xcb_get_atom_name_name_length(name), xcb_get_atom_name_name(name));
            } else {
                snprintf(d->id, sizeof(d->id), "X11-%d", count);
            }
            free(name);
            snprintf(d->name, sizeof(d->name), "%s", d->id);
            d->x = m->x;
            d->y = m->y;
            d->width = m->width;
            d->height = m->height;
            d->refresh_hz = hz;
            d->scale = 1.0f;
            d->primary = m->primary && !any_primary;
            any_primary |= d->primary;
            count++;
        }
        free(mons);
    }

    if (count == 0 && max_out > 0) {
        /* No RandR monitors (e.g. a bare Xvfb): expose the whole root window. */
        xcb_get_geometry_reply_t *geo =
            xcb_get_geometry_reply(c, xcb_get_geometry(c, screen->root), NULL);
        if (geo) {
            memset(&out[0], 0, sizeof(out[0]));
            snprintf(out[0].id, sizeof(out[0].id), "X11");
            snprintf(out[0].name, sizeof(out[0].name), "X11");
            out[0].width = geo->width;
            out[0].height = geo->height;
            out[0].refresh_hz = hz;
            out[0].scale = 1.0f;
            count = 1;
            free(geo);
        }
    }
    if (count > 0 && !any_primary) {
        out[0].primary = true;
    }
    return count;
}

bool tr_x11_find_monitor(xcb_connection_t *c, const xcb_screen_t *screen,
                         const char *display_id, tr_display_t *out) {
    tr_display_t list[16];
    int n = tr_x11_list_monitors(c, screen, list, 16);
    int pick = -1;
    for (int i = 0; i < n; ++i) {
        if (display_id && display_id[0] && strcmp(list[i].id, display_id) == 0) {
            pick = i;
            break;
        }
        if (list[i].primary) {
            pick = i;
        }
    }
    if (pick < 0) {
        return false;
    }
    *out = list[pick];
    return true;
}
