/**
 * @file flash_hash_test.c
 * @brief Tests for the picobin SHA-256 image hash check.
 */

#include "../unit_tests.h"
#include <furi_hal_flash.h>
#include <string.h>

#define TEST_IMAGE_SIZE         512
#define TEST_BLOCK1_OFFSET      0x40
#define TEST_BLOCK2_OFFSET      424
#define TEST_BLOCK2_SIZE        88
#define TEST_HASH_PREFIX_SIZE   40
#define TEST_XIP_BASE           0x10000000u
#define TEST_BLOCK_MARKER_START 0xFFFFDED3u
#define TEST_BLOCK_MARKER_END   0xAB123579u
#define TEST_IMAGE_TYPE_TBYB    0x8000u

// SHA-256 of the synthetic image below, with TBYB cleared in the hash block's image type
static const uint8_t test_digest[32] = {
    0x63, 0x92, 0xCA, 0x13, 0xA2, 0x10, 0x52, 0x04, 0x4E, 0x04, 0xED, 0x19, 0xBD, 0xB9, 0xBE, 0x04,
    0xF8, 0xA3, 0xC0, 0xCE, 0x61, 0xC9, 0xCA, 0x9B, 0x8D, 0x6F, 0xB0, 0xE5, 0x75, 0x2C, 0xD7, 0xD2,
};

// The same image with an absolute load map entry, which changes the hashed block prefix
static const uint8_t test_digest_absolute[32] = {
    0x59, 0x6E, 0xCC, 0xFE, 0xE3, 0x54, 0x29, 0xF4, 0xD9, 0x16, 0x61, 0xAC, 0x77, 0xB6, 0xBA, 0xC5,
    0xAF, 0x32, 0x9D, 0x87, 0x34, 0xDA, 0xC6, 0xD0, 0x97, 0x21, 0xFC, 0x9C, 0xD3, 0x5C, 0x2B, 0x23,
};

static void test_put_u32(uint8_t* dst, uint32_t value) {
    memcpy(dst, &value, sizeof(value));
}

static void test_build_image(uint8_t image[TEST_IMAGE_SIZE], bool bought, bool with_hash) {
    memset(image, 0, TEST_IMAGE_SIZE);

    // Start block: marker, IMAGE_TYPE, VERSION, LAST
    uint8_t* block1 = &image[TEST_BLOCK1_OFFSET];
    test_put_u32(&block1[0], TEST_BLOCK_MARKER_START);
    test_put_u32(&block1[4], 0x90210142u); // IMAGE_TYPE, 1 word, EXE | ARM | RP2350 | TBYB
    test_put_u32(&block1[8], 0x00000248u); // VERSION, 2 words
    test_put_u32(&block1[12], 0);
    test_put_u32(&block1[16], 0x000003FFu); // LAST, 3 words
    test_put_u32(&block1[20], with_hash ? (TEST_BLOCK2_OFFSET - TEST_BLOCK1_OFFSET) : 0);
    test_put_u32(&block1[24], TEST_BLOCK_MARKER_END);

    // Image data between the blocks
    for(size_t offset = TEST_BLOCK1_OFFSET + 28; offset < TEST_BLOCK2_OFFSET; offset++) {
        image[offset] = (uint8_t)(offset * 7 + 3);
    }

    if(!with_hash) {
        return;
    }

    // Hash block at the end: IMAGE_TYPE, VERSION, LOAD_MAP, HASH_DEF, HASH_VALUE, LAST
    uint8_t* block2 = &image[TEST_BLOCK2_OFFSET];
    test_put_u32(&block2[0], TEST_BLOCK_MARKER_START);
    test_put_u32(&block2[4], 0x90210142u);
    test_put_u32(&block2[8], 0x00000248u);
    test_put_u32(&block2[12], 0);
    test_put_u32(&block2[16], 0x01000406u); // LOAD_MAP, 4 words, 1 relative entry
    // Relative to the LOAD_MAP item at TEST_BLOCK2_OFFSET + 16, wrapping like the bootrom
    test_put_u32(&block2[20], (uint32_t)(0 - (TEST_BLOCK2_OFFSET + 16)));
    test_put_u32(&block2[24], TEST_XIP_BASE);
    test_put_u32(&block2[28], TEST_BLOCK2_OFFSET);
    test_put_u32(&block2[32], 0x01000247u); // HASH_DEF, 2 words, SHA-256
    test_put_u32(&block2[36], TEST_HASH_PREFIX_SIZE / 4);
    test_put_u32(&block2[40], 0x0000094Bu); // HASH_VALUE, 9 words
    memcpy(&block2[44], test_digest, sizeof(test_digest));
    test_put_u32(&block2[76], 0x000012FFu); // LAST, 18 words
    test_put_u32(&block2[80], (uint32_t)(TEST_BLOCK1_OFFSET - TEST_BLOCK2_OFFSET));
    test_put_u32(&block2[84], TEST_BLOCK_MARKER_END);

    if(bought) {
        // The bootrom clears TBYB in the IMAGE_TYPE of the block it picked
        block2[7] &= (uint8_t)~0x80;
    }
}

