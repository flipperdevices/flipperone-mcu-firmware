#pragma once

// Who runs first, the OPM's command or the reset of the whole stack
// (docs/integration.md §5). Every call is made under the image lock.

#include <stdbool.h>

typedef struct {
    bool control_pending;
    bool reset_pending;
} UsbPdDoorbell;

// The OPM wrote the last byte of CONTROL.
static inline void usb_pd_doorbell_ring(UsbPdDoorbell* bell) {
    bell->control_pending = true;
}

// usb_pd_reset: a command written before it goes with it.
static inline void usb_pd_doorbell_reset(UsbPdDoorbell* bell) {
    bell->control_pending = false;
    bell->reset_pending = true;
}

// The worker is about to reset the core.
static inline void usb_pd_doorbell_reset_taken(UsbPdDoorbell* bell) {
    bell->reset_pending = false;
}

// Whether the worker runs a command now. One written after a reset the
// worker has not served yet waits for it.
static inline bool usb_pd_doorbell_take(UsbPdDoorbell* bell) {
    if(bell->reset_pending || !bell->control_pending) {
        return false;
    }
    bell->control_pending = false;
    return true;
}
