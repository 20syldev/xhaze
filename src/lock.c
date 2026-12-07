#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <xcb/xinput.h>

#include "lock.h"

// Padlock cursor geometry in pixels: side of the square bitmaps, then the hotspot.
#define CURSOR_SIZE 24
#define CURSOR_HOT_X 12
#define CURSOR_HOT_Y 14

// Events grabbed on each device; XI 2.2 wants the touch bits together, else BadValue.
static const uint32_t GRAB_MASK =
    XCB_INPUT_XI_EVENT_MASK_KEY_PRESS | XCB_INPUT_XI_EVENT_MASK_KEY_RELEASE |
    XCB_INPUT_XI_EVENT_MASK_BUTTON_PRESS | XCB_INPUT_XI_EVENT_MASK_BUTTON_RELEASE |
    XCB_INPUT_XI_EVENT_MASK_MOTION | XCB_INPUT_XI_EVENT_MASK_TOUCH_BEGIN |
    XCB_INPUT_XI_EVENT_MASK_TOUCH_UPDATE | XCB_INPUT_XI_EVENT_MASK_TOUCH_END;

/**
 * Suspend the process for a short delay.
 * A signal handler can end the sleep early, the remaining time is then skipped.
 *
 * @param ms - Delay in milliseconds, must not be negative
 */
static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/**
 * Read the monotonic clock, so that wall clock changes do not affect deadlines.
 *
 * @returns Milliseconds since an arbitrary origin, only meaningful in differences
 */
static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/**
 * Classify one pixel of the padlock cursor.
 * The padlock is drawn from geometry, so no third-party bitmap is needed.
 *
 * @param x - Column in the cursor bitmap, from 0 (left) to CURSOR_SIZE - 1
 * @param y - Row in the cursor bitmap, from 0 (top) to CURSOR_SIZE - 1
 * @returns 0 outside the padlock, 1 in the keyhole (drawn in the outline colour), 2 on the
 *     body or the shackle
 */
static int padlock_pixel(int x, int y) {
    // Work in half-pixel units to stay in integers: centre of pixel = 2x+1.
    int cx = 2 * x + 1, cy = 2 * y + 1;

    bool in_body = cx >= 8 && cx <= 40 && cy >= 22 && cy <= 44;
    if (in_body) {
        int kx = cx - 24, ky = cy - 30;
        bool keyhole = kx * kx + ky * ky <= 9 || (cx >= 22 && cx <= 26 && cy >= 30 && cy <= 38);
        return keyhole ? 1 : 2;
    }

    int sx = cx - 24, sy = cy - 20;
    int d2 = sx * sx + sy * sy;
    if (cy <= 20 && d2 >= 36 && d2 <= 144) {
        return 2;
    }

    int ax = sx < 0 ? -sx : sx;
    if (cy > 20 && cy < 22 && ax >= 6 && ax <= 12) {
        return 2;
    }

    return 0;
}

/**
 * Upload a 1-bit image into a new pixmap of depth 1.
 * The bits are packed by hand to honour the server's bitmap unit, padding and bit and byte
 * order.
 *
 * @param lk - Lock whose conn and screen are already set
 * @param bits - Image indexed as [row][column], any non-zero value sets the pixel
 * @returns A pixmap owned by the caller, to release with xcb_free_pixmap
 */
static xcb_pixmap_t upload_bitmap(lock_t *lk, uint8_t bits[CURSOR_SIZE][CURSOR_SIZE]) {
    const xcb_setup_t *setup = xcb_get_setup(lk->conn);
    unsigned unit = setup->bitmap_format_scanline_unit;
    unsigned pad = setup->bitmap_format_scanline_pad;
    unsigned stride = (CURSOR_SIZE + pad - 1) / pad * pad / 8;
    uint8_t data[CURSOR_SIZE * 8];
    memset(data, 0, sizeof data);

    for (unsigned y = 0; y < CURSOR_SIZE; y++) {
        for (unsigned x = 0; x < CURSOR_SIZE; x++) {
            if (!bits[y][x]) {
                continue;
            }
            unsigned p = x % unit;
            unsigned s =
                setup->bitmap_format_bit_order == XCB_IMAGE_ORDER_LSB_FIRST ? p : unit - 1 - p;
            unsigned byte =
                setup->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST ? s / 8 : unit / 8 - 1 - s / 8;
            data[y * stride + x / unit * (unit / 8) + byte] |= (uint8_t)(1u << (s % 8));
        }
    }

    xcb_pixmap_t pm = xcb_generate_id(lk->conn);
    xcb_create_pixmap(lk->conn, 1, pm, lk->screen->root, CURSOR_SIZE, CURSOR_SIZE);
    xcb_gcontext_t gc = xcb_generate_id(lk->conn);
    uint32_t gc_values[] = {1, 0};
    xcb_create_gc(lk->conn, gc, pm, XCB_GC_FOREGROUND | XCB_GC_BACKGROUND, gc_values);
    xcb_put_image(lk->conn, XCB_IMAGE_FORMAT_XY_PIXMAP, pm, gc, CURSOR_SIZE, CURSOR_SIZE, 0, 0, 0,
                  1, stride * CURSOR_SIZE, data);
    xcb_free_gc(lk->conn, gc);
    return pm;
}

