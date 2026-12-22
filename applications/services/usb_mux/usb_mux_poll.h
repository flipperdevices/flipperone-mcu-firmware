/** @file
 * Mux power polling in power bank mode.
 */
#pragma once
#include <stdbool.h>

/** Power state of the mux while the MCU controls the expander */
typedef enum {
    UsbMuxPollStateOff, /**< Off until the next poll */
    UsbMuxPollStateProbe, /**< On for the detect window, status not read yet */
    UsbMuxPollStateOn, /**< Kept on: a device is attached or the status was not read */
} UsbMuxPollState;

/** What the caller does about the mux power after a poll or probe */
typedef enum {
    UsbMuxPollActionNone,
    UsbMuxPollActionEnable,
    UsbMuxPollActionDisable,
} UsbMuxPollAction;

typedef struct {
    UsbMuxPollState state;
} UsbMuxPoll;

/** Poll tick: switch the mux on for a probe when it is available, and off when
 * it is not available or a powered mux reports no connection.
 * @param available   the MCU drives the up ports output and owns the expander
 * @param read_ok     the status read succeeded
 * @param attached    the status read reports a connection
 * @return the power action to apply */
UsbMuxPollAction usb_mux_poll_on_tick(UsbMuxPoll* instance, bool available, bool read_ok, bool attached);

/** End of the detect window: keep the mux on when a connection is reported or
 * the status read failed, otherwise switch it off.
 * @param available   the MCU drives the up ports output and owns the expander
 * @param read_ok     the status read succeeded
 * @param attached    the status read reports a connection
 * @return the power action to apply */
UsbMuxPollAction usb_mux_poll_on_probe(UsbMuxPoll* instance, bool available, bool read_ok, bool attached);
