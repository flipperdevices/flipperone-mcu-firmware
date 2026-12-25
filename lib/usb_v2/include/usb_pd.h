/** @file
 * USB-C PD / UCSI PPM service around the UcsiPpm core (lib/usb). It owns the
 * worker thread, the FUSB302 I2C traffic and interrupt, and every timer; the
 * integrator supplies policy (PDO lists, CC mode, identity) and the power path
 * (VBUS source, supply). See lib/usb/docs/integration.md.
 *
 * @warning No other FUSB302 user may run beside this library.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>

#include <furi.h>
#include <furi_hal_gpio.h>
#include <furi_hal_i2c_types.h>

#include <ucsi_ppm.h>
#include <ucsi_ppm_config.h>

#ifdef __cplusplus
extern "C" {
#endif

/** UCSI 3.0 Table 4-1 register file layout. */
#define USB_PD_UCSI_OFFSET_VERSION     0u
#define USB_PD_UCSI_SIZE_VERSION       3u
#define USB_PD_UCSI_OFFSET_CCI         4u
#define USB_PD_UCSI_SIZE_CCI           4u
#define USB_PD_UCSI_OFFSET_CONTROL     8u
#define USB_PD_UCSI_SIZE_CONTROL       8u
#define USB_PD_UCSI_OFFSET_MESSAGE_IN  16u
#define USB_PD_UCSI_SIZE_MESSAGE_IN    255u
#define USB_PD_UCSI_OFFSET_MESSAGE_OUT 272u
#define USB_PD_UCSI_SIZE_MESSAGE_OUT   255u
#define USB_PD_UCSI_REGFILE_SIZE       528u

typedef struct UsbPd UsbPd;

/** Events on usb_pd_get_pubsub(). Subscribers run on the worker thread: keep
 * them short. */
typedef enum {
    UsbPdEventTypeConnectorStateChanged,
    UsbPdEventTypeContractChanged,
} UsbPdEventType;

typedef struct {
    UsbPdEventType type;
    UcsiPpmConnectorState connector_state;
    UcsiPpmContractInfo contract;
} UsbPdEvent;

/** Start or stop sourcing VBUS. Worker thread. Return false when the supply
 * could not be started, leaving it off: the port then goes through Error
 * Recovery. A refused stop is asked again until it takes. */
typedef bool (*UsbPdVbusSourceFn)(void* context, bool enable);

/** What vbus_source_set(true) needs written first. Called before the port's
 * last look at VBUS and CC, so that only the switch itself comes after it;
 * vbus_source_set(true) may not follow. False fails the switch-on, as a false
 * from vbus_source_set(true) does. Worker thread. */
typedef bool (*UsbPdVbusSourcePrepareFn)(void* context);

/** Switch the VBUS discharge path. On while VBUS drains to vSafe0V after
 * vbus_source_set(false) in a source-to-sink PR_Swap or a Hard Reset as
 * source, off once VBUS is low or the wait gave up. Worker thread. Return
 * false when the switch did not take: it is asked again, and
 * vbus_source_set(true) is not called until an off takes. */
typedef bool (*UsbPdVbusDischargeFn)(void* context, bool enable);

/** Read VBUS as the product measures it (the charger's ADC), in mV. Tells
 * vSafe0V (up to 0.8 V) where the FUSB302 comparator, in 0.42 V steps, cannot:
 * without it a port held at 0.6 V by a sink's leakage never gets our supply.
 * False when it could not be read, taken as VBUS not at vSafe0V. Worker
 * thread, before vbus_source_set(true) and while VBUS drains, when no frame
 * is due. */
typedef bool (*UsbPdVbusReadMvFn)(void* context, uint16_t* mv);

/** Program the source supply. Worker thread. Return false on failure: the
 * Accept is already out, so the link is Hard Reset at once.
 *
 * PS_RDY goes source_supply_settle_ms after the call returns true, once the
 * FUSB302 comparator sees VBUS at the requested voltage. */
typedef bool (*UsbPdPowerSupplySetFn)(void* context, uint16_t voltage_mv, uint16_t current_limit_ma);

/** Whether the device has a power source other than VBUS (battery, DC jack).
 * NULL means no. Worker thread. */
typedef bool (*UsbPdHasAltPowerFn)(void* context);

