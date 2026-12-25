/**
 * @file absent_services.c
 * Services for hardware this board does not have: no haptic, touchpad or headphone jack.
 * Each creates the records the rest of the firmware opens, with the types the real
 * service gives them, and reports its device as absent. The real services would drive
 * pins that are wired to other things here (the haptic enable is the display TE).
 */

#include <furi.h>
#include <haptic/haptic.h>
#include <headphones/headphones.h>
#include <input_touch/input_touch.h>

static void absent_service_park(void) {
    while(true) {
        furi_thread_flags_wait(0x1, FuriFlagWaitAny, FuriWaitForever);
    }
}

// Haptic

struct Haptic {
    bool enabled;
};

bool haptic_is_device_initialized(Haptic* instance, HapticDevice* device) {
    furi_check(instance);
    if(device) {
        *device = 0;
    }
    return false;
}

bool haptic_play_effect(Haptic* instance, Drv2605lEffect effect_index, uint32_t time_ms) {
    furi_check(instance);
    UNUSED(effect_index);
    UNUSED(time_ms);
    return false;
}

void haptic_set_enabled(Haptic* instance, bool enabled) {
    furi_check(instance);
    instance->enabled = enabled;
}

bool haptic_is_enabled(Haptic* instance) {
    furi_check(instance);
    return instance->enabled;
}

bool haptic_start(Haptic* instance) {
    furi_check(instance);
    return false;
}

bool haptic_stop(Haptic* instance) {
    furi_check(instance);
    return false;
}

bool haptic_force_auto_calibrate(Haptic* instance) {
    furi_check(instance);
    return false;
}

int32_t haptic_srv(void* p) {
    UNUSED(p);
    Haptic* instance = malloc(sizeof(Haptic));
    instance->enabled = false;
    furi_record_create(RECORD_HAPTIC, instance);
    absent_service_park();
    return 0;
}

// Headphones: nothing is ever published

int32_t headphones_srv(void* p) {
    UNUSED(p);
    furi_record_create(RECORD_HEADPHONES, furi_pubsub_alloc());
    absent_service_park();
    return 0;
}

// Touchpad: nothing is ever published

struct InputTouch {
    FuriPubSub* event_pubsub;
};

bool input_touch_is_device_initialized(InputTouch* instance, InputTouchDevice* device) {
    furi_check(instance);
    if(device) {
        *device = 0;
    }
    return false;
}

const char* input_touch_get_type_name(InputTouchType type) {
    switch(type) {
    case InputTouchTypeStart:
        return "Start";
    case InputTouchTypeMove:
        return "Move";
    case InputTouchTypeEnd:
        return "End";
    default:
        return "Unknown";
    }
}

int32_t input_touch_srv(void* p) {
    UNUSED(p);
    InputTouch* instance = malloc(sizeof(InputTouch));
    instance->event_pubsub = furi_pubsub_alloc();
    furi_record_create(RECORD_INPUT_TOUCH_EVENTS, instance->event_pubsub);
    furi_record_create(RECORD_INPUT_TOUCH, instance);
    absent_service_park();
    return 0;
}
