#pragma once

#include <stdbool.h>
#include <stdint.h>

#include <xcb/xcb.h>

/**
 * What the lock leaves visible. MODE_BLUR and MODE_BLACK hide every output behind an opaque
 * cover: black, unless lock_set_background gives it a picture, which MODE_BLUR is meant for.
 * MODE_TRANSPARENT locks the input only, the screen stays visible.
 */
typedef enum {
    MODE_BLUR,
    MODE_BLACK,
    MODE_TRANSPARENT,
} lock_mode_t;

/**
 * Situations that the padlock cursor tells apart by its colour.
 */
typedef enum {
    CURSOR_IDLE,
    CURSOR_TYPING,
    CURSOR_CHECKING,
    CURSOR_WRONG,
} cursor_state_t;

/**
 * X resources of the lock, filled by lock_init. conn and screen are borrowed from the caller.
 * input is the InputOnly window that owns every grab, cover is the opaque window (XCB_NONE in
 * transparent mode), and xi_opcode is the XInput major opcode that tags its generic events.
 */
typedef struct {
    xcb_connection_t *conn;
    xcb_screen_t *screen;
    xcb_window_t input;
    xcb_window_t cover;
    xcb_cursor_t cursor;
    uint8_t xi_opcode;
} lock_t;

int lock_init(lock_t *lk, xcb_connection_t *conn, xcb_screen_t *screen, lock_mode_t mode);
int lock_grab(lock_t *lk, int timeout_ms);
void lock_set_background(lock_t *lk, xcb_pixmap_t pixmap);
void lock_show(lock_t *lk);
void lock_raise(lock_t *lk);
void lock_resize(lock_t *lk, uint16_t width, uint16_t height);
void lock_set_cursor(lock_t *lk, cursor_state_t state);
bool lock_owns(const lock_t *lk, xcb_window_t win);
