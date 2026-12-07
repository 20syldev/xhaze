#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "../src/blur.h"

static const blur_masks_t RGB888 = {0xff0000, 0x00ff00, 0x0000ff};
static const blur_masks_t RGB101010 = {0x3ff00000, 0x000ffc00, 0x000003ff};

static int failures;

/**
 * Record and print the result of one check.
 *
 * @param ok - Whether it passed
 * @param name - What was checked
 */
static void check(bool ok, const char *name) {
    printf("  %s %s\n", ok ? "ok  " : "FAIL", name);
    failures += !ok;
}

/**
 * Allocate an image filled with one colour, or stop the tests.
 *
 * @param width - Width in pixels
 * @param height - Height in pixels
 * @param colour - Value of every pixel
 * @returns Image owned by the caller
 */
static uint32_t *image(size_t width, size_t height, uint32_t colour) {
    uint32_t *p = malloc(width * height * sizeof *p);
    if (!p) {
        exit(2);
    }
    for (size_t i = 0; i < width * height; i++) {
        p[i] = colour;
    }
    return p;
}

/**
 * Tell whether a blurred plain image keeps its exact colour.
 *
 * @param width - Width in pixels
 * @param height - Height in pixels
 * @param masks - Channel positions
 * @param colour - Colour to use, within the masks
 * @returns True if blur_image succeeds and no pixel changed
 */
static bool stays_plain(size_t width, size_t height, blur_masks_t masks, uint32_t colour) {
    uint32_t *p = image(width, height, colour);
    bool ok = blur_image(p, width, height, masks) == 0;
    for (size_t i = 0; i < width * height; i++) {
        ok = ok && p[i] == colour;
    }
    free(p);
    return ok;
}

/**
 * Check the blur on its own, without an X server.
 *
 * @returns 0 when every check passes, 1 otherwise
 */
int main(void) {
    enum { W = 320, H = 200 };

    check(stays_plain(W, H, RGB888, 0x336699), "a plain colour is kept");
    check(stays_plain(W, H, RGB101010, 0x2a5f1234 & 0x3fffffff), "a 10-bit colour is kept");
    check(stays_plain(1, 1, RGB888, 0xabcdef), "a single pixel works");
    check(stays_plain(13, 3, RGB888, 0x102030), "sizes smaller than the radius work");
    check(stays_plain(1281, 7, RGB888, 0xffffff), "sizes that are not a multiple work");

    // One pixel wide black and white columns, as thin as the strokes of small text.
    uint32_t *p = image(W, H, 0);
    for (size_t i = 0; i < W * H; i++) {
        p[i] = (i % W) % 2 ? 0xffffff : 0;
    }
    bool ok = blur_image(p, W, H, RGB888) == 0;
    for (size_t i = 0; i < W * H; i++) {
        uint32_t v = p[i] & 0xff;
        ok = ok && v >= 126 && v <= 129 && p[i] == v * 0x010101;
    }
    check(ok, "fine stripes turn into plain grey");
    free(p);

    // Black left half, white right half: the edge must become a long smooth slope.
    p = image(W, H, 0);
    for (size_t i = 0; i < W * H; i++) {
        p[i] = i % W >= W / 2 ? 0xffffff : 0;
    }
    ok = blur_image(p, W, H, RGB888) == 0;
    uint32_t *row = p + (size_t)(H / 2) * W;
    size_t slope = 0;
    for (size_t x = 1; x < W; x++) {
        int step = (int)(row[x] & 0xff) - (int)(row[x - 1] & 0xff);
        ok = ok && step >= 0 && step <= 8;
        slope += step > 0;
    }
    check(ok && (row[0] & 0xff) == 0 && (row[W - 1] & 0xff) == 255 && slope >= 60,
          "a sharp edge becomes a smooth slope");
    free(p);

    // Columns as wide as the strokes of a large title: a weaker blur would let them show.
    p = image(1280, H, 0);
    for (size_t i = 0; i < 1280 * H; i++) {
        p[i] = (i % 1280) / 64 % 2 ? 0xffffff : 0;
    }
    ok = blur_image(p, 1280, H, RGB888) == 0;
    for (size_t x = 320; x < 960; x++) {
        uint32_t v = p[(size_t)(H / 2) * 1280 + x] & 0xff;
        ok = ok && v >= 120 && v <= 135;
    }
    check(ok, "wide stripes turn into grey too");
    free(p);

    p = image(8, 8, 0x123456);
    check(blur_image(p, 8, 8, (blur_masks_t){0xff0000, 0, 0xff}) < 0 && p[0] == 0x123456 &&
              blur_image(p, 0, 8, RGB888) < 0,
          "bad arguments are refused and leave the image");
    free(p);

    return failures != 0;
}
