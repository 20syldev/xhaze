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
 * Test helper that tells whether someone holds the keyboard and pointer grabs.
 * It can also play another client: one hogging the keyboard, one forging a screen resize,
 * or one typing on a chosen keyboard.
 *
 * @param argc - 3 for hold, 4 for forge, 4 or more for type, anything else runs the grab check
 * @param argv - "hold SECS" keeps the keyboard grabbed for SECS seconds, "forge W H" sends
 *               a fake root ConfigureNotify announcing a W by H pixel screen, "type ID
 *               CODE..." presses keycodes on the keyboard with that XInput id
 * @returns 0 if both are already grabbed (locked) or the requested mode succeeded, 1 if the
 *          check finds at least one not already grabbed, 2 on error
 */
int main(int argc, char **argv) {
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) {
        fprintf(stderr, "probe: cannot open display\n");
        return 2;
    }
    xcb_window_t root = xcb_setup_roots_iterator(xcb_get_setup(c)).data->root;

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