/** What we may draw from the partner as a sink: the current, the voltage it
 * is for and where it comes from (UcsiPpmSinkLimits). Worker thread, only
 * when the set changes.
 *
 * Apply it to the input limits of whatever charges from VBUS: a charger left
 * at its own maximum browns the source out mid-negotiation and the link gets
 * Hard Reset. A lower current is owed within tSnkStdby of an Accept; call
 * usb_pd_notify_sink_limits_applied() with the set's seq once it is in
 * force. */
typedef void (*UsbPdSinkLimitsFn)(void* context, const UcsiPpmSinkLimits* limits);

/** Accept or refuse a PDO list the OPM installs with UCSI SET_PDOS: `source`
 * for source_caps, else sink_caps. The core has already checked the shape
 * (1 to 7 Fixed PDOs, the first at 5 V); check the hardware limits here.
 * False fails the command with PPM Policy Conflict and changes nothing. NULL
 * accepts any well-formed list. Worker thread. */
typedef bool (*UsbPdPdosAcceptFn)(void* context, bool source, const UcsiPpmPdoList* pdos);

/** Switch our draw from the partner's VBUS: UCSI SET_SINK_PATH. Called only
 * while attached as a sink, off only when has_alt_power is true, and back on
 * by the core at detach. False fails the command with Set Sink Path Rejected.
 * NULL makes the command Not Supported. Worker thread. */
typedef bool (*UsbPdSinkPathSetFn)(void* context, bool enable);

/** UCSI alert to the OPM: CCI has news. Worker thread, after the image is
 * refreshed, so CCI can be served from inside the callback. */
typedef void (*UsbPdUcsiAlertFn)(void* context);

/** Critical section around the UCSI register file image, taken by the
 * worker's refresh and doorbell copy and by usb_pd_ucsi_read() and
 * usb_pd_ucsi_write(), so a reader it masks sees whole fields. NULL means
 * FURI_CRITICAL. A transport whose reader runs above FURI_CRITICAL (an I2C
 * slave ISR reading usb_pd_ucsi_image()) supplies a lock that masks it. Must
 * work from ISR context. */
typedef uint32_t (*UsbPdUcsiLockFn)(void* context);
typedef void (*UsbPdUcsiUnlockFn)(void* context, uint32_t state);

typedef struct {
    /** NULL: the main bus. */
    const FuriHalI2cBusHandle* i2c_bus;
    /** 0: 0x22. */
    uint8_t fusb302_i2c_addr;
    /** FUSB302 INT_N, configured as an input with a pull-up, falling edge.
     * NULL: polling only, phy_poll_period_ms must be non-zero. */
    const GpioPin* irq_gpio;

    /** Period of the lost-IRQ poll of the FUSB302 interrupt registers, in
     * ms. 0 disables it. */
    uint32_t phy_poll_period_ms;
    /** 0: 2048 bytes. */
    uint32_t thread_stack_size;

    void* callback_context;
    /** Required. */
    UsbPdVbusSourceFn vbus_source_set;
    /** Optional. */
    UsbPdVbusSourcePrepareFn vbus_source_prepare;
    /** Optional. */
    UsbPdVbusDischargeFn vbus_discharge_set;
    /** Optional. */
    UsbPdVbusReadMvFn vbus_read_mv;
    /** How old vbus_read_mv's answer may be, ms: an ADC converting its
     * channels in turn holds each one's value for up to a round. A reading
     * counts only once VBUS has been under vSafe0V on the comparator that
     * long, and a PR_Swap's limit to switch on grows by it. */
    uint16_t vbus_read_age_ms;
    /** Required. */
    UsbPdPowerSupplySetFn power_supply_set;
    /** Optional. */
    UsbPdHasAltPowerFn has_alt_power;
    /** Optional but strongly advised. */
    UsbPdSinkLimitsFn sink_limits_set;
    /** Optional. */
    UsbPdPdosAcceptFn pdos_accept;
    /** Optional. */
    UsbPdSinkPathSetFn sink_path_set;
    /** Optional. */
    UsbPdUcsiAlertFn ucsi_alert;
    /** Optional, with ucsi_unlock. */
    UsbPdUcsiLockFn ucsi_lock;
    UsbPdUcsiUnlockFn ucsi_unlock;

    UcsiPpmCcOperationMode cc_operation_mode;
    UcsiPpmDrpFirstRole drp_advertise_first;
    UcsiPpmRpCurrent source_rp_current;
    /** First PDO must be Fixed 5 V. */
    UcsiPpmPdoList source_caps;
    /** First PDO must be Fixed 5 V. */
    UcsiPpmPdoList sink_caps;
    /** As a sink, the voltage to Request when offered at the full current of
     * our sink_caps entry at it; otherwise, or with 0, the most power. */
    uint16_t sink_preferred_mv;
    /** The least input current limit the product can hold as a sink, mA; 0
     * for none. Sink currents a host sets under it are refused. */
    uint16_t sink_min_current_ma;
    /** The step the supply's current limit is set in, mA; 0 for the PDO's
     * own 10 mA. A host's current cap is rounded down to it, and every Fixed
     * source_caps current must be a multiple of it. */
    uint16_t source_current_step_ma;
    /** How long the supply takes to settle after power_supply_set returns,
     * ms; PS_RDY goes no earlier. */
    uint16_t source_supply_settle_ms;
    /** Required: VID and PID must be non-zero, which the defaults are not. */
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
} UsbPdConfig;

