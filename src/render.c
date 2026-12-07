#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <xcb/xcb.h>

#include "blur.h"
#include "render.h"

// Byte the renderer writes to the pipe once the whole picture is drawn.
#define RENDER_OK 0x5a

/**
 * Read the monotonic clock, so that wall clock changes do not affect the deadline.
 *
 * @returns Milliseconds since an arbitrary origin, only meaningful in differences
 */
static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/**
 * Free the error of a checked request, if there is one.
 *
 * @param conn - Connection that sent the request
 * @param cookie - Cookie of a checked request, waited for here
 * @returns True if the server accepted the request
 */
static bool accepted(xcb_connection_t *conn, xcb_void_cookie_t cookie) {
    xcb_generic_error_t *err = xcb_request_check(conn, cookie);
    bool ok = !err;
    free(err);
    return ok;
}

/**
 * Find the colour channels of the root visual.
 *
 * @param screen - Screen whose root visual is looked up
 * @param masks - Receives the three channel masks
 * @returns False if the visual is not listed by the server
 */
static bool root_masks(const xcb_screen_t *screen, blur_masks_t *masks) {
    xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(screen);
    for (; d.rem; xcb_depth_next(&d)) {
        xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data);
        for (; v.rem; xcb_visualtype_next(&v)) {
            if (v.data->visual_id == screen->root_visual) {
                *masks = (blur_masks_t){v.data->red_mask, v.data->green_mask, v.data->blue_mask};
                return true;
            }
        }
    }
    return false;
}

/**
 * Tell whether images of a depth use 32-bit pixels in the byte order of this machine.
 * Other layouts are not worth supporting: the screen is then covered in black.
 *
 * @param setup - Setup of the connection
 * @param depth - Depth of the root window
 * @returns True if such an image can be read as an array of 32-bit integers
 */
static bool plain_images(const xcb_setup_t *setup, uint8_t depth) {
    uint8_t order = __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__ ? XCB_IMAGE_ORDER_LSB_FIRST
                                                              : XCB_IMAGE_ORDER_MSB_FIRST;
    xcb_format_iterator_t f = xcb_setup_pixmap_formats_iterator(setup);
    for (; f.rem; xcb_format_next(&f)) {
        if (f.data->depth == depth) {
            return f.data->bits_per_pixel == 32 && setup->image_byte_order == order;
        }
    }
    return false;
}

/**
 * Capture the screen, blur it and draw the result into a pixmap.
 *
 * @param conn - Connection of the renderer itself
 * @param screen - Screen to capture
 * @param pixmap - Pixmap of the root depth and of the given size, may belong to another client
 * @param width - Width of the screen in pixels
 * @param height - Height of the screen in pixels
 * @returns True only if every part of the picture was accepted by the server
 */
static bool paint(xcb_connection_t *conn, const xcb_screen_t *screen, xcb_pixmap_t pixmap,
                  uint16_t width, uint16_t height) {
    blur_masks_t masks;
    if (!root_masks(screen, &masks) || !plain_images(xcb_get_setup(conn), screen->root_depth)) {
        return false;
    }
    xcb_get_image_reply_t *image = xcb_get_image_reply(
        conn,
        xcb_get_image(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, screen->root, 0, 0, width, height, ~0u),
        NULL);
    size_t stride = (size_t)width * 4;
    if (!image || (size_t)xcb_get_image_data_length(image) < stride * height) {
        free(image);
        return false;
    }
    uint8_t *data = xcb_get_image_data(image);
    bool ok = blur_image((uint32_t *)data, width, height, masks) == 0;

    // A whole screen can exceed the largest request, so it is sent in horizontal strips.
    size_t room = (size_t)xcb_get_maximum_request_length(conn) * 4;
    size_t rows = (room - sizeof(xcb_put_image_request_t) - 4) / stride;
    xcb_gcontext_t gc = xcb_generate_id(conn);
    xcb_create_gc(conn, gc, pixmap, 0, NULL);
    for (size_t y = 0; ok && y < height; y += rows) {
        size_t n = height - y < rows ? height - y : rows;
        ok =
            rows > 0 &&
            accepted(conn, xcb_put_image_checked(conn, XCB_IMAGE_FORMAT_Z_PIXMAP, pixmap, gc, width,
                                                 (uint16_t)n, 0, (int16_t)y, 0, screen->root_depth,
                                                 (uint32_t)(n * stride), data + y * stride));
    }
    free(image);

    // A lost connection reports no error for a request, so it is checked here.
    return ok && !xcb_connection_has_error(conn);
}

