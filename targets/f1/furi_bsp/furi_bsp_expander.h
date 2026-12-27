/**
 * @file furi_bsp_expander.h
 * The board's I/O expanders: buttons, status LED power, host and port power lines.
 */

#pragma once
#include <stdint.h>
#include <toolbox/furi_callback.h>
#include <furi_hal_resources.h>

/** Who drives the main expander: the MCU, or the CPU (Linux) while the host is powered */
typedef enum {
    FuriBspControlExpanderMainMcu,
    FuriBspControlExpanderMainCpu,
} FuriBspControlExpanderMain;

typedef enum {
    FuriBspDeviceExpanderControl = (1 << 0),
    FuriBspDeviceExpanderMain = (1 << 1),
    FuriBspDeviceAllInit = (FuriBspDeviceExpanderControl | FuriBspDeviceExpanderMain),
} FuriBspDevice;

#ifdef __cplusplus
extern "C" {
#endif

/** Init all expander related hardware
 */
void furi_bsp_expander_init(void);

/** Check if expander hardware is initialized
 * @param device - pointer to store which expander(s) are initialized
 * @return bool - whether the requested expander(s) are initialized
 */
bool furi_bsp_expander_is_initialized(FuriBspDevice* device);

/** Returns the current state of buttons from the expander
 * @return uint16_t - bitmask of button states (InputKey)
 */
uint16_t furi_bsp_expander_control_read_buttons(void);

/** Attach a callback for button events
 * @param callback - function to call on button events
 * @param context - context to pass to the callback
 */
void furi_bsp_expander_control_attach_buttons_callback(FuriCallback callback, void* context);

/** Control power to status LED lines
 * @param led_mask - bitmask of LED lines to power on (StatusLedPower)
 */
void furi_bsp_expander_control_led_power(uint16_t led_mask);

/** Returns the current state of inputs from the main expander
 * @return uint16_t - bitmask of input states (InputExpMain)
 */
uint16_t furi_bsp_expander_main_read_input(void);

/** Control outputs on the main expander
 * @param output_mask - bitmask of outputs to set high (OutputExpMain)
 */
void furi_bsp_expander_main_write_output(uint16_t output_mask);

/** Returns the current state of outputs from the main expander
 * @return uint16_t - bitmask of output states (OutputExpMain)
 */
uint16_t furi_bsp_expander_main_read_output(void);

/** Set the outputs in mask to value under the expander's lock. A writer that
 * reads and writes in two steps can still overwrite it.
 * @return false when the expander did not answer; nothing written then
 */
bool furi_bsp_expander_main_modify_output(uint16_t mask, uint16_t value);

/** The inputs (InputExpMain) low when the interrupt thread last read them, with no
 * bus access: reading the input port would clear latched interrupts. */
InputExpMain furi_bsp_expander_main_get_low_inputs(void);

/** Control the main expander interrupt handler
 * @param control - whether to turn on or off the interrupt handler
 */
void furi_bsp_expander_main_set_control(FuriBspControlExpanderMain control);

/** Get the current state of the main expander interrupt handler
 * @return FuriBspControlExpanderMain - whether the interrupt handler is on or off
 */
FuriBspControlExpanderMain furi_bsp_expander_main_get_control_state(void);

/** Hold the up ports 5 V rail (USB ports, HDMI pull-ups, USB-C mux) on while it has users.
 * A running host holds it itself; a host power change drops it for a moment.
 * @return false when the rail could not be switched on; not counted then
 */
bool furi_bsp_expander_up_ports_power_acquire(void);

void furi_bsp_expander_up_ports_power_release(void);

/** Attach callbacks for main expander input events
 * @param callback - function to call on GPIO 5V0 fault events
 * @param context - context to pass to the callback
 */
void furi_bsp_expander_main_attach_gpio_5v0_flt_callback(FuriCallback callback, void* context);

/** Attach callbacks for main expander input events
 * @param callback - function to call on GPIO 3V3 fault events
 * @param context - context to pass to the callback
 */
void furi_bsp_expander_main_attach_gpio_3v3_flt_callback(FuriCallback callback, void* context);

/** Attach callbacks for main expander input events
 * @param callback - function to call on BQ2579xx interrupt events
 * @param context - context to pass to the callback
 */
void furi_bsp_expander_main_attach_bq2579x_callback(FuriCallback callback, void* context);

/** Attach callbacks for main expander input events
 * @param callback - function to call on FUSB302 interrupt events
 * @param context - context to pass to the callback
 */
void furi_bsp_expander_main_attach_fusb302_callback(FuriCallback callback, void* context);

/** Attach callbacks for main expander input events
 * @param callback - function to call on MUX VCONN fault events
 * @param context - context to pass to the callback
 */
void furi_bsp_expander_main_attach_mux_vconn_fault_callback(FuriCallback callback, void* context);

/** Attach callbacks for main expander input events
 * @param callback - function to call on Type-C Up SW PG events
 * @param context - context to pass to the callback
 */
void furi_bsp_expander_main_attach_type_c_up_sw_pg_callback(FuriCallback callback, void* context);

/** Attach callbacks for main expander input events
 * @param callback - function to call on Type-A Up SW PG events
 * @param context - context to pass to the callback
 */
void furi_bsp_expander_main_attach_type_a_up_sw_pg_callback(FuriCallback callback, void* context);

void furi_bsp_expander_main_reset(void);

#ifdef __cplusplus
}
#endif
