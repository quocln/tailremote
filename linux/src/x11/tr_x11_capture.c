#include "x11/tr_x11.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>
#include <xcb/damage.h>
#include <xcb/randr.h>
#include <xcb/shm.h>
#include <xcb/xfixes.h>

#define DRM_FORMAT_XRGB8888_LE 0x34325258u /* 'XR24': B, G, R, X in memory */

enum {
    IDLE_POLL_MS        = 250,
    RETRY_US            = 50000,
    SCREENSAVER_KICK_US = 30 * 1000000,
};

/* After motion stops, re-encode the last frame a few times so bitrate-limited areas sharpen. */
static const int k_settle_intervals_ms[] = {35, 50, 70, 95, 120, 150};
#define SETTLE_STEPS ((int)(sizeof(k_settle_intervals_ms) / sizeof(k_settle_intervals_ms[0])))

typedef struct {
    char        display_id[64];
    int         target_fps;
    tr_frame_cb on_frame;
    void       *userdata;

    pthread_t   thread;
    bool        started;
    int         wake_fd;
    atomic_bool stop_req;
    atomic_bool settle_req;
    atomic_bool show_cursor;
    atomic_bool cursor_dirty;

    /* Owned by start() until the thread runs, then by the thread. */
    xcb_connection_t *conn;
    xcb_screen_t     *screen;
    uint8_t           damage_event;
    uint8_t           randr_event;
    bool              have_randr;
    xcb_damage_damage_t damage;
    tr_display_t      mon;

    xcb_shm_seg_t seg;
    uint8_t      *pixels;
    size_t        pixels_size;

    int16_t  cursor_x;
    int16_t  cursor_y;
    uint32_t cursor_serial;
} x11_capture_t;

static x11_capture_t *self(tr_capture_t *cap) {
    return (x11_capture_t *)cap;
}

static int64_t mono_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + (int64_t)ts.tv_nsec / 1000LL;
}

static void wake(x11_capture_t *x) {
    uint64_t one = 1;
    ssize_t ign = write(x->wake_fd, &one, sizeof(one));
    (void)ign;
}

int tr_x11_capture_list_displays(tr_display_t *out, int max_out) {
    if (!out || max_out <= 0) {
        return -1;
    }
    xcb_screen_t *screen = NULL;
    xcb_connection_t *c = tr_x11_connect(&screen);
    if (!c) {
        return -1;
    }
    int n = tr_x11_list_monitors(c, screen, out, max_out);
    xcb_disconnect(c);
    return n;
}

static void free_shm(x11_capture_t *x) {
    if (x->pixels) {
        xcb_shm_detach(x->conn, x->seg);
        shmdt(x->pixels);
        x->pixels = NULL;
        x->pixels_size = 0;
    }
}

static bool ensure_shm(x11_capture_t *x, size_t size) {
    if (x->pixels && x->pixels_size >= size) {
        return true;
    }
    free_shm(x);
    int id = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
    if (id < 0) {
        fprintf(stderr, "[capture] shmget(%zu) failed: %s\n", size, strerror(errno));
        return false;
    }
    void *addr = shmat(id, NULL, 0);
    if (addr == (void *)-1) {
        shmctl(id, IPC_RMID, NULL);
        return false;
    }
    x->seg = xcb_generate_id(x->conn);
    xcb_generic_error_t *err =
        xcb_request_check(x->conn, xcb_shm_attach_checked(x->conn, x->seg, (uint32_t)id, 0));
    /* Both sides are attached (or failed): drop the id so a crash cannot leak the segment. */
    shmctl(id, IPC_RMID, NULL);
    if (err) {
        fprintf(stderr, "[capture] X server refused shared memory (error %d)\n", err->error_code);
        free(err);
        shmdt(addr);
        return false;
    }
    x->pixels = (uint8_t *)addr;
    x->pixels_size = size;
    return true;
}

/* Returns true when the pointer moved or changed shape since the last call. */
static bool cursor_changed(x11_capture_t *x) {
    xcb_xfixes_get_cursor_image_reply_t *cur =
        xcb_xfixes_get_cursor_image_reply(x->conn, xcb_xfixes_get_cursor_image(x->conn), NULL);
    if (!cur) {
        return false;
    }
    bool changed = cur->x != x->cursor_x || cur->y != x->cursor_y ||
                   cur->cursor_serial != x->cursor_serial;
    free(cur);
    return changed;
}

