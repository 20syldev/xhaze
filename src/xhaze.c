#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <xcb/xcb.h>
#include <xcb/xinput.h>

#include "auth.h"
#include "keys.h"
#include "lock.h"
#include "render.h"

// Normally set by the Makefile.
#ifndef XHAZE_VERSION
#define XHAZE_VERSION "dev"
#endif

// Time allowed to grab every device, when locking and after a lock window was unmapped.
#define GRAB_TIMEOUT_MS 2000

// Shorter limit for the grab that follows a change in the input devices.
#define REGRAB_TIMEOUT_MS 500

// Longest wait for the blurred picture, the screen is covered in black beyond it.
#define RENDER_TIMEOUT_MS 1000

// A password check still running after this long is killed; the test build lowers it.
#ifndef AUTH_TIMEOUT_MS
#define AUTH_TIMEOUT_MS 30000
#endif

// Longest time the cursor shows a failed attempt, typing or editing ends it sooner.
#define WRONG_DISPLAY_MS 1500

// The lock windows are raised again at least this often.
#define RAISE_INTERVAL_MS 2000

// Minimum gap between two raises by raise_now(); lock_show() and lock_resize() ignore it.
#define RAISE_MIN_GAP_MS 50

/**
 * The only place where the parent keeps the password: page-aligned, locked in memory by harden()
 * when mlock() succeeds, and wiped on every clear. buf stays NUL-terminated, len excludes the NUL.
 */
static struct {
    char buf[1024];
    size_t len;
} pw __attribute__((aligned(4096)));

typedef enum { STATE_IDLE, STATE_TYPING, STATE_CHECKING, STATE_WRONG } state_t;

/**
 * What identifies one delivery of a key press: the X timestamp, the keyboard that was typed
 * on, the device the event was sent for, and the keycode.
 */
typedef struct {
    xcb_timestamp_t time;
    xcb_input_device_id_t source;
    xcb_input_device_id_t device;
    uint32_t code;
} press_t;

/**
 * State of the running locker. auth_deadline, wrong_until and last_raise are now_ms() times; the
 * first two only mean something in STATE_CHECKING and STATE_WRONG respectively.
 */
typedef struct {
    xcb_connection_t *conn;
    xcb_screen_t *screen;
    lock_t lock;
    keys_t keys;
    press_t last_press;
    auth_t auth;
    state_t state;
    long auth_deadline;
    long wrong_until;
    long last_raise;
    bool raise_pending;
    bool unlocked;
} app_t;

/**
 * Read the monotonic clock, which wall clock changes do not affect.
 *
 * @returns Milliseconds since an arbitrary origin, only useful for delays and deadlines
 */
static long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

/**
 * Wipe the whole password buffer and mark it empty.
 * explicit_bzero() is used so that the compiler cannot optimise the wipe away.
 */
static void pw_clear(void) {
    explicit_bzero(pw.buf, sizeof pw.buf);
    pw.len = 0;
}

/**
 * Add typed text to the password buffer.
 *
 * @param s - UTF-8 bytes to copy, no NUL terminator needed
 * @param n - Length in bytes; the whole chunk is dropped if it leaves no room for the final NUL
 */
static void pw_append(const char *s, size_t n) {
    if (pw.len + n < sizeof pw.buf) {
        memcpy(pw.buf + pw.len, s, n);
        pw.len += n;
        pw.buf[pw.len] = 0;
    }
}

/**
 * Remove the last character of the password, if there is one.
 * A whole UTF-8 character is zeroed: its continuation bytes, then its lead byte.
 */
static void pw_erase(void) {
    while (pw.len > 0) {
        unsigned char c = (unsigned char)pw.buf[--pw.len];
        pw.buf[pw.len] = 0;
        if ((c & 0xc0) != 0x80) {
            break;
        }
    }
}

/**
 * Switch to a new state and give the cursor the matching colour.
 *
 * @param app - Its lock must already be initialised, the cursor is recoloured at once
 * @param st - For STATE_CHECKING and STATE_WRONG, the caller also sets the matching deadline
 */
