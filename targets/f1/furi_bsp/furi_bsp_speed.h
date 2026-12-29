#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** MCU speed: which PLL clk_sys runs from
 *
 * USB, the hardware UARTs, the ADC, the display and the timers run from the USB PLL or the crystal and do not
 * notice the change. Everything on this board that counts clk_sys is given the new clock by furi_bsp_speed_set().
 */
typedef enum {
    FuriBspSpeedLow, /**< USB_CLK_HZ from the USB PLL, the system PLL is off: enough for all but the host link */
    FuriBspSpeedFull, /**< SYS_CLK_HZ from the system PLL: what the MCU boots at */
} FuriBspSpeed;

/** Set the flash clock of the full speed, which the MCU boots at
 *
 * Call it before the first furi_bsp_speed_set(). Until then the flash is clocked as the ROM has left it.
 */
void furi_bsp_speed_init(void);

/** Change the MCU speed
 *
 * Waits for the I2C buses and the LEDs to be idle, so it can take tens of milliseconds. Not for an interrupt.
 * The host has to be off: the I2C slave of its link is taken off the bus for a moment to get its new timings.
 *
 * @param[in] speed the speed to run at; nothing is done, nor asked of the host, if the MCU runs at it already
 */
void furi_bsp_speed_set(FuriBspSpeed speed);

/** Get the speed the MCU runs at */
FuriBspSpeed furi_bsp_speed_get(void);

#ifdef __cplusplus
}
#endif
