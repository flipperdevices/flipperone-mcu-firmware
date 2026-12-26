#include <furi_hal_i2c_config.h>

const FuriHalI2cMasterBus furi_hal_i2c_master_buses[] = {
    {"control", &furi_hal_i2c_handle_control},
    {"main", &furi_hal_i2c_handle_main},
};
const size_t furi_hal_i2c_master_buses_count = COUNT_OF(furi_hal_i2c_master_buses);
