#include <furi_hal_pwm.h>
#include <furi_hal.h>
#include <furi_hal_gpio.h>
#include <hardware/pwm.h>
#include <hardware/clocks.h>

#define TAG "FuriHalPwm"

struct FuriHalPwm {
    const GpioPin* gpio;
    uint32_t slice_num;
    uint32_t channel_num;
    uint32_t max_value;
    bool invert;
};

// Counter steps per second each slice was asked for, 0 for a slice that is not in use: what its divider is
// computed from, at init and again when clk_sys changes
static uint32_t furi_hal_pwm_slice_rate[NUM_PWM_SLICES];
// Channels in use on each slice: the two of a slice share its divider and wrap, and so its rate
static uint8_t furi_hal_pwm_slice_users[NUM_PWM_SLICES];

static uint8_t furi_hal_pwm_set_divider(uint32_t slice_num) {
    // In one piece: a clk_sys change between the reading and the writing would leave the divider of the old clock
    FURI_CRITICAL_ENTER();
    // The divider has 8 integer bits: a rate out of its reach gets the nearest it can do
    const float div = roundf((float)clock_get_hz(clk_sys) / (float)furi_hal_pwm_slice_rate[slice_num]);
    const uint8_t div_value = (uint8_t)MIN(MAX(div, 1.0f), 255.0f);
    pwm_set_clkdiv_int_frac4(slice_num, div_value, 0);
    FURI_CRITICAL_EXIT();
    return div_value;
}

FuriHalPwm* furi_hal_pwm_init(const GpioPin* gpio, size_t bits, size_t freq_hz, bool invert) {
    furi_check(gpio->pin <= NUM_BANK0_GPIOS);
    furi_check(bits > 0 && bits <= 16);

    FuriHalPwm* instance = malloc(sizeof(FuriHalPwm));
    furi_hal_gpio_init_ex(gpio, GpioModeOutputPushPull, GpioPullNo, GpioSpeedLow, GpioAltFn4Pwm);
    furi_hal_gpio_set_drive_strength(gpio, GpioDriveStrengthMedium);

    instance->gpio = gpio;
    instance->slice_num = pwm_gpio_to_slice_num(gpio->pin);
    instance->channel_num = pwm_gpio_to_channel(gpio->pin);
    instance->max_value = (1 << bits);
    instance->invert = invert;

    furi_check(freq_hz <= UINT32_MAX / instance->max_value);
    furi_hal_pwm_slice_users[instance->slice_num]++;
    furi_hal_pwm_slice_rate[instance->slice_num] = freq_hz * instance->max_value;
    uint8_t div_value = furi_hal_pwm_set_divider(instance->slice_num);
    float freq_temp = (float)clock_get_hz(clk_sys) / (float)(div_value) / instance->max_value;
    FURI_LOG_D(
        TAG,
        "PWM %d: slice_num: %ld, channel_num: %ld, frequency: %.2f kHz, div: %u",
        gpio->pin,
        instance->slice_num,
        instance->channel_num,
        freq_temp / 1000.0f,
        div_value);

    // Set the PWM wrap value
    pwm_set_wrap(instance->slice_num, instance->max_value);

    // Apply polarity inversion in hardware (CSR A_INV/B_INV) instead of
    // inverting the level in software. Preserve the other channel's polarity
    // bit in case the slice is shared with another PWM instance.
    const uint32_t csr = pwm_hw->slice[instance->slice_num].csr;
    pwm_set_output_polarity(
        instance->slice_num,
        instance->channel_num == 0 ? invert : (bool)(csr & PWM_CH0_CSR_A_INV_BITS),
        instance->channel_num == 1 ? invert : (bool)(csr & PWM_CH0_CSR_B_INV_BITS));

    pwm_set_enabled(instance->slice_num, true);
    return instance;
}

void furi_hal_pwm_deinit(FuriHalPwm* instance) {
    furi_check(instance);

    furi_check(furi_hal_pwm_slice_users[instance->slice_num] > 0);
    if(--furi_hal_pwm_slice_users[instance->slice_num] == 0) {
        pwm_set_enabled(instance->slice_num, false);
        furi_hal_pwm_slice_rate[instance->slice_num] = 0;
    }
    // Clear this channel's inversion bit, preserving the other channel's.
    const uint32_t csr = pwm_hw->slice[instance->slice_num].csr;
    pwm_set_output_polarity(
        instance->slice_num,
        instance->channel_num == 0 ? false : (bool)(csr & PWM_CH0_CSR_A_INV_BITS),
        instance->channel_num == 1 ? false : (bool)(csr & PWM_CH0_CSR_B_INV_BITS));
    furi_hal_gpio_init_ex(instance->gpio, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);

    free(instance);
}

void furi_hal_pwm_clock_update(void) {
    for(uint32_t slice_num = 0; slice_num < NUM_PWM_SLICES; slice_num++) {
        if(furi_hal_pwm_slice_rate[slice_num]) {
            furi_hal_pwm_set_divider(slice_num);
        }
    }
}

void furi_hal_pwm_set_duty_cycle(FuriHalPwm* instance, uint32_t value) {
    furi_check(instance);

    if(value > instance->max_value) {
        value = instance->max_value;
    }

    // Polarity is handled by the slice's A_INV/B_INV hardware bit set at
    // init, so the level is written as-is.
    pwm_set_chan_level(instance->slice_num, instance->channel_num, value);
}
