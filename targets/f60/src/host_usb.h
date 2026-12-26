/** @file
 * The host on USB: requests, the session and its events, docs/protocols/HostUSB.md.
 */
#pragma once

#include <furi.h>
#include <furi_hal_resources.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * A session opened or closed: host_usb_get_session() has changed.
 *
 * Runs in the USB service thread and must not block.
 */
typedef void (*HostUsbSessionCallback)(void* context);

/** Accept sessions from now on. Call once. */
void host_usb_start(HostUsbSessionCallback callback, void* context);

/** Number of the open session, 0 if there is none */
uint32_t host_usb_get_session(void);

/** Tell the program about a button, from any thread. Ignored without a session. */
void host_usb_button(InputKey key, bool pressed);

#ifdef __cplusplus
}
#endif
