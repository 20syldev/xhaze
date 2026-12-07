#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#include <xcb/xcb.h>
#include <xcb/xcbext.h>
#include <xcb/xinput.h>

/**
 * Try to grab the keyboard and the pointer on the root window and report both statuses.
 * A grab that succeeds stays held by this connection until it is released or closed.
 *
 * @param c - Open connection without error, which becomes the owner of any successful grab
 * @param root - Grab window of both requests, it must be viewable for a grab to succeed
 * @param kbd - Receives the XCB_GRAB_STATUS_* of the keyboard, untouched on failure
 * @param ptr - Receives the XCB_GRAB_STATUS_* of the pointer, untouched on failure
 * @returns 0 when the server answered both requests, whatever the statuses, -1 otherwise
 */
static int try_grab(xcb_connection_t *c, xcb_window_t root, int *kbd, int *ptr) {
    xcb_grab_keyboard_reply_t *k = xcb_grab_keyboard_reply(
        c,
        xcb_grab_keyboard(c, 0, root, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC),
        NULL);
    xcb_grab_pointer_reply_t *p = xcb_grab_pointer_reply(
        c,
        xcb_grab_pointer(c, 0, root, 0, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC, XCB_NONE,
                         XCB_NONE, XCB_CURRENT_TIME),
        NULL);
    if (!k || !p) {
        free(k);
        free(p);
        return -1;
    }
    *kbd = k->status;
    *ptr = p->status;
    free(k);
    free(p);
    return 0;
}

/**
 * Press and release keys as if they came from one given keyboard, which xdotool cannot do.
 * The XTEST request is built by hand, so the tests need no extra development package.
 *
 * @param c - Open connection without error
 * @param device - XInput id of the keyboard, below 128
 * @param count - Number of keycodes
 * @param codes - Decimal X keycodes, pressed one after the other
 * @returns 0 on success, 2 if XInput or XTEST refused
 */
static int type_on(xcb_connection_t *c, uint8_t device, int count, char **codes) {
    static xcb_extension_t xtest = {"XTEST", 0};
    static const xcb_protocol_request_t fake_input = {
        .count = 2, .ext = &xtest, .opcode = 2, .isvoid = 1};
    const xcb_query_extension_reply_t *xi = xcb_get_extension_data(c, &xcb_input_id);
    if (!xi || !xi->present) {
        return 2;
    }

    for (int i = 0; i < count; i++) {
        for (int release = 0; release < 2; release++) {
            // Wire layout of XTestFakeInput, xcb fills the first four bytes.
            struct {
                uint8_t header[4];
                uint8_t type, detail;
                uint8_t unused[29];
                uint8_t device;
            } req = {.type = (uint8_t)(xi->first_event + 1 + release),
                     .detail = (uint8_t)atoi(codes[i]),
                     .device = device};
            struct iovec parts[4] = {[2] = {&req, sizeof req}};
            xcb_void_cookie_t ck = {
                xcb_send_request(c, XCB_REQUEST_CHECKED, parts + 2, &fake_input)};
            xcb_generic_error_t *err = xcb_request_check(c, ck);
            if (err) {
                fprintf(stderr, "probe: XTEST failed (error %d)\n", err->error_code);
                free(err);
                return 2;
            }
            usleep(20000);
        }
    }
    return 0;
}

/**
 * Give the screen a recognisable content: black and white vertical stripes, 4 pixels wide.
 * They are set as the root background, so they survive windows coming and going.
 *
 * @param c - Open connection without error
 * @param screen - Screen to paint
 */
static void paint_stripes(xcb_connection_t *c, const xcb_screen_t *screen) {
    xcb_pixmap_t pm = xcb_generate_id(c);
    xcb_create_pixmap(c, screen->root_depth, pm, screen->root, 8, 8);
    xcb_gcontext_t gc = xcb_generate_id(c);
    xcb_create_gc(c, gc, pm, XCB_GC_FOREGROUND, &screen->black_pixel);
    xcb_rectangle_t dark = {0, 0, 4, 8}, light = {4, 0, 4, 8};
    xcb_poly_fill_rectangle(c, pm, gc, 1, &dark);
    xcb_change_gc(c, gc, XCB_GC_FOREGROUND, &screen->white_pixel);
    xcb_poly_fill_rectangle(c, pm, gc, 1, &light);
    xcb_change_window_attributes(c, screen->root, XCB_CW_BACK_PIXMAP, &pm);
    xcb_clear_area(c, 0, screen->root, 0, 0, 0, 0);
    xcb_free_pixmap(c, pm);
    xcb_free_gc(c, gc);
    free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));
}