/**
 * Draw the blurred screen from a connection of its own, report success on the pipe and exit.
 * Runs in the forked renderer and never returns.
 *
 * @param wfd - Write end of the result pipe, receives RENDER_OK on success only
 * @param root - Root window of the screen to capture
 * @param pixmap - Pixmap of the parent to draw into
 * @param width - Width of the screen in pixels
 * @param height - Height of the screen in pixels
 */
static void child(int wfd, xcb_window_t root, xcb_pixmap_t pixmap, uint16_t width,
                  uint16_t height) {
    int sigs[] = {SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGTSTP, SIGTTIN, SIGTTOU};
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++) {
        signal(sigs[i], SIG_DFL);
    }

#ifdef XHAZE_TEST
    // Test builds can make the renderer die, hang or draw into nothing.
    const char *fault = getenv("XHAZE_TEST_RENDER");
    if (fault && strcmp(fault, "crash") == 0) {
        abort();
    }
    while (fault && strcmp(fault, "hang") == 0) {
        pause();
    }
    if (fault && strcmp(fault, "fail") == 0) {
        pixmap = XCB_NONE;
    }
#endif

    xcb_connection_t *conn = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(conn)) {
        _exit(1);
    }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(conn));
    while (it.rem && it.data->root != root) {
        xcb_screen_next(&it);
    }
    unsigned char verdict = RENDER_OK;
    if (!it.rem || !paint(conn, it.data, pixmap, width, height) || write(wfd, &verdict, 1) != 1) {
        _exit(1);
    }
    _exit(0);
}

/**
 * Wait for the renderer, killing it if it does not succeed in time, then reap it.
 *
 * @param pid - Renderer process
 * @param rfd - Read end of the result pipe, closed here
 * @param timeout_ms - Time left to the renderer, in milliseconds
 * @returns True only for an explicit RENDER_OK followed by a normal exit
 */
static bool finish(pid_t pid, int rfd, int timeout_ms) {
    long deadline = now_ms() + timeout_ms;
    struct pollfd p = {.fd = rfd, .events = POLLIN};
    int ready;
    do {
        long left = deadline - now_ms();
        ready = poll(&p, 1, left > 0 ? (int)left : 0);
    } while (ready < 0 && errno == EINTR);

    unsigned char verdict = 0;
    bool ok = ready == 1 && read(rfd, &verdict, 1) == 1 && verdict == RENDER_OK;
    if (!ok) {
        kill(pid, SIGKILL);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    close(rfd);
    return ok && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

/**
 * Make a blurred picture of the screen as it is now, in a separate process.
 * The caller never handles a pixel: whatever happens to the renderer, it stays unharmed.
 *
 * @param conn - Connection of the locker, which will own the pixmap
 * @param screen - Screen to capture, not yet hidden by the cover
 * @param timeout_ms - Longest time to wait for the picture, in milliseconds
 * @returns A pixmap of the screen size, to release with xcb_free_pixmap, or XCB_NONE if the
 *     picture could not be made; the renderer is gone in both cases
 */
xcb_pixmap_t render_blur(xcb_connection_t *conn, xcb_screen_t *screen, int timeout_ms) {
    uint16_t width = screen->width_in_pixels, height = screen->height_in_pixels;
    xcb_pixmap_t pixmap = xcb_generate_id(conn);
    if (!accepted(conn, xcb_create_pixmap_checked(conn, screen->root_depth, pixmap, screen->root,
                                                  width, height))) {
        return XCB_NONE;
    }

    // A new pixmap holds old video memory: paint it black before anything can show it.
    xcb_gcontext_t gc = xcb_generate_id(conn);
    xcb_create_gc(conn, gc, pixmap, XCB_GC_FOREGROUND, &screen->black_pixel);
    xcb_rectangle_t all = {0, 0, width, height};
    bool ok = accepted(conn, xcb_poly_fill_rectangle_checked(conn, pixmap, gc, 1, &all));
    xcb_free_gc(conn, gc);

    int p[2] = {-1, -1};
    pid_t pid = ok && pipe2(p, O_CLOEXEC) == 0 ? fork() : -1;
    if (pid == 0) {
        close(p[0]);
        close(xcb_get_file_descriptor(conn));
        child(p[1], screen->root, pixmap, width, height);
    }
    if (p[1] >= 0) {
        close(p[1]);
    }
    if (pid > 0) {
        ok = finish(pid, p[0], timeout_ms);
    } else {
        ok = false;
        if (p[0] >= 0) {
            close(p[0]);
        }
    }

    if (!ok) {
        xcb_free_pixmap(conn, pixmap);
        return XCB_NONE;
    }
    return pixmap;
}
