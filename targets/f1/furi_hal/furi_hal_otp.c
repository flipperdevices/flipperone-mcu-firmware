#include <furi_hal_otp.h>
#include <furi_hal_otp_i.h>
#include <furi_hal_otp_keys.h>

#include <furi.h>
#include <pico/unique_id.h>
#include <pico/sha256.h>
#include <hardware/platform_defs.h>
#include <string.h>
#include <uECC.h>
#include <version/version.h>

#define TAG "FuriHalOtp"

// Each block takes whole pages: locking them leaves no other data open
#define FURI_HAL_OTP_BLOCK1_ROW 0x0C0 // Page 3
#define FURI_HAL_OTP_BLOCK2_ROW 0x100 // Pages 4..5
#define FURI_HAL_OTP_BLOCK3_ROW 0x180 // Pages 6..7

static_assert(sizeof(FuriHalOtpHeader) == 16, "OTP header size");
static_assert(sizeof(FuriHalOtpBlock1Data) == 36, "OTP block 1 size");
static_assert(sizeof(FuriHalOtpBlock2Data) == 158, "OTP block 2 size");
static_assert(sizeof(FuriHalOtpBlock3Data) == 212, "OTP block 3 size");
static_assert(FURI_HAL_OTP_BLOCK1_ROW + sizeof(FuriHalOtpBlock1Data) / 2 <= 4 * NUM_OTP_PAGE_ROWS, "OTP block 1 outgrows page 3");
static_assert(FURI_HAL_OTP_BLOCK2_ROW + sizeof(FuriHalOtpBlock2Data) / 2 <= 6 * NUM_OTP_PAGE_ROWS, "OTP block 2 outgrows pages 4..5");
static_assert(FURI_HAL_OTP_BLOCK3_ROW + sizeof(FuriHalOtpBlock3Data) / 2 <= 8 * NUM_OTP_PAGE_ROWS, "OTP block 3 outgrows pages 6..7");
static_assert(sizeof(FuriHalOtpBlock1Data) <= FURI_HAL_OTP_BLOCK_MAX_SIZE && sizeof(FuriHalOtpBlock2Data) <= FURI_HAL_OTP_BLOCK_MAX_SIZE, "OTP block max size");
static_assert(PICO_UNIQUE_BOARD_ID_SIZE_BYTES == FURI_HAL_OTP_CHIP_ID_SIZE, "chip id size");

typedef struct {
    uint16_t row;
    uint16_t version;
    size_t size;
    void* copy; // The block once it is read valid
} FuriHalOtpBlockLayout;

static FuriHalOtpBlock1Data furi_hal_otp_block1;
static FuriHalOtpBlock2Data furi_hal_otp_block2;
static FuriHalOtpBlock3Data furi_hal_otp_block3;

static const FuriHalOtpBlockLayout furi_hal_otp_blocks[FuriHalOtpBlockLast + 1] = {
    [FuriHalOtpBlock1] = {FURI_HAL_OTP_BLOCK1_ROW, 1, sizeof(FuriHalOtpBlock1Data), &furi_hal_otp_block1},
    [FuriHalOtpBlock2] = {FURI_HAL_OTP_BLOCK2_ROW, 1, sizeof(FuriHalOtpBlock2Data), &furi_hal_otp_block2},
    [FuriHalOtpBlock3] = {FURI_HAL_OTP_BLOCK3_ROW, 1, sizeof(FuriHalOtpBlock3Data), &furi_hal_otp_block3},
};

// Set once a block's copy is read valid; OTP does not change after that
static volatile bool furi_hal_otp_block_cached[FuriHalOtpBlockLast + 1];

void furi_hal_otp_init(void) {
    furi_hal_otp_rows_init();
    if(!furi_hal_otp_usb_white_label_enabled()) {
        FURI_LOG_W(TAG, "USB white label is not written");
    }
    if(furi_hal_otp_bootsel_led_supported() && !furi_hal_otp_bootsel_led_enabled()) {
        FURI_LOG_W(TAG, "BOOTSEL LED is not written");
    }
}