/**
 * Print the darkest and the lightest blue level seen on a line across the middle of the screen.
 *
 * @param c - Open connection without error
 * @param screen - Screen to look at, 32 bits per pixel
 * @returns 0 once printed, 2 if the screen cannot be read
 */
static int look(xcb_connection_t *c, const xcb_screen_t *screen) {
    uint16_t width = screen->width_in_pixels / 2;
    xcb_get_image_reply_t *r = xcb_get_image_reply(
        c,
        xcb_get_image(c, XCB_IMAGE_FORMAT_Z_PIXMAP, screen->root, (int16_t)(width / 2),
                      (int16_t)(screen->height_in_pixels / 2), width, 1, ~0u),
        NULL);
    if (!r || xcb_get_image_data_length(r) < width * 4) {
        free(r);
        return 2;
    }
    const uint8_t *data = xcb_get_image_data(r);
    int low = 255, high = 0;
    for (int x = 0; x < width; x++) {
        int v = data[x * 4];
        low = v < low ? v : low;
        high = v > high ? v : high;
    }
    printf("%d %d\n", low, high);
    free(r);
    return 0;
}

/**
 * Test helper that tells whether someone holds the keyboard and pointer grabs.
 * It can also play another client: one hogging the keyboard, one forging a screen resize,
 * one typing on a chosen keyboard, or one drawing and reading the screen.
 *
 * @param argc - 2 for paint and look, 3 for hold, 4 for forge, 4 or more for type, anything
 *               else runs the grab check
 * @param argv - "hold SECS" keeps the keyboard grabbed for SECS seconds, "forge W H" sends
 *               a fake root ConfigureNotify announcing a W by H pixel screen, "type ID
 *               CODE..." presses keycodes on the keyboard with that XInput id, "paint" draws
 *               stripes on the screen and "look" prints its darkest and lightest levels
 * @returns 0 if both are already grabbed (locked) or the requested mode succeeded, 1 if the
 *          check finds at least one not already grabbed, 2 on error
 */
int main(int argc, char **argv) {
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) {
        fprintf(stderr, "probe: cannot open display\n");
        return 2;
    }
    xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_window_t root = screen->root;

    if (argc == 2 && strcmp(argv[1], "paint") == 0) {
        paint_stripes(c, screen);
        xcb_disconnect(c);
        return 0;
    }

    if (argc == 2 && strcmp(argv[1], "look") == 0) {
        int rc = look(c, screen);
        xcb_disconnect(c);
        return rc;
    }

    if (argc == 4 && strcmp(argv[1], "forge") == 0) {
        // Any client can forge this event. SendEvent carries 32 bytes, more than the struct.
        union {
            xcb_configure_notify_event_t ev;
            char raw[32];
        } u;
        memset(&u, 0, sizeof u);
        u.ev.response_type = XCB_CONFIGURE_NOTIFY;
        u.ev.event = root;
        u.ev.window = root;
        u.ev.width = (uint16_t)atoi(argv[2]);
        u.ev.height = (uint16_t)atoi(argv[3]);
        xcb_generic_error_t *err = xcb_request_check(
            c, xcb_send_event_checked(
                   c, 0, root, XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                   u.raw));
        xcb_disconnect(c);
        if (err) {
            fprintf(stderr, "probe: SendEvent failed (error %d)\n", err->error_code);
            return 2;
        }
        return 0;
    }

    if (argc >= 4 && strcmp(argv[1], "type") == 0) {
        int rc = type_on(c, (uint8_t)atoi(argv[2]), argc - 3, argv + 3);
        xcb_disconnect(c);
        return rc;
    }

    int kbd, ptr;
    if (try_grab(c, root, &kbd, &ptr) < 0) {
        return 2;
    }

    if (argc == 3 && strcmp(argv[1], "hold") == 0) {
        if (kbd != XCB_GRAB_STATUS_SUCCESS) {
            fprintf(stderr, "probe: keyboard already grabbed\n");
            return 2;
        }
        xcb_ungrab_pointer(c, XCB_CURRENT_TIME);
        xcb_flush(c);
        sleep((unsigned)atoi(argv[2]));
        return 0;
    }

    int locked = kbd == XCB_GRAB_STATUS_ALREADY_GRABBED && ptr == XCB_GRAB_STATUS_ALREADY_GRABBED;
    printf("keyboard=%s pointer=%s\n", kbd == XCB_GRAB_STATUS_SUCCESS ? "free" : "grabbed",
           ptr == XCB_GRAB_STATUS_SUCCESS ? "free" : "grabbed");
    xcb_disconnect(c);
    return locked ? 0 : 1;
}
