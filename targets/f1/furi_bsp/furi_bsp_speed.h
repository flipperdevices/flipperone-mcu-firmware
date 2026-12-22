#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** MCU speed: clk_sys at 48 MHz from the USB PLL, or at 150 MHz from the system PLL
 *
 * USB, the hardware UARTs, the ADC, the display and the timers run from the USB PLL or the crystal and do not
 * notice the change. Everything on this board that counts clk_sys is given the new clock by furi_bsp_speed_set().
 */
typedef enum {
    FuriBspSpeedLow, /**< 48 MHz, the system PLL is off: enough for all but the host link */
    FuriBspSpeedFull, /**< 150 MHz: what the MCU boots at */
} FuriBspSpeed;

void furi_bsp_speed_init(void);

/** Change the MCU speed
 *
 * Waits for the I2C buses and the LEDs to be idle, so it can take tens of milliseconds. Not for an interrupt.
 */
void furi_bsp_speed_set(FuriBspSpeed speed);

FuriBspSpeed furi_bsp_speed_get(void);

#ifdef __cplusplus
}
#endif
