#include <furi_hal_serial.h>
#include <furi_hal_serial_types_i.h>

#include <furi_hal_resources.h>
#include <furi_hal_interrupt.h>

#include <hardware/regs/uart.h>
#include <hardware/structs/uart.h>
#include <hardware/uart.h>
#include <hardware/clocks.h>

#include <uart_pio.h>

typedef struct {
    FuriHalSerialHandle* handle;
    uart_inst_t* periph_ptr;
    FuriHalSerialRxCallback rx_callback;
    FuriHalSerialTxCallback tx_callback;
    void* callback_context;
    volatile bool tx_active;
    bool is_isr_set;
    uint32_t dma_rx_channel;
    uint32_t dma_tx_channel;
    uint32_t baud_rate;
    uint32_t baud_rate_request;
    uint32_t baud_rate_clock_hz; // clk_peri the divisor was set for
    bool ready; // set up: furi_hal_serial_clock_update() looks after its bit clock
} FuriHalSerial;

typedef struct {
    uart_inst_t* periph;
    GpioAltFn alt_fn;
    const GpioPin* gpio[FuriHalSerialPinMax];
    FuriHalInterruptId irq;
    uint32_t tx_dma_request;
    uint32_t rx_dma_request;
} FuriHalSerialResources;

static const FuriHalSerialResources furi_hal_serial_resources[FuriHalSerialIdMax] = {
    [FuriHalSerialIdUart0] =
        {
            .periph = uart0,
            .alt_fn = GpioAltFn2Uart,
            .gpio =
                {
                    [FuriHalSerialPinTx] = &gpio_uart0_tx,
                    [FuriHalSerialPinRx] = &gpio_uart0_rx,
                    [FuriHalSerialPinRts] = NULL,
                    [FuriHalSerialPinCts] = NULL,
                },
            .irq = FuriHalInterruptIdUart0,
            .tx_dma_request = 0,
            .rx_dma_request = 0,
        },
    [FuriHalSerialIdUart1] =
        {
            .periph = uart1,
            .alt_fn = GpioAltFn2Uart,
            .gpio =
                {
                    [FuriHalSerialPinTx] = &gpio_uart1_tx,
                    [FuriHalSerialPinRx] = &gpio_uart1_rx,
                    [FuriHalSerialPinRts] = NULL,
                    [FuriHalSerialPinCts] = NULL,
                },
            .irq = FuriHalInterruptIdUart1,
            .tx_dma_request = 0,
            .rx_dma_request = 0,
        },
    [FuriHalSerialIdUartPio] =
        {
            .periph = NULL,
            .alt_fn = GpioAltFn7Pio1,
            .gpio =
                {
                    [FuriHalSerialPinTx] = &gpio_debug_tx,
                    [FuriHalSerialPinRx] = NULL,
                    [FuriHalSerialPinRts] = NULL,
                    [FuriHalSerialPinCts] = NULL,
                },
            .irq = FuriHalInterruptIdPio1Irq0,
            .tx_dma_request = 0,
            .rx_dma_request = 0,
        },
};

static FuriHalSerial* furi_hal_serial[FuriHalSerialIdMax];

static bool furi_hal_serial_is_enabled(FuriHalSerialHandle* handle);

void furi_hal_serial_set_config(
    FuriHalSerialHandle* handle,
    FuriHalSerialConfigDataBits data_bits,
    FuriHalSerialConfigParity parity,
    FuriHalSerialConfigStopBits stop_bits);

static inline void furi_hal_serial_check(FuriHalSerialHandle* handle) {
    furi_check(handle, "Serial: handle is NULL");
    furi_assert(furi_hal_serial[handle->id], "Serial: handle is not initialized");
}

