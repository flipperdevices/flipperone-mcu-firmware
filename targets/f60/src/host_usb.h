/** @file
 * The host on USB: requests, the session, its frames and events, docs/protocols/HostUSB.md.
 */
#pragma once

#include <furi.h>
#include <furi_hal_resources.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * host_usb_get_session() or host_usb_get_frame() has changed.
 *
 * Runs in the USB service thread and must not block.
 */
typedef void (*HostUsbCallback)(void* context);

/** Accept sessions from now on. Call once. */
void host_usb_start(HostUsbCallback callback, void* context);

/** Number of the open session, 0 if there is none */
uint32_t host_usb_get_session(void);

/** Number of the last frame of the open session, 0 before the first one. Frames
 * have different numbers across sessions too. */
uint32_t host_usb_get_frame(void);

/** Pixels of a frame, JD9853_WIDTH * JD9853_HEIGHT of 8-bit gray. They stay until
 * the next frame of the session is reported with host_usb_frame_shown(). */
uint8_t* host_usb_get_frame_data(uint32_t frame);

/** The frame is on the display, or will not be: the program is told, and may
 * send the next one. From any thread. */
void host_usb_frame_shown(uint32_t frame);

/** Tell the program about a button, from any thread. Ignored without a session. */
void host_usb_button(InputKey key, bool pressed);

#ifdef __cplusplus
}
#endif
