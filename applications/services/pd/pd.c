// USB-C Power Delivery service.
//
// Owns the PD/UCSI stack (lib/usb_v2) and everything product-specific about
// it: the power path (bq25792 OTG through the power service) and the Type-C
// policy below. The stack runs on its own thread, so this service's event
// loop exists for the request API — callers post a message and, when they
// need the result, wait on an api_lock.
//
// Exposing UCSI to an external OPM is NOT done here: this service only hands
// out the UsbPd handle via pd_get_usb_pd(), and the transport (i2c_negotiator)
// maps it into the intercom register space.

#include "pd.h"

#include <furi.h>
#include <api_lock.h>
#include <furi_hal_resources.h>
#include <furi_hal_usb.h>
#include <furi_hal_version.h>
#include <power/power.h>
#include <i2c_intercom/i2c_registers.h>

#define TAG "Pd"

#define PD_MAX_MESSAGES (8)

// Floor applied when the port grants nothing (detached, or sourcing). Low
// enough to be safe on any USB port, high enough to keep charging alive.
#define PD_SINK_MIN_INPUT_MA (100u)

// The most a PDO installed over UCSI SET_PDOS may promise: the ceilings the
// lists in pd_config_fill are built to. Sourcing is bounded by the product's
// 20 W source rating, sinking by the charger's input stage, both by the 3 A
// the connector is rated for, and no host gets to advertise past that.
#define PD_SOURCE_MAX_MV (9000u)
#define PD_SINK_MAX_MV   (20000u)
#define PD_PDO_MAX_MA    (3000u)

// VINDPM as a fraction of the contract voltage. The threshold has to sit low
// enough that the source's own ±5% tolerance plus the drop across cable and
// contacts never reaches it — tripping it needlessly throttles a healthy
// charger — and high enough that a source actually collapsing is caught long
// before it browns out. 85% clears both at every voltage we request.
#define PD_SINK_VINDPM_PERCENT (85u)
// Floor for the 5 V case, where 85% would land under the charger's own
// operating point. Matches what the hardware picks for itself at vSafe5V.
#define PD_SINK_VINDPM_MIN_MV  (4400u)

struct Pd {
    FuriEventLoop* event_loop;
    FuriMessageQueue* message_queue;

    Power* power;
    // NULL if the FUSB302 failed to come up. The service and its record
    // exist either way, so callers get an honest answer instead of blocking
    // forever on furi_record_open.
    UsbPd* usb_pd;

    FuriCallback ucsi_alert_callback;
    void* ucsi_alert_context;

    // Whether the battery could carry the device through losing VBUS.
    // Refreshed from the fuel gauge on this service's thread; read by the PD
    // stack from its worker, where a trip to the I2C bus is not welcome.
    FuriEventLoopTimer* alt_power_timer;
    volatile bool alt_power_ok;

    // The charger's input limits as the stack last decided them, applied by
    // this service's thread. Written on the UsbPd worker, read here, under
    // the critical section; one apply message is in the queue at a time, so
    // a value that changes twice before the thread gets to it is applied
    // once, at its latest, and never dropped.
    uint16_t input_limit_ma;
    bool input_limit_probe_allowed;
    uint16_t input_voltage_limit_mv;
    uint8_t input_limits_dirty; // PD_INPUT_LIMIT_* bits
    bool input_limits_queued;
};

typedef enum {
    PdMessageTypeResetConfig,
    PdMessageTypeApplyInputLimits,
} PdMessageType;

typedef struct {
    PdMessageType type;
    FuriApiLock lock;
    bool* result;
} PdMessage;

#define PD_INPUT_LIMIT_CURRENT (1u << 0)
#define PD_INPUT_LIMIT_VOLTAGE (1u << 1)

// --- UsbPd callbacks (UsbPd worker thread) ---------------------------------
//
// Logged through usb_pd_log: on the worker thread a line waits for the end
// of the tick instead of holding the PD engine on the UART.

