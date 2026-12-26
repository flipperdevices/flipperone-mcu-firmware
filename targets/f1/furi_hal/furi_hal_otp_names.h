/** @file
 * What the bootrom calls the board over USB in BOOTSEL mode. Burned into OTP with
 * block 1 for good: a change here does not reach the boards already made, and
 * their white label no longer matches.
 */
#pragma once

#define FURI_HAL_OTP_USB_PID          0xF102
#define FURI_HAL_OTP_USB_PRODUCT      "Flipper One MCU Bootloader" /**< Up to 30 chars */
#define FURI_HAL_OTP_USB_VOLUME_LABEL "FlipOneMCU" /**< Up to 11 chars */
#define FURI_HAL_OTP_USB_SCSI_PRODUCT "One" /**< Up to 16 chars */
#define FURI_HAL_OTP_USB_UPDATE_URL   "https://go.flipper.net/flipper_one_mcu_update"
#define FURI_HAL_OTP_USB_MODEL        "Flipper One"