// What the UART interrupt runs is in RAM, and reads nothing from the flash: code that is not in the flash cache
// arrives too late for a FIFO of 32 bytes, the later the slower the flash is clocked
static void __not_in_flash_func(furi_hal_serial_async_tx_fill)(FuriHalSerialHandle* handle, FuriHalSerial* serial, uart_hw_t* hw) {
    uint8_t byte;
    while(!(hw->fr & UART_UARTFR_TXFF_BITS)) {
        if(!serial->tx_callback(handle, &byte, serial->callback_context)) {
            serial->tx_active = false;
            hw_clear_bits(&hw->imsc, UART_UARTIMSC_TXIM_BITS);
            return;
        }
        hw->dr = byte;
    }
    // The FIFO is full: its level will fall through the threshold, and that raises the next interrupt
}

static void __not_in_flash_func(furi_hal_serial_irq_callback)(void* context) {
    FuriHalSerialHandle* handle = context;

    FuriHalSerial* serial = furi_hal_serial[handle->id];
    uart_inst_t* periph = serial->periph_ptr;

    uint32_t events = 0;
    uart_hw_t* hw = uart_get_hw(periph);
    uint32_t mis = hw->mis;

    if(mis & UART_UARTRIS_TXRIS_BITS) {
        hw_write_masked(&hw->icr, UART_UARTICR_TXIC_BITS, UART_UARTICR_TXIC_BITS);
    }

    if(mis & UART_UARTRIS_RXRIS_BITS) {
        events |= FuriHalSerialRxEventData;
    }
    if(mis & UART_UARTRIS_RTRIS_BITS) {
        events |= FuriHalSerialRxEventIdle;
    }

    if(mis & UART_UARTRIS_OERIS_BITS) {
        events |= FuriHalSerialRxEventOverrunError;
        // Clear overrun error interrupt
        hw_write_masked(&hw->icr, UART_UARTICR_OEIC_BITS, UART_UARTICR_OEIC_BITS);
    }
    if(mis & UART_UARTRIS_BERIS_BITS) {
        events |= FuriHalSerialRxEventBreakError;
        // Clear break error interrupt
        hw_write_masked(&hw->icr, UART_UARTICR_BEIC_BITS, UART_UARTICR_BEIC_BITS);
    }
    if(mis & UART_UARTRIS_FERIS_BITS) {
        events |= FuriHalSerialRxEventFrameError;
        // Clear framing error interrupt
        hw_write_masked(&hw->icr, UART_UARTICR_FEIC_BITS, UART_UARTICR_FEIC_BITS);
    }
    if(mis & UART_UARTRIS_PERIS_BITS) {
        events |= FuriHalSerialRxEventParityError;
        // Clear parity error interrupt
        hw_write_masked(&hw->icr, UART_UARTICR_PEIC_BITS, UART_UARTICR_PEIC_BITS);
    }

    if(events && serial->rx_callback) {
        serial->rx_callback(handle, events, serial->callback_context);
    }

    // After RX, whose FIFO has the tighter deadline. Any interrupt, or furi_hal_serial_async_tx_start() pending one
    // by hand, tops the TX FIFO up.
    if(serial->tx_active) {
        furi_hal_serial_async_tx_fill(handle, serial, hw);
    }
}

static void furi_hal_serial_dma_tx_init(FuriHalSerialHandle* handle) {
    furi_assert(handle);

    // Not implemented
}

static void furi_hal_serial_dma_rx_init(FuriHalSerialHandle* handle) {
    furi_assert(handle);

    // Not implemented
}

// Set the bit clock of a port for the clocks as they are now. With interrupts masked.
static void furi_hal_serial_clock_apply(FuriHalSerialId serial_id, FuriHalSerial* serial) {
    if(serial_id == FuriHalSerialIdUartPio) {
        // PIO counts clk_sys
        uart_pio_clock_update();
    } else {
        const uint32_t clock_hz = clock_get_hz(clk_peri);
        // Setting the divisor stops the UART for 15 bit times: only if its clock has in fact changed
        if(serial->baud_rate_clock_hz != clock_hz) {
            serial->baud_rate_clock_hz = clock_hz;
            serial->baud_rate = uart_set_baudrate(serial->periph_ptr, serial->baud_rate_request);
        }
    }
}