static void pd_vbus_source_set(void* context, bool enable) {
    Pd* instance = context;
    // Logged on purpose: an OTG boost that comes up while a charger holds
    // VBUS fights it, and nothing else in the trace would show who asked.
    usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "vbus source %s", enable ? "on" : "off");
    if(enable) {
        // Start at vSafe5V; the partner's Request retunes us via pd_power_supply_set.
        if(!power_bq2579x_set_otg_params(instance->power, 5000, 1500)) {
            usb_pd_log(instance->usb_pd, FuriLogLevelWarn, TAG, "otg params 5V/1.5A failed");
        }
        if(!power_bq2579x_otg_enable(instance->power, true)) {
            usb_pd_log(instance->usb_pd, FuriLogLevelWarn, TAG, "otg enable failed");
        }
    } else {
        (void)power_bq2579x_otg_enable(instance->power, false);
    }
}

// Below this the battery is treated as unable to carry the device on its own.
// A connector reset itself is short (tErrorRecovery plus the partner's
// re-attach, well under a second), so this is a margin against the fuel
// gauge's accuracy near empty rather than a capacity budget.
#define PD_ALT_POWER_MIN_SOC_PERCENT (5u)

// How often the cached answer is refreshed. State of charge moves by a
// percent every few minutes at most, so this is generous; it exists so the
// value a reset is decided on is never older than one period.
#define PD_ALT_POWER_REFRESH_MS (10000u)

// Whether losing VBUS would leave the device powered. The PD stack asks this
// before a host-requested CONNECTOR_RESET while we sink from the partner
// (UCSI 3.0 §6.5.3, dead battery): the reset opens CC and the charger cuts
// VBUS, so the answer has to be a battery that is present and holds a
// usable charge. Presence is read off the fuel gauge having come up — the
// gauge sits inside the pack — and charge off its relative state of charge
// and its own Fully Discharged flag.
//
// Runs on this service's thread, on a timer: the reads block on the power
// service and the I2C bus, which must not happen on the PD worker, where the
// stack asks the question. Any read failure counts as no battery — refusing
// a reset is the safe way to be wrong.
static void pd_alt_power_refresh(void* context) {
    Pd* instance = context;

    bool ok = false;
    uint8_t soc = 0;
    bool fully_discharged = false;

    PowerDevice devices = 0;
    (void)power_is_device_initialized(instance->power, &devices);
    if(!(devices & PowerDeviceBq28z620)) {
        FURI_LOG_W(TAG, "alt power: no fuel gauge, assuming no battery");
    } else if(!power_bq28z620_get_relative_state_of_charge(instance->power, &soc)) {
        FURI_LOG_W(TAG, "alt power: soc read failed, assuming no battery");
    } else {
        Bq28z620StdCmdBatteryStatusRegBits status = {0};
        if(!power_bq28z620_get_battery_status(instance->power, &status)) {
            FURI_LOG_W(TAG, "alt power: battery status read failed, assuming no battery");
        } else {
            fully_discharged = status.fully_discharged;
            ok = soc >= PD_ALT_POWER_MIN_SOC_PERCENT && !fully_discharged;
        }
    }

    if(ok != instance->alt_power_ok) {
        FURI_LOG_I(TAG, "alt power: soc %u%%%s -> %s", soc, fully_discharged ? ", fully discharged" : "", ok ? "yes" : "no");
    }
    instance->alt_power_ok = ok;
}

// UsbPd worker thread, from inside a UCSI command. Only the cached flag: no
// bus, no blocking, nothing a PD timer could miss.
static bool pd_has_alt_power(void* context) {
    Pd* instance = context;
    return instance->alt_power_ok;
}

