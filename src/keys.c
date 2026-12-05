#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <xcb/xkb.h>
#include <xkbcommon/xkbcommon-x11.h>

#include "keys.h"

/**
 * Pick the locale used to load the compose table.
 *
 * @returns First non-empty value among LC_ALL, LC_CTYPE and LANG, pointing into the
 *     environment, or "C" when there is none
 */
static const char *compose_locale(void) {
    const char *vars[] = {"LC_ALL", "LC_CTYPE", "LANG"};
    for (size_t i = 0; i < sizeof vars / sizeof *vars; i++) {
        const char *v = getenv(vars[i]);
        if (v && *v) {
            return v;
        }
    }
    return "C";
}

/**
 * Ask the server to report every change of the keyboard layout.
 * Core MappingNotify is not enough: an XKB client gets none when setxkbmap changes the layout.
 *
 * @param conn - XKB must already be set up on it
 * @param device - XKB device id of the keyboard to watch
 * @returns 0 on success, -1 if the server refuses the request
 */
static int select_layout_events(xcb_connection_t *conn, int32_t device) {
    const uint16_t events = XCB_XKB_EVENT_TYPE_NEW_KEYBOARD_NOTIFY | XCB_XKB_EVENT_TYPE_MAP_NOTIFY;
    const uint16_t parts = XCB_XKB_MAP_PART_KEY_TYPES | XCB_XKB_MAP_PART_KEY_SYMS |
                           XCB_XKB_MAP_PART_MODIFIER_MAP | XCB_XKB_MAP_PART_EXPLICIT_COMPONENTS |
                           XCB_XKB_MAP_PART_KEY_ACTIONS | XCB_XKB_MAP_PART_VIRTUAL_MODS |
                           XCB_XKB_MAP_PART_VIRTUAL_MOD_MAP;
    const xcb_xkb_select_events_details_t details = {
        .affectNewKeyboard = XCB_XKB_NKN_DETAIL_KEYCODES,
        .newKeyboardDetails = XCB_XKB_NKN_DETAIL_KEYCODES,
    };

    xcb_generic_error_t *err = xcb_request_check(
        conn, xcb_xkb_select_events_aux_checked(conn, (xcb_xkb_device_spec_t)device, events, 0, 0,
                                                parts, parts, &details));
    int rc = err ? -1 : 0;
    free(err);
    return rc;
}

/**
 * Set up key translation for the core keyboard of the X server.
 * The reason for a failure is printed on stderr.
 *
 * @param k - Overwritten entirely; partly filled on failure, which keys_free accepts
 * @param conn - Borrowed for later reloads, must stay open as long as k is used
 * @returns 0 on success, -1 if XKB is unusable, there is no core keyboard or the keyboard
 *     layout cannot be loaded; a missing compose table is not an error
 */
int keys_init(keys_t *k, xcb_connection_t *conn) {
    memset(k, 0, sizeof *k);
    k->conn = conn;

    if (!xkb_x11_setup_xkb_extension(
            conn, XKB_X11_MIN_MAJOR_XKB_VERSION, XKB_X11_MIN_MINOR_XKB_VERSION,
            XKB_X11_SETUP_XKB_EXTENSION_NO_FLAGS, NULL, NULL, &k->xkb_event, NULL)) {
        fprintf(stderr, "xhaze: the X server has no usable XKB extension\n");
        return -1;
    }
    k->device_id = xkb_x11_get_core_keyboard_device_id(conn);
    if (k->device_id < 0) {
        fprintf(stderr, "xhaze: no core keyboard\n");
        return -1;
    }
    // Subscribe before the first load, so that no change can slip in between.
    if (select_layout_events(conn, k->device_id) < 0) {
        fprintf(stderr, "xhaze: cannot watch the keyboard layout\n");
        return -1;
    }
    k->ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!k->ctx || keys_reload(k) < 0) {
        fprintf(stderr, "xhaze: cannot load the keyboard layout\n");
        return -1;
    }

    // Compose table for dead keys; plain keys work without it, so it is not fatal.
    k->compose_table =
        xkb_compose_table_new_from_locale(k->ctx, compose_locale(), XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (k->compose_table) {
        k->compose = xkb_compose_state_new(k->compose_table, XKB_COMPOSE_STATE_NO_FLAGS);
    }
    return 0;
}

/**
 * Fetch the keymap and the keyboard state from the server.
 * Used by keys_init, and again by keys_handle_event when the layout changes.
 *
 * @param k - Needs ctx, conn and device_id; keeps its previous keymap if this fails
 * @returns 0 on success, -1 if the keymap or the state cannot be obtained
 */
int keys_reload(keys_t *k) {
    struct xkb_keymap *keymap =
        xkb_x11_keymap_new_from_device(k->ctx, k->conn, k->device_id, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) {
        return -1;
    }
    struct xkb_state *state = xkb_x11_state_new_from_device(keymap, k->conn, k->device_id);
    if (!state) {
        xkb_keymap_unref(keymap);
        return -1;
    }
    xkb_state_unref(k->state);
    xkb_keymap_unref(k->keymap);
    k->keymap = keymap;
    k->state = state;
    return 0;
}