static void blend_cursor(x11_capture_t *x) {
    xcb_xfixes_get_cursor_image_reply_t *cur =
        xcb_xfixes_get_cursor_image_reply(x->conn, xcb_xfixes_get_cursor_image(x->conn), NULL);
    if (!cur) {
        return;
    }
    x->cursor_x = cur->x;
    x->cursor_y = cur->y;
    x->cursor_serial = cur->cursor_serial;

    const uint32_t *src = xcb_xfixes_get_cursor_image_cursor_image(cur);
    uint32_t *dst = (uint32_t *)(void *)x->pixels;
    const int left = cur->x - cur->xhot - x->mon.x;
    const int top  = cur->y - cur->yhot - x->mon.y;
    for (int row = 0; row < cur->height; ++row) {
        const int dy = top + row;
        if (dy < 0 || dy >= x->mon.height) {
            continue;
        }
        for (int col = 0; col < cur->width; ++col) {
            const int dx = left + col;
            if (dx < 0 || dx >= x->mon.width) {
                continue;
            }
            const uint32_t s = src[(size_t)row * cur->width + (size_t)col]; /* premultiplied */
            const uint32_t inv = 255u - (s >> 24);
            uint32_t *d = &dst[(size_t)dy * (size_t)x->mon.width + (size_t)dx];
            const uint32_t rb = (((*d & 0xff00ffu) * inv + 0x800080u) >> 8) & 0xff00ffu;
            const uint32_t g  = (((*d & 0x00ff00u) * inv + 0x008000u) >> 8) & 0x00ff00u;
            *d = (s & 0xffffffu) + (inv == 255u ? (*d & 0xffffffu) : (rb | g));
        }
    }
    free(cur);
}

static bool grab(x11_capture_t *x) {
    const size_t size = (size_t)x->mon.width * (size_t)x->mon.height * 4u;
    if (!ensure_shm(x, size)) {
        return false;
    }
    /* Clear damage before reading so a draw that lands mid-copy raises a new event. */
    xcb_damage_subtract(x->conn, x->damage, XCB_NONE, XCB_NONE);
    xcb_shm_get_image_reply_t *img = xcb_shm_get_image_reply(
        x->conn,
        xcb_shm_get_image(x->conn, x->screen->root, (int16_t)x->mon.x, (int16_t)x->mon.y,
                          (uint16_t)x->mon.width, (uint16_t)x->mon.height, ~0u,
                          XCB_IMAGE_FORMAT_Z_PIXMAP, x->seg, 0),
        NULL);
    if (!img) {
        return false; /* typically a resize in progress */
    }
    free(img);
    if (atomic_load(&x->show_cursor)) {
        blend_cursor(x);
    }
    return true;
}

static void emit(x11_capture_t *x, bool is_settle) {
    tr_frame_t f;
    memset(&f, 0, sizeof(f));
    f.width      = (uint32_t)x->mon.width;
    f.height     = (uint32_t)x->mon.height;
    f.stride     = (uint32_t)x->mon.width * 4u;
    f.drm_format = DRM_FORMAT_XRGB8888_LE;
    f.dmabuf_fd  = -1;
    f.shm_data   = x->pixels;
    f.shm_size   = (size_t)f.stride * f.height;
    f.pts_us     = mono_us();
    f.is_settle  = is_settle;
    x->on_frame(&f, x->userdata);
}

static void close_x11(x11_capture_t *x) {
    if (x->conn) {
        free_shm(x);
        xcb_disconnect(x->conn); /* also frees the damage object */
        x->conn = NULL;
    }
}

static bool has_extension(xcb_connection_t *c, xcb_extension_t *ext, const char *name) {
    const xcb_query_extension_reply_t *r = xcb_get_extension_data(c, ext);
    if (r && r->present) {
        return true;
    }
    fprintf(stderr, "[capture] X server has no %s extension\n", name);
    return false;
}

static bool is_bgrx32(const xcb_setup_t *setup, const xcb_screen_t *screen) {
    if (setup->image_byte_order != XCB_IMAGE_ORDER_LSB_FIRST) {
        return false;
    }
    bool bpp32 = false;
    xcb_format_iterator_t fi = xcb_setup_pixmap_formats_iterator(setup);
    for (; fi.rem > 0; xcb_format_next(&fi)) {
        bpp32 |= fi.data->depth == screen->root_depth && fi.data->bits_per_pixel == 32;
    }
    xcb_depth_iterator_t di = xcb_screen_allowed_depths_iterator(screen);
    for (; di.rem > 0; xcb_depth_next(&di)) {
        xcb_visualtype_iterator_t vi = xcb_depth_visuals_iterator(di.data);
        for (; vi.rem > 0; xcb_visualtype_next(&vi)) {
            if (vi.data->visual_id == screen->root_visual) {
                return bpp32 && vi.data->red_mask == 0xff0000u &&
                       vi.data->green_mask == 0xff00u && vi.data->blue_mask == 0xffu;
            }
        }
    }
    return false;
}