/** Fills every field with a working default. The caller still provides the
 * required callbacks and the identity. */
void usb_pd_config_init_default(UsbPdConfig* config);

/** Nothing runs and no callback is called before usb_pd_start, so the caller
 * can store the instance and subscribe to its pubsub first. */
UsbPd* usb_pd_alloc(const UsbPdConfig* config);

/** Start the worker and bring up the FUSB302. Blocks until that is done.
 * @return false if the bring-up failed (I2C error, config the core refuses):
 * usb_pd_free is all that is left to call. */
bool usb_pd_start(UsbPd* instance);

/** Stop the worker and free everything; blocks until the thread has joined.
 * An attached partner is fine: the chip is left with open terminations. */
void usb_pd_free(UsbPd* instance);

/** Delivers UsbPdEvent. */
FuriPubSub* usb_pd_get_pubsub(UsbPd* instance);

/** Log a product line. On the worker thread, where the UsbPdConfig callbacks
 * and pubsub subscribers run, the line is held until the tick is over: a
 * line costs the better part of a millisecond. From any other thread, or
 * with a NULL instance, it is logged at once. */
void usb_pd_log(UsbPd* instance, FuriLogLevel level, const char* tag, const char* fmt, ...) __attribute__((__format__(__printf__, 4, 5)));

/** Thread-safe snapshot, taken after every tick. */
UcsiPpmConnectorState usb_pd_get_connector_state(UsbPd* instance);

/** Thread-safe snapshot, taken after every tick.
 * @return true if an explicit PD contract is in place. */
bool usb_pd_get_contract(UsbPd* instance, UcsiPpmContractInfo* out);

/** Read the UCSI register file image. CONTROL and MESSAGE_OUT read back what
 * the OPM wrote. ISR-safe, non-blocking.
 * @return false if [offset, offset+length) is outside the register file. */
bool usb_pd_ucsi_read(UsbPd* instance, uint16_t offset, uint16_t length, uint8_t* data);

/** The image itself, USB_PD_UCSI_REGFILE_SIZE bytes, valid for the life of
 * the instance, for a transport that serves reads straight from memory. Only
 * a reader that ucsi_lock masks sees whole fields, see UsbPdUcsiLockFn. */
const volatile uint8_t* usb_pd_ucsi_image(const UsbPd* instance);

/** Store an OPM write in the image. ISR-safe, non-blocking, any chunks down
 * to single bytes. A write covering the last byte of CONTROL (offset 15) is
 * the doorbell: the worker then hands MESSAGE_OUT and CONTROL to the core.
 * The OPM must not write a new command before CCI reports the previous one
 * completed.
 * @return false if a non-empty write is not entirely inside CONTROL or
 *         MESSAGE_OUT. */
bool usb_pd_ucsi_write(UsbPd* instance, uint16_t offset, uint16_t length, const uint8_t* data);

/** Reset the PPM: the out-of-band equivalent of PPM_RESET, which cannot
 * collide with a host command in flight. Drops any contract, re-inits the
 * FUSB302 and zeroes the PPM-owned fields bar VERSION. Non-blocking: runs on
 * the worker. No UCSI alert is raised; an attached partner is published as a
 * detach. */
void usb_pd_reset(UsbPd* instance);

/** The sink limits set `seq` is in force (UsbPdSinkLimitsFn). Any thread. */
void usb_pd_notify_sink_limits_applied(UsbPd* instance, uint32_t seq);

#ifdef __cplusplus
}
#endif
