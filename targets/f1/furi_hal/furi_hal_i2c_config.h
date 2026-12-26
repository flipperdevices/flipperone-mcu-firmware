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

typedef struct {
    const char* name;
    const FuriHalI2cBusHandle* handle;
} FuriHalI2cMasterBus;

/** The buses the MCU is the master of, in furi_hal_i2c_buses.c of the target */
extern const FuriHalI2cMasterBus furi_hal_i2c_master_buses[];
extern const size_t furi_hal_i2c_master_buses_count;

#ifdef __cplusplus
}
#endif
