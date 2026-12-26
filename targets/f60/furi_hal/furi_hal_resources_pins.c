#include <furi_hal_gpio.h>
#include <furi_hal_resources.h>

const GpioPin gpio_qspi0_cs1 = {.pin = 0};
const GpioPin gpio_nboot_disable = {.pin = 1};

const GpioPin gpio_cpu_i3c0_sda = {.pin = 2};
const GpioPin gpio_cpu_i3c0_scl = {.pin = 3};

const GpioPin gpio_i2c_control_sda = {.pin = 4};
const GpioPin gpio_i2c_control_scl = {.pin = 5};

const GpioPin gpio_display_backlight_pwm = {.pin = 6};
const GpioPin gpio_display_te = {.pin = 7};
const GpioPin gpio_display_reset = {.pin = 12};
const GpioPin gpio_display_backlight_en = {.pin = 13};
const GpioPin gpio_display_d2 = {.pin = 14};
const GpioPin gpio_display_d1 = {.pin = 15};
const GpioPin gpio_display_d0 = {.pin = 16};
const GpioPin gpio_display_cs = {.pin = 17};
const GpioPin gpio_display_scl = {.pin = 18};
const GpioPin gpio_display_sda = {.pin = 19};

const GpioPin gpio_power_led_blue_dfu = {.pin = 24};
const GpioPin gpio_power_led_green = {.pin = 29};
const GpioPin gpio_power_led_red = {.pin = 39};

const GpioPin gpio_cpu_spi_cs = {.pin = 25};
const GpioPin gpio_cpu_spi_sck = {.pin = 26};
const GpioPin gpio_cpu_spi_miso = {.pin = 27};
const GpioPin gpio_cpu_spi_mosi = {.pin = 28};

// Host
const GpioPin gpio_uart0_tx = {.pin = 32};
const GpioPin gpio_uart0_rx = {.pin = 33};

// MCU console
const GpioPin gpio_uart1_tx = {.pin = 36};
const GpioPin gpio_uart1_rx = {.pin = 37};

const GpioPin gpio_m40 = {.pin = 40};

const GpioPin gpio_cpu_int = {.pin = 42};

// Logs
const GpioPin gpio_debug_tx = {.pin = 44};

const GpioPin gpio_expander_reset = {.pin = 45};
const GpioPin gpio_expander_int = {.pin = 46};

// Not the pins on the host header: another device may drive them
const GpioPinRecord gpio_pins[] = {
    {.pin = &gpio_m40, .name = "m40", .number = 40, .debug = true},
};
const size_t gpio_pins_count = COUNT_OF(gpio_pins);

const InputPin input_pins[] = {
    {.key = InputKey1, .inverted = true, .name = "Key1"},
    {.key = InputKey2, .inverted = true, .name = "Key2"},
    {.key = InputKeyPower, .inverted = true, .name = "Key3"},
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
