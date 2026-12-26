/** @file
 * The board's pins and buttons.
 */
#pragma once

#include <furi.h>
#include <furi_hal_gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define INPUT_DEBOUNCE_TICKS 4

/** The bits of the buttons register of the host. The expander has 1 and 2 the
 * other way round: furi_bsp_expander_control_read_buttons() swaps them. */
typedef enum {
    InputKey2 = (1 << 0),
    InputKey1 = (1 << 1),
    InputKeyPower = (1 << 2), /**< Button 3 */
    InputKey4 = (1 << 3),
    InputKey5 = (1 << 4),
    InputKeySw = (1 << 5),
    InputKeyBack = (1 << 6),
    InputKeyDown = (1 << 7),
    InputKeyRight = (1 << 8),
    InputKeyOk = (1 << 9),
    InputKeyLeft = (1 << 10),
    InputKeyUp = (1 << 11),
    InputKeyPtt = (1 << 12), /**< Not on this board */

    InputKeyMask = (0x0FFF),
} InputKey;

typedef enum {
    SwPowerKey = (1 << 0),
    SwKeyMask = (0b0000000000000001),
} SwInputKey;

typedef struct {
    const InputKey key;
    const bool inverted;
    const char* name;
} InputPin;

typedef struct {
    const GpioPin* pin;
    const char* name;
    const uint8_t number;
    const bool debug;
} GpioPinRecord;

extern const GpioPin gpio_qspi0_cs1;
extern const GpioPin gpio_nboot_disable;

extern const GpioPin gpio_display_te;
extern const GpioPin gpio_display_backlight_pwm;
extern const GpioPin gpio_display_backlight_en;
extern const GpioPin gpio_display_reset;
extern const GpioPin gpio_display_d2;
extern const GpioPin gpio_display_d1;
extern const GpioPin gpio_display_d0;
extern const GpioPin gpio_display_cs;
extern const GpioPin gpio_display_scl;
extern const GpioPin gpio_display_sda;

extern const GpioPin gpio_power_led_red;
extern const GpioPin gpio_power_led_green;
extern const GpioPin gpio_power_led_blue_dfu;
/** The LED the bootrom lights in BOOTSEL mode, written to OTP with block 1 */
#define FURI_HAL_RESOURCES_BOOTSEL_LED gpio_power_led_blue_dfu

extern const GpioPin gpio_i2c_control_sda;
extern const GpioPin gpio_i2c_control_scl;

extern const GpioPin gpio_uart1_tx;
extern const GpioPin gpio_uart1_rx;

extern const GpioPin gpio_expander_reset;
extern const GpioPin gpio_expander_int;

extern const GpioPin gpio_cpu_spi_cs;
extern const GpioPin gpio_cpu_spi_sck;
extern const GpioPin gpio_cpu_spi_miso;
extern const GpioPin gpio_cpu_spi_mosi;

extern const GpioPin gpio_cpu_int;

extern const GpioPin gpio_cpu_i3c0_sda;
extern const GpioPin gpio_cpu_i3c0_scl;

extern const GpioPin gpio_m40;

extern const GpioPin gpio_uart0_tx;
extern const GpioPin gpio_uart0_rx;

extern const GpioPin gpio_debug_tx;

/** Outputs the gpio CLI command sets, low from the start. For debugging: the
 * firmware may drive them too. */
extern const GpioPinRecord gpio_pins[];
extern const size_t gpio_pins_count;

extern const InputPin input_pins[];
extern const size_t input_pins_count;

void furi_hal_resources_init_early(void);

void furi_hal_resources_deinit_early(void);

void furi_hal_resources_init(void);

#ifdef __cplusplus
}
#endif
