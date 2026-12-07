#pragma once

#include <stddef.h>
#include <stdint.h>

/**
 * Where each colour channel sits in a 32-bit pixel, as given by the masks of an X visual. Each
 * mask is one block of contiguous bits, at most 16 of them.
 */
typedef struct {
    uint32_t red;
    uint32_t green;
    uint32_t blue;
} blur_masks_t;

int blur_image(uint32_t *pixels, size_t width, size_t height, blur_masks_t masks);
