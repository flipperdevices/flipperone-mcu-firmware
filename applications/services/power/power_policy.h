/** @file
 * What a power off request does while USB input power is present.
 */
#pragma once
#include <stdbool.h>

/** Who asked for the power off */
typedef enum {
    PowerOffSourceMenu, /**< The user picked Power OFF in the menu */
    PowerOffSourceAutoOff, /**< The inactivity timeout expired */
} PowerOffSource;

/** What the power service does with the request */
typedef enum {
    PowerOffActionProceed, /**< Switch the device off */
    PowerOffActionAskDisconnectUsb, /**< Keep it on and tell the user to disconnect USB */
    PowerOffActionSkip, /**< Keep it on with no countdown and no message */
} PowerOffAction;

/** USB input power keeps the device up, so no request can switch it off */
static inline PowerOffAction power_off_action(PowerOffSource source, bool usb_input_present) {
    if(!usb_input_present) {
        return PowerOffActionProceed;
    }
    return source == PowerOffSourceMenu ? PowerOffActionAskDisconnectUsb : PowerOffActionSkip;
}
