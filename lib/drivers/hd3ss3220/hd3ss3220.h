#pragma once

#include <furi_hal_i2c_types.h>
#include <furi_hal_gpio.h>
#include "hd3ss3220_reg.h"

#define HD3SS3220_ADDRESS 0x47

typedef struct Hd3ss3220 Hd3ss3220;
typedef void (*Hd3ss3220CallbackInput)(void* context);

typedef struct {
    uint8_t connect_status; /**< Connection Status register, 0x08 */
    uint8_t control; /**< Connection Status and Control register, 0x09 */
} Hd3ss3220Connection;

typedef enum {
    Hd3ss3220StatusUnknown = 0,
    Hd3ss3220StatusOk = 1,
    Hd3ss3220StatusError = -1,
    Hd3ss3220StatusTimeout = -2,
} Hd3ss3220Status;

#ifdef __cplusplus
extern "C" {
#endif

Hd3ss3220* hd3ss3220_init(const FuriHalI2cBusHandle* i2c_handle, uint8_t address, const GpioPin* pin_interrupt);
void hd3ss3220_deinit(Hd3ss3220* instance);
void hd3ss3220_set_input_callback(Hd3ss3220* instance, Hd3ss3220CallbackInput callback, void* context);

/** Read the Connection Status and Control registers.
 * @return Hd3ss3220StatusOk when both registers were read */
Hd3ss3220Status hd3ss3220_read_connection(Hd3ss3220* instance, Hd3ss3220Connection* connection);

/** True when the connection registers report an attached state, an active cable or an accessory. */
bool hd3ss3220_connection_is_attached(const Hd3ss3220Connection* connection);

#ifdef __cplusplus
}
#endif