static const FuriHalOtpBlockLayout* furi_hal_otp_block_layout(FuriHalOtpBlock block) {
    furi_check(block >= FuriHalOtpBlock1 && block <= FuriHalOtpBlockLast);
    return &furi_hal_otp_blocks[block];
}

size_t furi_hal_otp_block_size(FuriHalOtpBlock block) {
    return furi_hal_otp_block_layout(block)->size;
}

// CRC-16/CCITT-FALSE of all but the magic and the CRC itself.
// An ECC read does not report a row it cannot correct; this does.
static uint16_t furi_hal_otp_block_crc(const uint8_t* data, size_t size) {
    uint16_t crc = 0xFFFF;
    for(size_t i = sizeof(uint32_t); i < size - sizeof(uint16_t); i++) {
        crc ^= (uint16_t)data[i] << 8;
        for(int bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
        }
    }
    return crc;
}

static bool furi_hal_otp_block_check(FuriHalOtpBlock block, const uint8_t* data) {
    const FuriHalOtpBlockLayout* layout = furi_hal_otp_block_layout(block);
    FuriHalOtpHeader header;
    uint16_t crc;
    memcpy(&header, data, sizeof(header));
    memcpy(&crc, data + layout->size - sizeof(crc), sizeof(crc));
    return header.magic == FURI_HAL_OTP_MAGIC && header.index == block && header.version == layout->version &&
           crc == furi_hal_otp_block_crc(data, layout->size);
}

static bool furi_hal_otp_block_read_rows(FuriHalOtpBlock block, void* data) {
    const FuriHalOtpBlockLayout* layout = furi_hal_otp_block_layout(block);
    // ECC reads take a 2-byte aligned buffer; data may be a packed struct
    uint16_t rows[FURI_HAL_OTP_BLOCK_MAX_SIZE / 2];
    if(!furi_hal_otp_read_ecc(layout->row, rows, layout->size)) {
        return false;
    }
    memcpy(data, rows, layout->size);
    return true;
}

bool furi_hal_otp_block_dump(FuriHalOtpBlock block, void* data, size_t size) {
    furi_check(size == furi_hal_otp_block_layout(block)->size);
    return furi_hal_otp_block_read_rows(block, data);
}

static bool furi_hal_otp_block_read(FuriHalOtpBlock block, void* data) {
    const FuriHalOtpBlockLayout* layout = furi_hal_otp_block_layout(block);
    // The magic is written last: a block without it is not written yet
    const uint16_t magic[2] = {FURI_HAL_OTP_MAGIC & 0xFFFF, FURI_HAL_OTP_MAGIC >> 16};
    if(!furi_hal_otp_rows_match((FuriHalOtpRows){.row = layout->row, .count = 2, .values = magic})) {
        return false;
    }
    if(!furi_hal_otp_block_read_rows(block, data) || !furi_hal_otp_block_check(block, data)) {
        FURI_LOG_E(TAG, "Block %u is damaged", block);
        return false;
    }
    return true;
}

const void* furi_hal_otp_block_get(FuriHalOtpBlock block) {
    const FuriHalOtpBlockLayout* layout = furi_hal_otp_block_layout(block);
    if(!furi_hal_otp_block_cached[block]) {
        uint8_t data[FURI_HAL_OTP_BLOCK_MAX_SIZE];
        furi_hal_otp_acquire();
        if(!furi_hal_otp_block_cached[block] && furi_hal_otp_block_read(block, data)) {
            memcpy(layout->copy, data, layout->size);
            // Readers that see the flag see the copy
            __DMB();
            furi_hal_otp_block_cached[block] = true;
        }
        furi_hal_otp_release();
    }
    return furi_hal_otp_block_cached[block] ? layout->copy : NULL;
}

bool furi_hal_otp_block_locked(FuriHalOtpBlock block) {
    const FuriHalOtpBlockLayout* layout = furi_hal_otp_block_layout(block);
    return furi_hal_otp_pages_locked(layout->row, layout->size / 2);
}

