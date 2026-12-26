/** @file
 * Handles of the board's I2C buses.
 */
#pragma once

#include <furi_hal_i2c_types.h>

#ifdef __cplusplus
extern "C" {
#endif

extern const FuriHalI2cBusHandle furi_hal_i2c_handle_control;

extern const FuriHalI2cBusHandle furi_hal_i2c_handle_main;

extern const FuriHalI2cBusHandle furi_hal_i2c_handle_cpu;

#ifdef __cplusplus
}
#endif
