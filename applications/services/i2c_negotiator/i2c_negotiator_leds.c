#include "i2c_negotiator_i.h"
#include <i2c_intercom/i2c_registers.h>
#include <i2c_intercom/i2c_registers_map.h>

void i2c_negotiator_link_led_brightness_set(I2CNegotiator* instance, uint16_t value) {
    led_set_brightness(instance->led, LedGroupLink, value & 0xFF);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_link_led_brightness_set);

void i2c_negotiator_power_led_brightness_set(I2CNegotiator* instance, uint16_t value) {
    led_set_brightness(instance->led, LedGroupPower, value & 0xFF);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_power_led_brightness_set);

void i2c_negotiator_wattmeter_led_brightness_set(I2CNegotiator* instance, uint16_t value) {
    led_set_brightness(instance->led, LedGroupWattmeter, value & 0xFF);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_wattmeter_led_brightness_set);

void i2c_negotiator_led_link1(I2CNegotiator* instance, uint16_t value) {
    LedColor color = LED_COLOR_RGB565(value);
    led_set_color_single(instance->led, FuriBspLedTypeNet, color);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_led_link1);

void i2c_negotiator_led_link2(I2CNegotiator* instance, uint16_t value) {
    LedColor color = LED_COLOR_RGB565(value);
    led_set_color_single(instance->led, FuriBspLedTypeWiFi, color);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_led_link2);

void i2c_negotiator_led_link3(I2CNegotiator* instance, uint16_t value) {
    LedColor color = LED_COLOR_RGB565(value);
    led_set_color_single(instance->led, FuriBspLedTypeEth2, color);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_led_link3);

void i2c_negotiator_led_link4(I2CNegotiator* instance, uint16_t value) {
    LedColor color = LED_COLOR_RGB565(value);
    led_set_color_single(instance->led, FuriBspLedTypeEth1, color);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_led_link4);

void i2c_negotiator_led_link1_pattern(I2CNegotiator* instance, uint16_t value) {
    led_set_pattern(instance->led, FuriBspLedTypeNet, (LedPattern)value);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_led_link1_pattern);

void i2c_negotiator_led_link2_pattern(I2CNegotiator* instance, uint16_t value) {
    led_set_pattern(instance->led, FuriBspLedTypeWiFi, (LedPattern)value);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_led_link2_pattern);

void i2c_negotiator_led_link3_pattern(I2CNegotiator* instance, uint16_t value) {
    led_set_pattern(instance->led, FuriBspLedTypeEth2, (LedPattern)value);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_led_link3_pattern);

void i2c_negotiator_led_link4_pattern(I2CNegotiator* instance, uint16_t value) {
    led_set_pattern(instance->led, FuriBspLedTypeEth1, (LedPattern)value);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_led_link4_pattern);

static void i2c_negotiator_link_led_brightness_callback(const void* item, void* context) {
    UNUSED(context);
    uint8_t* brightness = (uint8_t*)item;
    with_i2c_register({ i2c_register_update(I2C_LED_BRIGHTNESS_LINK_REG_ADDRESS, *brightness, 0xFF); });
}

static void i2c_negotiator_power_led_brightness_callback(const void* item, void* context) {
    UNUSED(context);
    uint8_t* brightness = (uint8_t*)item;
    with_i2c_register({ i2c_register_update(I2C_LED_BRIGHTNESS_POWER_REG_ADDRESS, *brightness, 0xFF); });
}

static void i2c_negotiator_wattmeter_led_brightness_callback(const void* item, void* context) {
    UNUSED(context);
    uint8_t* brightness = (uint8_t*)item;
    with_i2c_register({ i2c_register_update(I2C_LED_BRIGHTNESS_WATTMETER_REG_ADDRESS, *brightness, 0xFF); });
}

void i2c_negotiator_setup_leds(I2CNegotiator* instance) {
    i2c_register_add_writable(I2C_LED_LINK1_COLOR_REG_ADDRESS, 0, i2c_negotiator_led_link1_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_LED_LINK2_COLOR_REG_ADDRESS, 0, i2c_negotiator_led_link2_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_LED_LINK3_COLOR_REG_ADDRESS, 0, i2c_negotiator_led_link3_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_LED_LINK4_COLOR_REG_ADDRESS, 0, i2c_negotiator_led_link4_message, instance->negotiator_queue);

    i2c_register_add_writable(I2C_LED_LINK1_PATTERN_REG_ADDRESS, LedPatternStaticColor, i2c_negotiator_led_link1_pattern_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_LED_LINK2_PATTERN_REG_ADDRESS, LedPatternStaticColor, i2c_negotiator_led_link2_pattern_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_LED_LINK3_PATTERN_REG_ADDRESS, LedPatternStaticColor, i2c_negotiator_led_link3_pattern_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_LED_LINK4_PATTERN_REG_ADDRESS, LedPatternStaticColor, i2c_negotiator_led_link4_pattern_message, instance->negotiator_queue);

    i2c_register_add_writable(I2C_LED_BRIGHTNESS_LINK_REG_ADDRESS, 0, i2c_negotiator_link_led_brightness_set_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_LED_BRIGHTNESS_POWER_REG_ADDRESS, 0, i2c_negotiator_power_led_brightness_set_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_LED_BRIGHTNESS_WATTMETER_REG_ADDRESS, 0, i2c_negotiator_wattmeter_led_brightness_set_message, instance->negotiator_queue);

    furi_state_subscribe(led_get_brightness_state(instance->led, LedGroupLink), i2c_negotiator_link_led_brightness_callback, NULL);
    furi_state_subscribe(led_get_brightness_state(instance->led, LedGroupPower), i2c_negotiator_power_led_brightness_callback, NULL);
    furi_state_subscribe(led_get_brightness_state(instance->led, LedGroupWattmeter), i2c_negotiator_wattmeter_led_brightness_callback, NULL);
}
