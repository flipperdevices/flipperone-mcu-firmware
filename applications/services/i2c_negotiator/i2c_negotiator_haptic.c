#include "i2c_negotiator_i.h"
#include <i2c_intercom/i2c_registers.h>
#include <i2c_intercom/i2c_registers_map.h>
#include <haptic/haptic.h>
#include <drivers/drv2605l/drv2605l.h>

#define TAG "I2CNegotiator"

void i2c_negotiator_haptic_play_effect(I2CNegotiator* instance, uint16_t value) {
    Drv2605lEffect effect_id = (Drv2605lEffect)((value & I2C_HAPTIC_NUM_EFFECT_MASK) >> I2C_HAPTIC_NUM_EFFECT_SHIFT);

    if(effect_id >= Drv2605lEffectCountMax) {
        FURI_LOG_E(TAG, "Invalid haptic effect ID: %d", effect_id);
        return;
    }

    if(value & (1 << I2C_HAPTIC_PLAY_EFFECT_BIT)) {
        uint32_t time_ms = (value & I2C_HAPTIC_DURATION_MASK) >> I2C_HAPTIC_DURATION_SHIFT;
        haptic_play_effect(instance->haptic, effect_id, time_ms <= 1 ? 0 : time_ms);
    } else {
        haptic_stop(instance->haptic);
    }
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_haptic_play_effect);

void i2c_negotiator_setup_haptic(I2CNegotiator* instance) {
    instance->haptic = furi_record_open(RECORD_HAPTIC);
    i2c_register_add_writable(I2C_HAPTIC_PLAY_EFFECT_REG_ADDRESS, 0, i2c_negotiator_haptic_play_effect_message, instance->negotiator_queue);
}
