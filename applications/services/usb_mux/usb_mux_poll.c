#include "usb_mux_poll.h"
#include <furi.h>

UsbMuxPollAction usb_mux_poll_on_tick(UsbMuxPoll* instance, bool available, bool read_ok, bool attached) {
    furi_check(instance);

    switch(instance->state) {
    case UsbMuxPollStateOff:
        if(!available) {
            return UsbMuxPollActionNone;
        }
        instance->state = UsbMuxPollStateProbe;
        return UsbMuxPollActionEnable;
    case UsbMuxPollStateProbe:
        if(!available) {
            instance->state = UsbMuxPollStateOff;
            return UsbMuxPollActionDisable;
        }
        return UsbMuxPollActionNone;
    case UsbMuxPollStateOn:
        if(!available) {
            instance->state = UsbMuxPollStateOff;
            return UsbMuxPollActionDisable;
        }
        if(read_ok && !attached) {
            instance->state = UsbMuxPollStateOff;
            return UsbMuxPollActionDisable;
        }
        return UsbMuxPollActionNone;
    default:
        furi_crash("Invalid mux poll state");
        break;
    }
    return UsbMuxPollActionNone;
}

UsbMuxPollAction usb_mux_poll_on_probe(UsbMuxPoll* instance, bool available, bool read_ok, bool attached) {
    furi_check(instance);

    if(instance->state != UsbMuxPollStateProbe) {
        return UsbMuxPollActionNone;
    }
    if(!available) {
        instance->state = UsbMuxPollStateOff;
        return UsbMuxPollActionDisable;
    }
    if(read_ok && !attached) {
        instance->state = UsbMuxPollStateOff;
        return UsbMuxPollActionDisable;
    }
    instance->state = UsbMuxPollStateOn;
    return UsbMuxPollActionNone;
}