static bool open_x11(x11_capture_t *x) {
    x->conn = tr_x11_connect(&x->screen);
    if (!x->conn) {
        fprintf(stderr, "[capture] cannot connect to X display %s\n",
                getenv("DISPLAY") ? getenv("DISPLAY") : "(unset)");
        return false;
    }
    if (!is_bgrx32(xcb_get_setup(x->conn), x->screen)) {
        fprintf(stderr, "[capture] unsupported X pixel format (need 24-bit color)\n");
        close_x11(x);
        return false;
    }
    if (!has_extension(x->conn, &xcb_shm_id, "MIT-SHM") ||
        !has_extension(x->conn, &xcb_damage_id, "DAMAGE") ||
        !has_extension(x->conn, &xcb_xfixes_id, "XFIXES") ||
        !tr_x11_find_monitor(x->conn, x->screen, x->display_id, &x->mon)) {
        close_x11(x);
        return false;
    }
    /* The protocol requires version negotiation before other requests. */
    free(xcb_damage_query_version_reply(x->conn, xcb_damage_query_version(x->conn, 1, 1), NULL));
    free(xcb_xfixes_query_version_reply(x->conn, xcb_xfixes_query_version(x->conn, 4, 0), NULL));
    x->damage_event = xcb_get_extension_data(x->conn, &xcb_damage_id)->first_event;

    const xcb_query_extension_reply_t *randr = xcb_get_extension_data(x->conn, &xcb_randr_id);
    x->have_randr = randr && randr->present;
    if (x->have_randr) {
        x->randr_event = randr->first_event;
        xcb_randr_select_input(x->conn, x->screen->root, XCB_RANDR_NOTIFY_MASK_SCREEN_CHANGE);
    }
    x->damage = xcb_generate_id(x->conn);
    xcb_damage_create(x->conn, x->damage, x->screen->root, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
    xcb_force_screen_saver(x->conn, XCB_SCREEN_SAVER_RESET);
    xcb_flush(x->conn);
    return true;
}

static void *capture_thread_main(void *arg) {
    x11_capture_t *x = (x11_capture_t *)arg;
    const int64_t interval_us = 1000000LL / x->target_fps;
    const int xfd = xcb_get_file_descriptor(x->conn);

    bool    dirty = true;
    bool    have_frame = false;
    bool    layout_changed = false;
    int     settle_left = 0;
    int64_t next_grab_us = 0;
    int64_t last_emit_us = 0;
    int64_t next_kick_us = mono_us() + SCREENSAVER_KICK_US;

    while (!atomic_load(&x->stop_req)) {
        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(x->conn)) != NULL) {
            const uint8_t type = ev->response_type & 0x7f;
            if (type == x->damage_event + XCB_DAMAGE_NOTIFY) {
                dirty = true;
            } else if (x->have_randr && type == x->randr_event + XCB_RANDR_SCREEN_CHANGE_NOTIFY) {
                layout_changed = true;
            }
            free(ev);
        }
        if (xcb_connection_has_error(x->conn)) {
            fprintf(stderr, "[capture] lost connection to the X server\n");
            break;
        }

        int64_t now = mono_us();
        const bool show_cursor = atomic_load(&x->show_cursor);
        if (atomic_exchange(&x->cursor_dirty, false)) {
            dirty = true;
        }
        if (atomic_exchange(&x->settle_req, false)) {
            settle_left = SETTLE_STEPS;
            last_emit_us = now - (int64_t)k_settle_intervals_ms[0] * 1000LL;
        }
        if (layout_changed) {
            layout_changed = false;
            dirty = true;
            have_frame = false;
            tr_display_t mon;
            if (tr_x11_find_monitor(x->conn, x->screen, x->display_id, &mon)) {
                x->mon = mon;
            }
        }
        if (now >= next_kick_us) {
            xcb_force_screen_saver(x->conn, XCB_SCREEN_SAVER_RESET);
            next_kick_us = now + SCREENSAVER_KICK_US;
        }

        if (now >= next_grab_us) {
            if (!dirty && show_cursor) {
                dirty = cursor_changed(x);
            }
            if (dirty) {
                if (grab(x)) {
                    dirty = false;
                    have_frame = true;
                    emit(x, false);
                    settle_left = SETTLE_STEPS;
                    last_emit_us = mono_us();
                    next_grab_us = now + interval_us;
                } else {
                    layout_changed = true;
                    next_grab_us = now + RETRY_US;
                }
            } else if (show_cursor) {
                next_grab_us = now + interval_us;
            }
        }

        int64_t settle_due = INT64_MAX;
        if (!dirty && have_frame && settle_left > 0) {
            settle_due = last_emit_us +
                         (int64_t)k_settle_intervals_ms[SETTLE_STEPS - settle_left] * 1000LL;
            if (mono_us() >= settle_due) {
                emit(x, true);
                settle_left--;
                last_emit_us = mono_us();
                continue;
            }
        }

        /* Replies may have queued events that poll() can no longer see on the socket. */
        xcb_flush(x->conn);
        ev = xcb_poll_for_queued_event(x->conn);
        if (ev) {
            if ((ev->response_type & 0x7f) == x->damage_event + XCB_DAMAGE_NOTIFY) {
                dirty = true;
            } else {
                layout_changed = true;
            }
            free(ev);
        }

        now = mono_us();
        int64_t wake_at = now + IDLE_POLL_MS * 1000LL;
        if ((dirty || show_cursor || layout_changed) && next_grab_us < wake_at) {
            wake_at = next_grab_us;
        }
        if (settle_due < wake_at) {
            wake_at = settle_due;
        }
        struct pollfd pfds[2] = {
            {.fd = xfd, .events = POLLIN},
            {.fd = x->wake_fd, .events = POLLIN},
        };
        int timeout_ms = wake_at > now ? (int)((wake_at - now + 999) / 1000) : 0;
        if (poll(pfds, 2, timeout_ms) < 0 && errno != EINTR) {
            break;
        }
        if (pfds[1].revents & POLLIN) {
            uint64_t v;
            ssize_t ign = read(x->wake_fd, &v, sizeof(v));
            (void)ign;
        }
    }

    close_x11(x);
    return NULL;
}

