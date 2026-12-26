/** @file
 * PWM made by a PIO state machine, for a pin whose PWM channel is taken.
 */
#pragma once

#include <furi_hal_gpio.h>

typedef struct PioPwm PioPwm;

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Take a free state machine and start with a duty cycle of 0.
 *
 * @param bits The duty cycle goes from 0 to 2^bits - 1, up to 16 bits
 * @param freq_hz Up to the system clock / 2^(bits + 1)
 * @param invert The pin is low for the duty cycle and high for the rest
 */
PioPwm* pio_pwm_init(const GpioPin* gpio, size_t bits, size_t freq_hz, bool invert);
void pio_pwm_deinit(PioPwm* instance);

/** Takes effect with the next period. 0 is a constant level, the maximum is not quite. */
void pio_pwm_set_duty_cycle(PioPwm* instance, uint32_t value);

#ifdef __cplusplus
}
#endif
