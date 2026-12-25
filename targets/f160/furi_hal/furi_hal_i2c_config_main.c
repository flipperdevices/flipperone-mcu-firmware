#include <furi_hal_i2c_config.h>
#include <furi_hal_i2c_config_i.h>
#include <pico/error.h>

// Main bus: this board has none. Every transfer fails at once and no pin is touched,
// so the drivers that probe it (charger, gauge, PD, USB-C mux) find nothing.

static int furi_hal_i2c_bus_null_read_blocking(void* instance, uint8_t addr, uint8_t* rxbuf, uint len, bool nostop, absolute_time_t until) {
    UNUSED(instance);
    UNUSED(addr);
    UNUSED(rxbuf);
    UNUSED(len);
    UNUSED(nostop);
    UNUSED(until);
    return PICO_ERROR_GENERIC;
}

static int furi_hal_i2c_bus_null_write_blocking(void* instance, uint8_t addr, const uint8_t* src, size_t len, bool nostop, absolute_time_t until) {
    UNUSED(instance);
    UNUSED(addr);
    UNUSED(src);
    UNUSED(len);
    UNUSED(nostop);
    UNUSED(until);
    return PICO_ERROR_GENERIC;
}

FuriHalI2cBus furi_hal_i2c_bus_main = {
    .data = NULL,
    .name = "None",
    .sda = NULL,
    .scl = NULL,
    .mode = FuriHalI2cModeMaster,
    .api =
        {.event = furi_hal_i2c_bus_common_event,
         .master =
             {
                 .read_blocking = furi_hal_i2c_bus_null_read_blocking,
                 .write_blocking = furi_hal_i2c_bus_null_write_blocking,
             }},
};

static void furi_hal_i2c_bus_handle_main_event(const FuriHalI2cBusHandle* handle, FuriHalI2cBusHandleEvent event) {
    UNUSED(handle);
    UNUSED(event);
}

const FuriHalI2cBusHandle furi_hal_i2c_handle_main = {
    .bus = &furi_hal_i2c_bus_main,
    .callback = furi_hal_i2c_bus_handle_main_event,
};

void furi_hal_i2c_init_main(void) {
    furi_hal_i2c_bus_main.api.event(&furi_hal_i2c_bus_main, FuriHalI2cBusEventInit);
}

void furi_hal_i2c_deinit_main(void) {
    furi_hal_i2c_bus_main.api.event(&furi_hal_i2c_bus_main, FuriHalI2cBusEventDeinit);
}