// furi_hal_serial_clock_update() leaves a port alone while it is being set up or taken down. A clock change
// that came meanwhile is caught up with at the moment the port becomes ready.
static void furi_hal_serial_set_ready(FuriHalSerialId serial_id, FuriHalSerial* serial, bool ready) {
    FURI_CRITICAL_ENTER();
    serial->ready = ready;
    if(ready) {
        furi_hal_serial_clock_apply(serial_id, serial);
    }
    FURI_CRITICAL_EXIT();
}

void furi_hal_serial_init(FuriHalSerialHandle* handle, uint32_t baud_rate) {
    furi_check(handle);

    const FuriHalSerialId serial_id = handle->id;
    furi_check(furi_hal_serial[serial_id] == NULL);

    furi_hal_serial[serial_id] = malloc(sizeof(FuriHalSerial));

    FuriHalSerial* serial = furi_hal_serial[serial_id];
    uart_inst_t* periph = furi_hal_serial_resources[serial_id].periph;

    serial->handle = handle;
    serial->periph_ptr = periph;

    if(serial_id == FuriHalSerialIdUartPio) {
        uart_pio_init(baud_rate, furi_hal_serial_resources[serial_id].gpio[FuriHalSerialPinTx]);
        furi_hal_serial_set_ready(serial_id, serial, true);
        return;
    }

    // TODO: This should not be called by default
    furi_hal_serial_dma_tx_init(handle);
    furi_hal_serial_dma_rx_init(handle);

    serial->baud_rate_request = baud_rate;
    serial->baud_rate_clock_hz = clock_get_hz(clk_peri);
    serial->baud_rate = uart_init(periph, baud_rate);

    // Initialize GPIOs
    for(size_t i = 0; i < FuriHalSerialPinMax; i++) {
        const GpioPin* gpio = furi_hal_serial_resources[serial_id].gpio[i];
        if(gpio != NULL) {
            furi_hal_gpio_init_ex(gpio, GpioModeOutputPushPull, GpioPullUp, GpioSpeedFast, furi_hal_serial_resources[serial_id].alt_fn);
        }
    }

    furi_hal_serial_set_config(handle, FuriHalSerialConfigDataBits8, FuriHalSerialConfigParityNone, FuriHalSerialConfigStopBits_1);

    furi_hal_serial_set_hw_flow_control(handle, FuriHalSerialHwFlowControlNone);

    uart_set_fifo_enabled(periph, true);
    furi_hal_serial_clear(handle);
    furi_hal_serial_set_ready(serial_id, serial, true);
}

static void furi_hal_serial_dma_tx_deinit(FuriHalSerialHandle* handle) {
    furi_assert(handle);

    // Not implemented
}

static void furi_hal_serial_dma_rx_deinit(FuriHalSerialHandle* handle) {
    furi_assert(handle);

    // Not implemented
}

void furi_hal_serial_deinit(FuriHalSerialHandle* handle) {
    furi_check(handle);

    FuriHalSerialId serial_id = handle->id;
    FuriHalSerial* serial = furi_hal_serial[serial_id];
    // TODO: deinit() should NOT be called before init()
    if(serial == NULL) return;

    furi_hal_serial_set_ready(serial_id, serial, false);
    uart_inst_t* periph = serial->periph_ptr;

    if(serial_id == FuriHalSerialIdUartPio) {
        furi_hal_serial[serial_id] = NULL;
        free(serial);
        uart_pio_deinit();
        return;
    }

    furi_hal_serial_set_callback(handle, NULL, NULL, NULL);
    furi_hal_serial_dma_rx_deinit(handle);
    furi_hal_serial_dma_tx_deinit(handle);

    uart_deinit(periph);

    // Deinitialize GPIOs
    for(size_t i = 0; i < FuriHalSerialPinMax; i++) {
        const GpioPin* gpio = furi_hal_serial_resources[serial_id].gpio[i];
        if(gpio != NULL) {
            furi_hal_gpio_init_ex(gpio, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
        }
    }

    furi_hal_serial[serial_id] = NULL;
    free(serial);
}

inline void furi_hal_serial_suspend(FuriHalSerialHandle* handle) {
    furi_hal_serial_check(handle);

    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return;
    }

    uart_inst_t* periph = furi_hal_serial[handle->id]->periph_ptr;
    uart_hw_t* hw = uart_get_hw(periph);
    hw_write_masked(&hw->cr, 0, UART_UARTCR_UARTEN_BITS);
}

