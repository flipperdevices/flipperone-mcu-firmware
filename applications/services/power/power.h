/** @file
 * Power service: battery, charger and power meter, auto power off.
 */
#pragma once
#include <furi.h>
#include <drivers/bq2579x/bq2579x_reg.h>
#include <drivers/bq2579x/bq2579x_helper.h>
#include <drivers/bq28z620/bq28z620_reg.h>
#include <toolbox/furi_callback.h>

#define RECORD_POWER "power"

typedef struct Power Power;

/** Rails the device feeds out to its ports */
typedef enum {
    PowerOutputGpio5v0,
    PowerOutputGpio3v3,
    PowerOutputUpPorts, /**< USB-A and USB-C2 5V */
    PowerOutputCount,
} PowerOutput;

typedef enum {
    PowerChargeStateDischarging,
    PowerChargeStateCharging,
    PowerChargeStateCharged,
} PowerChargeState;

typedef enum {
    PowerBatteryTypeThanksunA2 = 0x00,
    PowerBatteryTypeCount,
} PowerBatteryType;

/** The battery pack the gauge reports, and the calibration data the pack carries */
typedef struct {
    PowerBatteryType battery_type;
    uint8_t calibration_major;
    uint8_t calibration_minor;
} PowerBatteryInfo;

typedef enum {
    PowerDeviceIna219 = (1 << 0),
    PowerDeviceBq2579x = (1 << 1),
    PowerDeviceBq28z620 = (1 << 2),
    PowerDeviceAllInit = (PowerDeviceIna219 | PowerDeviceBq2579x | PowerDeviceBq28z620),
} PowerDevice;

