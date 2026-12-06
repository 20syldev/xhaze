#include <stdio.h>
#include <string.h>

#include "../src/keys.h"

/**
 * X keycodes (evdev + 8) on a pc105 keyboard, named after the XKB keys.
 * With the fr layout AD01 is a, AD03 is e, AD05 is t, AD07 is u, AD11 is the dead circumflex,
 * AE02 is e acute, AE07 is e grave and RALT is AltGr (ISO_Level3_Shift).
 */
enum {
    KC_AD01 = 24,
    KC_AD03 = 26,
    KC_AD05 = 28,
    KC_AD11 = 34,
    KC_AE02 = 11,
    KC_LFSH = 50,
    KC_LCTL = 37,
    KC_RALT = 108,
    KC_AE07 = 16,
    KC_RTRN = 36,
    KC_BKSP = 22,
    KC_ESC = 9,
    KC_AD07 = 30,
};

static int failures;

/**
 * Press one key with the given modifiers held down and translate it with keys_press().
 * The modifiers only apply to this press, but the compose state of k carries over.
 *
 * @param k - Keyboard with its keymap, state and compose state already set up
 * @param held - Zero-terminated X keycodes of the held modifiers, or NULL for none
 * @param key - X keycode of the key being pressed
 * @param out - Buffer of at least 64 bytes, cleared first, left empty unless text is produced
 * @param len - Receives the number of UTF-8 bytes written to out, 0 unless text is produced
 * @returns The action from keys_press(), KEY_NONE for an ignored key, a pending dead key or a
 *          cancelled compose sequence
 */
static key_action_t press(keys_t *k, const int *held, int key, char *out, size_t *len) {
    struct xkb_state *tmp = xkb_state_new(k->keymap);
    for (const int *h = held; h && *h; h++) {
        xkb_state_update_key(tmp, (xkb_keycode_t)*h, XKB_KEY_DOWN);
    }
    key_state_t st = {
        .mods_base = xkb_state_serialize_mods(tmp, XKB_STATE_MODS_DEPRESSED),
        .mods_latched = xkb_state_serialize_mods(tmp, XKB_STATE_MODS_LATCHED),
        .mods_locked = xkb_state_serialize_mods(tmp, XKB_STATE_MODS_LOCKED),
        .group_base = (uint8_t)xkb_state_serialize_layout(tmp, XKB_STATE_LAYOUT_DEPRESSED),
        .group_latched = (uint8_t)xkb_state_serialize_layout(tmp, XKB_STATE_LAYOUT_LATCHED),
        .group_locked = (uint8_t)xkb_state_serialize_layout(tmp, XKB_STATE_LAYOUT_LOCKED),
    };
    xkb_state_unref(tmp);
    memset(out, 0, 64);
    return keys_press(k, (uint32_t)key, &st, out, 64, len);
}

/**
 * Type a sequence of keys without modifiers and concatenate the produced text.
 * Actions other than KEY_TEXT add nothing and do not edit what was already collected.
 *
 * @param k - Keyboard to type on, whose compose state carries over between calls
 * @param seq - Zero-terminated list of X keycodes
 * @param buf - Receives the NUL-terminated text, truncated if it does not fit
 * @param size - Capacity of buf in bytes, at least 1
 */
static void type(keys_t *k, const int *seq, char *buf, size_t size) {
    buf[0] = 0;
    char out[64];
    size_t len;
    for (const int *s = seq; *s; s++) {
        if (press(k, NULL, *s, out, &len) == KEY_TEXT) {
            strncat(buf, out, size - strlen(buf) - 1);
        }
    }
}

/**
 * Check a produced string and print the verdict.
 *
 * @param name - Label of the test case in the output
 * @param got - NUL-terminated, may be empty, printed next to want on mismatch
 * @param want - Exact text expected, a mismatch increments failures
 */