inline void furi_hal_serial_resume(FuriHalSerialHandle* handle) {
    furi_hal_serial_check(handle);

    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return;
    }

    uart_inst_t* periph = furi_hal_serial[handle->id]->periph_ptr;
    uart_hw_t* hw = uart_get_hw(periph);
    hw_write_masked(&hw->cr, UART_UARTCR_UARTEN_BITS, UART_UARTCR_UARTEN_BITS);
}

bool furi_hal_serial_is_baud_rate_supported(FuriHalSerialHandle* handle, uint32_t baud_rate) {
    UNUSED(handle);
    return baud_rate >= 10 && baud_rate <= 7800000;
}

uint32_t furi_hal_serial_get_baud_rate(FuriHalSerialHandle* handle) {
    furi_check(handle);

    if(handle->id == FuriHalSerialIdUartPio) {
        return uart_pio_get_baud_rate();
    }

    FuriHalSerial* serial = furi_hal_serial[handle->id];
    furi_check(serial);

    return serial->baud_rate;
}

void furi_hal_serial_set_baud_rate(FuriHalSerialHandle* handle, uint32_t baud_rate) {
    furi_check(handle);
    furi_check(furi_hal_serial_is_baud_rate_supported(handle, baud_rate));

    FuriHalSerial* serial = furi_hal_serial[handle->id];
    furi_check(serial);

    if(handle->id == FuriHalSerialIdUartPio) {
        // The PIO UART is taken down and set up again
        furi_hal_serial_set_ready(handle->id, serial, false);
        uart_pio_set_baud_rate(baud_rate);
        furi_hal_serial_set_ready(handle->id, serial, true);
        return;
    }

    uart_inst_t* periph = serial->periph_ptr;
    serial->baud_rate_request = baud_rate;
    serial->baud_rate_clock_hz = clock_get_hz(clk_peri);
    serial->baud_rate = uart_set_baudrate(periph, baud_rate);
}

void furi_hal_serial_clock_update(void) {
    FURI_CRITICAL_ENTER();
    for(size_t id = 0; id < FuriHalSerialIdMax; id++) {
        FuriHalSerial* serial = furi_hal_serial[id];
        // Not initialized, or in the middle of it: furi_hal_serial_set_ready() sets its bit clock then
        if(serial && serial->ready) {
            furi_hal_serial_clock_apply(id, serial);
        }
    }
    FURI_CRITICAL_EXIT();
}

