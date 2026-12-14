/** @file
 * OTP blocks 1..3, the USB white label and the page locks: see docs/OTP.md
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FURI_HAL_OTP_MAGIC 0x544F3146 /* "F1OT" */

typedef enum {
    FuriHalOtpBlock1 = 1,
    FuriHalOtpBlock2,
    FuriHalOtpBlock3,
    FuriHalOtpBlockCount = FuriHalOtpBlock3,
} FuriHalOtpBlock;

typedef struct __attribute__((packed)) {
    uint32_t magic; /* FURI_HAL_OTP_MAGIC */
    uint16_t index; /* FuriHalOtpBlock */
    uint16_t version; /* layout version of this block */
    uint64_t timestamp; /* seconds since the epoch */
} FuriHalOtpHeader;

#define FURI_HAL_OTP_CHIP_ID_SIZE 8 /* RP2350 CHIPID, as pico_get_unique_board_id() */
#define FURI_HAL_OTP_MAC_SIZE     6
#define FURI_HAL_OTP_STR_SIZE     32 /* 31 chars + NUL */
#define FURI_HAL_OTP_PUBLIC_SIZE  64 /* X || Y */
#define FURI_HAL_OTP_SIGN_SIZE    64 /* r || s */

/** The boot ROM's USB drive name, from the white label */
#define FURI_HAL_OTP_USB_VOLUME_LABEL "FlipOneMCU"

typedef enum {
    FuriHalOtpCurveSecp256r1 = 1, /* ECDSA P-256 with SHA-256 */
} FuriHalOtpCurve;

/* Block 1, version 1: the board */
typedef struct __attribute__((packed)) {
    FuriHalOtpHeader header;
    uint16_t hw_version;
    uint16_t target; /* FW_TARGET number: f2 is 2 */
    uint16_t body;
    uint16_t connect;
    uint16_t display;
    uint8_t chip_id[FURI_HAL_OTP_CHIP_ID_SIZE]; /* must be this chip's */
    uint16_t crc;
} FuriHalOtpBlock1Data;

typedef enum {
    FuriHalOtpMacEth0,
    FuriHalOtpMacEth1,
    FuriHalOtpMacUsb,
    FuriHalOtpMacWifi24Sta,
    FuriHalOtpMacWifi5Sta,
    FuriHalOtpMacWifi24Ap,
    FuriHalOtpMacWifi5Ap,
    FuriHalOtpMacBt,
    FuriHalOtpMacCount,
} FuriHalOtpMac;

/* Block 2, version 1: the device */
typedef struct __attribute__((packed)) {
    FuriHalOtpHeader header;
    uint8_t mac[FuriHalOtpMacCount][FURI_HAL_OTP_MAC_SIZE];
    char name[FURI_HAL_OTP_STR_SIZE]; /* NUL terminated */
    char model[FURI_HAL_OTP_STR_SIZE]; /* NUL terminated */
    uint16_t color;
    char region[2]; /* two letters, no NUL */
    uint8_t cpu_id[16];
    uint32_t ram_gb;
    uint32_t ufs_gb;
    uint16_t crc;
} FuriHalOtpBlock2Data;

/* Block 3, version 1: the signatures */
typedef struct __attribute__((packed)) {
    FuriHalOtpHeader header;
    uint16_t curve; /* FuriHalOtpCurve */
    uint8_t public_key[FURI_HAL_OTP_PUBLIC_SIZE]; /* the key that made the signatures */
    uint8_t block1_signature[FURI_HAL_OTP_SIGN_SIZE];
    uint8_t block2_signature[FURI_HAL_OTP_SIGN_SIZE];
    uint16_t crc;
} FuriHalOtpBlock3Data;

#define FURI_HAL_OTP_BLOCK_MAX_SIZE sizeof(FuriHalOtpBlock3Data)

void furi_hal_otp_init(void);