// UsbPd worker thread, from inside a UCSI command. Pure arithmetic on the
// list the OPM proposes, nothing touches the hardware here.
static bool pd_pdos_accept(void* context, bool source, const UcsiPpmPdoList* pdos) {
    Pd* instance = context;
    const uint16_t max_mv = source ? PD_SOURCE_MAX_MV : PD_SINK_MAX_MV;
    for(uint8_t i = 0; i < pdos->count; ++i) {
        const uint16_t mv = ucsi_ppm_pdo_fixed_voltage_mv(pdos->pdos[i]);
        const uint16_t ma = ucsi_ppm_pdo_fixed_current_ma(pdos->pdos[i]);
        if(mv > max_mv || ma > PD_PDO_MAX_MA) {
            usb_pd_log(
                instance->usb_pd,
                FuriLogLevelWarn,
                TAG,
                "%s pdo%u %u mV %u mA refused, the limit is %u mV %u mA",
                source ? "source" : "sink",
                i + 1u,
                mv,
                ma,
                max_mv,
                PD_PDO_MAX_MA);
            return false;
        }
    }
    return true;
}

// UsbPd worker thread, same as pd_vbus_source_set and with the same blocking
// trip to the power service. Only ever called between OTG going off and VBUS
// reaching vSafe0V, in a source→sink PR_Swap, when the partner is waiting on
// our PS_RDY, or in a Hard Reset as source, when the partner is reset and
// nothing on the bus needs servicing. The bq25792
// pull-down is 6 kΩ — ~0.8 mA at 5 V — so this helps a partner without a
// bleed of its own but is no substitute for one on large bulk capacitance.
static void pd_vbus_discharge_set(void* context, bool enable) {
    Pd* instance = context;
    usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "vbus discharge %s", enable ? "on" : "off");
    if(!power_bq2579x_vbus_pulldown_enable(instance->power, enable)) {
        usb_pd_log(instance->usb_pd, FuriLogLevelWarn, TAG, "vbus pull-down %s failed", enable ? "on" : "off");
    }
}

static bool pd_power_supply_set(void* context, uint16_t voltage_mv, uint16_t current_limit_ma) {
    Pd* instance = context;
    usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "supply %u mV %u mA", voltage_mv, current_limit_ma);
    if(!power_bq2579x_set_otg_params(instance->power, voltage_mv, current_limit_ma)) {
        usb_pd_log(instance->usb_pd, FuriLogLevelWarn, TAG, "otg params %umV/%umA failed", voltage_mv, current_limit_ma);
        return false;
    }
    return true;
}

// Asks the service thread to apply the input limits in the slots. One
// message at a time: while one is queued the slots are read when it runs,
// so a newer value only has to be in them. A queue full of reset requests,
// which never happens in practice, leaves the slots dirty for the next
// message of any kind to apply.
static void pd_queue_apply_input_limits(Pd* instance) {
    FURI_CRITICAL_ENTER();
    const bool queue = !instance->input_limits_queued;
    instance->input_limits_queued = true;
    FURI_CRITICAL_EXIT();
    if(!queue) return;

    const PdMessage msg = {.type = PdMessageTypeApplyInputLimits};
    if(furi_message_queue_put(instance->message_queue, &msg, 0) != FuriStatusOk) {
        usb_pd_log(instance->usb_pd, FuriLogLevelWarn, TAG, "input limits wait for the next message, queue full");
        FURI_CRITICAL_ENTER();
        instance->input_limits_queued = false;
        FURI_CRITICAL_EXIT();
    }
}

// Applies what the port allows us to draw to the charger's input limit.
//
// This closes the failure that dominated bring-up: bq25792 boots configured
// for its own maximum and starts optimizing input current the moment VBUS
// appears, roughly 190 ms in. PD negotiation lands in the same window, so
// whichever won the race decided the outcome — when the charger won it
// pulled the source below its Type-C advertisement, the BMC frames on CC
// arrived corrupted, and the source Hard Reset the connection.
static void pd_sink_current_limit_set(void* context, uint16_t current_ma, UcsiPpmSinkLimitSource source) {
    Pd* instance = context;

    // Input Current Optimization deliberately draws past the configured limit
    // until the source sags, to find what it can really deliver. That is only
    // acceptable once nobody is negotiating any more: a partner still in the
    // middle of PD sees the overdraw as a fault and Hard Resets the link, and
    // ICO starts the moment VBUS appears — long before a contract exists.
    const bool probe_allowed = source == UcsiPpmSinkLimitTypeCOnly;
    static const char* const source_names[] = {"none", "type-c Rp", "type-c only", "pd contract"};
    usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "input limit: %u mA (%s, ico %s)", current_ma, source_names[source], probe_allowed ? "on" : "off");

    // Runs on the PD worker thread, in the middle of PD event handling.
    // power_bq2579x_set_input_current_limit_ma() blocks on the power service
    // thread and then talks I2C on the same bus the FUSB302 is on, so calling
    // it from here stalls PD exactly when frames need servicing. Hand it to
    // our own thread instead and return immediately.
    FURI_CRITICAL_ENTER();
    // Never leave the charger above what the port grants;
    // PD_SINK_MIN_INPUT_MA keeps it alive when nothing is granted at all.
    instance->input_limit_ma = current_ma > 0u ? current_ma : PD_SINK_MIN_INPUT_MA;
    instance->input_limit_probe_allowed = probe_allowed;
    instance->input_limits_dirty |= PD_INPUT_LIMIT_CURRENT;
    FURI_CRITICAL_EXIT();
    pd_queue_apply_input_limits(instance);
}

