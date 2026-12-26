#include <furi_bsp_led.h>

#include <furi.h>
#include <furi_hal_pwm.h>
#include <furi_hal_resources.h>
#include <hardware/clocks.h>
#include <hardware/pio.h>

#define LED_PWM_RESOLUTION 8
#define LED_PWM_FREQ_HZ    10000
#define LED_LEVEL_MAX      255

// Green is on the PWM channel of the backlight (GPIO 13 and 29: slice 6, B), so a
// PIO state machine makes its PWM. X is the level less one, ISR the period.
#define LED_PIO_PROGRAM_LEN 7
#define LED_PIO_CYCLES      (2 * LED_LEVEL_MAX + 5) // Of one period
#define LED_PIO_LEVEL_OFF   UINT32_MAX // Never counted to

typedef struct {
    PIO pio;
    uint sm;
    uint offset;
} LedPio;

struct FuriBspLed {
    FuriHalPwm* red_pwm;
    FuriHalPwm* blue_pwm;
    LedPio green_pio;
    uint8_t red;
    uint8_t green;
    uint8_t blue;
};

static void led_pio_init(LedPio* led, const GpioPin* gpio) {
    // The pin sinks the LED's current: 0 is on
    const uint16_t instructions[LED_PIO_PROGRAM_LEN] = {
        pio_encode_pull(false, false), // 0: a new level, or X again
        pio_encode_mov(pio_x, pio_osr),
        pio_encode_mov(pio_y, pio_isr),
        pio_encode_jmp_x_ne_y(5), // 3: count down
        pio_encode_set(pio_pins, 0),
        pio_encode_jmp_y_dec(3), // 5
        pio_encode_set(pio_pins, 1),
    };
    const pio_program_t program = {.instructions = instructions, .length = LED_PIO_PROGRAM_LEN, .origin = -1};
    furi_check(pio_claim_free_sm_and_add_program_for_gpio_range(&program, &led->pio, &led->sm, &led->offset, gpio->pin, 1, true));

    pio_sm_config config = pio_get_default_sm_config();
    sm_config_set_wrap(&config, led->offset, led->offset + LED_PIO_PROGRAM_LEN - 1);
    sm_config_set_set_pins(&config, gpio->pin, 1);
    sm_config_set_clkdiv(&config, (float)clock_get_hz(clk_sys) / (LED_PWM_FREQ_HZ * LED_PIO_CYCLES));
    pio_sm_init(led->pio, led->sm, led->offset, &config);

    pio_sm_put(led->pio, led->sm, LED_LEVEL_MAX - 1);
    pio_sm_exec(led->pio, led->sm, pio_encode_pull(false, false));
    pio_sm_exec(led->pio, led->sm, pio_encode_mov(pio_isr, pio_osr));
    pio_sm_put(led->pio, led->sm, LED_PIO_LEVEL_OFF);

    pio_sm_set_pins_with_mask64(led->pio, led->sm, 1ull << gpio->pin, 1ull << gpio->pin);
    pio_sm_set_consecutive_pindirs(led->pio, led->sm, gpio->pin, 1, true);
    pio_gpio_init(led->pio, gpio->pin);
    pio_sm_set_enabled(led->pio, led->sm, true);
}

static void led_pio_deinit(LedPio* led, const GpioPin* gpio) {
    furi_hal_gpio_init_ex(gpio, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
    pio_sm_set_enabled(led->pio, led->sm, false);
    // Only the length is used
    const pio_program_t program = {.length = LED_PIO_PROGRAM_LEN, .origin = -1};
    pio_remove_program_and_unclaim_sm(&program, led->pio, led->sm, led->offset);
}

static void led_pio_set(LedPio* led, uint8_t level) {
    pio_sm_put_blocking(led->pio, led->sm, level ? level - 1u : LED_PIO_LEVEL_OFF);
}

FuriBspLed* furi_bsp_led_alloc(void) {
    FuriBspLed* instance = malloc(sizeof(FuriBspLed));
    // Red goes through a transistor, the others sink the LED's current
    instance->red_pwm = furi_hal_pwm_init(&gpio_power_led_red, LED_PWM_RESOLUTION, LED_PWM_FREQ_HZ, false);
    instance->blue_pwm = furi_hal_pwm_init(&gpio_power_led_blue_dfu, LED_PWM_RESOLUTION, LED_PWM_FREQ_HZ, true);
    led_pio_init(&instance->green_pio, &gpio_power_led_green);
    furi_bsp_led_update(instance);
    return instance;
}

void furi_bsp_led_free(FuriBspLed* instance) {
    furi_check(instance);
    furi_hal_pwm_deinit(instance->red_pwm);
    furi_hal_pwm_deinit(instance->blue_pwm);
    led_pio_deinit(&instance->green_pio, &gpio_power_led_green);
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
    led_pio_set(&instance->green_pio, instance->green);
    furi_hal_pwm_set_duty_cycle(instance->blue_pwm, instance->blue);
}
