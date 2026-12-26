#include <furi_bsp_led.h>

#include <drivers/pio_pwm/pio_pwm.h>
#include <furi.h>
#include <furi_hal_pwm.h>
#include <furi_hal_resources.h>

#define LED_PWM_RESOLUTION 8
#define LED_PWM_FREQ_HZ    10000

struct FuriBspLed {
    FuriHalPwm* red_pwm;
    PioPwm* green_pwm; // GPIO 29: its PWM channel, slice 6 B, is the backlight's
    FuriHalPwm* blue_pwm;
    uint8_t red;
    uint8_t green;
    uint8_t blue;
};

FuriBspLed* furi_bsp_led_alloc(void) {
    FuriBspLed* instance = malloc(sizeof(FuriBspLed));
    // Red goes through a transistor, the others sink the LED's current
    instance->red_pwm = furi_hal_pwm_init(&gpio_power_led_red, LED_PWM_RESOLUTION, LED_PWM_FREQ_HZ, false);
    instance->blue_pwm = furi_hal_pwm_init(&gpio_power_led_blue_dfu, LED_PWM_RESOLUTION, LED_PWM_FREQ_HZ, true);
    instance->green_pwm = pio_pwm_init(&gpio_power_led_green, LED_PWM_RESOLUTION, LED_PWM_FREQ_HZ, true);
    furi_bsp_led_all_off(instance);
    furi_bsp_led_update(instance);
    return instance;
}

void furi_bsp_led_free(FuriBspLed* instance) {
    furi_check(instance);
    furi_hal_pwm_deinit(instance->red_pwm);
    furi_hal_pwm_deinit(instance->blue_pwm);
    pio_pwm_deinit(instance->green_pwm);
    free(instance);
}

void furi_bsp_led_set(FuriBspLed* instance, FuriBspLedType type, uint8_t r, uint8_t g, uint8_t b) {
    furi_check(instance);
    if(type != FuriBspLedTypePower) {
        return;
    }
    instance->red = r;
    instance->green = g;
    instance->blue = b;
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
    instance->red = 0;
    instance->green = 0;
    instance->blue = 0;
}

void furi_bsp_led_update(FuriBspLed* instance) {
    furi_check(instance);
    furi_hal_pwm_set_duty_cycle(instance->red_pwm, instance->red);
    pio_pwm_set_duty_cycle(instance->green_pwm, instance->green);
    furi_hal_pwm_set_duty_cycle(instance->blue_pwm, instance->blue);
}
