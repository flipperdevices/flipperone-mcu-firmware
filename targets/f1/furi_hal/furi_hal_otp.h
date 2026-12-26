/**
 * @file furi_hal_otp.h
 * OTP HAL API: blocks 1..3, the USB white label and the BOOTSEL LED.
 * docs/OTP.md describes the layout, the write order and how a write cut short is finished.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FURI_HAL_OTP_MAGIC 0x544F3146 /**< "F1OT" */

typedef enum {
    FuriHalOtpBlock1 = 1, /**< The board */
    FuriHalOtpBlock2, /**< The device */
    FuriHalOtpBlock3, /**< The signatures of blocks 1 and 2 */
    FuriHalOtpBlockLast = FuriHalOtpBlock3,
} FuriHalOtpBlock;

typedef struct __attribute__((packed)) {
    uint32_t magic; /**< FURI_HAL_OTP_MAGIC */
    uint16_t index; /**< FuriHalOtpBlock */
    uint16_t version; /**< Layout version of this block */
    uint64_t timestamp; /**< When the block was made, seconds since the epoch */
} FuriHalOtpHeader;

#define FURI_HAL_OTP_CHIP_ID_SIZE 8 /**< RP2350 CHIPID, as pico_get_unique_board_id() gives it */
#define FURI_HAL_OTP_MAC_SIZE     6
#define FURI_HAL_OTP_STR_SIZE     32 /**< 31 chars and a NUL */
#define FURI_HAL_OTP_PUBLIC_SIZE  64 /**< X || Y */
#define FURI_HAL_OTP_SIGN_SIZE    64 /**< r || s */

/** The volume label of the bootrom's USB drive, from the white label */
#define FURI_HAL_OTP_USB_VOLUME_LABEL "FlipOneMCU"

typedef enum {
    FuriHalOtpCurveSecp256r1 = 1, /**< ECDSA P-256 with SHA-256 */
} FuriHalOtpCurve;