MU_TEST(flash_hash_valid) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, false, true);

    mu_assert(furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "a valid image is refused");
}

MU_TEST(flash_hash_valid_after_buy) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, true, true);

    mu_assert(furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "a bought image is refused");
}

MU_TEST(flash_hash_absolute_load_map) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, true, true);
    uint8_t* block2 = &image[TEST_BLOCK2_OFFSET];
    test_put_u32(&block2[16], 0x81000406u); // absolute LOAD_MAP
    test_put_u32(&block2[20], TEST_XIP_BASE);
    test_put_u32(&block2[24], TEST_XIP_BASE);
    test_put_u32(&block2[28], TEST_XIP_BASE + TEST_BLOCK2_OFFSET);
    memcpy(&block2[44], test_digest_absolute, sizeof(test_digest_absolute));

    mu_assert(furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "an absolute load map is refused");
}

MU_TEST(flash_hash_wrong_hash) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, false, true);
    image[TEST_BLOCK2_OFFSET + 44] ^= 0x01;

    mu_assert(!furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "a wrong hash is accepted");
}

MU_TEST(flash_hash_corrupted_data) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, false, true);
    image[TEST_BLOCK1_OFFSET + 32] ^= 0x01;

    mu_assert(!furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "corrupted data is accepted");
}

MU_TEST(flash_hash_first_block_tbyb_cleared) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, false, true);
    // The hash covers the first block as stored; the bootrom only clears the hash block's flag
    image[TEST_BLOCK1_OFFSET + 7] &= (uint8_t)~0x80;

    mu_assert(!furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "changed first block data is accepted");
}

MU_TEST(flash_hash_old_image_without_hash) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, false, false);

    mu_assert(!furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "an image without a hash is accepted");
}

MU_TEST(flash_hash_incomplete_write_truncated) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, false, true);

    mu_assert(!furi_hal_flash_image_hash_is_valid(image, TEST_BLOCK2_OFFSET), "a truncated image is accepted");
}

MU_TEST(flash_hash_incomplete_write_erased_tail) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, false, true);
    memset(&image[TEST_BLOCK2_OFFSET + TEST_HASH_PREFIX_SIZE], 0xFF, TEST_BLOCK2_SIZE - TEST_HASH_PREFIX_SIZE);

    mu_assert(!furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "an erased hash block is accepted");
}

MU_TEST(flash_hash_out_of_bounds_load_map) {
    uint8_t image[TEST_IMAGE_SIZE];
    test_build_image(image, false, true);
    test_put_u32(&image[TEST_BLOCK2_OFFSET + 28], TEST_IMAGE_SIZE + 4);

    mu_assert(!furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "an out of bounds load map is accepted");
}

MU_TEST(flash_hash_no_picobin_block) {
    uint8_t image[TEST_IMAGE_SIZE];
    memset(image, 0xFF, sizeof(image));

    mu_assert(!furi_hal_flash_image_hash_is_valid(image, sizeof(image)), "an erased image is accepted");
}

MU_TEST_SUITE(flash_hash_suite) {
    MU_RUN_TEST(flash_hash_valid);
    MU_RUN_TEST(flash_hash_valid_after_buy);
    MU_RUN_TEST(flash_hash_absolute_load_map);
    MU_RUN_TEST(flash_hash_wrong_hash);
    MU_RUN_TEST(flash_hash_corrupted_data);
    MU_RUN_TEST(flash_hash_first_block_tbyb_cleared);
    MU_RUN_TEST(flash_hash_old_image_without_hash);
    MU_RUN_TEST(flash_hash_incomplete_write_truncated);
    MU_RUN_TEST(flash_hash_incomplete_write_erased_tail);
    MU_RUN_TEST(flash_hash_out_of_bounds_load_map);
    MU_RUN_TEST(flash_hash_no_picobin_block);
}

int run_flash_hash_test(void) {
    MU_RUN_SUITE(flash_hash_suite);
    return MU_EXIT_CODE;
}