/**
 * Reload the keymap if an X event says that the layout changed.
 *
 * @param k - Loaded keyboard
 * @param ev - Any event of the connection, those that are not about the layout are ignored
 * @returns 0 if nothing had to be done or the reload worked, -1 if the reload failed
 */
int keys_handle_event(keys_t *k, const xcb_generic_event_t *ev) {
    if ((ev->response_type & 0x7f) != k->xkb_event) {
        return 0;
    }

    // Every XKB event shares one event code, its kind is in the second byte.
    if (ev->pad0 != XCB_XKB_NEW_KEYBOARD_NOTIFY && ev->pad0 != XCB_XKB_MAP_NOTIFY) {
        return 0;
    }

    // Other keyboards are reported too; both event kinds keep the device id at one offset.
    const xcb_xkb_map_notify_event_t *map = (const xcb_xkb_map_notify_event_t *)ev;
    if (map->deviceID != k->device_id) {
        return 0;
    }
    return keys_reload(k);
}

/**
 * Discard the compose sequence in progress.
 *
 * @param k - Nothing happens if it has no compose state, for lack of a compose table
 */
static void compose_reset(keys_t *k) {
    if (k->compose) {
        xkb_compose_state_reset(k->compose);
    }
}

/**
 * Translate a key press into an action on the password.
 * Editing keys and Ctrl shortcuts also abort the compose sequence in progress.
 *
 * @param k - Loaded keyboard; its modifiers and compose sequence are updated
 * @param keycode - X keycode, as found in the detail field of the event
 * @param st - Modifiers and layout of the event, applied before looking up the key
 * @param out - Receives NUL-terminated UTF-8 on KEY_TEXT; this is password material that the
 *     caller must wipe
 * @param out_size - Size of out in bytes, NUL included; text that does not fit is dropped
 * @param len - Set to the length of the text in bytes on KEY_TEXT, to 0 otherwise
 * @returns The action to apply, KEY_NONE for anything ignored: modifiers and other keys without
 *     text, Ctrl shortcuts other than Ctrl+U, unfinished or cancelled compose sequences, ASCII
 *     control characters, oversized text
 */
key_action_t keys_press(keys_t *k, uint32_t keycode, const key_state_t *st, char *out,
                        size_t out_size, size_t *len) {
    *len = 0;

    // Modifiers and layout come from the event, which stays in sync even under the grab.
    xkb_state_update_mask(k->state, st->mods_base, st->mods_latched, st->mods_locked,
                          st->group_base, st->group_latched, st->group_locked);
    xkb_keysym_t sym = xkb_state_key_get_one_sym(k->state, keycode);

    switch (sym) {
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter:
    case XKB_KEY_ISO_Enter:
        compose_reset(k);
        return KEY_SUBMIT;
    case XKB_KEY_BackSpace:
        compose_reset(k);
        return KEY_ERASE;
    case XKB_KEY_Escape:
        compose_reset(k);
        return KEY_CLEAR;
    default:
        break;
    }

    if (xkb_state_mod_name_is_active(k->state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) {
        compose_reset(k);
        sym = xkb_keysym_to_lower(sym);
        return sym == XKB_KEY_u ? KEY_CLEAR : KEY_NONE;
    }

    int n = 0;
    if (k->compose && xkb_compose_state_feed(k->compose, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
        switch (xkb_compose_state_get_status(k->compose)) {
        case XKB_COMPOSE_COMPOSING:
            return KEY_NONE;
        case XKB_COMPOSE_CANCELLED:
            compose_reset(k);
            return KEY_NONE;
        case XKB_COMPOSE_COMPOSED:
            n = xkb_compose_state_get_utf8(k->compose, out, out_size);
            compose_reset(k);
            break;
        case XKB_COMPOSE_NOTHING:
            n = xkb_state_key_get_utf8(k->state, keycode, out, out_size);
            break;
        }
    } else {
        n = xkb_state_key_get_utf8(k->state, keycode, out, out_size);
    }

    // Truncated text: that piece of the password must not stay in the buffer.
    if (n <= 0 || (size_t)n >= out_size) {
        explicit_bzero(out, out_size);
        return KEY_NONE;
    }

    // Drop control characters; they never belong in a password typed here.
    unsigned char c = (unsigned char)out[0];
    if (n == 1 && (c < 0x20 || c == 0x7f)) {
        out[0] = 0;
        return KEY_NONE;
    }
    *len = (size_t)n;
    return KEY_TEXT;
}

/**
 * Release every xkbcommon object and zero the structure.
 *
 * @param k - May be partly filled or already zeroed; its X connection is left open
 */
void keys_free(keys_t *k) {
    xkb_compose_state_unref(k->compose);
    xkb_compose_table_unref(k->compose_table);
    xkb_state_unref(k->state);
    xkb_keymap_unref(k->keymap);
    xkb_context_unref(k->ctx);
    memset(k, 0, sizeof *k);
}