// The host reads the UCSI register file straight out of the stack's image
// from the I2C slave ISR, which runs above FURI_CRITICAL: the image is
// updated under the register lock so the host never sees half a field.
static uint32_t pd_ucsi_lock(void* context) {
    UNUSED(context);
    return i2c_registers_lock();
}

static void pd_ucsi_unlock(void* context, uint32_t state) {
    UNUSED(context);
    i2c_registers_unlock(state);
}

static void pd_ucsi_alert(void* context) {
    Pd* instance = context;

    // Snapshot the pair so a concurrent pd_set_ucsi_alert_callback cannot
    // pair a new callback with a stale context.
    FURI_CRITICAL_ENTER();
    const FuriCallback callback = instance->ucsi_alert_callback;
    void* callback_context = instance->ucsi_alert_context;
    FURI_CRITICAL_EXIT();

    if(callback) {
        callback(callback_context);
    }
}

// --- observability ---------------------------------------------------------

static const char* pd_connector_state_str(UcsiPpmConnectorState state) {
    switch(state) {
    case UcsiPpmStateUnattached:
        return "Unattached";
    case UcsiPpmStateAttachWait:
        return "AttachWait";
    case UcsiPpmStateAttachedSrc:
        return "Attached.SRC";
    case UcsiPpmStateAttachedSnk:
        return "Attached.SNK";
    case UcsiPpmStateErrorRecovery:
        return "ErrorRecovery";
    case UcsiPpmStateDisabled:
        return "Disabled";
    }
    return "?";
}

// Runs on the UsbPd worker thread. The PD stack itself is silent, so this is
// the only place the connector's behaviour shows up in the log — keep it,
// bring-up on the host side is unreadable without it.
// Keeps VINDPM in step with the voltage we actually negotiated. The charger
// derives its own threshold from the VBUS present when the adapter appears,
// which is always vSafe5V, and never revisits it — so after a 15 V contract it
// would sit near 4.4 V and hold full input current while the source collapsed
// all the way down, instead of backing off. Equally important in the other
// direction: a threshold left at 12.75 V when the contract drops back to 5 V
// would trip immediately and cut input current to nothing.
static void pd_apply_contract_vindpm(Pd* instance, const UsbPdEvent* event) {
    // Only meaningful while we consume. Sourcing runs through OTG, where this
    // register does not participate.
    if(event->contract.contract_in_place && event->contract.is_source) return;

    uint32_t vindpm_mv = PD_SINK_VINDPM_MIN_MV;
    if(event->contract.contract_in_place) {
        vindpm_mv = ((uint32_t)event->contract.voltage_mv * PD_SINK_VINDPM_PERCENT) / 100u;
        if(vindpm_mv < PD_SINK_VINDPM_MIN_MV) vindpm_mv = PD_SINK_VINDPM_MIN_MV;
    }

    // Same reasoning as the input current limit: we are on the UsbPd worker
    // thread and the power service call blocks on I2C.
    FURI_CRITICAL_ENTER();
    instance->input_voltage_limit_mv = (uint16_t)vindpm_mv;
    instance->input_limits_dirty |= PD_INPUT_LIMIT_VOLTAGE;
    FURI_CRITICAL_EXIT();
    pd_queue_apply_input_limits(instance);
}

