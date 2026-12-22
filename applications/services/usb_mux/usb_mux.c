#include "usb_mux.h"
#include "usb_mux_poll.h"

#include <drivers/hd3ss3220/hd3ss3220.h>
#include <furi_hal_i2c_config.h>
#include <furi_hal_resources.h>
#include <api_lock.h>
#include <furi_bsp_expander.h>
#include <power/power.h>

#define TAG "UsbMux"

// The mux answered 61 ms after power on at the bench, the datasheet gives no time
#define USB_MUX_POWER_UP_MS    100
// Covers the power up above and the default 168 ms CC debounce before a status read
#define USB_MUX_DETECT_MS      300
#define USB_MUX_POLL_PERIOD_MS 1000

#define USB_MUX_MAX_MESSAGES (8)

struct UsbMux {
    FuriEventLoop* event_loop;
    Hd3ss3220* usb_mux_header;
    FuriMessageQueue* message_queue;
    UsbMuxDevice device;
    FuriEventLoopTimer* poll_timer;
    FuriEventLoopTimer* detect_timer;
    UsbMuxPoll poll;
};

typedef enum {
    UsbMuxMessageTypeTest = 0,
} UsbMuxMessageType;

typedef struct {
    UsbMuxMessageType type;
    FuriApiLock lock;
    bool* result;
    // union {
    //     struct {
    //         uint32_t test_value;
    //     } test;
    // } as;
} UsbMuxMessage;

static void usb_mux_message_queue_callback(FuriEventLoopObject* object, void* context) {
    furi_assert(context);
    UsbMux* instance = (UsbMux*)context;
    furi_assert(object == instance->message_queue);

    UsbMuxMessage msg;
    furi_check(furi_message_queue_get(instance->message_queue, &msg, 0) == FuriStatusOk);

    bool result = false;

    switch(msg.type) {
    default:
        furi_crash("Invalid message type");
        break;
    }

    if(msg.result) {
        *msg.result = result;
    }

    if(msg.lock) {
        api_lock_unlock(msg.lock);
    }
}

// static void usb_mux_send_message(UsbMux* instance, const UsbMuxMessage* message) {
//     furi_check(furi_message_queue_put(instance->message_queue, message, FuriWaitForever) == FuriStatusOk);

//     if(message->lock) {
//         api_lock_wait_unlock_and_free(message->lock);
//     }
// }

static bool usb_mux_switch_supported(void) {
    // The f1 main expander mask does not include nMUX_EN
    return (OutputExpMainMask & OutputExpMainNMuxEn) != 0;
}

static bool usb_mux_set_enabled(bool enabled) {
    return furi_bsp_expander_main_modify_output(OutputExpMainNMuxEn, enabled ? 0 : OutputExpMainNMuxEn);
}

static bool usb_mux_power_bank_active(UsbMux* instance) {
    furi_assert(instance);
    if(!instance->usb_mux_header || furi_bsp_expander_main_get_control_state() != FuriBspControlExpanderMainMcu) {
        return false;
    }
    Power* power = furi_record_open(RECORD_POWER);
    const bool active = power_output_is_enabled(power, PowerOutputUpPorts);
    furi_record_close(RECORD_POWER);
    return active;
}

static bool usb_mux_read_attached(UsbMux* instance, bool* attached) {
    furi_assert(instance);
    furi_assert(attached);
    Hd3ss3220Connection connection = {0};
    if(hd3ss3220_read_connection(instance->usb_mux_header, &connection) != Hd3ss3220StatusOk) {
        return false;
    }
    *attached = hd3ss3220_connection_is_attached(&connection);
    return true;
}

static void usb_mux_apply_action(UsbMux* instance, UsbMuxPollAction action) {
    furi_assert(instance);

    switch(action) {
    case UsbMuxPollActionNone:
        break;
    case UsbMuxPollActionEnable:
        if(!usb_mux_set_enabled(true)) {
            FURI_LOG_E(TAG, "Failed to switch the mux on");
            instance->poll.state = UsbMuxPollStateOff;
            break;
        }
        furi_event_loop_timer_start(instance->detect_timer, furi_ms_to_ticks(USB_MUX_DETECT_MS));
        break;
    case UsbMuxPollActionDisable:
        furi_event_loop_timer_stop(instance->detect_timer);
        if(furi_bsp_expander_main_get_control_state() == FuriBspControlExpanderMainMcu && !usb_mux_set_enabled(false)) {
            FURI_LOG_E(TAG, "Failed to switch the mux off");
        }
        break;
    default:
        furi_crash("Invalid mux poll action");
        break;
    }
}