static void set_state(app_t *app, state_t st) {
    static const cursor_state_t cursor[] = {
        [STATE_IDLE] = CURSOR_IDLE,
        [STATE_TYPING] = CURSOR_TYPING,
        [STATE_CHECKING] = CURSOR_CHECKING,
        [STATE_WRONG] = CURSOR_WRONG,
    };

    app->state = st;
    lock_set_cursor(&app->lock, cursor[st]);
}

/**
 * Put the lock windows back on top of the stack, unless that was done a moment ago.
 *
 * @param app - raise_pending is set when the raise is postponed, for run() to retry, and cleared
 *              once it is done
 */
static void raise_now(app_t *app) {
    long t = now_ms();
    if (t - app->last_raise < RAISE_MIN_GAP_MS) {
        // Another client keeps restacking: do not ping-pong at full speed.
        app->raise_pending = true;
        return;
    }
    lock_raise(&app->lock);
    app->last_raise = t;
    app->raise_pending = false;
}

/**
 * Start checking the typed password, then wipe it without waiting for the verdict.
 * The child closes the X connection descriptor, so PAM code does not inherit it.
 *
 * @param app - No check may be running; nothing happens if the password is empty, and the state
 *              becomes STATE_WRONG if the checker cannot be started
 */
static void submit(app_t *app) {
    if (pw.len == 0) {
        return;
    }
    int rc = auth_start(&app->auth, pw.buf, xcb_get_file_descriptor(app->conn));
    pw_clear();
    if (rc < 0) {
        perror("xhaze: cannot start the password check");
        app->wrong_until = now_ms() + WRONG_DISPLAY_MS;
        set_state(app, STATE_WRONG);
        return;
    }
    app->auth_deadline = now_ms() + AUTH_TIMEOUT_MS;
    set_state(app, STATE_CHECKING);
}

/**
 * Tell whether a key press is a second copy of the one just handled.
 * A keyboard grabbed while floating keeps that grab once attached again, and the server then
 * sends each press twice, for the keyboard and for its master. Releasing the grab instead can
 * crash the X server.
 *
 * @param app - Remembers the press when it is not a copy
 * @param ev - XI2 key press
 * @returns true for the same press of the same keyboard, delivered through another device
 */
static bool is_copy(app_t *app, const xcb_input_key_press_event_t *ev) {
    press_t *last = &app->last_press;
    if (ev->time == last->time && ev->sourceid == last->source && ev->detail == last->code &&
        ev->deviceid != last->device) {
        return true;
    }
    *last = (press_t){ev->time, ev->sourceid, ev->deviceid, ev->detail};
    return false;
}

/**
 * Apply one key press to the password and to the state.
 * The decoded text is a piece of the password, so it is wiped before returning.
 *
 * @param app - Keys are dropped, not queued, while its state is STATE_CHECKING
 * @param ev - XI2 key press, decoded with the modifiers and layout group it carries
 */
static void on_key(app_t *app, const xcb_input_key_press_event_t *ev) {
    if (is_copy(app, ev) || app->state == STATE_CHECKING) {
        return;
    }
    key_state_t st = {
        .mods_base = ev->mods.base,
        .mods_latched = ev->mods.latched,
        .mods_locked = ev->mods.locked,
        .group_base = ev->group.base,
        .group_latched = ev->group.latched,
        .group_locked = ev->group.locked,
    };
    char text[64];
    size_t len = 0;
    key_action_t action = keys_press(&app->keys, ev->detail, &st, text, sizeof text, &len);

    switch (action) {
    case KEY_TEXT:
        pw_append(text, len);
        set_state(app, STATE_TYPING);
        break;
    case KEY_ERASE:
        pw_erase();
        set_state(app, pw.len ? STATE_TYPING : STATE_IDLE);
        break;
    case KEY_CLEAR:
        pw_clear();
        set_state(app, STATE_IDLE);
        break;
    case KEY_SUBMIT:
        submit(app);
        break;
    case KEY_NONE:
        break;
    }
    explicit_bzero(text, sizeof text);
}