bool furi_hal_otp_usb_white_label_matches(void) {
    const FuriHalOtpBlock1Data* block1 = furi_hal_otp_block_get(FuriHalOtpBlock1);
    if(!block1) {
        return false;
    }
    char board_id[FURI_HAL_OTP_BOARD_ID_SIZE];
    furi_hal_otp_board_id(block1, board_id);
    return furi_hal_otp_white_label_written(board_id);
}

// Signatures

static void furi_hal_otp_chip_id(uint8_t chip_id[FURI_HAL_OTP_CHIP_ID_SIZE]) {
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    memcpy(chip_id, id.id, FURI_HAL_OTP_CHIP_ID_SIZE);
}

// Over chip id || "-otp<n>-" || block
static bool furi_hal_otp_signature_verify(
    const uint8_t key[FURI_HAL_OTP_PUBLIC_SIZE],
    const uint8_t chip_id[FURI_HAL_OTP_CHIP_ID_SIZE],
    FuriHalOtpBlock block,
    const void* data,
    size_t size,
    const uint8_t signature[FURI_HAL_OTP_SIGN_SIZE]) {
    char label[8];
    const int label_len = snprintf(label, sizeof(label), "-otp%u-", block);
    pico_sha256_state_t state;
    sha256_result_t hash;
    if(pico_sha256_start_blocking(&state, SHA256_BIG_ENDIAN, false) != PICO_OK) {
        return false;
    }
    pico_sha256_update_blocking(&state, chip_id, FURI_HAL_OTP_CHIP_ID_SIZE);
    pico_sha256_update_blocking(&state, (const uint8_t*)label, label_len);
    pico_sha256_update_blocking(&state, data, size);
    pico_sha256_finish(&state, &hash);
    return uECC_verify(key, hash.bytes, sizeof(hash.bytes), signature, uECC_secp256r1());
}

// Checks the signatures with the key block 3 carries; furi_hal_otp_key_name() says whose key it is
static bool furi_hal_otp_signatures_verify(const FuriHalOtpBlock1Data* block1, const FuriHalOtpBlock2Data* block2, const FuriHalOtpBlock3Data* block3) {
    // The chip id in the signed data ties the signatures to this chip: another device's OTP copied here does not verify
    uint8_t chip_id[FURI_HAL_OTP_CHIP_ID_SIZE];
    furi_hal_otp_chip_id(chip_id);
    if(memcmp(block1->chip_id, chip_id, sizeof(chip_id))) {
        FURI_LOG_E(TAG, "Block 1 is made for another chip");
        return false;
    }
    if(block3->curve != FuriHalOtpCurveSecp256r1) {
        FURI_LOG_E(TAG, "Block 3: unknown curve %u", block3->curve);
        return false;
    }
    return furi_hal_otp_signature_verify(block3->public_key, block1->chip_id, FuriHalOtpBlock1, block1, sizeof(*block1), block3->block1_signature) &&
           furi_hal_otp_signature_verify(block3->public_key, block1->chip_id, FuriHalOtpBlock2, block2, sizeof(*block2), block3->block2_signature);
}

bool furi_hal_otp_sign_valid(void) {
    // Two ECDSA checks take about 140 ms: run them once, when all three blocks are valid
    static bool checked = false;
    static bool valid = false;
    furi_hal_otp_acquire();
    if(!checked) {
        const FuriHalOtpBlock1Data* block1 = furi_hal_otp_block_get(FuriHalOtpBlock1);
        const FuriHalOtpBlock2Data* block2 = furi_hal_otp_block_get(FuriHalOtpBlock2);
        const FuriHalOtpBlock3Data* block3 = furi_hal_otp_block_get(FuriHalOtpBlock3);
        if(block1 && block2 && block3) {
            valid = furi_hal_otp_signatures_verify(block1, block2, block3);
            checked = true;
        }
    }
    furi_hal_otp_release();
    return valid;
}

