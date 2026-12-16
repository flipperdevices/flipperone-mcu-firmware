/**
 * @file furi_hal_config.h
 * Configuration of Furi HAL for this target
 */

#pragma once

// ================================
// furi_hal_interrupt configuration
// ================================

/**
 * @brief The list of all interrupts on this platform
 */
typedef enum {
    // Timer IRQs
    FuriHalInterruptIdTimer0Irq0,
    FuriHalInterruptIdTimer0Irq1,
    FuriHalInterruptIdTimer0Irq2,
    FuriHalInterruptIdTimer0Irq3,
    FuriHalInterruptIdTimer1Irq0,
    FuriHalInterruptIdTimer1Irq1,
    FuriHalInterruptIdTimer1Irq2,
    FuriHalInterruptIdTimer1Irq3,
    // PWM IRQs
    FuriHalInterruptIdPwmWrap0,
    FuriHalInterruptIdPwmWrap1,
    // DMA IRQs
    FuriHalInterruptIdDmaChannel0,
    FuriHalInterruptIdDmaChannel1,
    FuriHalInterruptIdDmaChannel2,
    FuriHalInterruptIdDmaChannel3,
    // USBCTRL
    FuriHalInterruptIdUsbCtrl,
    // PIO0
    FuriHalInterruptIdPio0Irq0,
    FuriHalInterruptIdPio0Irq1,
    // PIO1
    FuriHalInterruptIdPio1Irq0,
    FuriHalInterruptIdPio1Irq1,
    // PIO2
    FuriHalInterruptIdPio2Irq0,
    FuriHalInterruptIdPio2Irq1,
    // IO_BANK0
    FuriHalInterruptIdIoBank0,
    FuriHalInterruptIdIoBank0Ns,
    // IO_QSPI
    FuriHalInterruptIdIoQspi,
    FuriHalInterruptIdIoQspiNs,
    // SIO
    FuriHalInterruptIdSioFifo,
    FuriHalInterruptIdSioBell,
    FuriHalInterruptIdSioFifoNs,
    FuriHalInterruptIdSioBellNs,
    FuriHalInterruptIdSioMtimecmp,
    // CLOCKS
    FuriHalInterruptIdClocks,
    // SPI
    FuriHalInterruptIdSpi0,
    FuriHalInterruptIdSpi1,
    // UART
    FuriHalInterruptIdUart0,
    FuriHalInterruptIdUart1,
    // ADC
    FuriHalInterruptIdAdcFifo,
    // I2C
    FuriHalInterruptIdI2c0,
    FuriHalInterruptIdI2c1,
    // OTP
    FuriHalInterruptIdOtp,
    // TRNG
    FuriHalInterruptIdTrng,
    // PROC CTI
    FuriHalInterruptIdProc0Cti,
    FuriHalInterruptIdProc1Cti,
    // PLL
    FuriHalInterruptIdPllSys,
    FuriHalInterruptIdPllUsb,
    // POWMAN
    FuriHalInterruptIdPowmanPow,
    FuriHalInterruptIdPowmanTimer,
    // SPARE IRQs
    FuriHalInterruptIdSpareIrq0,
    FuriHalInterruptIdSpareIrq1,
    FuriHalInterruptIdSpareIrq2,
    FuriHalInterruptIdSpareIrq3,
    FuriHalInterruptIdSpareIrq4,
    FuriHalInterruptIdSpareIrq5,

    // Service value
    FuriHalInterruptIdMax,
} FuriHalInterruptId;

// ==============================
// furi_hal_handoff configuration
// ==============================

/**
 * @brief The list of all boot modes of this platform
 */
typedef enum {
    FuriHalHandoffBootModeNormal,
} FuriHalHandoffBootMode;

// =============================
// furi_hal_serial configuration
// =============================

#define FURI_HAL_SERIAL_AVAILABLE

/**
 * @brief The list of all UART channels on this platform
 */
typedef enum {
    FuriHalSerialIdUart0,
    FuriHalSerialIdUart1,
    FuriHalSerialIdUartPio,
    
    FuriHalSerialIdMax,
} FuriHalSerialId;

// ==============================
// furi_hal_usb_cdc configuration
// ==============================

#define FURI_HAL_USB_CDC_AVAILABLE
