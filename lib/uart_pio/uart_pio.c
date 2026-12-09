#include <furi.h>
#include "uart_pio.h"
#include "hardware/pio.h"
#include "hardware/timer.h"
#include "uart_tx.pio.h"

typedef struct {
    const GpioPin* gpio_tx;
    PIO pio;
    uint sm;
    uint offset;
    uint32_t baud_rate;
} UartPio;

static UartPio* uart_pio_instance = NULL;

void uart_pio_init(uint32_t baud_rate, const GpioPin* gpio_tx) {
    furi_check(uart_pio_instance == NULL);
    uart_pio_instance = malloc(sizeof(UartPio));
    uart_pio_instance->gpio_tx = gpio_tx;
    uart_pio_instance->baud_rate = baud_rate;
    bool success = pio_claim_free_sm_and_add_program_for_gpio_range(
        &uart_tx_program, &uart_pio_instance->pio, &uart_pio_instance->sm, &uart_pio_instance->offset, uart_pio_instance->gpio_tx->pin, 1, true);
    furi_check(success);
    uart_tx_program_init(uart_pio_instance->pio, uart_pio_instance->sm, uart_pio_instance->offset, uart_pio_instance->gpio_tx->pin, baud_rate);
}

void uart_pio_deinit(void) {
    furi_check(uart_pio_instance != NULL);
    UartPio* instance = uart_pio_instance;
    // A writer must never reach the state machine once it is unclaimed
    uart_pio_instance = NULL;
    pio_remove_program_and_unclaim_sm(&uart_tx_program, instance->pio, instance->sm, instance->offset);
    free(instance);
}

void uart_pio_set_baud_rate(uint32_t baud_rate) {
    furi_check(uart_pio_instance != NULL);
    const GpioPin* gpio_tx = uart_pio_instance->gpio_tx;
    uart_pio_deinit();
    uart_pio_init(baud_rate, gpio_tx);
}

uint32_t uart_pio_get_baud_rate(void) {
    furi_check(uart_pio_instance != NULL);
    return uart_pio_instance->baud_rate;
}

size_t uart_pio_blocking_tx(const uint8_t* data, size_t size) {
    furi_check(uart_pio_instance != NULL);
    for(size_t i = 0; i < size; i++) {
        uart_tx_program_putc(uart_pio_instance->pio, uart_pio_instance->sm, data[i]);
    }
    // A log line that ends here is on the wire before a crash can halt the core.
    uart_pio_tx_wait_idle();
    return size;
}

size_t uart_pio_tx(const uint8_t* data, size_t size, uint32_t stall_timeout_us) {
    // A crash report runs through here with the sink possibly gone or stopped
    if(uart_pio_instance == NULL) {
        return 0;
    }

    UartPio* instance = uart_pio_instance;
    size_t queued = 0;
    uint32_t last_progress = time_us_32();

    for(; queued < size; queued++) {
        while(pio_sm_is_tx_fifo_full(instance->pio, instance->sm)) {
            // A full FIFO stays full only while the state machine is not consuming
            if(time_us_32() - last_progress >= stall_timeout_us) {
                return queued;
            }
        }
        pio_sm_put(instance->pio, instance->sm, data[queued]);
        last_progress = time_us_32();
    }

    uart_pio_tx_wait_idle_timeout(stall_timeout_us);
    return queued;
}

bool uart_pio_tx_wait_idle_timeout(uint32_t stall_timeout_us) {
    if(uart_pio_instance == NULL) {
        return true;
    }

    UartPio* instance = uart_pio_instance;
    uint32_t last_level = pio_sm_get_tx_fifo_level(instance->pio, instance->sm);
    uint32_t last_progress = time_us_32();

    while(!pio_sm_is_tx_fifo_empty(instance->pio, instance->sm)) {
        const uint32_t level = pio_sm_get_tx_fifo_level(instance->pio, instance->sm);
        if(level != last_level) {
            last_level = level;
            last_progress = time_us_32();
        } else if(time_us_32() - last_progress >= stall_timeout_us) {
            return false;
        }
    }

    // One character in flight: 8n1 is ten bit times.
    furi_delay_us(10 * 1000000UL / instance->baud_rate + 1);
    return true;
}

void uart_pio_tx_wait_idle(void) {
    if(uart_pio_instance == NULL) {
        return;
    }
    while(!pio_sm_is_tx_fifo_empty(uart_pio_instance->pio, uart_pio_instance->sm)) {
    }
    // One character in flight: 8n1 is ten bit times.
    furi_delay_us(10 * 1000000UL / uart_pio_instance->baud_rate + 1);
}
