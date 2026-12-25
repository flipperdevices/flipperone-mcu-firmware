/**
 * @file furi_usb_config.h
 * Flipper One Control's USB device identity and interfaces.
 */
#pragma once

#define USB_VID          0x37C1
#define USB_PID          0xF160
#define USB_PRODUCT_NAME "Flipper One Control"

/* CDC ports: 0 the console, 1 the display link (frames in, keys out) */
#define USB_CDC_COUNT        2
#define USB_DISPLAY_CDC_ITF  1
/* Both ports get these. Each OUT transfer takes up to USB_CDC_EP_BUFSIZE bytes (16 packets)
 * per wakeup of the USB thread, and the FIFO keeps a few transfers in flight */
#define USB_CDC_EP_BUFSIZE   1024
#define USB_CDC_RX_BUFSIZE   4096
