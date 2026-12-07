#include <stdlib.h>

#include "blur.h"

// Side of the square of screen pixels averaged into one; with 8, large titles stayed readable.
#define SCALE 16

// Radius of one box blur on the small image, and how many are applied in a row.
#define RADIUS 3
#define PASSES 3

/**
 * Where one screen pixel falls between two values of the small image, along one axis: the index
 * before it, the one after it (the same on the edges) and the share of the second out of 256.
 */
typedef struct {
    uint32_t first;
    uint32_t second;
    uint32_t weight;
} span_t;

/**
 * Average each block of SCALE by SCALE pixels into one cell of red, green and blue.
 * The blocks of the last column and row are smaller when the size is not a multiple of SCALE.
 *
 * @param pixels - Image of width by height pixels, row after row, only read
 * @param width - Width of the image in pixels
 * @param height - Height of the image in pixels
 * @param mask - Bits of red, green and blue in a pixel, none empty
 * @param out - Receives three values per block, row after row
 */
static void shrink(const uint32_t *pixels, size_t width, size_t height, const uint32_t mask[3],
                   uint16_t *out) {
    int rs = __builtin_ctz(mask[0]), gs = __builtin_ctz(mask[1]), bs = __builtin_ctz(mask[2]);
    for (size_t y0 = 0; y0 < height; y0 += SCALE) {
        size_t y1 = y0 + SCALE < height ? y0 + SCALE : height;
        for (size_t x0 = 0; x0 < width; x0 += SCALE) {
            size_t x1 = x0 + SCALE < width ? x0 + SCALE : width;
            uint32_t r = 0, g = 0, b = 0;
            for (size_t y = y0; y < y1; y++) {
                for (size_t x = x0; x < x1; x++) {
                    uint32_t p = pixels[y * width + x];
                    r += (p & mask[0]) >> rs;
                    g += (p & mask[1]) >> gs;
                    b += (p & mask[2]) >> bs;
                }
            }
            uint32_t n = (uint32_t)((x1 - x0) * (y1 - y0));
            *out++ = (uint16_t)((r + n / 2) / n);
            *out++ = (uint16_t)((g + n / 2) / n);
            *out++ = (uint16_t)((b + n / 2) / n);
        }
    }
}

/**
 * Box blur one row or one column of a channel in place.
 * Past both ends, the first and last values are repeated.
 *
 * @param line - First value of the row or column
 * @param n - Number of values, at least 1
 * @param stride - Distance between two values of the same channel
 * @param copy - Scratch space for n values
 */
static void box(uint16_t *line, size_t n, size_t stride, uint16_t *copy) {
    for (size_t i = 0; i < n; i++) {
        copy[i] = line[i * stride];
    }

    uint32_t sum = (RADIUS + 1) * (uint32_t)copy[0];
    for (size_t i = 1; i <= RADIUS; i++) {
        sum += copy[i < n ? i : n - 1];
    }
    for (size_t i = 0; i < n; i++) {
        line[i * stride] = (uint16_t)((sum + RADIUS) / (2 * RADIUS + 1));
        size_t next = i + RADIUS + 1;
        sum += copy[next < n ? next : n - 1];
        sum -= copy[i > RADIUS ? i - RADIUS : 0];
    }
}

/**
 * Find the two cells of the small image around one screen pixel, along one axis.
 *
 * @param i - Position of the screen pixel
 * @param n - Size of the small image along that axis, at least 1
 * @returns The two cells and the weight between them
 */
static span_t neighbours(size_t i, size_t n) {
    // Position of the pixel centre among the block centres, in 1/256 of a block.
    size_t centre = (2 * i + 1) * 256 / (2 * SCALE);
    size_t pos = centre > 128 ? centre - 128 : 0;

    uint32_t first = (uint32_t)(pos >> 8 < n ? pos >> 8 : n - 1);
    return (span_t){first, first + 1 < n ? first + 1 : first, pos & 255};
}

/**
 * Stretch the small image back over the screen, with linear interpolation.
 *
 * @param in - Small image, three values per cell
 * @param sw - Width of the small image
 * @param sh - Height of the small image
 * @param mask - Bits of red, green and blue in a pixel, the other bits are written as zero
 * @param pixels - Image of width by height pixels to overwrite
 * @param width - Width of the image in pixels
 * @param height - Height of the image in pixels
 * @param columns - Scratch space for width spans
 * @param row - Scratch space for three times sw values
 */
static void grow(const uint16_t *in, size_t sw, size_t sh, const uint32_t mask[3], uint32_t *pixels,
                 size_t width, size_t height, span_t *columns, uint16_t *row) {
    int shift[3] = {__builtin_ctz(mask[0]), __builtin_ctz(mask[1]), __builtin_ctz(mask[2])};
    for (size_t x = 0; x < width; x++) {
        columns[x] = neighbours(x, sw);
    }

    for (size_t y = 0; y < height; y++) {
        span_t v = neighbours(y, sh);
        const uint16_t *above = in + v.first * 3 * sw, *below = in + v.second * 3 * sw;
        for (size_t i = 0; i < 3 * sw; i++) {
            row[i] = (uint16_t)((above[i] * (256 - v.weight) + below[i] * v.weight + 128) >> 8);
        }

        for (size_t x = 0; x < width; x++) {
            span_t h = columns[x];
            const uint16_t *a = row + (size_t)h.first * 3, *b = row + (size_t)h.second * 3;
            uint32_t p = 0;
            for (int c = 0; c < 3; c++) {
                p |= ((a[c] * (256 - h.weight) + b[c] * h.weight + 128) >> 8) << shift[c];
            }
            pixels[y * width + x] = p;
        }
    }
}

/**
 * Blur an image in place, strongly enough that text of usual sizes cannot be read.
 * The image is shrunk, which discards the details for good, blurred and stretched back.
 *
 * @param pixels - Image of width by height 32-bit pixels, row after row
 * @param width - Width in pixels
 * @param height - Height in pixels
 * @param masks - Channel positions; the bits outside the three masks end up cleared
 * @returns 0 on success, -1 with the image unchanged if it is empty, a mask is zero or memory
 *     is short
 */
int blur_image(uint32_t *pixels, size_t width, size_t height, blur_masks_t masks) {
    if (!width || !height || !masks.red || !masks.green || !masks.blue) {
        return -1;
    }
    size_t sw = (width + SCALE - 1) / SCALE, sh = (height + SCALE - 1) / SCALE;
    size_t values = 3 * sw * sh;
    uint32_t mask[3] = {masks.red, masks.green, masks.blue};

    // The small image, then room for one of its columns or one of its rows with three channels.
    uint16_t *small = calloc(values + (3 * sw > sh ? 3 * sw : sh), sizeof *small);
    span_t *columns = calloc(width, sizeof *columns);
    if (!small || !columns) {
        free(small);
        free(columns);
        return -1;
    }
    uint16_t *scratch = small + values;

    shrink(pixels, width, height, mask, small);
    for (int pass = 0; pass < PASSES; pass++) {
        for (size_t c = 0; c < 3; c++) {
            for (size_t y = 0; y < sh; y++) {
                box(small + y * 3 * sw + c, sw, 3, scratch);
            }
            for (size_t x = 0; x < sw; x++) {
                box(small + x * 3 + c, sh, 3 * sw, scratch);
            }
        }
    }
    grow(small, sw, sh, mask, pixels, width, height, columns, scratch);

    free(small);
    free(columns);
    return 0;
}
