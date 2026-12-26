/** @file
 * The board's I/O expander: the buttons.
 */
#pragma once
#include <stdint.h>
#include <toolbox/furi_callback.h>
#include <furi_hal_resources.h>

typedef enum {
    FuriBspDeviceExpanderControl = (1 << 0),
} FuriBspDevice;

#ifdef __cplusplus
extern "C" {
#endif

void furi_bsp_expander_init(void);

/** @param[out] device The expanders that are initialized, may be NULL. */
bool furi_bsp_expander_is_initialized(FuriBspDevice* device);

/** @return InputKey bits of the pressed buttons. */
uint16_t furi_bsp_expander_control_read_buttons(void);

void furi_bsp_expander_control_attach_buttons_callback(FuriCallback callback, void* context);

#ifdef __cplusplus
}
#endif
