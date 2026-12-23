#pragma once

#include <furi_hal_otp.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// furi_hal_otp_rows.c: rows and page locks

void furi_hal_otp_rows_init(void);

// Serialises bootrom OTP calls; a block write holds it across its checks and writes. Recursive.
void furi_hal_otp_acquire(void);
void furi_hal_otp_release(void);

// A run of ECC rows and the values they are to hold
typedef struct {
    uint16_t row;
    uint16_t count;
    const uint16_t* values;
} FuriHalOtpRows;

FuriHalOtpRows furi_hal_otp_rows_slice(FuriHalOtpRows rows, uint16_t first, uint16_t count);

typedef enum {
    FuriHalOtpScanFits, // Every row is blank, holds its value, or holds part of it from a write cut short
    FuriHalOtpScanOther, // A row holds other data
    FuriHalOtpScanReadFailed,
} FuriHalOtpScan;

FuriHalOtpScan furi_hal_otp_rows_scan(FuriHalOtpRows rows);

typedef enum {
    FuriHalOtpMatchYes, // Every row reads as its value through ECC
    FuriHalOtpMatchNo,
    FuriHalOtpMatchReadFailed,
} FuriHalOtpMatch;

// For the checks before a write, where a read failure must not pass for a mismatch
FuriHalOtpMatch furi_hal_otp_rows_compare(FuriHalOtpRows rows);

// Whether every row reads as its value through ECC. False if OTP cannot be read.
bool furi_hal_otp_rows_match(FuriHalOtpRows rows);

bool furi_hal_otp_rows_write(FuriHalOtpRows rows);

// Writes again the rows that read right only through ECC correction.
// False unless every row holds its value exactly afterwards.
bool furi_hal_otp_rows_finish(FuriHalOtpRows rows);

bool furi_hal_otp_read_ecc(uint16_t row, void* data, size_t size);

// A row stored three times: each bit is the majority of its copies, as the bootrom reads it
bool furi_hal_otp_read_copies(uint16_t row, uint32_t* value);

// Sets bits in all three copies of a row
bool furi_hal_otp_write_copies(uint16_t row, uint32_t bits);

bool furi_hal_otp_pages_lock(uint16_t row, uint16_t count);
bool furi_hal_otp_pages_locked(uint16_t row, uint16_t count);

// furi_hal_otp_boot.c: the USB white label and the BOOTSEL LED

#define FURI_HAL_OTP_BOARD_ID_SIZE 19 // "F65535B65535C65535" and a NUL

void furi_hal_otp_board_id(const FuriHalOtpBlock1Data* block1, char board_id[FURI_HAL_OTP_BOARD_ID_SIZE]);

FuriHalOtpScan furi_hal_otp_white_label_scan(const char* board_id);

// Whether the white label is written for this board id: its rows hold it and the bootrom uses it
bool furi_hal_otp_white_label_written(const char* board_id);

// Writes, finishes and locks the white label
bool furi_hal_otp_white_label_write(const char* board_id);

FuriHalOtpScan furi_hal_otp_bootsel_led_scan(void);

// Writes the LED config, then sets its enable flag
bool furi_hal_otp_bootsel_led_write(void);
