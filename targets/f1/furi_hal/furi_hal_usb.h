/** @file
 * USB identity of the device.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** VID and PID of the USB device descriptor. The bootloader has its own PID in
 * furi_hal_otp_names.h. */
#define FURI_HAL_USB_VID     0x37C1
#define FURI_HAL_USB_PID     0xF101
#define FURI_HAL_USB_PRODUCT "Flipper One MCU Debug"

/** Force the host to enumerate the USB device again
 *
 * Drops the D+ pull-up for a moment and brings it back, which the host sees
 * as an unplug and replug. Safe to call from a thread or an ISR, the
 * reconnect itself runs in the USB service thread.
 */
void furi_hal_usb_reconnect(void);

#ifdef __cplusplus
}
#endif
