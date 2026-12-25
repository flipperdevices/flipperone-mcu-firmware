/**
 * @file furi_usb_config.h
 * The board's USB device identity and interfaces. A board with its own PID shadows this file.
 */
#pragma once

#define USB_VID          0x37C1
#define USB_PID          0xF101
#define USB_PRODUCT_NAME "Flipper One MCU Debug"

/* CDC ports: the console only */
#define USB_CDC_COUNT      1
#define USB_CDC_EP_BUFSIZE 64
#define USB_CDC_RX_BUFSIZE 64
