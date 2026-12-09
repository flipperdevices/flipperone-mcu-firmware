/**
 * @file furi_hal_serial.h
 *
 * Serial HAL API
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include <furi_hal_serial_types.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Serial hardware flow control modes */
typedef enum {
    FuriHalSerialHwFlowControlNone, /**< Do not use any hardware flow control */
    FuriHalSerialHwFlowControlRts, /**< Use the Request to send (RTS) signal only */
    FuriHalSerialHwFlowControlCts, /**< Use the Clear to send (CTS) signal only */
    FuriHalSerialHwFlowControlRtsCts, /**< Use both RTS and CTS signals */
} FuriHalSerialHwFlowControl;

/** Serial RX events */
typedef enum {
    FuriHalSerialRxEventData = (1 << 0), /**< Data: new data available */
    FuriHalSerialRxEventIdle = (1 << 1), /**< Idle: bus idle detected */
    FuriHalSerialRxEventFrameError = (1 << 2), /**< Framing Error: incorrect frame detected */
    FuriHalSerialRxEventBreakError = (1 << 3), /**< Break Error: break condition detected */
    FuriHalSerialRxEventParityError = (1 << 4), /**< Parity Error: incorrect parity detected */
    FuriHalSerialRxEventOverrunError = (1 << 5), /**< Overrun Error: no space for received data */
} FuriHalSerialRxEvent;

/**
 * Receive callback function type. Called from the interrupt; it must read the RX FIFO empty, or the interrupt
 * stays raised and the callback runs again and again.
 *
 * @param handle Pointer to the serial handle.
 * @param event Bitmask of occurred events.
 * @param context Pointer to the context object.
 */
typedef void (*FuriHalSerialRxCallback)(
    FuriHalSerialHandle* handle,
    FuriHalSerialRxEvent event,
    void* context);

/**
 * Transmit callback function type: gives interrupt-driven transmission its next byte.
 * Called from the interrupt.
 *
 * @param handle Pointer to the serial handle.
 * @param byte Where to put the byte.
 * @param context Pointer to the context object.
 * @returns true if a byte was put, false if there is nothing to send; then the calls stop until
 *          furi_hal_serial_async_tx_start().
 */
typedef bool (*FuriHalSerialTxCallback)(FuriHalSerialHandle* handle, uint8_t* byte, void* context);

/**
 * Initialize the serial interface.
 *
 * @param handle Pointer to the serial handle.
 * @param baud_rate Baud rate.
 *      @arg min: 10UL
 *      @arg max: 7800000UL
 */
void furi_hal_serial_init(FuriHalSerialHandle* handle, uint32_t baud_rate);

/**
 * Deinitialize the serial interface.
 *
 * @param handle Pointer to the serial handle.
 */
void furi_hal_serial_deinit(FuriHalSerialHandle* handle);

/**
 * Suspend the serial interface.
 * @param handle Pointer to the serial handle.
 */
void furi_hal_serial_suspend(FuriHalSerialHandle* handle);

/**
 * Resume the serial interface.
 * @param handle Pointer to the serial handle.
 */
void furi_hal_serial_resume(FuriHalSerialHandle* handle);

/**
 * @brief Determine whether a certain baud rate is supported
 *
 * @param      handle  Serial handle
 * @param      baud_rate Baud rate to be checked
 * @returns    true if baud rate is supported, false otherwise.
 */
bool furi_hal_serial_is_baud_rate_supported(FuriHalSerialHandle* handle, uint32_t baud_rate);

/**
 * Get the baud rate for the serial interface.
 * @param handle Pointer to the serial handle.
 * @returns Baud rate.
 */
uint32_t furi_hal_serial_get_baud_rate(FuriHalSerialHandle* handle);

/**
 * Set the baud rate for the serial interface.
 *
 * @param handle Pointer to the serial handle.
 * @param baud_rate Baud rate.
 *      @arg min: 10UL
 *      @arg max: 7800000UL
 */
void furi_hal_serial_set_baud_rate(FuriHalSerialHandle* handle, uint32_t baud_rate);

/**
 * Set the hardware flow control mode for the serial interface.
 *
 * @param handle Pointer to the serial handle.
 * @param flow_control Flow control mode.
 */
void furi_hal_serial_set_hw_flow_control(
    FuriHalSerialHandle* handle,
    FuriHalSerialHwFlowControl flow_control);

/**
 * Set the callback functions for the serial interface. Stops interrupt-driven receiving and transmitting;
 * start them again with furi_hal_serial_async_rx_start() and furi_hal_serial_async_tx_start().
 *
 * @param handle Pointer to the serial handle.
 * @param tx_callback Pointer to the transmit callback function.
 * @param rx_callback Pointer to the receive callback function.
 * @param context Pointer to the context object.
 */
void furi_hal_serial_set_callback(
    FuriHalSerialHandle* handle,
    FuriHalSerialTxCallback tx_callback,
    FuriHalSerialRxCallback rx_callback,
    void* context);

/* Blocking API */

/**
 * Put data into the UART transmit FIFO buffer
 *
 * @param handle Pointer to the serial handle.
 * @param buffer Pointer to the data buffer.
 * @param buffer_size Size of the data buffer.
 * @param timeout Timeout in milliseconds, or `FuriWaitForever`.
 * 
 * @return Number of bytes put into the buffer within the specified timeout
 */
size_t furi_hal_serial_tx(
    FuriHalSerialHandle* handle,
    const uint8_t* buffer,
    size_t buffer_size,
    uint32_t timeout);