#ifdef __cplusplus
extern "C" {
#endif
FuriPubSub* power_get_pubsub(Power* power);

bool power_is_device_initialized(Power* instance, PowerDevice* device);

float_t power_ina219_get_voltage_v(Power* instance);
float_t power_ina219_get_current_a(Power* instance);
float_t power_ina219_get_power_w(Power* instance);
float_t power_ina219_get_shunt_voltage_mv(Power* instance);

bool power_bq2579x_reset_config(Power* instance);
bool power_bq2579x_set_power_switch(Power* instance, Bq2579xPowerSwitch power_switch);
bool power_bq2579x_get_ibus_ma(Power* instance, int16_t* ibus);
bool power_bq2579x_get_ibat_ma(Power* instance, int16_t* ibat);
bool power_bq2579x_get_vbus_mv(Power* instance, uint16_t* vbus);
bool power_bq2579x_get_vbat_mv(Power* instance, uint16_t* vbat);
bool power_bq2579x_get_vsys_mv(Power* instance, uint16_t* vsys);
bool power_bq2579x_get_charger_temperature(Power* instance, float* temperature);
bool power_bq2579x_get_temperature_battery_celsius(Power* instance, float* temperature);
bool power_bq2579x_get_input_current_limit_ma(Power* instance, uint16_t* input_current_limit);
bool power_bq2579x_set_input_current_limit_ma(Power* instance, uint16_t input_current_limit);
bool power_bq2579x_get_charge_voltage_limit_ma(Power* instance, uint16_t* charge_voltage_limit);
bool power_bq2579x_set_charge_voltage_limit_ma(Power* instance, uint16_t charge_voltage_limit);
bool power_bq2579x_get_charge_current_limit_ma(Power* instance, uint16_t* charge_current_limit);
bool power_bq2579x_set_charge_current_limit_ma(Power* instance, uint16_t charge_current_limit);
bool power_bq2579x_charge_enable(Power* instance, bool enable);
bool power_bq2579x_charge_is_enabled(Power* instance, bool* enabled);
bool power_bq2579x_get_charger_status(Power* instance, Bq2579xChargerStatusReg* status);
bool power_bq2579x_get_charger_fault(Power* instance, Bq2579xFaultStatusReg* fault);
bool power_bq2579x_get_charger_irq_flags(Power* instance, Bq2579xChargerFlagReg* irq_flags);
bool power_bq2579x_adc_enable(Power* instance, bool enable);
bool power_bq2579x_watchdog_reset(Power* instance);
bool power_bq2579x_get_ico_current_limit_ma(Power* instance, uint16_t* ico_current_limit);
bool power_bq2579x_set_otg_params(Power* instance, uint16_t voltage_mv, uint16_t current_ma);
bool power_bq2579x_otg_enable(Power* instance, bool enable);
bool power_bq2579x_usb_is_connected(Power* instance, bool* usb_connected);

/** VINDPM read-back, see bq2579x_get_input_voltage_limit_mv(). */
bool power_bq2579x_get_input_voltage_limit_mv(Power* instance, uint16_t* input_voltage_limit);
/** VINDPM, see bq2579x_set_input_voltage_limit_mv() — must follow the PD
 * contract voltage, the hardware default only ever matches vSafe5V. */
bool power_bq2579x_set_input_voltage_limit_mv(Power* instance, uint16_t input_voltage_limit);

/** Input Current Optimization, see bq2579x_ico_enable(). Enable it only for a
 * source whose real capability we cannot know — with a PD contract or a
 * Type-C Rp advertisement the limit is already exact and probing past it
 * browns the source out. */
bool power_bq2579x_ico_enable(Power* instance, bool enable);

/** VBUS 6 kΩ pull-down, see bq2579x_vbus_pulldown_enable(). Used by the PD
 * stack to bleed VBUS to vSafe0V after OTG goes off in a PR_Swap; off at all
 * other times. */
bool power_bq2579x_vbus_pulldown_enable(Power* instance, bool enable);

/** OTG overcurrent (IINDPM/IOTG) callback. Runs in the BQ2579X IRQ worker thread — keep it short. */
void power_bq2579x_set_otg_overcurrent_callback(Power* instance, FuriCallback callback, void* context);

bool power_bq28z620_get_control_status(Power* instance, Bq28z620StdCmdControlStatusRegBits* control_status);
bool power_bq28z620_get_time_to_empty(Power* instance, uint16_t* time_to_empty);
bool power_bq28z620_get_temperature(Power* instance, float* temperature);
bool power_bq28z620_get_voltage(Power* instance, float* voltage);
bool power_bq28z620_get_battery_status(Power* instance, Bq28z620StdCmdBatteryStatusRegBits* battery_status);
bool power_bq28z620_get_current(Power* instance, int16_t* current);
bool power_bq28z620_get_remaining_capacity(Power* instance, uint16_t* remaining_capacity);
bool power_bq28z620_get_full_charge_capacity(Power* instance, uint16_t* full_charge_capacity);
bool power_bq28z620_get_average_current(Power* instance, int16_t* average_current);
bool power_bq28z620_get_average_time_to_empty(Power* instance, uint16_t* average_time_to_empty);
bool power_bq28z620_get_average_time_to_full(Power* instance, uint16_t* average_time_to_full);
bool power_bq28z620_get_standby_current(Power* instance, int16_t* standby_current);
bool power_bq28z620_get_standby_time_to_empty(Power* instance, uint16_t* standby_time_to_empty);
bool power_bq28z620_get_max_load_current(Power* instance, int16_t* max_load_current);
bool power_bq28z620_get_max_load_time_to_empty(Power* instance, uint16_t* max_load_time_to_empty);
bool power_bq28z620_get_average_power(Power* instance, int16_t* average_power);
bool power_bq28z620_get_internal_temperature(Power* instance, float* internal_temperature);
bool power_bq28z620_get_cycle_count(Power* instance, uint16_t* cycle_count);
bool power_bq28z620_get_relative_state_of_charge(Power* instance, uint8_t* relative_state_of_charge);
bool power_bq28z620_get_state_of_health(Power* instance, uint8_t* state_of_health);
bool power_bq28z620_get_charging_voltage(Power* instance, float* charging_voltage);
bool power_bq28z620_get_charging_current(Power* instance, int16_t* charging_current);
bool power_bq28z620_get_design_capacity(Power* instance, uint16_t* design_capacity);

/** Switch the whole device off; false when the charger did not take it.
 * It stays on while external power keeps the system up. */
bool power_off(Power* instance);

/** The battery charge in percent, read once when the service started with
 * the host off; false when it is not known. */
bool power_get_battery_charge(Power* instance, uint8_t* percent);

/** The battery info from the gauge, read once when the service started with
 * the host off; false when it is not known or not valid. */
bool power_get_battery_info(Power* instance, PowerBatteryInfo* info);

/** Name of a battery type code, NULL for an unknown one */
const char* power_battery_type_name(PowerBatteryType battery_type);

/** Power off after time_s without a key press or a touch: 0 never, at most
 * an hour. Kept in NVM. */
void power_auto_off_set_time(Power* instance, uint32_t time_s);

uint32_t power_auto_off_get_time(Power* instance);

/** While held the countdown stops, on release it starts over. The host holds
 * it while it is powered. */
void power_auto_off_hold(Power* instance, bool hold);

/** Seconds until the auto power off, rounded up; false when not counting down. */
bool power_auto_off_get_remaining(Power* instance, uint32_t* remaining_s);

/** Switch an output now and keep it in NVM. Only with the host off: false,
 * nothing kept, while the host drives the expander or when the switch failed.
 * A failed NVM write still switches it, until a reset. */
bool power_output_set_enabled(Power* instance, PowerOutput output, bool enabled);

/** The kept state, not the pin */
bool power_output_is_enabled(Power* instance, PowerOutput output);

/** Apply the kept outputs after an expander reset; nothing while the host drives
 * the expander. */
void power_output_restore(Power* instance);

/** The host takes the expander: let go of the up ports rail the outputs hold.
 * The host calls it before each expander reset; restore takes the rail again. */
void power_output_hand_over(Power* instance);

/** False when the charger did not answer */
bool power_get_charge_state(Power* instance, PowerChargeState* state);

#ifdef __cplusplus
}
#endif
