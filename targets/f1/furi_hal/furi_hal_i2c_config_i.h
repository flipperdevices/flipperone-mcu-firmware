/**
 * @file furi_hal_i2c_config_i.h
 * Shared between the bus definitions: furi_hal_i2c_config.c and furi_hal_i2c_config_main.c.
 */
#pragma once

#include <furi_hal_i2c_types.h>

#define FURI_HAL_I2C_CONFIG_I2C_TIMINGS_100   100000
#define FURI_HAL_I2C_CONFIG_I2C_TIMINGS_400   400000
#define FURI_HAL_I2C_CONFIG_I2C_TIMINGS_1000  1000000
#define FURI_HAL_I2C_CONFIG_I2C_SLAVE_ADDRESS 0x69

/** Mutex handling every bus shares: init, deinit, lock and unlock */
void furi_hal_i2c_bus_common_event(FuriHalI2cBus* bus, FuriHalI2cBusEvent event);
