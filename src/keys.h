#pragma once

#include <stddef.h>
#include <stdint.h>

#include <xcb/xcb.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

/**
 * What the caller has to do after a key press.
 * KEY_NONE means nothing to do (modifier, dead key in progress, ignored input) and KEY_TEXT
 * that UTF-8 text was written to the output buffer. KEY_SUBMIT is Return or Enter, KEY_ERASE
 * is BackSpace, KEY_CLEAR is Escape or Ctrl+U.
 */
typedef enum {
    KEY_NONE,
    KEY_TEXT,
    KEY_SUBMIT,
    KEY_ERASE,
    KEY_CLEAR,
} key_action_t;

/**
 * Everything needed to translate the keys of the core keyboard.
 * conn is borrowed from the caller, the xkbcommon objects are owned and released by
 * keys_free. compose_table and compose stay NULL when the locale has no compose table.
 * xkb_event is the event code the server gave to XKB.
 */
typedef struct {
    xcb_connection_t *conn;
    int32_t device_id;
    uint8_t xkb_event;
    struct xkb_context *ctx;
    struct xkb_keymap *keymap;
    struct xkb_state *state;
    struct xkb_compose_table *compose_table;
    struct xkb_compose_state *compose;
} keys_t;

/**
 * Modifier and layout state as carried by an XI2 key event.
 */
typedef struct {
    uint32_t mods_base, mods_latched, mods_locked;
    uint8_t group_base, group_latched, group_locked;
} key_state_t;

int keys_init(keys_t *k, xcb_connection_t *conn);
int keys_reload(keys_t *k);
int keys_handle_event(keys_t *k, const xcb_generic_event_t *ev);
key_action_t keys_press(keys_t *k, uint32_t keycode, const key_state_t *st, char *out,
                        size_t out_size, size_t *len);
void keys_free(keys_t *k);