static void usb_mux_poll_timer_callback(void* context) {
    furi_assert(context);
    UsbMux* instance = context;

    const bool available = usb_mux_power_bank_active(instance);
    bool read_ok = false;
    bool attached = false;
    if(available && instance->poll.state == UsbMuxPollStateOn) {
        // A host handover or an output write may have switched the mux off without this service seeing it
        if(!usb_mux_set_enabled(true)) {
            FURI_LOG_E(TAG, "Failed to switch the mux on");
            instance->poll.state = UsbMuxPollStateOff;
            return;
        }
        read_ok = usb_mux_read_attached(instance, &attached);
        if(!read_ok) {
            FURI_LOG_W(TAG, "Failed to read the mux status");
        }
    }

    const UsbMuxPollAction action = usb_mux_poll_on_tick(&instance->poll, available, read_ok, attached);
    usb_mux_apply_action(instance, action);
}

static void usb_mux_detect_timer_callback(void* context) {
    furi_assert(context);
    UsbMux* instance = context;

    const bool available = usb_mux_power_bank_active(instance);
    bool read_ok = false;
    bool attached = false;
    if(available) {
        if(!usb_mux_set_enabled(true)) {
            FURI_LOG_E(TAG, "Failed to switch the mux on");
            instance->poll.state = UsbMuxPollStateOff;
            return;
        }
        read_ok = usb_mux_read_attached(instance, &attached);
        if(!read_ok) {
            FURI_LOG_W(TAG, "Failed to read the mux status");
        }
    }

    const UsbMuxPollAction action = usb_mux_poll_on_probe(&instance->poll, available, read_ok, attached);
    usb_mux_apply_action(instance, action);
}

static UsbMux* usb_mux_alloc(void) {
    UsbMux* instance = (UsbMux*)malloc(sizeof(UsbMux));
    instance->event_loop = furi_event_loop_alloc();
    instance->message_queue = furi_message_queue_alloc(USB_MUX_MAX_MESSAGES, sizeof(UsbMuxMessage));
    instance->poll_timer = furi_event_loop_timer_alloc(instance->event_loop, usb_mux_poll_timer_callback, FuriEventLoopTimerTypePeriodic, instance);
    instance->detect_timer = furi_event_loop_timer_alloc(instance->event_loop, usb_mux_detect_timer_callback, FuriEventLoopTimerTypeOnce, instance);

    if(furi_bsp_expander_up_ports_power_acquire()) {
        furi_delay_ms(USB_MUX_POWER_UP_MS);
        instance->usb_mux_header = hd3ss3220_init(&furi_hal_i2c_handle_main, HD3SS3220_ADDRESS, NULL);
        furi_bsp_expander_up_ports_power_release();
    } else {
        FURI_LOG_E(TAG, "Failed to switch the up ports rail on");
    }
    if(instance->usb_mux_header) {
        instance->device |= UsbMuxDeviceHd3ss3220;
    } else {
        FURI_LOG_E(TAG, "Failed to initialize HD3SS3220");
    }

    if(instance->usb_mux_header) {
        // TODO: add interrupt support for hd3ss3220
    }

    furi_event_loop_subscribe_message_queue(instance->event_loop, instance->message_queue, FuriEventLoopEventIn, usb_mux_message_queue_callback, instance);
    furi_record_create(RECORD_USBMUX, instance);

    if(instance->usb_mux_header && usb_mux_switch_supported()) {
        furi_event_loop_timer_start(instance->poll_timer, furi_ms_to_ticks(USB_MUX_POLL_PERIOD_MS));
    }

    return instance;
}

bool usb_mux_is_device_initialized(UsbMux* instance, UsbMuxDevice* device) {
    furi_check(instance);
    bool initialized = (instance->device & UsbMuxDeviceHd3ss3220) == UsbMuxDeviceHd3ss3220;

    if(device) {
        *device = instance->device;
    }
    if(!initialized) {
        FURI_LOG_E(TAG, "UsbMux device not initialized");
    }
    return initialized;
}

int32_t usb_mux_srv(void* p) {
    UNUSED(p);

    UsbMux* instance = usb_mux_alloc();
    furi_event_loop_run(instance->event_loop);

    return 0;
}