const char* furi_hal_otp_key_name(void) {
    const FuriHalOtpBlock3Data* block3 = furi_hal_otp_block_get(FuriHalOtpBlock3);
    if(block3) {
        for(size_t i = 0; i < COUNT_OF(furi_hal_otp_keys); i++) {
            if(!memcmp(block3->public_key, furi_hal_otp_keys[i].key, FURI_HAL_OTP_PUBLIC_SIZE)) {
                return furi_hal_otp_keys[i].name;
            }
        }
    }
    return NULL;
}

// Writing a block

// Whether the rows can take the block: blank, holding it, or holding part of it from a write cut short
static FuriHalOtpError furi_hal_otp_block_writable(FuriHalOtpRows rows) {
    const FuriHalOtpScan scan = furi_hal_otp_rows_scan(rows);
    if(scan == FuriHalOtpScanReadFailed) {
        return FuriHalOtpErrorReadFailed;
    }
    const FuriHalOtpMatch block = furi_hal_otp_rows_compare(rows);
    if(block == FuriHalOtpMatchReadFailed) {
        return FuriHalOtpErrorReadFailed;
    }
    if(block == FuriHalOtpMatchNo) {
        // The magic goes on last: with it, a whole block is there
        const FuriHalOtpMatch magic = furi_hal_otp_rows_compare(furi_hal_otp_rows_slice(rows, 0, 2));
        if(magic == FuriHalOtpMatchReadFailed) {
            return FuriHalOtpErrorReadFailed;
        }
        if(magic == FuriHalOtpMatchYes) {
            return FuriHalOtpErrorAlreadyWritten;
        }
        if(scan == FuriHalOtpScanOther) {
            return FuriHalOtpErrorPartialOther;
        }
    }
    return FuriHalOtpErrorNone;
}

// Rows after the magic, then the magic once they read back right, then the page locks.
// Calling again with the same rows finishes a write cut short at any point.
static FuriHalOtpError furi_hal_otp_block_write(FuriHalOtpRows rows) {
    const FuriHalOtpRows body = furi_hal_otp_rows_slice(rows, 2, rows.count - 2);
    if(!furi_hal_otp_rows_match(rows)) {
        if(!furi_hal_otp_rows_write(body)) {
            return FuriHalOtpErrorWriteFailed;
        }
        furi_hal_otp_rows_finish(body);
        // The bootrom does not check what it wrote: a block that reads back wrong gets no magic, so it can be written again
        if(!furi_hal_otp_rows_match(body)) {
            FURI_LOG_E(TAG, "Block at row 0x%04x reads back wrong", rows.row);
            return FuriHalOtpErrorWriteFailed;
        }
        const FuriHalOtpRows magic = furi_hal_otp_rows_slice(rows, 0, 2);
        if(!furi_hal_otp_rows_write(furi_hal_otp_rows_slice(magic, 1, 1)) || !furi_hal_otp_rows_write(furi_hal_otp_rows_slice(magic, 0, 1))) {
            return FuriHalOtpErrorWriteFailed;
        }
        if(!furi_hal_otp_rows_match(magic)) {
            FURI_LOG_E(TAG, "Block at row 0x%04x: magic reads back wrong", rows.row);
            return FuriHalOtpErrorWriteFailed;
        }
    }
    // Locked even with a row missing a bit: that bit will not program, and an open page is worse
    if(!furi_hal_otp_rows_finish(rows)) {
        FURI_LOG_W(TAG, "Block at row 0x%04x: locked with a row missing a bit", rows.row);
    }
    if(!furi_hal_otp_pages_lock(rows.row, rows.count)) {
        return FuriHalOtpErrorLockFailed;
    }
    return FuriHalOtpErrorNone;
}

