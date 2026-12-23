/** @file
 * Configuration of the UCSI PPM core: PDO lists and their helpers, product identity, policy hooks and capability claims.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#include "ucsi_ppm_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UCSI_PPM_MAX_PDOS 7

typedef uint32_t UcsiPpmPdo;

typedef struct {
    UcsiPpmPdo pdos[UCSI_PPM_MAX_PDOS];
    uint8_t count;
} UcsiPpmPdoList;

UcsiPpmPdo ucsi_ppm_pdo_fixed_source(
    uint16_t voltage_mv,
    uint16_t max_current_ma,
    bool dual_role_power,
    bool unconstrained_power,
    bool usb_comms,
    bool dual_role_data);

UcsiPpmPdo ucsi_ppm_pdo_fixed_sink(
    uint16_t voltage_mv,
    uint16_t max_current_ma,
    bool dual_role_power,
    bool higher_capability,
    bool unconstrained_power,
    bool usb_comms,
    bool dual_role_data);

/** Whether a PDO, of either direction, is a Fixed Supply one. The voltage
 * and current accessors below are meaningful only when this says so. */
bool ucsi_ppm_pdo_is_fixed(UcsiPpmPdo pdo);
uint16_t ucsi_ppm_pdo_fixed_voltage_mv(UcsiPpmPdo pdo);
uint16_t ucsi_ppm_pdo_fixed_current_ma(UcsiPpmPdo pdo);

/** The product's say on a PDO list the OPM wants to install with SET_PDOS
 * (docs/ucsi-commands.md §7), source_caps when `source`, sink_caps otherwise.
 * The core has checked the shape already: 1..7 Fixed PDOs, the first at 5 V.
 * Return false to refuse: the command fails with PPM Policy Conflict and
 * nothing changes. Optional; NULL takes any well-formed list, which lets a
 * host advertise what the hardware cannot deliver. */
typedef bool (*UcsiPpmPdosAcceptFn)(void* ctx, bool source, const UcsiPpmPdoList* pdos);

/** Switches the sink path, our draw from the partner's VBUS, on or off: UCSI
 * SET_SINK_PATH (docs/ucsi-commands.md §7). Called for the command only
 * while attached as a sink, and off only when has_alt_power says we survive
 * it. Return false if the hardware cannot do it; the command then fails with
 * Set Sink Path Rejected. Optional; NULL makes the command Not Supported.
 * The core switches it back on at detach and PPM_RESET. */
typedef bool (*UcsiPpmSinkPathSetFn)(void* ctx, bool enable);

/** VBUS as the product measures it (its charger's ADC), mV: what tells
 * vSafe0V (up to 0.8 V) where the port controller's comparator, in 0.42 V
 * steps, cannot. False when it could not be read. Called from the worker while
 * no frame is due, before our supply goes on. */
typedef bool (*UcsiPpmVbusReadMvFn)(void* ctx, uint16_t* mv);

typedef enum {
    UcsiPpmCcModeRpOnly,
    UcsiPpmCcModeRdOnly,
    UcsiPpmCcModeDrp,
    UcsiPpmCcModeDisabled,
} UcsiPpmCcOperationMode;

typedef enum {
    UcsiPpmDrpFirstSrc,
    UcsiPpmDrpFirstSnk,
} UcsiPpmDrpFirstRole;

typedef enum {
    UcsiPpmRpCurrentUsbDefault,
    UcsiPpmRpCurrent1A5,
    UcsiPpmRpCurrent3A,
} UcsiPpmRpCurrent;

/** Who we are on the wire: the identity of Source_Capabilities_Extended (PD
 * R3.2 Table 6.50, bytes 0..9). An answer to Discover_Identity, NAKed today,
 * would have to carry the same values. */
typedef struct {
    uint16_t vid; /**< USB-IF assigned Vendor ID; init refuses 0. */
    uint16_t pid; /**< Vendor assigned Product ID; init refuses 0. */
    uint32_t xid; /**< USB-IF assigned per product, 0 without a certification. */
    uint8_t fw_version;
    uint8_t hw_version;
} UcsiPpmProductIdentity;

