/**
 * @file
 * Run-length encoding of byte blocks, as described in rle_encode.c.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/**
 * Encode src into dest as runs of equal blocks.
 *
 * @param[in]  src_len     a multiple of blk_size
 * @param[in]  blk_size    bytes per block, e.g. per pixel
 * @param[out] result_len  bytes written to dest
 * @return false unless the encoded data is shorter than dest_len
 */
bool rle_compress(const uint8_t* src, size_t src_len, uint8_t* dest, size_t dest_len, size_t blk_size, size_t* result_len);
