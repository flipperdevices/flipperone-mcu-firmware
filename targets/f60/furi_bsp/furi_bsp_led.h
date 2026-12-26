/** @file
 * The board's one RGB LED, FuriBspLedTypePower. The other types are accepted and
 * light nothing.
 */
#pragma once

#include <furi_bsp_led_type.h>
#include <stdint.h>

typedef struct FuriBspLed FuriBspLed;

#define LED_TOTAL_LEDS_COUNT (FuriBspLedTypeBatteryOutline2 + 1U)

#ifdef __cplusplus
extern "C" {
#endif

FuriBspLed* furi_bsp_led_alloc(void);
void furi_bsp_led_free(FuriBspLed* instance);

/** A color is on or off: green shares its PWM output with the backlight */
void furi_bsp_led_set(FuriBspLed* instance, FuriBspLedType type, uint8_t r, uint8_t g, uint8_t b);

/** The type's place in an array of LED_TOTAL_LEDS_COUNT */
uint8_t furi_bsp_led_get_physical_index(FuriBspLedType type);
uint8_t furi_bsp_led_get_leds_count(FuriBspLedType type);
void furi_bsp_led_all_off(FuriBspLed* instance);
void furi_bsp_led_update(FuriBspLed* instance);

#ifdef __cplusplus
}
#endif