/**
 * Handle the XInput events: key presses and changes in the input devices.
 *
 * @param app - A device change grabs again, which can block for about REGRAB_TIMEOUT_MS
 * @param ge - Generic event, ignored when it comes from another extension than XInput
 */
static void on_generic(app_t *app, xcb_ge_generic_event_t *ge) {
    if (ge->extension != app->lock.xi_opcode) {
        return;
    }
    switch (ge->event_type) {
    case XCB_INPUT_KEY_PRESS:
        on_key(app, (xcb_input_key_press_event_t *)ge);
        break;

    // A device may have appeared or been floated: make sure it is held too.
    case XCB_INPUT_HIERARCHY:
        if (lock_grab(&app->lock, REGRAB_TIMEOUT_MS) < 0) {
            fprintf(stderr, "xhaze: warning: a new input device could not be grabbed\n");
        }
        break;
    default:
        break;
    }
}

/**
 * Handle one X event: typed keys, device and layout changes, and threats to the lock windows.
 *
 * @param app - Locker whose windows are already shown
 * @param ev - Still owned by the caller; a core event may be forged by another client (SendEvent)
 */
static void on_event(app_t *app, xcb_generic_event_t *ev) {
    xcb_window_t root = app->screen->root;

    // XKB event codes are only known at run time, so they cannot be switch cases.
    if (keys_handle_event(&app->keys, ev) < 0) {
        fprintf(stderr, "xhaze: warning: cannot reload the keyboard layout\n");
    }

    switch (ev->response_type & 0x7f) {
    case XCB_GE_GENERIC:
        on_generic(app, (xcb_ge_generic_event_t *)ev);
        break;

    case XCB_CONFIGURE_NOTIFY: {
        xcb_configure_notify_event_t *e = (xcb_configure_notify_event_t *)ev;
        if (e->window == root) {
            // Screen resized, but the event can be forged: ask the server for the real size.
            xcb_get_geometry_reply_t *g =
                xcb_get_geometry_reply(app->conn, xcb_get_geometry(app->conn, root), NULL);
            if (g) {
                lock_resize(&app->lock, g->width, g->height);
                free(g);
            }
        } else if (e->event == root && !lock_owns(&app->lock, e->window)) {
            raise_now(app);
        }
        break;
    }

    case XCB_MAP_NOTIFY: {
        xcb_map_notify_event_t *e = (xcb_map_notify_event_t *)ev;
        if (e->event == root && !lock_owns(&app->lock, e->window)) {
            raise_now(app);
        }
        break;
    }

    case XCB_UNMAP_NOTIFY: {
        // One of our windows was unmapped, which can drop the grabs: take everything back.
        xcb_unmap_notify_event_t *e = (xcb_unmap_notify_event_t *)ev;
        if (e->event == e->window && lock_owns(&app->lock, e->window)) {
            fprintf(stderr, "xhaze: lock window was unmapped, restoring\n");
            if (lock_grab(&app->lock, GRAB_TIMEOUT_MS) < 0) {
                fprintf(stderr, "xhaze: warning: could not grab every device again\n");
            }
            lock_show(&app->lock);
        }
        break;
    }

    case XCB_VISIBILITY_NOTIFY: {
        xcb_visibility_notify_event_t *e = (xcb_visibility_notify_event_t *)ev;
        if (e->state != XCB_VISIBILITY_UNOBSCURED) {
            raise_now(app);
        }
        break;
    }

    default:
        break;
    }
}

/**
 * Compute how long poll() may sleep before a timed action is due.
 *
 * @param app - Only the deadlines that apply to its state and pending raise are considered
 * @param t - Current time as given by now_ms()
 * @returns Delay in milliseconds, 0 if already due, never negative (which would block forever)
 */
