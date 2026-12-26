#include <input_touch/input_touch.h>
#include <furi.h>

// No touchpad: only the events of a remote control come here (rpc_input_handler.c)
int32_t input_touch_on_system_start(void* p) {
    UNUSED(p);
    furi_record_create(RECORD_INPUT_TOUCH_EVENTS, furi_pubsub_alloc());
    return 0;
}

const char* input_touch_get_type_name(InputTouchType type) {
    switch(type) {
    case InputTouchTypeMove:
        return "Move";
    case InputTouchTypeStart:
        return "Start";
    case InputTouchTypeEnd:
        return "End";
    default:
        return "Unknown";
    }
}