/** Block 1, version 1: the board */
typedef struct __attribute__((packed)) {
    FuriHalOtpHeader header;
    uint16_t hw_version;
    uint16_t target; /**< FW_TARGET number: f2 is 2 */
    uint16_t body;
    uint16_t connect;
    uint16_t display; /**< FuriHalVersionDisplay */
    uint8_t chip_id[FURI_HAL_OTP_CHIP_ID_SIZE]; /**< The chip the block is made for */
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

/** Block 2, version 1: the device */
typedef struct __attribute__((packed)) {
    FuriHalOtpHeader header;
    uint8_t mac[FuriHalOtpMacCount][FURI_HAL_OTP_MAC_SIZE];
    char name[FURI_HAL_OTP_STR_SIZE]; /**< NUL terminated */
    char model[FURI_HAL_OTP_STR_SIZE]; /**< NUL terminated */
    uint16_t color; /**< FuriHalVersionColor */
    char region[2]; /**< ISO 3166-1 alpha-2, or "00" for the whole world; no NUL */
    uint8_t cpu_id[16];
    uint32_t ram_gb;
    uint32_t ufs_gb;
    uint16_t crc;
} FuriHalOtpBlock2Data;

/** Block 3, version 1: the signatures */
typedef struct __attribute__((packed)) {
    FuriHalOtpHeader header;
    uint16_t curve; /**< FuriHalOtpCurve */
    uint8_t public_key[FURI_HAL_OTP_PUBLIC_SIZE]; /**< The key that made the signatures */
    uint8_t block1_signature[FURI_HAL_OTP_SIGN_SIZE];
    uint8_t block2_signature[FURI_HAL_OTP_SIGN_SIZE];
    uint16_t crc;
} FuriHalOtpBlock3Data;

#define FURI_HAL_OTP_BLOCK_MAX_SIZE sizeof(FuriHalOtpBlock3Data)

void furi_hal_otp_init(void);

/** Results of furi_hal_otp_block_program(), as docs/OTP.md lists them */
typedef enum {
    FuriHalOtpErrorNone,
    FuriHalOtpErrorInvalidBlock, /**< Wrong size, magic, index, version or CRC */
    FuriHalOtpErrorChipId, /**< Block 1 is made for another chip */
    FuriHalOtpErrorTarget, /**< Block 1 is made for another target than this firmware */
    FuriHalOtpErrorAlreadyWritten, /**< A valid block with other data is there */
    FuriHalOtpErrorPartialOther, /**< Another block's write, cut short, is there */
    FuriHalOtpErrorReadFailed, /**< Reading OTP failed before anything was written */
    FuriHalOtpErrorWriteFailed,
    FuriHalOtpErrorLockFailed, /**< Written, but its pages are not locked */
    FuriHalOtpErrorWhiteLabelFailed, /**< The white label is not written whole and locked; block 1 is not written */
    FuriHalOtpErrorWhiteLabelMismatch, /**< The white label holds other data */
    FuriHalOtpErrorBootselLedFailed, /**< The white label is written, the BOOTSEL LED is not; block 1 is not written */
    FuriHalOtpErrorBootselLedMismatch, /**< The BOOTSEL LED config holds another pin */
} FuriHalOtpError;

const char* furi_hal_otp_error_to_string(FuriHalOtpError error);

/** Size of a block in bytes. An index outside FuriHalOtpBlock is a crash, as in every function here. */
size_t furi_hal_otp_block_size(FuriHalOtpBlock block);

/** A block that is written and valid: magic, index, version and CRC
 *
 * @return     The block's FuriHalOtpBlock<n>Data, kept for as long as the firmware runs; NULL if not valid
 */
const void* furi_hal_otp_block_get(FuriHalOtpBlock block);

/** Read a block through ECC, valid or not, for a dump
 *
 * @param[out] data  Buffer of furi_hal_otp_block_size() bytes
 * @return     false if OTP cannot be read
 */
bool furi_hal_otp_block_dump(FuriHalOtpBlock block, void* data, size_t size);

/** Write a block built off the device and lock its pages. Irreversible.
 *
 * Every check runs before the first write: a block that is refused leaves OTP
 * as it was. Block 1 also writes the USB white label and the BOOTSEL LED first.
 * Calling again with the same block finishes a write cut short.
 */
FuriHalOtpError furi_hal_otp_block_program(FuriHalOtpBlock block, const void* data, size_t size);

/** Whether a block's pages have their lock rows written read only.
 * The lock takes effect from the next reset.
 */
bool furi_hal_otp_block_locked(FuriHalOtpBlock block);

/** Whether all three blocks are valid, block 1 carries this chip's id, and
 * block 3's signatures verify with the key block 3 carries.
 * A device is trusted only with this and furi_hal_otp_key_name().
 */
bool furi_hal_otp_sign_valid(void);

/** Name of the firmware's key (furi_hal_otp_keys.h) that block 3 carries
 *
 * @return     NULL if block 3 is not valid or the firmware does not carry its key
 */
const char* furi_hal_otp_key_name(void);

/** Whether the bootrom uses the USB white label: its USB_BOOT_FLAGS are set */
bool furi_hal_otp_usb_white_label_enabled(void);

/** Whether the USB white label holds exactly what block 1 writes for its board id.
 * False without a valid block 1.
 */
bool furi_hal_otp_usb_white_label_matches(void);

/** Whether the USB white label's pages have their lock rows written read only */
bool furi_hal_otp_usb_white_label_locked(void);

/** Whether this board has an LED the bootrom can light in BOOTSEL mode (FURI_HAL_RESOURCES_BOOTSEL_LED) */
bool furi_hal_otp_bootsel_led_supported(void);

/** Whether the bootrom lights the board's BOOTSEL LED: its pin is configured and enabled.
 * False on a board without one.
 */
bool furi_hal_otp_bootsel_led_enabled(void);
