#include <furi_hal_i2c_config.h>
#include <furi_hal_i2c_config_i.h>
#include <furi_hal_resources.h>
#include <drivers/i2c_master_pio/pio_i2c.h>

#define FURI_HAL_I2C_CONFIG_MAIN_BAUDRATE 400000

static int furi_hal_i2c_bus_pio_read_blocking(void* instance, uint8_t addr, uint8_t* rxbuf, uint len, bool nostop, absolute_time_t until) {
    return pio_i2c_read_blocking(instance, addr, rxbuf, len, nostop, until);
}

static int furi_hal_i2c_bus_pio_write_blocking(void* instance, uint8_t addr, const uint8_t* src, size_t len, bool nostop, absolute_time_t until) {
    return pio_i2c_write_blocking(instance, addr, src, len, nostop, until);
}

FuriHalI2cBus furi_hal_i2c_bus_main = {
    .data = NULL,
    .name = "PIO I2C",
    .sda = &gpio_i2c_main_sda,
    .scl = &gpio_i2c_main_scl,
    .mode = FuriHalI2cModeMaster,
    .api =
        {.event = furi_hal_i2c_bus_common_event,
         .master =
             {
                 .read_blocking = furi_hal_i2c_bus_pio_read_blocking,
                 .write_blocking = furi_hal_i2c_bus_pio_write_blocking,
             }},
};

void furi_hal_i2c_bus_handle_main_event(const FuriHalI2cBusHandle* handle, FuriHalI2cBusHandleEvent event) {
    UNUSED(handle);

    if(event == FuriHalI2cBusHandleEventActivate) {
        furi_assert(handle->bus->data == NULL);
        handle->bus->data = pio_i2c_init(handle->bus->sda, handle->bus->scl, FURI_HAL_I2C_CONFIG_MAIN_BAUDRATE);
    } else if(event == FuriHalI2cBusHandleEventDeactivate) {
        furi_assert(handle->bus->data != NULL);
        pio_i2c_deinit(handle->bus->data);
        handle->bus->data = NULL;
    }
}

const FuriHalI2cBusHandle furi_hal_i2c_handle_main = {
    .bus = &furi_hal_i2c_bus_main,
    .callback = furi_hal_i2c_bus_handle_main_event,
};