static int next_timeout(const app_t *app, long t) {
    long until = app->last_raise + RAISE_INTERVAL_MS;
    if (app->raise_pending) {
        until = app->last_raise + RAISE_MIN_GAP_MS;
    }
    if (app->state == STATE_CHECKING && app->auth_deadline < until) {
        until = app->auth_deadline;
    }
    if (app->state == STATE_WRONG && app->wrong_until < until) {
        until = app->wrong_until;
    }
    long ms = until - t;
    return ms < 0 ? 0 : (int)ms;
}

/**
 * Handle every X event already received, without waiting for more.
 *
 * @param app - Locker whose windows are already shown
 */
static void drain(app_t *app) {
    xcb_generic_event_t *ev;
    while ((ev = xcb_poll_for_event(app->conn))) {
        on_event(app, ev);
        free(ev);
    }
}

/**
 * Process X events, password verdicts and timers until the right password is given.
 * Exits the process with status 1 if the connection to the X server is lost.
 *
 * @param app - Input must be grabbed and the windows shown; unlocked is true on return
 */
static void run(app_t *app) {
    int xfd = xcb_get_file_descriptor(app->conn);

    while (!app->unlocked) {
        struct pollfd fds[2] = {
            {.fd = xfd, .events = POLLIN},
            {.fd = app->state == STATE_CHECKING ? app->auth.fd : -1, .events = POLLIN},
        };
        if (poll(fds, 2, next_timeout(app, now_ms())) < 0 && errno != EINTR) {
            perror("xhaze: poll");
        }

        // Always drain: xcb may hold events queued while waiting for replies.
        drain(app);
        if (xcb_connection_has_error(app->conn)) {
            // The server is gone or dropped us (XKillClient): this connection cannot lock any more.
            fprintf(stderr, "xhaze: lost the connection to the X server\n");
            exit(1);
        }

        long t = now_ms();
        if (app->state == STATE_CHECKING) {
            if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (auth_finish(&app->auth)) {
                    app->unlocked = true;
                    break;
                }
                app->wrong_until = t + WRONG_DISPLAY_MS;
                set_state(app, STATE_WRONG);
            } else if (t >= app->auth_deadline) {
                fprintf(stderr, "xhaze: password check timed out\n");
                auth_abort(&app->auth);
                app->wrong_until = t + WRONG_DISPLAY_MS;
                set_state(app, STATE_WRONG);
            }
        }
        if (app->state == STATE_WRONG && t >= app->wrong_until) {
            set_state(app, pw.len ? STATE_TYPING : STATE_IDLE);
        }
        if (app->raise_pending || t - app->last_raise >= RAISE_INTERVAL_MS) {
            raise_now(app);
        }
    }
}

/**
 * Protect the password in memory and the lock against stray signals.
 * All of it is best effort, only a failure of mlock() is reported.
 */
static void harden(void) {
    // No core dumps and no ptrace from other processes of the same user.
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    struct rlimit no_core = {0, 0};
    setrlimit(RLIMIT_CORE, &no_core);

    if (mlock(&pw, sizeof pw) < 0) {
        perror("xhaze: warning: mlock");
    }

    // A closing terminal or Ctrl+C must not end the lock; SIGTERM stays the way out.
    int sigs[] = {SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGTSTP, SIGTTIN, SIGTTOU};
    for (size_t i = 0; i < sizeof sigs / sizeof *sigs; i++) {
        signal(sigs[i], SIG_IGN);
    }
}

/**
 * Get the sleep lock descriptor passed by xss-lock --transfer-sleep-lock.
 * While it is open, suspend is delayed (for a limited time): close it only once the screen is
 * locked, so the machine does not suspend showing the desktop.
 *
 * @returns Open descriptor for the caller to close, or -1 if XSS_SLEEP_LOCK_FD is unset, is not a
 *          number from 0 to 65535 or does not name an open descriptor
 */
static int sleep_lock_fd(void) {
    const char *s = getenv("XSS_SLEEP_LOCK_FD");
    if (!s || !*s) {
        return -1;
    }
    char *end;
    long fd = strtol(s, &end, 10);
    if (*end || fd < 0 || fd > 65535 || fcntl((int)fd, F_GETFD) < 0) {
        return -1;
    }

    // Defence in depth: no program executed by this process may inherit it.
    fcntl((int)fd, F_SETFD, FD_CLOEXEC);
    return (int)fd;
}

