/**
 * @file furi_hal_resources.h
 * @brief Hardware resources API
 */
#pragma once

#include <furi.h>
#include <furi_hal_gpio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Input Related Constants */
#define INPUT_DEBOUNCE_TICKS 4

typedef enum {
    InputKey2 = (1 << 0),
    InputKey1 = (1 << 1),
    InputKeyPower = (1 << 2),
    InputKey4 = (1 << 3),
    InputKey5 = (1 << 4),
    InputKeySw = (1 << 5),
    InputKeyBack = (1 << 6),
    InputKeyDown = (1 << 7),
    InputKeyRight = (1 << 8),
    InputKeyOk = (1 << 9),
    InputKeyLeft = (1 << 10),
    InputKeyUp = (1 << 11),
    InputKeyPtt = (1 << 12),
    InputKey3 = (1 << 13),

    InputKeyMask = (0x3FFF),
} InputKey;

/* Key expander (PCAL6416A, I2C0 0x20) port bits on this board. Port 1 bits 4-7 are
 * pulled down and unused. The BSP translates them to InputKey. */
typedef enum {
    KeyExpKey1 = (1 << 0),
    KeyExpKey2 = (1 << 1),
    KeyExpKey3 = (1 << 2),
    KeyExpKey4 = (1 << 3),
    KeyExpKey5 = (1 << 4),
    KeyExpSw = (1 << 5),
    KeyExpBack = (1 << 6),
    KeyExpDown = (1 << 7),
    KeyExpRight = (1 << 8),
    KeyExpOk = (1 << 9),
    KeyExpLeft = (1 << 10),
    KeyExpUp = (1 << 11),

    KeyExpMask = (0x0FFF),
} KeyExp;

typedef enum {
    SwPowerKey = (1 << 0),
    SwKeyMask = (0b0000000000000001),
} SwInputKey;

typedef enum {
    StatusLedPowerLine3 = (1 << 13),
    StatusLedPowerLine2 = (1 << 14),
    StatusLedPowerLine1 = (1 << 15),
    StatusLedPowerMask = (0xE000),
} StatusLedPower;

typedef enum {
    InputExpMainGpio5v0Flt = (1 << 0),
    InputExpMainGpio3v3Flt = (1 << 1),
    InputExpMainBq2579xInt = (1 << 2),
    InputExpMainFusb302Int = (1 << 3),
    InputExpMainMuxVconnFault = (1 << 4),
    InputExpMainTypeCUpSwPg = (1 << 5),
    InputExpMainTypeAUpSwPg = (1 << 6),

    InputExpMainInputMask = (0x007F),
} InputExpMain;

typedef enum {
    OutputExpMainNMuxEn = (1 << 7),
    OutputExpMainUsb20Sel = (1 << 8),
    OutputExpMainHubPwrEn = (1 << 9),
    OutputExpMainTypeAUpSwEn = (1 << 10),
    OutputExpMainVcc5v0DevS0En = (1 << 11),
    OutputExpMainVcc5v0SysS5En = (1 << 12),
    OutputExpMainGpio5v0En = (1 << 13),
    OutputExpMainGpio3v3En = (1 << 14),
    OutputExpMainMaskromEn = (1 << 15),

    OutputExpMainMask = (0xFF80),
} OutputExpMain;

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

extern const GpioPin gpio_haptic_en;
extern const GpioPin gpio_haptic_pwm;

extern const GpioPin gpio_touchpad_rdy;

extern const GpioPin gpio_power_led_red;
extern const GpioPin gpio_power_led_green;
extern const GpioPin gpio_power_led_blue_dfu;

extern const GpioPin gpio_i2c_control_sda;
extern const GpioPin gpio_i2c_control_scl;
extern const GpioPin gpio_i2c_main_sda;
extern const GpioPin gpio_i2c_main_scl;

extern const GpioPin gpio_status_led_dcdc_enable;
extern const GpioPin gpio_status_led_line1;
extern const GpioPin gpio_status_led_line2;
extern const GpioPin gpio_status_led_line3;

extern const GpioPin gpio_audio_hp_detect;
extern const GpioPin gpio_audio_key;

extern const GpioPin gpio_uart1_tx;
extern const GpioPin gpio_uart1_rx;

extern const GpioPin gpio_expander_reset;
extern const GpioPin gpio_expander_int;
//interconnect
extern const GpioPin gpio_cpu_spi_cs;
extern const GpioPin gpio_cpu_spi_sck;
extern const GpioPin gpio_cpu_spi_miso;
extern const GpioPin gpio_cpu_spi_mosi;

extern const GpioPin gpio_cpu_audio_hp_int;
extern const GpioPin gpio_cpu_int;

extern const GpioPin gpio_cpu_i3c0_sda;
extern const GpioPin gpio_cpu_i3c0_scl;

extern const GpioPin gpio_cpu_adc_in1_boot;

extern const GpioPin gpio_m40;
extern const GpioPin gpio_m41;

extern const GpioPin gpio_main_board_reset;
extern const GpioPin gpio_main_expander_int;

extern const GpioPin gpio_uart0_tx;
extern const GpioPin gpio_uart0_rx;

extern const GpioPin gpio_debug_tx;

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