static void pd_usb_pd_event(const void* message, void* context) {
    Pd* instance = context;
    const UsbPdEvent* event = message;

    switch(event->type) {
    case UsbPdEventTypeConnectorStateChanged:
        usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "connector: %s", pd_connector_state_str(event->connector_state));
        break;
    case UsbPdEventTypeContractChanged:
        if(event->contract.contract_in_place) {
            usb_pd_log(
                instance->usb_pd,
                FuriLogLevelInfo,
                TAG,
                "contract: %u mV %u mA, we are %s/%s",
                event->contract.voltage_mv,
                event->contract.current_ma,
                event->contract.is_source ? "source" : "sink",
                event->contract.is_dfp ? "DFP" : "UFP");
        } else {
            usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "contract: dropped");
        }
        pd_apply_contract_vindpm(instance, event);
        break;
    }
}

// --- service thread --------------------------------------------------------

static bool pd_handle_reset_config(Pd* instance) {
    if(!instance->usb_pd) return false;
    usb_pd_reset(instance->usb_pd);
    return true;
}

// Service thread. Takes the dirty slots and applies them to the charger.
static void pd_apply_input_limits(Pd* instance) {
    FURI_CRITICAL_ENTER();
    const uint8_t dirty = instance->input_limits_dirty;
    const uint16_t limit_ma = instance->input_limit_ma;
    const bool probe_allowed = instance->input_limit_probe_allowed;
    const uint16_t vindpm_mv = instance->input_voltage_limit_mv;
    instance->input_limits_dirty = 0u;
    instance->input_limits_queued = false;
    FURI_CRITICAL_EXIT();

    if(dirty & PD_INPUT_LIMIT_CURRENT) {
        // Order matters on the way up: stop the optimizer before raising the
        // ceiling, so it cannot be mid-probe with the new number.
        if(!probe_allowed && !power_bq2579x_ico_enable(instance->power, false)) {
            FURI_LOG_W(TAG, "ico disable failed");
        }
        if(!power_bq2579x_set_input_current_limit_ma(instance->power, limit_ma)) {
            FURI_LOG_W(TAG, "input limit %u mA failed", limit_ma);
        }
        if(probe_allowed && !power_bq2579x_ico_enable(instance->power, true)) {
            FURI_LOG_W(TAG, "ico enable failed");
        }
        // No read-back here on purpose. Verifying what the charger ended up
        // with costs two more I2C transactions on the bus the FUSB302 shares,
        // issued from a blocking cross-thread call, and this path runs on every
        // contract change. That delay lands squarely inside PD negotiation: the
        // partner's request goes unserviced, its SenderResponseTimer expires and
        // it Soft_Resets, which drops the contract and brings us straight back
        // here. Diagnostics do not belong on a bus the protocol depends on.
    }
    if(dirty & PD_INPUT_LIMIT_VOLTAGE) {
        if(!power_bq2579x_set_input_voltage_limit_mv(instance->power, vindpm_mv)) {
            FURI_LOG_W(TAG, "vindpm %u mV failed", vindpm_mv);
        }
        // Same reasoning as above: no verification read on the shared bus.
    }
}

static void pd_message_queue_callback(FuriEventLoopObject* object, void* context) {
    Pd* instance = context;
    furi_assert(object == instance->message_queue);

    PdMessage msg;
    furi_check(furi_message_queue_get(instance->message_queue, &msg, 0) == FuriStatusOk);

    bool result = false;
    switch(msg.type) {
    case PdMessageTypeResetConfig:
        result = pd_handle_reset_config(instance);
        break;
    case PdMessageTypeApplyInputLimits:
        result = true;
        break;
    default:
        furi_crash("Invalid message type");
        break;
    }

    if(msg.result) {
        *msg.result = result;
    }
    if(msg.lock) {
        api_lock_unlock(msg.lock);
    }

    // After every message, not only the one that asked: the slots hold the
    // latest values whichever message got here first.
    pd_apply_input_limits(instance);
}

