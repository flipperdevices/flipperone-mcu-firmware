#include "i2c_negotiator_i.h"
#include <i2c_intercom/i2c_registers.h>
#include <i2c_intercom/i2c_registers_map.h>

static bool i2c_negotiator_input_touch_event_glue(InputTouchEvent* event, void* context) {
    UNUSED(context);
    furi_check(event);
    if(event->type == InputTouchTypeStart || event->type == InputTouchTypeMove || event->type == InputTouchTypeEnd) {
        with_i2c_register({
            bool interrupt = false;

            if(event->type == InputTouchTypeStart || event->type == InputTouchTypeMove) {
                if(i2c_register_update(I2C_TOUCHPAD_X_REG_ADDRESS, event->x, 0xFFFF)) {
                    interrupt = true;
                }

                if(i2c_register_update(I2C_TOUCHPAD_Y_REG_ADDRESS, event->y, 0xFFFF)) {
                    interrupt = true;
                }
            }

            if(i2c_register_update(I2C_TOUCHPAD_PRESS_REG_ADDRESS, event->pressure, 0xFFFF)) {
                interrupt = true;
            }

            if(interrupt) {
                i2c_register_set_interrupt(I2C_INPUT_INTERRUPT_REG_ADDRESS, 1 << I2C_INPUT_INTERRUPT_REG_BIT_TOUCHPAD);
            }
        });
    }

    // we dont consume the event in any case
    return false;
}

void i2c_negotiator_setup_touchpad(I2CNegotiator* instance) {
    i2c_register_add_readable(I2C_TOUCHPAD_X_REG_ADDRESS, 0);
    i2c_register_add_readable(I2C_TOUCHPAD_Y_REG_ADDRESS, 0);
    i2c_register_add_readable(I2C_TOUCHPAD_PRESS_REG_ADDRESS, 0);

    gui_add_unhandled_touch_input_callback(instance->gui, i2c_negotiator_input_touch_event_glue, instance);
}
