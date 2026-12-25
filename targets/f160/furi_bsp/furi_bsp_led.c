#include "furi_bsp_led.h"

#include <furi.h>
#include <furi_hal_resources.h>
#include <furi_hal_pwm.h>

#define TAG "FuriBspLed"

// Only the power LED exists on this board: an RGB LED on three PWM pins. The status
// LED types keep the f2 indexing so the LED service and its registers work unchanged;
// setting them changes nothing.

#define LED_BATTERY_OUTLINE_LEDS_COUNT (2U)

#define LED_POWER_PWM_RESOLUTION 8 // 8-bit PWM for power led
#define LED_POWER_PWM_FREQ_HZ    2000 // 2kHz PWM for power led

struct FuriBspLed {
    FuriHalPwm* pwm_power_r;
    FuriHalPwm* pwm_power_g;
    FuriHalPwm* pwm_power_b;
};

static uint8_t led_type_to_physical_index(FuriBspLedType type) {
    switch(type) {
    case FuriBspLedTypeBatteryOutline1:
        return (uint8_t)FuriBspLedTypeBatteryOutline;
    case FuriBspLedTypeBatteryOutline2:
        return (uint8_t)((uint8_t)FuriBspLedTypeBatteryOutline + 1U);
    default:
        break;
    }

    if(type > FuriBspLedTypeBatteryOutline) {
        return (uint8_t)(type + 1);
    }
    return (uint8_t)type;
}

static bool led_type_is_addressable(FuriBspLedType type) {
    return type <= FuriBspLedTypeBatteryCenter || type == FuriBspLedTypeBatteryOutline1 ||
           type == FuriBspLedTypeBatteryOutline2;
}

uint8_t furi_bsp_led_get_physical_index(FuriBspLedType type) {
    furi_check(led_type_is_addressable(type));
    return led_type_to_physical_index(type);
}

uint8_t furi_bsp_led_get_leds_count(FuriBspLedType type) {
    return (type == FuriBspLedTypeBatteryOutline) ? LED_BATTERY_OUTLINE_LEDS_COUNT : 1U;
}

void furi_bsp_led_set(FuriBspLed* instance, FuriBspLedType type, uint8_t r, uint8_t g, uint8_t b) {
    furi_assert(instance);
    furi_check(led_type_is_addressable(type));

    if(type == FuriBspLedTypePower) {
        furi_hal_pwm_set_duty_cycle(instance->pwm_power_r, r);
        furi_hal_pwm_set_duty_cycle(instance->pwm_power_g, g);
        furi_hal_pwm_set_duty_cycle(instance->pwm_power_b, b);
    }
}

void furi_bsp_led_all_off(FuriBspLed* instance) {
    furi_assert(instance);
    furi_hal_pwm_set_duty_cycle(instance->pwm_power_r, 0);
    furi_hal_pwm_set_duty_cycle(instance->pwm_power_g, 0);
    furi_hal_pwm_set_duty_cycle(instance->pwm_power_b, 0);
}

void furi_bsp_led_update(FuriBspLed* instance) {
    furi_assert(instance);
}

FuriBspLed* furi_bsp_led_alloc(void) {
    FuriBspLed* instance = (FuriBspLed*)malloc(sizeof(FuriBspLed));

    // Red drives a MOSFET gate (active high); green and blue sink the common-anode LED
    instance->pwm_power_r = furi_hal_pwm_init(&gpio_power_led_red, LED_POWER_PWM_RESOLUTION, LED_POWER_PWM_FREQ_HZ, false);
    instance->pwm_power_g = furi_hal_pwm_init(&gpio_power_led_green, LED_POWER_PWM_RESOLUTION, LED_POWER_PWM_FREQ_HZ, true);
    instance->pwm_power_b = furi_hal_pwm_init(&gpio_power_led_blue_dfu, LED_POWER_PWM_RESOLUTION, LED_POWER_PWM_FREQ_HZ, true);
    furi_bsp_led_all_off(instance);

    return instance;
}

void furi_bsp_led_free(FuriBspLed* instance) {
    furi_check(instance);

    furi_hal_pwm_deinit(instance->pwm_power_r);
    furi_hal_pwm_deinit(instance->pwm_power_g);
    furi_hal_pwm_deinit(instance->pwm_power_b);

    free(instance);
}
