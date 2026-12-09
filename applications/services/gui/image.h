/** @file
 * The images the canvas draws: their formats and row layout.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef enum {
    /** 1 byte per pixel, 0x00 black .. 0xFF white */
    ImageFormatRawGray8,
    /** 1 bit per pixel, a set bit is black (ink), a clear bit is white.
     * Rows are packed most significant bit first and padded to a whole byte. */
    ImageFormatMono1,
} ImageFormat;

typedef struct {
    ImageFormat format;
    uint32_t width;
    uint32_t height;
    const void* data;
    /** Transparency, 1 bit per pixel in the Mono1 layout: a clear bit is not
     * drawn. NULL for a fully opaque image. Applies to every format. */
    const uint8_t* mask;
} Image;

/** Bytes in one row of a 1 bit per pixel plane (Mono1 data or a mask) */
static inline uint32_t image_mono1_stride(uint32_t width) {
    return (width + 7) / 8;
}

/** Bytes in one row of the image's data, not of its mask */
static inline uint32_t image_stride(const Image* image) {
    return image->format == ImageFormatRawGray8 ? image->width : image_mono1_stride(image->width);
}

/** The image from row down; it shares the image's data */
static inline Image image_from_row(const Image* image, uint32_t row) {
    Image rows = *image;
    rows.height -= row;
    rows.data = (const uint8_t*)image->data + row * image_stride(image);
    if(image->mask) {
        rows.mask = image->mask + row * image_mono1_stride(image->width);
    }
    return rows;
}
