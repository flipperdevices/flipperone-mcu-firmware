#include "i2c_negotiator_i.h"
#include <i2c_intercom/i2c_registers.h>
#include <i2c_intercom/i2c_registers_map.h>
#include <headphones/headphones.h>

static void i2c_negotiator_headphones_event_glue(const void* value, void* ctx) {
    UNUSED(ctx);
    furi_check(value);
    HeadphonesEvent* event = (HeadphonesEvent*)value;
    with_i2c_register({
        i2c_register_update(I2C_HEADPHONES_STATE_REG_ADDRESS, event->hp_status, 0xFFFF);
        i2c_register_set_interrupt(I2C_INPUT_INTERRUPT_REG_ADDRESS, 1 << I2C_INPUT_INTERRUPT_REG_BIT_HEADPHONES);
    });
}

void i2c_negotiator_setup_headphones(I2CNegotiator* instance) {
    UNUSED(instance);
    i2c_register_add_readable(I2C_HEADPHONES_STATE_REG_ADDRESS, 0);
    furi_pubsub_subscribe(furi_record_open(RECORD_HEADPHONES), i2c_negotiator_headphones_event_glue, NULL);
}