typedef struct {
    void* hal_ctx;

    UcsiPpmTimeMsFn time_ms;
    /** Optional. */
    UcsiPpmIrqAgeUsFn irq_age_us;
    UcsiPpmAlertFn alert;
    UcsiPpmI2cReadFn i2c_read;
    UcsiPpmI2cWriteFn i2c_write;
    /** Optional. i2c_write for a frame that must not start late: with the
     * bus taken, however long that was, and time_ms at or past deadline_ms,
     * nothing is written and the answer is UcsiPpmStatusBusy. Without it
     * the wait for the bus is not bounded by the deadline. */
    UcsiPpmI2cWriteByFn i2c_write_by;
    /** Optional. */
    UcsiPpmI2cWriteReadFn i2c_write_read;
    UcsiPpmVbusSourceFn gpio_write_vbus_source;
    /** Optional. */
    UcsiPpmVbusSourcePrepareFn vbus_source_prepare;
    UcsiPpmPowerSupplySetFn power_supply_set;
    UcsiPpmHasAltPowerFn has_alt_power;
    /** Optional. */
    UcsiPpmSinkLimitsFn sink_limits;
    /** Optional. */
    UcsiPpmPdosAcceptFn pdos_accept;
    /** Optional. */
    UcsiPpmSinkPathSetFn sink_path_set;

    /** Optional. */
    UcsiPpmGpioReadFn gpio_read_fusb302_int;
    /** Optional. */
    UcsiPpmVbusDischargeFn gpio_write_vbus_discharge;
    /** Optional. */
    UcsiPpmVbusReadMvFn vbus_read_mv;
    /** How old vbus_read_mv's answer may be, ms: an ADC that converts its
     * channels in turn holds each one's last value for up to a round. */
    uint16_t vbus_read_age_ms;
    /** Optional. */
    UcsiPpmLogFn log;
    /** Optional: spares the bus reads made only to be logged. Without it
     * every line is taken as printed. */
    UcsiPpmLogEnabledFn log_enabled;

    uint8_t fusb302_i2c_addr;

    UcsiPpmCcOperationMode initial_cc_operation_mode;
    UcsiPpmDrpFirstRole drp_advertise_first;
    UcsiPpmRpCurrent source_rp_current;

    UcsiPpmPdoList source_caps;
    UcsiPpmPdoList sink_caps;
    /** As a sink, the voltage to Request when the source offers it with at
     * least the current our sink_caps entry at it asks for; 0 picks the most
     * power. See docs/policy-engine.md §2. */
    uint16_t sink_preferred_mv;
    /** The least input current limit the product can hold as a sink, mA, a
     * multiple of 10; 0 for none. A sink PDO under it, configured or set by SET_PDOS, and a
     * SET_POWER_LEVEL current under it are refused; a source that offers
     * less is asked for what it offers with Capability Mismatch. */
    uint16_t sink_min_current_ma;
    /** The step our supply sets its current limit in, mA: a multiple of the
     * PDO's 10 mA, or 0 for 10 mA itself. A SET_POWER_LEVEL current cap is
     * rounded down to it, and every Fixed source current, configured or set
     * by SET_PDOS, must be a multiple of it. */
    uint16_t source_current_step_ma;
    /** How long our supply takes to settle at a new voltage once
     * power_supply_set has returned, ms. PS_RDY goes no earlier, whatever
     * the comparator reads: its window is wider than the PDO's tolerance. */
    uint16_t source_supply_settle_ms;

    UcsiPpmProductIdentity identity;

    bool supports_disabled_state;
    bool supports_battery_charging;
    bool supports_usb_pd;
    bool supports_typec_current;
    bool power_source_ac;
    bool power_source_other;
    bool power_source_vbus;

    bool supports_set_ccom;
    bool supports_alt_mode_details;
    bool supports_alt_mode_override;
    bool supports_pdo_details;
    bool supports_cable_details;
    bool supports_external_supply_notif;
    bool supports_pd_reset_notif;
    bool supports_get_pd_message;
    bool supports_get_attention_vdo;
    bool supports_fw_update_request;
    bool supports_negotiated_pl_notif;
    bool supports_security_request;
    bool supports_set_retimer_mode;
    bool supports_chunking;

    bool connector_usb2_capable;
    bool connector_usb3_capable;
} UcsiPpmConfig;

#ifdef __cplusplus
}
#endif
