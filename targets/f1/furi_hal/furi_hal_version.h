/**
 * @file furi_hal_version.h
 * Version HAL API: the board and device as OTP blocks 1..3 describe them, and the chip's UID.
 * A value of a block that is not valid reads as 0 or NULL. furi_hal_otp.h has the OTP itself:
 * locks, the USB white label, the BOOTSEL LED and the signature check.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <furi.h>
#include <furi_hal_otp.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Display codes of OTP block 1: X(enum name, code, name as otp.py and docs/OTP.md give it) */
#define FURI_HAL_VERSION_DISPLAYS(X) X(Default, 1, "default")

/** Color codes of OTP block 2: X(enum name, code, name as otp.py and docs/OTP.md give it) */
#define FURI_HAL_VERSION_COLORS(X) X(Black, 1, "black")

#define FURI_HAL_VERSION_DISPLAY_ENUM(name, code, str) FuriHalVersionDisplay##name = code,
#define FURI_HAL_VERSION_COLOR_ENUM(name, code, str)   FuriHalVersionColor##name = code,

typedef enum {
    FuriHalVersionDisplayUnknown = 0,
    FURI_HAL_VERSION_DISPLAYS(FURI_HAL_VERSION_DISPLAY_ENUM)
} FuriHalVersionDisplay;

typedef enum {
    FuriHalVersionColorUnknown = 0,
    FURI_HAL_VERSION_COLORS(FURI_HAL_VERSION_COLOR_ENUM)
} FuriHalVersionColor;

#undef FURI_HAL_VERSION_DISPLAY_ENUM
#undef FURI_HAL_VERSION_COLOR_ENUM

/** Read the OTP blocks and log what they hold */
void furi_hal_version_init(void);

/** Whether an OTP block is written and valid */
bool furi_hal_version_is_otp_valid(FuriHalOtpBlock block);

/** When an OTP block was made, seconds since the epoch */
uint64_t furi_hal_version_get_otp_timestamp(FuriHalOtpBlock block);

// Block 1, the board

uint16_t furi_hal_version_get_hw_version(void);

/** FW_TARGET number the board is made for: f2 is 2 */
uint16_t furi_hal_version_get_hw_target(void);

uint16_t furi_hal_version_get_hw_body(void);

uint16_t furi_hal_version_get_hw_connect(void);

FuriHalVersionDisplay furi_hal_version_get_hw_display(void);

/** Name of the display code, NULL for 0 or a code this firmware does not know */
const char* furi_hal_version_get_hw_display_name(void);

/** "<version>.F<target>.B<body>.C<connect>" */
const char* furi_hal_version_get_hw_version_code(void);

/** The chip id block 1 is made for */
const uint8_t* furi_hal_version_get_otp_chip_id(void);

// Block 2, the device

const uint8_t* furi_hal_version_get_mac(FuriHalOtpMac mac);

/** Device name, NULL if not NUL terminated */
const char* furi_hal_version_get_name_ptr(void);

/** Model name, NULL if not NUL terminated */
const char* furi_hal_version_get_model_ptr(void);

FuriHalVersionColor furi_hal_version_get_hw_color(void);

/** Name of the color code, NULL for 0 or a code this firmware does not know */
const char* furi_hal_version_get_hw_color_name(void);

/** Two capital letters (ISO 3166-1 alpha-2) or "00" for the whole world; NULL if neither */
const char* furi_hal_version_get_hw_region_name(void);

const uint8_t* furi_hal_version_get_cpu_id(void);

uint32_t furi_hal_version_get_ram_gb(void);

uint32_t furi_hal_version_get_ufs_gb(void);

// Block 3, the signatures

/** FuriHalOtpCurve */
uint16_t furi_hal_version_get_sign_curve(void);

const uint8_t* furi_hal_version_get_sign_public_key(void);

/** Block 3's signature of block 1 or 2 */
const uint8_t* furi_hal_version_get_otp_signature(FuriHalOtpBlock block);

// The chip

/** Size of the chip's UID in bytes */
size_t furi_hal_version_uid_size(void);

/** The chip's UID */
const uint8_t* furi_hal_version_uid(void);

/** The chip's UID as a hex string
 *
 * @param[out] uid  String to store it in
 */
void furi_hal_version_get_uid_str(FuriString* uid);

#ifdef __cplusplus
}
#endif