static void pd_send_message(Pd* instance, const PdMessage* message) {
    furi_check(furi_message_queue_put(instance->message_queue, message, FuriWaitForever) == FuriStatusOk);
    if(message->lock) {
        api_lock_wait_unlock_and_free(message->lock);
    }
}

// --- policy ----------------------------------------------------------------

// Everything the PD stack cannot know about the product: what we are willing
// to source, what we are willing to sink, and how the connector behaves.
// Policy is spelled out here in full even where it matches the library
// default — this is the one place that decides how the port behaves, and it
// should not silently change if a default in lib/usb_v2 ever does.
static void pd_config_fill(Pd* instance, UsbPdConfig* config) {
    usb_pd_config_init_default(config);

    config->callback_context = instance;
    config->vbus_source_set = pd_vbus_source_set;
    config->vbus_discharge_set = pd_vbus_discharge_set;
    config->power_supply_set = pd_power_supply_set;
    config->sink_current_limit_set = pd_sink_current_limit_set;
    config->has_alt_power = pd_has_alt_power;
    config->pdos_accept = pd_pdos_accept;
    // No sink_path_set: the power service has no input-disable (HIZ) call
    // yet, so UCSI SET_SINK_PATH answers Not Supported. See lib/usb/docs/todo.md.
    config->ucsi_alert = pd_ucsi_alert;
    config->ucsi_lock = pd_ucsi_lock;
    config->ucsi_unlock = pd_ucsi_unlock;

    // FUSB302 INT_N is wired both into the main expander and straight to this
    // pin. We take the direct line: no I2C round trip through the expander to
    // find out who interrupted, and no dependency on the expander's own
    // interrupt configuration. The pin is named after the headset interrupt
    // it was originally meant for and is otherwise unused.
    config->irq_gpio = &gpio_cpu_audio_hp_int;

    config->cc_operation_mode = UcsiPpmCcModeDrp;
    // 15 W guaranteed to any sink (the VIF's PD_Power_As_Source_Guaranteed):
    // 5 V at 3 A, so Rp says 3 A.
    config->source_rp_current = UcsiPpmRpCurrent3A;

    // Source, the VIF's list less PPS: 20 W PDP, vSafe5V mandatory at
    // position 1, 9 V at the 2.22 A the PDP allows (the Power Rules, PD R3.2
    // §10.2). Unconstrained Power (4th arg) is deliberately false — it claims
    // mains behind us (PD R3.0 Table 6-9), and we run off one cell. The
    // flags belong to the first PDO alone; in the others they are reserved
    // (PD R3.2 Table 6.10). The PPS APDO of the VIF is not offered yet.
    config->source_caps.pdos[0] = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    config->source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 2220, false, false, false, false);
    config->source_caps.count = 2;

    // Sink, the VIF's list less PPS: 25 W at most (PD_Power_As_Sink), the
    // current at each voltage the one that power allows. 12 V is the
    // charger's best operating point and is taken whenever a source offers
    // it at our full 1.8 A, 21.6 W; otherwise the most power wins.
    config->sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    config->sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(9000, 2220, false, false, false, false, false);
    config->sink_caps.pdos[2] = ucsi_ppm_pdo_fixed_sink(12000, 1800, false, false, false, false, false);
    config->sink_caps.pdos[3] = ucsi_ppm_pdo_fixed_sink(15000, 1660, false, false, false, false, false);
    config->sink_caps.pdos[4] = ucsi_ppm_pdo_fixed_sink(20000, 1250, false, false, false, false, false);
    config->sink_caps.count = 5;
    config->sink_preferred_mv = 12000;

    // The PD identity names the same product as the USB device descriptor.
    // XID stays 0: it is USB-IF assigned with a certification we do not
    // have. The versions are vendor defined 8-bit fields: the board revision
    // from OTP (0 when the OTP is blank), and a firmware number we have not
    // started counting yet.
    config->identity.vid = FURI_HAL_USB_VID;
    config->identity.pid = FURI_HAL_USB_PID;
    config->identity.xid = 0;
    config->identity.fw_version = 1;
    config->identity.hw_version = (uint8_t)furi_hal_version_get_hw_version();

    config->supports_usb_pd = true;
    config->supports_typec_current = true;
    config->power_source_vbus = true;
    // Claimed because implemented: the Linux ucsi driver sends GET_PDOS and
    // GET_CABLE_PROPERTY only for the bits GET_CAPABILITY sets, and the
    // partner's PDOs reach its power supply sysfs through GET_PDOS.
    config->supports_set_ccom = true;
    config->supports_pdo_details = true;
    config->supports_cable_details = true;
    config->supports_pd_reset_notif = true;
    config->supports_negotiated_pl_notif = true;
    config->connector_usb2_capable = true;
    config->connector_usb3_capable = true; // USB 3.2 Gen 1 on the port
}

