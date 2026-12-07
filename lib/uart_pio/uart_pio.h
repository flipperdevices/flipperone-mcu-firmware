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

/** Wait until the last character has left the wire
 *
 * The transmit program pulls from an empty FIFO with the line idle, so an empty
 * FIFO plus one frame means every queued byte is out. Safe with interrupts off.
 */
void uart_pio_tx_wait_idle(void);

#ifdef __cplusplus
}
#endif
