/** @file
 * Decoder of one LZ4 block that takes the block in pieces of any size and
 * decodes straight into the output, with no buffer of its own.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t* output;
    size_t size;
    size_t produced;
    size_t literals; // left in this sequence
    size_t match; // length of its match
    uint16_t offset;
    uint8_t state;
} Lz4Stream;

/** Start a block that decodes to `size` bytes at `output` */
void lz4_stream_begin(Lz4Stream* instance, uint8_t* output, size_t size);

/** Decode the next piece. After an error the rest is ignored. */
void lz4_stream_feed(Lz4Stream* instance, const uint8_t* data, size_t length);

/** Whether what was fed is a whole block of exactly the size expected */
bool lz4_stream_is_complete(const Lz4Stream* instance);

#ifdef __cplusplus
}
#endif