static Pd* pd_alloc(void) {
    Pd* instance = malloc(sizeof(Pd));

    instance->event_loop = furi_event_loop_alloc();
    instance->message_queue = furi_message_queue_alloc(PD_MAX_MESSAGES, sizeof(PdMessage));
    furi_event_loop_subscribe_message_queue(instance->event_loop, instance->message_queue, FuriEventLoopEventIn, pd_message_queue_callback, instance);

    instance->power = furi_record_open(RECORD_POWER);

    // First answer before the stack exists, so a reset request can never find
    // the flag unset; from then on the timer keeps it current.
    instance->alt_power_ok = false;
    pd_alt_power_refresh(instance);
    instance->input_limits_dirty = 0u;
    instance->input_limits_queued = false;
    instance->alt_power_timer = furi_event_loop_timer_alloc(instance->event_loop, pd_alt_power_refresh, FuriEventLoopTimerTypePeriodic, instance);
    furi_event_loop_timer_start(instance->alt_power_timer, PD_ALT_POWER_REFRESH_MS);

    UsbPdConfig config;
    pd_config_fill(instance, &config);

    instance->usb_pd = usb_pd_alloc(&config);
    if(instance->usb_pd) {
        // Never unsubscribed — the service lives for the lifetime of the system.
        furi_pubsub_subscribe(usb_pd_get_pubsub(instance->usb_pd), pd_usb_pd_event, instance);
    } else {
        FURI_LOG_E(TAG, "Failed to initialize PD stack");
    }

    furi_record_create(RECORD_PD, instance);

    return instance;
}

int32_t pd_srv(void* p) {
    UNUSED(p);

    Pd* instance = pd_alloc();
    furi_event_loop_run(instance->event_loop);

    return 0;
}

// --- public API ------------------------------------------------------------

bool pd_is_device_initialized(Pd* instance, PdDevice* device) {
    furi_check(instance);

    const bool initialized = instance->usb_pd != NULL;
    if(device) {
        *device = initialized ? PdDeviceFusb302 : 0;
    }
    if(!initialized) {
        FURI_LOG_E(TAG, "PD device not initialized");
    }
    return initialized;
}

bool pd_reset_config(Pd* instance) {
    furi_check(instance);

    bool result = false;
    PdMessage msg = {
        .type = PdMessageTypeResetConfig,
        .lock = api_lock_alloc_locked(),
        .result = &result,
    };

    pd_send_message(instance, &msg);
    return result;
}

UsbPd* pd_get_usb_pd(Pd* instance) {
    furi_check(instance);
    return instance->usb_pd;
}

void pd_set_ucsi_alert_callback(Pd* instance, FuriCallback callback, void* context) {
    furi_check(instance);

    // Read on the UsbPd worker thread, so publish the pair atomically.
    FURI_CRITICAL_ENTER();
    instance->ucsi_alert_callback = callback;
    instance->ucsi_alert_context = context;
    FURI_CRITICAL_EXIT();
}

FuriPubSub* pd_get_pubsub(Pd* instance) {
    furi_check(instance);
    return instance->usb_pd ? usb_pd_get_pubsub(instance->usb_pd) : NULL;
}
