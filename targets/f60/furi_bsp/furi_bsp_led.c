#include <furi_bsp_led.h>

#include <furi.h>
#include <furi_hal_resources.h>

struct FuriBspLed {
    bool red;
    bool green;
    bool blue;
};

static void led_init_pin(const GpioPin* pin, bool off_level) {
    furi_hal_gpio_write(pin, off_level);
    furi_hal_gpio_init_simple(pin, GpioModeOutputPushPull);
    furi_hal_gpio_write(pin, off_level);
}

FuriBspLed* furi_bsp_led_alloc(void) {
    FuriBspLed* instance = malloc(sizeof(FuriBspLed));
    led_init_pin(&gpio_power_led_red, false);
    led_init_pin(&gpio_power_led_green, true);
    led_init_pin(&gpio_power_led_blue_dfu, true);
    return instance;
}

void furi_bsp_led_free(FuriBspLed* instance) {
    furi_check(instance);
    furi_bsp_led_all_off(instance);
    furi_bsp_led_update(instance);
    free(instance);
}

void furi_bsp_led_set(FuriBspLed* instance, FuriBspLedType type, uint8_t r, uint8_t g, uint8_t b) {
    furi_check(instance);
    if(type != FuriBspLedTypePower) {
        return;
    }
    instance->red = r != 0;
    instance->green = g != 0;
    instance->blue = b != 0;
}

uint8_t furi_bsp_led_get_physical_index(FuriBspLedType type) {
    furi_check(type < LED_TOTAL_LEDS_COUNT);
    return (uint8_t)type;
}

uint8_t furi_bsp_led_get_leds_count(FuriBspLedType type) {
    UNUSED(type);
    return 1;
}

void furi_bsp_led_all_off(FuriBspLed* instance) {
    furi_check(instance);
    instance->red = false;
    instance->green = false;
    instance->blue = false;
}

void furi_bsp_led_update(FuriBspLed* instance) {
    furi_check(instance);
    // Red goes through a transistor, the others sink the LED's current
    furi_hal_gpio_write(&gpio_power_led_red, instance->red);
    furi_hal_gpio_write(&gpio_power_led_green, !instance->green);
    furi_hal_gpio_write(&gpio_power_led_blue_dfu, !instance->blue);
}
