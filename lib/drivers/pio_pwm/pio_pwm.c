#include "pio_pwm.h"

#include <furi.h>
#include <hardware/clocks.h>
#include <hardware/pio.h>

// X is the duty cycle less one, ISR the maximum less one
#define PIO_PWM_PROGRAM_LEN 7
#define PIO_PWM_OFF         UINT32_MAX // Never counted to

struct PioPwm {
    const GpioPin* gpio;
    PIO pio;
    uint sm;
    uint offset;
    uint32_t max_value;
};

PioPwm* pio_pwm_init(const GpioPin* gpio, size_t bits, size_t freq_hz, bool invert) {
    furi_check(gpio);
    furi_check(bits > 0 && bits <= 16);
    furi_check(freq_hz > 0);

    PioPwm* instance = malloc(sizeof(PioPwm));
    instance->gpio = gpio;
    instance->max_value = (1u << bits) - 1;

    const uint16_t instructions[PIO_PWM_PROGRAM_LEN] = {
        pio_encode_pull(false, false), // 0: a new duty cycle, or X again
        pio_encode_mov(pio_x, pio_osr),
        pio_encode_mov(pio_y, pio_isr),
        pio_encode_jmp_x_ne_y(5), // 3: count down
        pio_encode_set(pio_pins, !invert),
        pio_encode_jmp_y_dec(3), // 5
        pio_encode_set(pio_pins, invert),
    };
    const pio_program_t program = {.instructions = instructions, .length = PIO_PWM_PROGRAM_LEN, .origin = -1};
    furi_check(pio_claim_free_sm_and_add_program_for_gpio_range(&program, &instance->pio, &instance->sm, &instance->offset, gpio->pin, 1, true));

    // Two cycles a count, one more at the duty cycle, four around the loop
    const float period = 2.0f * instance->max_value + 5.0f;
    const float divider = (float)clock_get_hz(clk_sys) / ((float)freq_hz * period);
    furi_check(divider >= 1.0f && divider < 65536.0f);

    pio_sm_config config = pio_get_default_sm_config();
    sm_config_set_wrap(&config, instance->offset, instance->offset + PIO_PWM_PROGRAM_LEN - 1);
    sm_config_set_set_pins(&config, gpio->pin, 1);
    sm_config_set_clkdiv(&config, divider);
    pio_sm_init(instance->pio, instance->sm, instance->offset, &config);

    pio_sm_put(instance->pio, instance->sm, instance->max_value - 1);
    pio_sm_exec(instance->pio, instance->sm, pio_encode_pull(false, false));
    pio_sm_exec(instance->pio, instance->sm, pio_encode_mov(pio_isr, pio_osr));
    pio_pwm_set_duty_cycle(instance, 0);

    const uint64_t mask = 1ull << gpio->pin;
    pio_sm_set_pins_with_mask64(instance->pio, instance->sm, invert ? mask : 0, mask);
    pio_sm_set_consecutive_pindirs(instance->pio, instance->sm, gpio->pin, 1, true);
    pio_gpio_init(instance->pio, gpio->pin);
    pio_sm_set_enabled(instance->pio, instance->sm, true);
    return instance;
}

void pio_pwm_deinit(PioPwm* instance) {
    furi_check(instance);
    furi_hal_gpio_init_ex(instance->gpio, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
    pio_sm_set_enabled(instance->pio, instance->sm, false);
    // Only the length is used
    const pio_program_t program = {.length = PIO_PWM_PROGRAM_LEN, .origin = -1};
    pio_remove_program_and_unclaim_sm(&program, instance->pio, instance->sm, instance->offset);
    free(instance);
}

void pio_pwm_set_duty_cycle(PioPwm* instance, uint32_t value) {
    furi_check(instance);
    pio_sm_put_blocking(instance->pio, instance->sm, value ? MIN(value, instance->max_value) - 1 : PIO_PWM_OFF);
}