tr_capture_t *tr_x11_capture_create(const char *display_id, int target_fps,
                                    tr_frame_cb on_frame, void *userdata) {
    if (!on_frame) {
        return NULL;
    }
    x11_capture_t *x = (x11_capture_t *)calloc(1, sizeof(*x));
    if (!x) {
        return NULL;
    }
    x->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (x->wake_fd < 0) {
        free(x);
        return NULL;
    }
    if (display_id) {
        snprintf(x->display_id, sizeof(x->display_id), "%s", display_id);
    }
    x->target_fps = target_fps > 0 ? target_fps : 60;
    x->on_frame = on_frame;
    x->userdata = userdata;
    atomic_init(&x->stop_req, false);
    atomic_init(&x->settle_req, false);
    atomic_init(&x->show_cursor, false);
    atomic_init(&x->cursor_dirty, false);
    return (tr_capture_t *)x;
}

int tr_x11_capture_start(tr_capture_t *cap) {
    x11_capture_t *x = self(cap);
    if (!x || x->started || !open_x11(x)) {
        return -1;
    }
    atomic_store(&x->stop_req, false);
    if (pthread_create(&x->thread, NULL, capture_thread_main, x) != 0) {
        close_x11(x);
        return -1;
    }
    x->started = true;
    return 0;
}

void tr_x11_capture_stop(tr_capture_t *cap) {
    x11_capture_t *x = self(cap);
    if (!x || !x->started) {
        return;
    }
    atomic_store(&x->stop_req, true);
    wake(x);
    pthread_join(x->thread, NULL);
    x->started = false;
}

void tr_x11_capture_set_show_cursor(tr_capture_t *cap, bool show) {
    x11_capture_t *x = self(cap);
    if (x && atomic_exchange(&x->show_cursor, show) != show) {
        atomic_store(&x->cursor_dirty, true);
        wake(x);
    }
}

void tr_x11_capture_request_settle(tr_capture_t *cap) {
    x11_capture_t *x = self(cap);
    if (x) {
        atomic_store(&x->settle_req, true);
        wake(x);
    }
}

void tr_x11_capture_destroy(tr_capture_t *cap) {
    x11_capture_t *x = self(cap);
    if (!x) {
        return;
    }
    tr_x11_capture_stop(cap);
    close(x->wake_fd);
    free(x);
}