/**
 * Build the padlock cursor, white with a black outline.
 *
 * @param lk - Lock whose conn and screen are already set, receives the new cursor
 */
static void create_cursor(lock_t *lk) {
    uint8_t source[CURSOR_SIZE][CURSOR_SIZE] = {0};
    uint8_t shape[CURSOR_SIZE][CURSOR_SIZE] = {0};
    uint8_t mask[CURSOR_SIZE][CURSOR_SIZE] = {0};

    for (int y = 0; y < CURSOR_SIZE; y++) {
        for (int x = 0; x < CURSOR_SIZE; x++) {
            int p = padlock_pixel(x, y);
            source[y][x] = p == 2;
            shape[y][x] = p != 0;
        }
    }

    // The mask is the shape grown by one pixel, an outline readable on dark and light.
    for (int y = 0; y < CURSOR_SIZE; y++) {
        for (int x = 0; x < CURSOR_SIZE; x++) {
            for (int dy = -1; dy <= 1 && !mask[y][x]; dy++) {
                for (int dx = -1; dx <= 1; dx++) {
                    int nx = x + dx, ny = y + dy;
                    if (nx >= 0 && ny >= 0 && nx < CURSOR_SIZE && ny < CURSOR_SIZE &&
                        shape[ny][nx]) {
                        mask[y][x] = 1;
                        break;
                    }
                }
            }
        }
    }

    xcb_pixmap_t src = upload_bitmap(lk, source);
    xcb_pixmap_t msk = upload_bitmap(lk, mask);
    lk->cursor = xcb_generate_id(lk->conn);
    xcb_create_cursor(lk->conn, lk->cursor, src, msk, 0xffff, 0xffff, 0xffff, 0, 0, 0, CURSOR_HOT_X,
                      CURSOR_HOT_Y);
    xcb_free_pixmap(lk->conn, src);
    xcb_free_pixmap(lk->conn, msk);
}

/**
 * Set WM_NAME and WM_CLASS of a window to "xhaze".
 *
 * @param lk - Lock providing the connection, the two requests are not flushed here
 * @param win - One of the lock's own windows
 */
static void set_name(lock_t *lk, xcb_window_t win) {
    static const char name[] = "xhaze";
    static const char class[] = "xhaze\0xhaze";
    xcb_change_property(lk->conn, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                        sizeof name - 1, name);
    xcb_change_property(lk->conn, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
                        sizeof class, class);
}

/**
 * Create the lock windows and the padlock cursor, and select the events to watch.
 * Nothing is mapped or grabbed yet.
 *
 * @param lk - Overwritten entirely, no previous content is needed
 * @param conn - Open connection, borrowed: it must outlive the lock
 * @param screen - Screen to lock, borrowed from the connection setup
 * @param mode - Every mode but MODE_TRANSPARENT creates the cover window, black at first
 * @returns 0 on success, -1 (with a message on stderr) if XInput 2.2 cannot be negotiated; the
 *     other requests are not checked for errors
 */
