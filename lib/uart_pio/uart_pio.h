#pragma once

#include <stdint.h>
#include <stddef.h>
#include "furi_hal_resources.h"

#ifdef __cplusplus
extern "C" {
#endif

void uart_pio_init(uint32_t baud_rate, const GpioPin* gpio_tx);
void uart_pio_deinit(void);
void uart_pio_set_baud_rate(uint32_t baud_rate);
uint32_t uart_pio_get_baud_rate(void);
size_t uart_pio_blocking_tx(const uint8_t* data, size_t size);

/** Wait until the last character has left the wire. Safe with interrupts off. */
void uart_pio_tx_wait_idle(void);

/** Set the bit clock again after clk_sys has changed. Safe with interrupts off, and before the init. */
void uart_pio_clock_update(void);

#ifdef __cplusplus
}
#endif