void furi_hal_serial_set_hw_flow_control(FuriHalSerialHandle* handle, FuriHalSerialHwFlowControl flow_control) {
    furi_check(handle);

    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return;
    }

    const FuriHalSerialResources* resources = &furi_hal_serial_resources[handle->id];

    const GpioPin* gpio_rts = resources->gpio[FuriHalSerialPinRts];
    const GpioPin* gpio_cts = resources->gpio[FuriHalSerialPinCts];
    const GpioAltFn alt_fn = resources->alt_fn;

    if(gpio_rts == NULL || gpio_cts == NULL) {
        // Assuming that both pins must be defined
        return;
    }

    bool rts_enabled = false;
    bool cts_enabled = false;

    if(flow_control == FuriHalSerialHwFlowControlNone) {
        if(gpio_rts != NULL) furi_hal_gpio_init_ex(gpio_rts, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
        if(gpio_cts != NULL) furi_hal_gpio_init_ex(gpio_cts, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);

    } else if(flow_control == FuriHalSerialHwFlowControlRts) {
        if(gpio_rts != NULL) furi_hal_gpio_init_ex(gpio_rts, GpioModeOutputPushPull, GpioPullNo, GpioSpeedFast, alt_fn);
        if(gpio_cts != NULL) furi_hal_gpio_init_ex(gpio_cts, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
        rts_enabled = true;

    } else if(flow_control == FuriHalSerialHwFlowControlCts) {
        if(gpio_rts != NULL) furi_hal_gpio_init_ex(gpio_rts, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
        if(gpio_cts != NULL) furi_hal_gpio_init_ex(gpio_cts, GpioModeInput, GpioPullUp, GpioSpeedLow, alt_fn);
        cts_enabled = true;

    } else if(flow_control == FuriHalSerialHwFlowControlRtsCts) {
        if(gpio_rts != NULL) furi_hal_gpio_init_ex(gpio_rts, GpioModeOutputPushPull, GpioPullNo, GpioSpeedFast, alt_fn);
        if(gpio_cts != NULL) furi_hal_gpio_init_ex(gpio_cts, GpioModeInput, GpioPullUp, GpioSpeedLow, alt_fn);
        rts_enabled = true;
        cts_enabled = true;

    } else {
        furi_crash();
    }

    const bool is_enabled = furi_hal_serial_is_enabled(handle);
    if(is_enabled) {
        furi_hal_serial_suspend(handle);
    }

    // Set UART flow control CTS/RTS, we don't want these, so turn them off
    uart_set_hw_flow(resources->periph, cts_enabled, rts_enabled);

    if(is_enabled) {
        furi_hal_serial_resume(handle);
    }
}

void furi_hal_serial_set_callback(FuriHalSerialHandle* handle, FuriHalSerialTxCallback tx_callback, FuriHalSerialRxCallback rx_callback, void* context) {
    furi_check(handle);

    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return;
    }

    FuriHalSerial* serial = furi_hal_serial[handle->id];
    furi_check(serial);
    const FuriHalSerialResources* resources = &furi_hal_serial_resources[handle->id];

    FURI_CRITICAL_ENTER();
    serial->tx_active = false;
    uart_get_hw(resources->periph)->imsc = 0;
    if(serial->is_isr_set) {
        furi_hal_interrupt_set_isr(resources->irq, NULL, NULL);
        serial->is_isr_set = false;
    }

    serial->tx_callback = tx_callback;
    serial->rx_callback = rx_callback;
    serial->callback_context = context;

    if(tx_callback || rx_callback) {
        furi_hal_interrupt_set_isr(resources->irq, furi_hal_serial_irq_callback, handle);
        serial->is_isr_set = true;
    }
    FURI_CRITICAL_EXIT();
}

size_t furi_hal_serial_tx(FuriHalSerialHandle* handle, const uint8_t* buffer, size_t buffer_size, uint32_t timeout) {
    furi_check(handle);
    furi_check(buffer);
    furi_check(buffer_size);

    if(handle->id == FuriHalSerialIdUartPio) {
        return uart_pio_blocking_tx(buffer, buffer_size);
    }

    //Todo: implement timeout
    uart_write_blocking(furi_hal_serial_resources[handle->id].periph, buffer, buffer_size);
    //Todo: You can remove the wait for sending all bytes of data, but hope to implement the wait before going into deep sleep
    furi_hal_serial_tx_wait_complete(handle, timeout);

    return buffer_size;
}

bool furi_hal_serial_tx_wait_complete(FuriHalSerialHandle* handle, uint32_t timeout) {
    furi_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        uart_pio_tx_wait_idle();
        return true;
    }
    //Todo: implement timeout
    UNUSED(timeout);
    uart_tx_wait_blocking(furi_hal_serial_resources[handle->id].periph);

    return true;
}

void furi_hal_serial_tx_non_blocking(FuriHalSerialHandle* handle, uint8_t data) {
    furi_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return;
    }
    uart_get_hw(furi_hal_serial_resources[handle->id].periph)->dr = data;
}

bool furi_hal_serial_tx_ready(FuriHalSerialHandle* handle) {
    furi_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return true;
    }
    return uart_is_writable(furi_hal_serial_resources[handle->id].periph);
}

