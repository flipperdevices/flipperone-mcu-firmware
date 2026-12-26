/** @file
 * What the bootrom calls the board over USB in BOOTSEL mode. Burned into OTP with
 * block 1 for good: a change here does not reach the boards already made, and
 * their white label no longer matches.
 */
#pragma once

#define FURI_HAL_OTP_USB_PID          0xF161
#define FURI_HAL_OTP_USB_PRODUCT      "FlipCTL CB Bootloader" /**< Up to 30 chars */
#define FURI_HAL_OTP_USB_VOLUME_LABEL "FlipCTL CB" /**< Up to 11 chars */
#define FURI_HAL_OTP_USB_SCSI_PRODUCT "FlipCTL CB" /**< Up to 16 chars */
#define FURI_HAL_OTP_USB_UPDATE_URL   "https://go.flipper.net/flipctl_control_board_update"
#define FURI_HAL_OTP_USB_MODEL        "FlipCTL Control Board"
