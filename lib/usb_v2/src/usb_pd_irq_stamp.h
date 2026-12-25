#pragma once

// When INT_N fell with what the chip still holds (docs/integration.md §3).

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    volatile bool pending;
    volatile uint32_t at_us;
} UsbPdIrqStamp;

// From the ISR. A fall before the chip was read to the end adds to what it
// already holds: the oldest counts.
static inline __attribute__((always_inline)) void usb_pd_irq_stamp_fell(UsbPdIrqStamp* stamp, uint32_t now_us) {
    if(!stamp->pending) {
        stamp->at_us = now_us;
        stamp->pending = true;
    }
}

// The level of INT_N as the worker reads it, with the ISR held off from the
// read to the return. High: the chip holds nothing, and only this ends a stamp.
static inline void usb_pd_irq_stamp_level(UsbPdIrqStamp* stamp, bool high) {
    if(high) {
        stamp->pending = false;
    }
}

// Microseconds since the fall, 0 with none pending.
static inline uint32_t usb_pd_irq_stamp_age_us(const UsbPdIrqStamp* stamp, uint32_t now_us) {
    return stamp->pending ? now_us - stamp->at_us : 0u;
}