// Every check comes before the first write: a refused block leaves OTP as it was
static FuriHalOtpError furi_hal_otp_block_check_and_write(FuriHalOtpBlock block, const void* data, size_t size) {
    const FuriHalOtpBlockLayout* layout = furi_hal_otp_block_layout(block);
    if(size != layout->size) {
        return FuriHalOtpErrorInvalidBlock;
    }
    uint16_t values[FURI_HAL_OTP_BLOCK_MAX_SIZE / 2];
    memcpy(values, data, size);
    if(!furi_hal_otp_block_check(block, (const uint8_t*)values)) {
        return FuriHalOtpErrorInvalidBlock;
    }
    const FuriHalOtpRows rows = {.row = layout->row, .count = size / 2, .values = values};

    char board_id[FURI_HAL_OTP_BOARD_ID_SIZE];
    if(block == FuriHalOtpBlock1) {
        FuriHalOtpBlock1Data block1;
        uint8_t chip_id[FURI_HAL_OTP_CHIP_ID_SIZE];
        memcpy(&block1, values, sizeof(block1));
        furi_hal_otp_chip_id(chip_id);
        if(memcmp(block1.chip_id, chip_id, sizeof(chip_id))) {
            return FuriHalOtpErrorChipId;
        }
        // The white label and the LED written with it are those of this firmware's target
        if(block1.target != version_get_target(NULL)) {
            return FuriHalOtpErrorTarget;
        }
        furi_hal_otp_board_id(&block1, board_id);
    }

    FuriHalOtpError error = furi_hal_otp_block_writable(rows);
    if(error != FuriHalOtpErrorNone) {
        return error;
    }

    if(block == FuriHalOtpBlock1) {
        FuriHalOtpScan scan = furi_hal_otp_white_label_scan(board_id);
        if(scan != FuriHalOtpScanFits) {
            return scan == FuriHalOtpScanOther ? FuriHalOtpErrorWhiteLabelMismatch : FuriHalOtpErrorReadFailed;
        }
        scan = furi_hal_otp_bootsel_led_scan();
        if(scan != FuriHalOtpScanFits) {
            return scan == FuriHalOtpScanOther ? FuriHalOtpErrorBootselLedMismatch : FuriHalOtpErrorReadFailed;
        }

        // Block 1 goes last: a valid block 1 means its white label and LED are written.
        // Until then, a block 1 of the same board id finishes them.
        if(!furi_hal_otp_white_label_write(board_id)) {
            return FuriHalOtpErrorWhiteLabelFailed;
        }
        if(!furi_hal_otp_bootsel_led_write()) {
            return FuriHalOtpErrorBootselLedFailed;
        }
    }

    return furi_hal_otp_block_write(rows);
}

FuriHalOtpError furi_hal_otp_block_program(FuriHalOtpBlock block, const void* data, size_t size) {
    furi_check(block >= FuriHalOtpBlock1 && block <= FuriHalOtpBlockLast);
    // Held across the checks and the writes: two writers cannot both find the rows blank
    furi_hal_otp_acquire();
    const FuriHalOtpError error = furi_hal_otp_block_check_and_write(block, data, size);
    furi_hal_otp_release();
    return error;
}

const char* furi_hal_otp_error_to_string(FuriHalOtpError error) {
    switch(error) {
    case FuriHalOtpErrorNone:
        return "None";
    case FuriHalOtpErrorInvalidBlock:
        return "Not a valid block: size, magic, index, version or CRC";
    case FuriHalOtpErrorChipId:
        return "Block 1 is made for another chip";
    case FuriHalOtpErrorTarget:
        return "Block 1 is made for another target than this firmware";
    case FuriHalOtpErrorAlreadyWritten:
        return "Already written with other data";
    case FuriHalOtpErrorPartialOther:
        return "Holds other data from a write cut short";
    case FuriHalOtpErrorReadFailed:
        return "Reading OTP failed; nothing written";
    case FuriHalOtpErrorWriteFailed:
        return "Write failed";
    case FuriHalOtpErrorLockFailed:
        return "Written, but locking its pages failed";
    case FuriHalOtpErrorWhiteLabelFailed:
        return "USB white label not written whole and locked; block 1 not written";
    case FuriHalOtpErrorWhiteLabelMismatch:
        return "The USB white label holds other data";
    case FuriHalOtpErrorBootselLedFailed:
        return "USB white label written, BOOTSEL LED failed; block 1 not written";
    case FuriHalOtpErrorBootselLedMismatch:
        return "The BOOTSEL LED config holds another pin";
    }
    return "Unknown error";
}
