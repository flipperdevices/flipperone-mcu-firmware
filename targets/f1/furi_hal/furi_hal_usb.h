/** @file
 * USB identity of the device.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** USB identity of the device: the USB-IF Vendor ID and our Product ID.
 * The device descriptor and the PD identity (Source_Capabilities_Extended,
 * later the Product VDO) describe the same product, so they read it from
 * here. The bootloader is a different device with its own PID in
 * furi_hal_otp.c. */
#define FURI_HAL_USB_VID 0x37C1
#define FURI_HAL_USB_PID 0xF101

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