int lock_init(lock_t *lk, xcb_connection_t *conn, xcb_screen_t *screen, lock_mode_t mode) {
    memset(lk, 0, sizeof *lk);
    lk->conn = conn;
    lk->screen = screen;

    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(conn, &xcb_input_id);
    if (!ext || !ext->present) {
        fprintf(stderr, "xhaze: the X server has no XInput extension\n");
        return -1;
    }
    lk->xi_opcode = ext->major_opcode;

    // Announce XI 2.2 so the server lets us grab touch events.
    xcb_input_xi_query_version_reply_t *ver =
        xcb_input_xi_query_version_reply(conn, xcb_input_xi_query_version(conn, 2, 2), NULL);
    bool ok =
        ver && (ver->major_version > 2 || (ver->major_version == 2 && ver->minor_version >= 2));
    free(ver);
    if (!ok) {
        fprintf(stderr, "xhaze: XInput 2.2 or newer is required\n");
        return -1;
    }

    uint16_t w = screen->width_in_pixels, h = screen->height_in_pixels;
    uint32_t own_mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;

    lk->input = xcb_generate_id(conn);
    uint32_t input_values[] = {1, own_mask};
    xcb_create_window(conn, XCB_COPY_FROM_PARENT, lk->input, screen->root, 0, 0, w, h, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                      XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, input_values);
    set_name(lk, lk->input);

    lk->cover = XCB_NONE;
    if (mode != MODE_TRANSPARENT) {
        lk->cover = xcb_generate_id(conn);
        uint32_t cover_values[] = {screen->black_pixel, 1,
                                   own_mask | XCB_EVENT_MASK_VISIBILITY_CHANGE};
        xcb_create_window(conn, XCB_COPY_FROM_PARENT, lk->cover, screen->root, 0, 0, w, h, 0,
                          XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
                          XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK,
                          cover_values);
        set_name(lk, lk->cover);
    }

    // Root events report screen resizes and windows raised above us.
    uint32_t root_mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    xcb_change_window_attributes(conn, screen->root, XCB_CW_EVENT_MASK, &root_mask);

    // Device hotplug: a new keyboard or touchscreen must be grabbed too.
    struct {
        xcb_input_event_mask_t head;
        uint32_t mask;
    } hier = {{XCB_INPUT_DEVICE_ALL, 1}, XCB_INPUT_XI_EVENT_MASK_HIERARCHY};
    xcb_input_xi_select_events(conn, screen->root, 1, &hier.head);

    create_cursor(lk);
    xcb_flush(conn);
    return 0;
}

/**
 * Actively grab one XInput device on the input window.
 *
 * @param lk - Lock whose input window is mapped
 * @param id - XInput id of a master device or of a floating slave
 * @param with_cursor - Show the padlock cursor while the grab lasts, for a master pointer
 * @returns The XInput grab status (0 is success), or -1 if the request got an X error or no
 *     reply at all
 */
static int grab_device(lock_t *lk, xcb_input_device_id_t id, bool with_cursor) {
    xcb_input_xi_grab_device_cookie_t ck = xcb_input_xi_grab_device(
        lk->conn, lk->input, XCB_CURRENT_TIME, with_cursor ? lk->cursor : XCB_NONE, id,
        XCB_INPUT_GRAB_MODE_22_ASYNC, XCB_INPUT_GRAB_MODE_22_ASYNC, XCB_INPUT_GRAB_OWNER_NO_OWNER,
        1, &GRAB_MASK);
    xcb_generic_error_t *err = NULL;
    xcb_input_xi_grab_device_reply_t *r = xcb_input_xi_grab_device_reply(lk->conn, ck, &err);
    int status = r ? r->status : -1;
    free(r);
    free(err);
    return status;
}

/**
 * Try once to grab every master device and floating slave.
 *
 * @param lk - Lock whose input window is mapped
 * @param report - Print a line on stderr for each device that cannot be grabbed
 * @returns Number of devices left ungrabbed, 1 if the device list cannot be queried
 */
static int grab_all(lock_t *lk, bool report) {
    xcb_input_xi_query_device_reply_t *r = xcb_input_xi_query_device_reply(
        lk->conn, xcb_input_xi_query_device(lk->conn, XCB_INPUT_DEVICE_ALL), NULL);
    if (!r) {
        return 1;
    }

    int failed = 0;
    xcb_input_xi_device_info_iterator_t it = xcb_input_xi_query_device_infos_iterator(r);
    for (; it.rem; xcb_input_xi_device_info_next(&it)) {
        xcb_input_xi_device_info_t *d = it.data;

        // Slaves attached to a master are covered by the master grab.
        if (d->type != XCB_INPUT_DEVICE_TYPE_MASTER_POINTER &&
            d->type != XCB_INPUT_DEVICE_TYPE_MASTER_KEYBOARD &&
            d->type != XCB_INPUT_DEVICE_TYPE_FLOATING_SLAVE) {
            continue;
        }
        int status = grab_device(lk, d->deviceid, d->type == XCB_INPUT_DEVICE_TYPE_MASTER_POINTER);
        if (status != XCB_GRAB_STATUS_SUCCESS) {
            failed++;
            if (report) {
                fprintf(stderr, "xhaze: cannot grab device %u \"%.*s\" (status %d)\n", d->deviceid,
                        xcb_input_xi_device_info_name_length(d), xcb_input_xi_device_info_name(d),
                        status);
            }
        }
    }
    free(r);
    return failed;
}