static void expect_text(const char *name, const char *got, const char *want) {
    if (strcmp(got, want) == 0) {
        printf("  ok   %s\n", name);
    } else {
        printf("  FAIL %s: got \"%s\", want \"%s\"\n", name, got, want);
        failures++;
    }
}

/**
 * Check a key action and print the verdict.
 *
 * @param name - Label of the test case in the output
 * @param got - Action that was returned, printed as a number on mismatch
 * @param want - Action expected, a mismatch increments failures
 */
static void expect_action(const char *name, key_action_t got, key_action_t want) {
    if (got == want) {
        printf("  ok   %s\n", name);
    } else {
        printf("  FAIL %s: got action %d, want %d\n", name, got, want);
        failures++;
    }
}

/**
 * Run the keys_press() tests on French AZERTY: dead keys, AltGr and editing keys.
 * No X server is needed because the keymap is built from names.
 *
 * @returns 0 if every test passed, 1 if any failed, 2 if the keymap or compose table is missing
 */
int main(void) {
    keys_t k = {0};
    k.ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_rule_names names = {.rules = "evdev", .model = "pc105", .layout = "fr"};
    k.keymap = xkb_keymap_new_from_names(k.ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!k.keymap) {
        fprintf(stderr, "typing: cannot build the fr keymap (xkb-data missing?)\n");
        return 2;
    }
    k.state = xkb_state_new(k.keymap);
    k.compose_table =
        xkb_compose_table_new_from_locale(k.ctx, "fr_FR.UTF-8", XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (!k.compose_table) {
        fprintf(stderr, "typing: no compose table for fr_FR.UTF-8\n");
        return 2;
    }
    k.compose = xkb_compose_state_new(k.compose_table, XKB_COMPOSE_STATE_NO_FLAGS);

    char buf[128], out[64];
    size_t len;

    printf("keyboard tests (fr AZERTY)\n");

    int azerty[] = {KC_AD01, 0};
    type(&k, azerty, buf, sizeof buf);
    expect_text("AZERTY key AD01 types 'a'", buf, "a");

    int tete[] = {KC_AD05, KC_AD11, KC_AD03, KC_AD05, KC_AD03, 0};
    type(&k, tete, buf, sizeof buf);
    expect_text("dead circumflex + e types 't\xc3\xaate'", buf, "t\xc3\xaate");

    int accents[] = {KC_AE02, KC_AE07, 0};
    type(&k, accents, buf, sizeof buf);
    expect_text("direct accented keys type '\xc3\xa9\xc3\xa8'", buf, "\xc3\xa9\xc3\xa8");

    int shift[] = {KC_LFSH, 0};
    press(&k, shift, KC_AD01, out, &len);
    expect_text("Shift + a types 'A'", out, "A");

    int altgr[] = {KC_RALT, 0};
    press(&k, altgr, KC_AD03, out, &len);
    expect_text("AltGr + e types '\xe2\x82\xac'", out, "\xe2\x82\xac");

    int ctrl[] = {KC_LCTL, 0};
    expect_action("Ctrl + u clears", press(&k, ctrl, KC_AD07, out, &len), KEY_CLEAR);
    expect_action("Ctrl + a is ignored", press(&k, ctrl, KC_AD01, out, &len), KEY_NONE);
    expect_action("Return submits", press(&k, NULL, KC_RTRN, out, &len), KEY_SUBMIT);
    expect_action("BackSpace erases", press(&k, NULL, KC_BKSP, out, &len), KEY_ERASE);
    expect_action("Escape clears", press(&k, NULL, KC_ESC, out, &len), KEY_CLEAR);

    // A dead key followed by Return must not leave the compose state half way.
    press(&k, NULL, KC_AD11, out, &len);
    press(&k, NULL, KC_RTRN, out, &len);
    int e[] = {KC_AD03, 0};
    type(&k, e, buf, sizeof buf);
    expect_text("compose is reset by Return", buf, "e");

    keys_free(&k);
    printf("%s\n", failures ? "keyboard tests FAILED" : "keyboard tests passed");
    return failures ? 1 : 0;
}