bool furi_hal_serial_rx_available(FuriHalSerialHandle* handle) {
    furi_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return false;
    }
    return uart_is_readable(furi_hal_serial_resources[handle->id].periph);
}

uint8_t furi_hal_serial_rx(FuriHalSerialHandle* handle) {
    furi_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        furi_crash();
    }
    uint8_t data = (uint8_t)uart_get_hw(furi_hal_serial_resources[handle->id].periph)->dr;
    return data;
}

// Called from the UART interrupt
size_t __not_in_flash_func(furi_hal_serial_rx_data_non_blocking)(FuriHalSerialHandle* handle, uint8_t* data, size_t data_size) {
    furi_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return 0;
    }
    uart_inst_t* periph = furi_hal_serial[handle->id]->periph_ptr;
    size_t received = 0;
    while(received < data_size && uart_is_readable(periph)) {
        data[received++] = (uint8_t)uart_get_hw(periph)->dr;
    }
    return received;
}

void furi_hal_serial_async_rx_start(FuriHalSerialHandle* handle, bool report_errors) {
    furi_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return;
    }
    const FuriHalSerialResources* resources = &furi_hal_serial_resources[handle->id];
    uart_inst_t* periph = resources->periph;

    FuriHalSerial* serial = furi_hal_serial[handle->id];
    furi_check(serial);
    furi_check(serial->rx_callback);

    FURI_CRITICAL_ENTER();
    hw_set_bits(&uart_get_hw(periph)->imsc, UART_UARTIMSC_RXIM_BITS | UART_UARTIMSC_RTIM_BITS);

    // Enable error interrupts if requested
    hw_write_masked(
        &uart_get_hw(periph)->imsc,
        (bool_to_bit(report_errors) << UART_UARTIMSC_OEIM_LSB) | (bool_to_bit(report_errors) << UART_UARTIMSC_BEIM_LSB) |
            (bool_to_bit(report_errors) << UART_UARTIMSC_PEIM_LSB) | (bool_to_bit(report_errors) << UART_UARTIMSC_FEIM_LSB),
        (UART_UARTIMSC_OEIM_BITS | UART_UARTIMSC_BEIM_BITS | UART_UARTIMSC_PEIM_BITS | UART_UARTIMSC_FEIM_BITS));

    uint32_t rx_threshold = 0b010; // Interrupt when the RX FIFO is half full, 16 of its 32 bytes
    hw_write_masked(&uart_get_hw(periph)->ifls, (rx_threshold) << UART_UARTIFLS_RXIFLSEL_LSB, UART_UARTIFLS_RXIFLSEL_BITS);
    FURI_CRITICAL_EXIT();
}

void furi_hal_serial_async_rx_stop(FuriHalSerialHandle* handle) {
    furi_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return;
    }
    const FuriHalSerialResources* resources = &furi_hal_serial_resources[handle->id];
    uart_inst_t* periph = resources->periph;

    hw_clear_bits(
        &uart_get_hw(periph)->imsc,
        UART_UARTIMSC_RXIM_BITS | UART_UARTIMSC_RTIM_BITS | UART_UARTIMSC_OEIM_BITS | UART_UARTIMSC_BEIM_BITS | UART_UARTIMSC_PEIM_BITS |
            UART_UARTIMSC_FEIM_BITS);
}

void furi_hal_serial_async_tx_start(FuriHalSerialHandle* handle) {
    furi_check(handle);
    furi_check(handle->id != FuriHalSerialIdUartPio);
    FuriHalSerial* serial = furi_hal_serial[handle->id];
    furi_check(serial);
    furi_check(serial->tx_callback);
    const FuriHalSerialResources* resources = &furi_hal_serial_resources[handle->id];

    // Together, so that the interrupt never sees one without the other
    FURI_CRITICAL_ENTER();
    const bool was_active = serial->tx_active;
    serial->tx_active = true;
    hw_set_bits(&uart_get_hw(resources->periph)->imsc, UART_UARTIMSC_TXIM_BITS);
    FURI_CRITICAL_EXIT();

    // The FIFO raises its interrupt only when its level falls through the threshold, which an idle FIFO never does.
    // While active, the FIFO is full or a pend is already waiting, and either brings the next interrupt.
    if(!was_active) furi_hal_interrupt_set_pending(resources->irq);
}

