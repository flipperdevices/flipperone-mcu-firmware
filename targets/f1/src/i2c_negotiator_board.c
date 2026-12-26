#include <i2c_negotiator/i2c_negotiator_i.h>

void i2c_negotiator_board_setup(I2CNegotiator* instance) {
    i2c_negotiator_setup_touchpad(instance);
    i2c_negotiator_setup_headphones(instance);
    i2c_negotiator_setup_leds(instance);
    i2c_negotiator_setup_haptic(instance);
}