/**
 * Wait for the UART transmit FIFO buffer to empty, meaning all bytes have been
 * transmitted
 *
 * @param handle Pointer to the serial handle.
 * @param timeout Timeout in milliseconds.
 * @returns true if the transmission was complete within the timeout, false otherwise
 */
bool furi_hal_serial_tx_wait_complete(FuriHalSerialHandle* handle, uint32_t timeout);

/**
 * Transmit without waiting on a stalled peripheral: gives up when the transmitter
 * accepts no byte for `stall_timeout_us`. Safe with interrupts off.
 *
 * @param handle Pointer to the serial handle.
 * @param buffer Pointer to the data buffer.
 * @param buffer_size Size of the data buffer.
 * @param stall_timeout_us How long the transmitter may accept nothing.
 *
 * @return Number of bytes accepted by the transmitter
 */
size_t furi_hal_serial_tx_bounded(FuriHalSerialHandle* handle, const uint8_t* buffer, size_t buffer_size, uint32_t stall_timeout_us);

/**
 * Wait for all bytes to leave the wire, giving up when the transmitter advances no
 * byte for `stall_timeout_us`. Safe with interrupts off.
 *
 * @param handle Pointer to the serial handle.
 * @param stall_timeout_us How long the transmitter may accept nothing.
 * @returns true if the transmission completed within the bound
 */
bool furi_hal_serial_tx_wait_complete_bounded(FuriHalSerialHandle* handle, uint32_t stall_timeout_us);

/**
 * Put a single byte into the UART transmit FIFO buffer without blocking.
 *
 * @param handle Pointer to the serial handle.
 * @param data The byte to be transmitted.
 */
void furi_hal_serial_tx_non_blocking(FuriHalSerialHandle* handle, uint8_t data);

/**
 * Determine whether the UART transmit FIFO buffer is ready to accept new data.
 *
 * @param handle Pointer to the serial handle.
 * @returns true if the transmit buffer is ready, false otherwise.
 */
bool furi_hal_serial_tx_ready(FuriHalSerialHandle* handle);

/**
 * Determine whether there is received data ready for reading.
 *
 * @param handle Pointer to the serial handle.
 * @returns true if there is data ready to be read, false otherwise.
 */
bool furi_hal_serial_rx_available(FuriHalSerialHandle* handle);

/**
 * Read the next received data character.
 *
 * @param handle Pointer to the serial handle.
 * @returns the value of the first available received character.
 */
uint8_t furi_hal_serial_rx(FuriHalSerialHandle* handle);

/* Interrupt-based asynchronous API */

/**
 * Read available received data characters without blocking.
 *
 * @param handle Pointer to the serial handle.
 * @param data Pointer to the data buffer.
 * @param data_size Size of the data buffer.
 * @returns Number of bytes read into the buffer.
 */
size_t furi_hal_serial_rx_data_non_blocking(FuriHalSerialHandle* handle, uint8_t* data, size_t data_size);

/**
 * Start receiving in interrupt-driven mode. Needs a receive callback from furi_hal_serial_set_callback().
 *
 * @param handle Pointer to the serial handle.
 * @param report_errors Enable error events if set to true, do not enable otherwise.
 */
void furi_hal_serial_async_rx_start(FuriHalSerialHandle* handle, bool report_errors);

/**
 * Stop receiving in interrupt-driven mode. Transmission and the interrupt handler stay as they are.
 *
 * @param handle Pointer to the serial handle.
 */
void furi_hal_serial_async_rx_stop(FuriHalSerialHandle* handle);

/**
 * Start transmitting in interrupt-driven mode: the transmit callback is called from the interrupt for one byte
 * after another until it returns false. Call it whenever there is new data to send; calling it while
 * transmitting is harmless. Can be called from a thread, or from an interrupt of a priority not above the UART
 * one: a higher one could start transmission just before the UART interrupt stops it, and the start would be lost.
 *
 * @param handle Pointer to the serial handle.
 */
void furi_hal_serial_async_tx_start(FuriHalSerialHandle* handle);

/* DMA-based asynchronous API */

/**
 * Transmit data over the serial interface using DMA.
 *
 * @param handle Pointer to the serial handle.
 * @param buffer Pointer to the data buffer.
 * @param buffer_size Size of the data buffer.
 */
void furi_hal_serial_dma_tx(FuriHalSerialHandle* handle, const uint8_t* buffer, size_t buffer_size);

/**
 * Start receiving in DMA mode.
 *
 * @note In this mode, the receive event will only be generated once the whole buffer has been filled.
 *
 * @param handle Pointer to the serial handle.
 * @param buffer Pointer to the receive buffer (must be allocated and of appropriate size).
 * @param buffer_size Size of the receive buffer.
 */
void furi_hal_serial_dma_rx_start(FuriHalSerialHandle* handle, uint8_t* buffer, size_t buffer_size);

/**
 * Stop receiving in DMA mode.
 *
 * @param handle Pointer to the serial handle.
 */
void furi_hal_serial_dma_rx_stop(FuriHalSerialHandle* handle);

/* Misc functions */

/**
 * Clear pending characters in (a) specified direction(s).
 *
 * @param handle Pointer to the serial handle.
 */
void furi_hal_serial_clear(FuriHalSerialHandle* handle);

/**
 * Set serial framing configuration.
 *
 * @param handle Pointer to the serial handle.
 * @param data_bits Number of data bits.
 * @param parity Parity configuration.
 * @param stop_bits Number of stop bits.
 */
void furi_hal_serial_set_config(
    FuriHalSerialHandle* handle,
    FuriHalSerialConfigDataBits data_bits,
    FuriHalSerialConfigParity parity,
    FuriHalSerialConfigStopBits stop_bits);

#ifdef __cplusplus
}
#endif