typedef enum {
    FuriHalOtpErrorNone,
    FuriHalOtpErrorInvalidBlock, /* Wrong size, magic, index, version or CRC */
    FuriHalOtpErrorChipId, /* Block 1 is made for another chip */
    FuriHalOtpErrorAlreadyWritten, /* The block is written with other data */
    FuriHalOtpErrorNotBlank, /* No magic, and rows hold other data than this write's */
    FuriHalOtpErrorWriteFailed,
    FuriHalOtpErrorLockFailed, /* Written, but its pages are not locked */
    FuriHalOtpErrorWhiteLabelFailed, /* The white label not written whole and locked; block 1 not written */
    FuriHalOtpErrorWhiteLabelMismatch, /* The white label holds other data: nothing written */
    FuriHalOtpErrorBootselLedFailed, /* The white label written, the BOOTSEL LED not; block 1 not written */
    FuriHalOtpErrorBootselLedMismatch, /* The BOOTSEL LED config holds another pin: nothing written */
} FuriHalOtpError;

const char* furi_hal_otp_error_to_string(FuriHalOtpError error);

/** Size of a block in bytes, 0 for an unknown index */
size_t furi_hal_otp_block_size(FuriHalOtpBlock block);

/** Read a block: true if it is written whole, of a known version, with a
 * right CRC. data is zeroed otherwise. size must be the block's size. */
bool furi_hal_otp_block_read(FuriHalOtpBlock block, void* data, size_t size);

/** Read a block through ECC, valid or not, for a dump */
bool furi_hal_otp_block_dump(FuriHalOtpBlock block, void* data, size_t size);

/** Write a block built off the device and lock its pages. Irreversible.
 * Refused, with nothing written, unless it is valid itself, its rows are blank
 * or hold this block, and block 1 carries this chip's id and its white label
 * and BOOTSEL LED rows can take it; the order of the blocks and block 3's
 * signatures are the writer's to check.
 * Block 1 first writes and locks the USB white label with its board id
 * "F<target>B<body>C<connect>", then the BOOTSEL LED on a board that has one,
 * and only then itself: a valid block 1 means both are written.
 * A call cut short is finished by calling again with the same block, or, while
 * block 1's own rows are blank, with a block 1 of the same board id. */
FuriHalOtpError furi_hal_otp_block_program(FuriHalOtpBlock block, const void* data, size_t size);

/** Whether a block's OTP pages are locked read only, as their lock rows hold
 * it: permanent from the reset after the write */
bool furi_hal_otp_block_locked(FuriHalOtpBlock block);

/** Whether all three blocks are written, block 1 carries this chip's id and
 * block 3's signatures verify with the key block 3 carries. Says nothing of
 * whom the key is: see furi_hal_otp_key_name(). */
bool furi_hal_otp_sign_valid(void);

/** Name of the firmware's key (furi_hal_otp_keys.h) that block 3 carries, NULL
 * if block 3 is not written or the firmware does not carry its key. A trusted
 * device has both furi_hal_otp_sign_valid() and a key name. */
const char* furi_hal_otp_key_name(void);

/** Whether the bootrom takes the USB white label as written: the flags of its
 * entries. Block 1 writes it; signatures do not cover it. */
bool furi_hal_otp_usb_white_label_valid(void);

/** Whether the USB white label holds what block 1 writes for its board id:
 * every row, the address and the flags. False without a valid block 1. */
bool furi_hal_otp_usb_white_label_content_valid(void);

/** Whether the USB white label's OTP pages are locked read only, as their
 * lock rows hold it */
bool furi_hal_otp_usb_white_label_locked(void);

/** Whether the board has an LED the bootrom lights in BOOTSEL mode
 * (FURI_HAL_RESOURCES_BOOTSEL_LED) */
bool furi_hal_otp_bootsel_led_supported(void);

/** Whether the bootrom lights the board's BOOTSEL LED: BOOTSEL_LED_CFG holds
 * its pin and BOOT_FLAGS0.ENABLE_BOOTSEL_LED is set. Block 1 writes it; it is
 * not covered by the signatures. False on a board without one. */
bool furi_hal_otp_bootsel_led_valid(void);