void furi_hal_serial_dma_tx(FuriHalSerialHandle* handle, const uint8_t* buffer, size_t buffer_size) {
    furi_check(handle);
    UNUSED(buffer);
    UNUSED(buffer_size);

    // Not implemented
}

void furi_hal_serial_dma_rx_start(FuriHalSerialHandle* handle, uint8_t* buffer, size_t buffer_size) {
    furi_check(handle);
    furi_check(buffer);
    furi_check(buffer_size);

    // Not implemented
}

void furi_hal_serial_dma_rx_stop(FuriHalSerialHandle* handle) {
    furi_check(handle);

    // Not implemented
}

void furi_hal_serial_clear(FuriHalSerialHandle* handle) {
    furi_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return;
    }
    uart_inst_t* periph = furi_hal_serial_resources[handle->id].periph;

    // Wait until TX is complete
    uart_tx_wait_blocking(periph);
    // Clear RX buffer
    while(uart_is_readable(periph)) {
        volatile uint8_t dummy = uart_get_hw(periph)->dr;
        UNUSED(dummy);
    }
}

const GpioPin* furi_hal_serial_gpio_get_pin(FuriHalSerialHandle* handle, FuriHalSerialPin pin) {
    furi_hal_serial_check(handle);
    return furi_hal_serial_resources[handle->id].gpio[pin];
}

void furi_hal_serial_set_config(
    FuriHalSerialHandle* handle,
    FuriHalSerialConfigDataBits data_bits,
    FuriHalSerialConfigParity parity,
    FuriHalSerialConfigStopBits stop_bits) {
    furi_hal_serial_check(handle);

    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return;
    }

    uint32_t data_width = 8;
    uint32_t parity_mode = UART_PARITY_NONE;
    uint32_t stop_bits_mode = 1;
    bool is_enabled = furi_hal_serial_is_enabled(handle);

    switch(data_bits) {
    case FuriHalSerialConfigDataBits5:
        data_width = 5;
        break;
    case FuriHalSerialConfigDataBits6:
        data_width = 6;
        break;
    case FuriHalSerialConfigDataBits7:
        data_width = 7;
        break;
    case FuriHalSerialConfigDataBits8:
        data_width = 8;
        break;
    default:
        furi_crash("Serial: Invalid data bits");
        break;
    }

    switch(parity) {
    case FuriHalSerialConfigParityNone:
        parity_mode = UART_PARITY_NONE;
        break;
    case FuriHalSerialConfigParityEven:
        parity_mode = UART_PARITY_EVEN;
        break;
    case FuriHalSerialConfigParityOdd:
        parity_mode = UART_PARITY_ODD;
        break;
    default:
        furi_crash("Serial: Invalid parity");
        break;
    }

    switch(stop_bits) {
    case FuriHalSerialConfigStopBits_1:
        stop_bits_mode = 1;
        break;
    case FuriHalSerialConfigStopBits_2:
        stop_bits_mode = 2;
        break;
    default:
        furi_crash("Serial: Invalid stop bits");
        break;
    }

    if(is_enabled) {
        furi_hal_serial_suspend(handle);
    }

    uart_set_format(furi_hal_serial[handle->id]->periph_ptr, data_width, stop_bits_mode, parity_mode);

    if(is_enabled) {
        furi_hal_serial_resume(handle);
    }
}

inline bool furi_hal_serial_is_enabled(FuriHalSerialHandle* handle) {
    furi_hal_serial_check(handle);
    if(handle->id == FuriHalSerialIdUartPio) {
        // Not supported
        return true;
    }
    return uart_is_enabled(furi_hal_serial[handle->id]->periph_ptr);
}
