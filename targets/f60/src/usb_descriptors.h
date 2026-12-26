/** @file
 * What the USB descriptors and the host's vendor interface have in common.
 */
#pragma once

#include <tusb.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Interface number of the vendor interface, docs/protocols/HostUSB.md */
#define USB_ITF_HOST (2)

/** bRequest with which Windows reads the Microsoft OS 2.0 descriptors */
#define USB_VENDOR_REQUEST_MS_OS_20 (0x20)

/** Answer USB_VENDOR_REQUEST_MS_OS_20, false if it is malformed */
bool usb_descriptors_ms_os_20_request(uint8_t rhport, const tusb_control_request_t* request);

#ifdef __cplusplus
}
#endif