/**
 * Map the input window and grab every keyboard, pointer and touchscreen.
 * Grabs already obtained are not released on failure.
 *
 * @param lk - Lock set up by lock_init, may already be locked (hotplug, unmapped window)
 * @param timeout_ms - How long to keep retrying, in milliseconds
 * @returns 0 once every master device and floating slave is grabbed, -1 on timeout, after
 *     naming on stderr the devices that still resist
 */
int lock_grab(lock_t *lk, int timeout_ms) {
    xcb_map_window(lk->conn, lk->input);
    uint32_t above = XCB_STACK_MODE_ABOVE;
    xcb_configure_window(lk->conn, lk->input, XCB_CONFIG_WINDOW_STACK_MODE, &above);

    // An open menu or a held mouse button keeps a grab for a moment: retry.
    long deadline = now_ms() + timeout_ms;
    while (grab_all(lk, false) > 0) {
        if (now_ms() >= deadline) {
            grab_all(lk, true);
            return -1;
        }
        sleep_ms(10);
    }
    return 0;
}

/**
 * Show a picture on the cover instead of plain black, from the next time it is painted.
 * The server tiles it if the screen grows later.
 *
 * @param lk - Lock set up by lock_init with a cover window
 * @param pixmap - Picture of the root depth, freed here: the server keeps it for the window
 */
void lock_set_background(lock_t *lk, xcb_pixmap_t pixmap) {
    xcb_change_window_attributes(lk->conn, lk->cover, XCB_CW_BACK_PIXMAP, &pixmap);
    xcb_free_pixmap(lk->conn, pixmap);
}

/**
 * Map the cover (if any), raise the lock windows and wait until the server has done it.
 *
 * @param lk - Lock set up by lock_init, in either mode
 */
void lock_show(lock_t *lk) {
    if (lk->cover != XCB_NONE) {
        xcb_map_window(lk->conn, lk->cover);
    }
    lock_raise(lk);

    // Round trip: once it returns, the server has processed the map.
    free(xcb_get_input_focus_reply(lk->conn, xcb_get_input_focus(lk->conn), NULL));
}

/**
 * Put the lock windows back on top of the stack and flush the requests.
 * The input window is raised last, so it ends up above the cover.
 *
 * @param lk - Lock set up by lock_init, its windows are not mapped by this call
 */
void lock_raise(lock_t *lk) {
    uint32_t above = XCB_STACK_MODE_ABOVE;
    if (lk->cover != XCB_NONE) {
        xcb_configure_window(lk->conn, lk->cover, XCB_CONFIG_WINDOW_STACK_MODE, &above);
    }
    xcb_configure_window(lk->conn, lk->input, XCB_CONFIG_WINDOW_STACK_MODE, &above);
    xcb_flush(lk->conn);
}

/**
 * Stretch the lock windows over a new screen size, then raise them.
 *
 * @param lk - Lock set up by lock_init
 * @param width - New width of the root window in pixels
 * @param height - New height of the root window in pixels
 */
void lock_resize(lock_t *lk, uint16_t width, uint16_t height) {
    uint32_t geom[] = {0, 0, width, height};
    uint16_t mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH |
                    XCB_CONFIG_WINDOW_HEIGHT;
    if (lk->cover != XCB_NONE) {
        xcb_configure_window(lk->conn, lk->cover, mask, geom);
    }
    xcb_configure_window(lk->conn, lk->input, mask, geom);
    lock_raise(lk);
}

/**
 * Recolour the padlock cursor to give feedback on the lock state.
 * Only the foreground changes, the outline always stays black.
 *
 * @param lk - Lock set up by lock_init
 * @param state - White when idle, blue when typing, amber when checking, red when wrong; it
 *     indexes the colour table without a bounds check
 */
void lock_set_cursor(lock_t *lk, cursor_state_t state) {
    static const uint16_t colors[][3] = {
        [CURSOR_IDLE] = {0xffff, 0xffff, 0xffff},
        [CURSOR_TYPING] = {0x7e7e, 0xc8c8, 0xffff},
        [CURSOR_CHECKING] = {0xffff, 0xc9c9, 0x4d4d},
        [CURSOR_WRONG] = {0xffff, 0x5c5c, 0x5c5c},
    };
    const uint16_t *c = colors[state];
    xcb_recolor_cursor(lk->conn, lk->cursor, c[0], c[1], c[2], 0, 0, 0);
    xcb_flush(lk->conn);
}

/**
 * Tell whether a window is one of the lock's own windows.
 *
 * @param lk - Lock set up by lock_init
 * @param win - Any window id, typically taken from an X event
 * @returns True for the input window or the cover, false otherwise (XCB_NONE included)
 */
bool lock_owns(const lock_t *lk, xcb_window_t win) {
    return win == lk->input || (lk->cover != XCB_NONE && win == lk->cover);
}
