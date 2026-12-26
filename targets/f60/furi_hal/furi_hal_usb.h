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
#define FURI_HAL_USB_PID     0xF160
#define FURI_HAL_USB_PRODUCT "FlipCTL CB"

/** Make the host enumerate the device again, as after a replug. From a thread or
 * an ISR; the reconnect itself runs in the USB service thread. */
void furi_hal_usb_reconnect(void);

#ifdef __cplusplus
}
#endif
