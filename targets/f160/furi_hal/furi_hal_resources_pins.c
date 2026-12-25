#include <furi_hal_gpio.h>
#include <furi_hal_resources.h>

// Flipper One Control (FlipCTL): the MCU, display and buttons of f2 on their own board.
// The host connects through the 40-pin header X4 (Raspberry Pi layout) or over USB.

const GpioPin gpio_qspi0_cs1 = {.pin = 0}; // APS6404 PSRAM
const GpioPin gpio_nboot_disable = {.pin = 1}; // high: KEY_1 + KEY_5 cannot pull QSPI_SS low

// interconnect: I2C1 target, X4 pins 3/5
const GpioPin gpio_cpu_i3c0_sda = {.pin = 2};
const GpioPin gpio_cpu_i3c0_scl = {.pin = 3};

// i2c: key expander
const GpioPin gpio_i2c_control_sda = {.pin = 4};
const GpioPin gpio_i2c_control_scl = {.pin = 5};

// display
const GpioPin gpio_display_backlight_pwm = {.pin = 6}; // into the boost converter's FB node
const GpioPin gpio_display_te = {.pin = 7};

// GPIO8-11: X4 pins 27, 28, 11, 13

const GpioPin gpio_display_reset = {.pin = 12}; // through a diode: can only pull the reset low
const GpioPin gpio_display_backlight_en = {.pin = 13};
const GpioPin gpio_display_d2 = {.pin = 14};
const GpioPin gpio_display_d1 = {.pin = 15};
const GpioPin gpio_display_d0 = {.pin = 16};
const GpioPin gpio_display_cs = {.pin = 17};
const GpioPin gpio_display_scl = {.pin = 18};
const GpioPin gpio_display_sda = {.pin = 19};

// GPIO20-23: X4 pins 29, 33, 7, 31

const GpioPin gpio_power_led_blue_dfu = {.pin = 24}; // active low

// spi: host, X4 pins 24/23/21/19
const GpioPin gpio_cpu_spi_cs = {.pin = 25};
const GpioPin gpio_cpu_spi_sck = {.pin = 26};
const GpioPin gpio_cpu_spi_miso = {.pin = 27};
const GpioPin gpio_cpu_spi_mosi = {.pin = 28};

const GpioPin gpio_power_led_green = {.pin = 29}; // active low

// GPIO30, 31: X4 pins 22, 18

// uart: host, X4 pins 8/10
const GpioPin gpio_uart0_tx = {.pin = 32};
const GpioPin gpio_uart0_rx = {.pin = 33};

// GPIO34, 35: X4 pins 26, 15

// uart: mcu console, debug header X5
const GpioPin gpio_uart1_tx = {.pin = 36};
const GpioPin gpio_uart1_rx = {.pin = 37};

const GpioPin gpio_main_board_reset = {.pin = 38}; // X4 pin 32, open drain
const GpioPin gpio_power_led_red = {.pin = 39}; // active high, through a MOSFET; pulled up, on at reset

const GpioPin gpio_m40 = {.pin = 40}; // debug header X5, mirrors CPU_INT
const GpioPin gpio_m41 = {.pin = 41}; // X4 pin 16

const GpioPin gpio_cpu_int = {.pin = 42}; // X4 pin 40, open drain

// GPIO43: X4 pin 38

// uart: logs, debug header X5
const GpioPin gpio_debug_tx = {.pin = 44};

const GpioPin gpio_expander_reset = {.pin = 45};
const GpioPin gpio_expander_int = {.pin = 46};

// GPIO47: X4 pin 12

const GpioPinRecord gpio_pins[] = {};
const size_t gpio_pins_count = COUNT_OF(gpio_pins);

const InputPin input_pins[] = {
    {.key = InputKey1, .inverted = true, .name = "Key1"},
    {.key = InputKey2, .inverted = true, .name = "Key2"},
    {.key = InputKey3, .inverted = true, .name = "Key3"},
    {.key = InputKey4, .inverted = true, .name = "Key4"},
    {.key = InputKey5, .inverted = true, .name = "Key5"},
    {.key = InputKeyBack, .inverted = true, .name = "Back"},
    {.key = InputKeyUp, .inverted = true, .name = "Up"},
    {.key = InputKeyDown, .inverted = true, .name = "Down"},
    {.key = InputKeyRight, .inverted = true, .name = "Right"},
    {.key = InputKeyLeft, .inverted = true, .name = "Left"},
    {.key = InputKeyOk, .inverted = true, .name = "OK"},
    {.key = InputKeySw, .inverted = true, .name = "Sw"},
};

const size_t input_pins_count = COUNT_OF(input_pins);