/**
 * Print the command line help.
 *
 * @param out - stdout when the help was asked for, stderr after invalid arguments
 */
static void usage(FILE *out) {
    fprintf(out, "usage: xhaze [-b | -t] [-h] [-v]\n"
                 "Without option, the screen is blurred.\n"
                 "  -b             hide the screen behind black\n"
                 "  -t             transparent: lock input only, the screen stays visible\n"
                 "  -h, --help     show this help\n"
                 "  -v, --version  show the version\n");
}

/**
 * Lock the X display until the password of the user is typed.
 *
 * @param argc - Argument count; non-option arguments are refused, unless -h or -v answers first
 * @param argv - Options -b (black), -t (transparent), -h or --help, -v or --version; the screen
 *               is blurred without -b or -t
 * @returns 0 once unlocked or after help or version, 1 if it cannot lock or loses the X server,
 *          2 on invalid arguments
 */
int main(int argc, char **argv) {
    static const struct option long_options[] = {
        {"help", no_argument, NULL, 'h'},
        {"version", no_argument, NULL, 'v'},
        {NULL, 0, NULL, 0},
    };
    lock_mode_t mode = MODE_BLUR;
    int opt;
    while ((opt = getopt_long(argc, argv, "bthv", long_options, NULL)) != -1) {
        switch (opt) {
        case 'b':
            mode = MODE_BLACK;
            break;
        case 't':
            mode = MODE_TRANSPARENT;
            break;
        case 'h':
            usage(stdout);
            return 0;
        case 'v':
            printf("xhaze %s\n", XHAZE_VERSION);
            return 0;
        default:
            usage(stderr);
            return 2;
        }
    }
    if (optind < argc) {
        usage(stderr);
        return 2;
    }

    harden();

    // Refuse to lock rather than lock the user out for good.
    if (!auth_service_ok()) {
        fprintf(stderr, "xhaze: PAM service file \"%s\" not found; run 'make install'\n",
                XHAZE_PAM_SERVICE);
        return 1;
    }

    int sleep_fd = sleep_lock_fd();

    app_t app = {.auth = {.fd = -1}};
    int screen_num;
    app.conn = xcb_connect(NULL, &screen_num);
    if (xcb_connection_has_error(app.conn)) {
        fprintf(stderr, "xhaze: cannot open display\n");
        return 1;
    }
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(xcb_get_setup(app.conn));
    for (int i = 0; i < screen_num && it.rem; i++) {
        xcb_screen_next(&it);
    }
    app.screen = it.data;

    if (keys_init(&app.keys, app.conn) < 0 ||
        lock_init(&app.lock, app.conn, app.screen, mode) < 0) {
        return 1;
    }

    // Input first, before anything is drawn.
    if (lock_grab(&app.lock, GRAB_TIMEOUT_MS) < 0) {
        fprintf(stderr, "xhaze: could not grab input; is a menu open or another locker "
                        "running? Not locking.\n");
        return 1;
    }

    // The picture is taken once input is held, and before the cover hides the screen.
    if (mode == MODE_BLUR) {
        xcb_pixmap_t blurred = render_blur(app.conn, app.screen, RENDER_TIMEOUT_MS);
        if (blurred == XCB_NONE) {
            fprintf(stderr, "xhaze: warning: cannot blur the screen, covering it in black\n");
        } else {
            lock_set_background(&app.lock, blurred);
        }
    }
    lock_show(&app.lock);
    app.last_raise = now_ms();
    set_state(&app, STATE_IDLE);

    // Events received while locking, a screen resize for one, wait in a queue poll() cannot see.
    drain(&app);

    if (sleep_fd >= 0) {
        close(sleep_fd);
    }

    run(&app);

    pw_clear();
    keys_free(&app.keys);
    xcb_disconnect(app.conn);
    return 0;
}
