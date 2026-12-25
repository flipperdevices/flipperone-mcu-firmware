// USB-C PD service: the product hooks and policy of the lib/usb_v2 runtime
// (lib/usb/docs/integration.md §6, §7). UCSI is exposed to the OPM by
// i2c_negotiator, not here.

#include "pd.h"

#include <furi.h>
#include <api_lock.h>
#include <furi_hal_resources.h>
#include <furi_hal_usb.h>
#include <furi_hal_version.h>
#include <furi_power_config.h>
#include <power/power.h>
#include <i2c_intercom/i2c_registers.h>

#define TAG "Pd"

#define PD_MAX_MESSAGES (8)

// Input limit when the port grants nothing: safe on any USB port, enough for
// the MCU alone.
#define PD_SINK_MIN_INPUT_MA (100u)

// Limits for a PDO installed over UCSI SET_PDOS, the ones the
// pd_config_fill lists are built to: the 20 W source and 25 W sink ratings,
// the charger's input stage and the connector's 3 A.
#define PD_SOURCE_MAX_MV (9000u)
#define PD_SINK_MAX_MV   (20000u)
#define PD_PDO_MAX_MA    (3000u)
// The charger regulates no OTG current below this (BQ2579x IOTG).
#define PD_SOURCE_MIN_MA (120u)
// and sets it in these steps.
#define PD_SOURCE_STEP_MA (40u)
#define PD_PDO_MIN_MV    (5000u)
#define PD_SOURCE_MAX_MW (20000u)
#define PD_SINK_MAX_MW   (25000u)
// How long the charger's OTG output takes to settle after a new voltage is
// written: the write returning says only that the BQ2579x took it. Inside
// tSrcSettle (PD R3.2 Table 7.24); not measured on the bench yet.
#define PD_SUPPLY_SETTLE_MS (50u)

// VINDPM as a fraction of the contract voltage: below the source's ±5%
// tolerance plus the cable drop, so a healthy source is not throttled, and
// high enough to catch a collapsing source before it browns out.
#define PD_SINK_VINDPM_PERCENT (85u)
// Floor for 5 V, where the percentage would land under the charger's own
// operating point; the hardware picks the same at vSafe5V.
#define PD_SINK_VINDPM_MIN_MV  (4400u)

// What the stack reports for a USB default Rp.
#define PD_SINK_USB_DEFAULT_MA (500u)

struct Pd {
    FuriEventLoop* event_loop;
    FuriMessageQueue* message_queue;

    Power* power;
    // NULL if the FUSB302 failed to come up. The record exists either way,
    // so callers get an answer instead of blocking on furi_record_open.
    UsbPd* usb_pd;

    FuriCallback ucsi_alert_callback;
    void* ucsi_alert_context;

    // Whether the battery could carry the device through losing VBUS.
    // Refreshed on this service's thread, read on the UsbPd worker.
    FuriEventLoopTimer* alt_power_timer;
    // Runs while a limit the charger did not take is still owed to it.
    FuriEventLoopTimer* input_limits_retry_timer;
    uint32_t input_limits_retry_ms;
    volatile bool alt_power_ok;
    const char* alt_power_failure; // the reason last logged, NULL when the reads work

    // The charger's input limits as the stack last decided them. Written on
    // the UsbPd worker, read on this service's thread, under the critical
    // section. One apply message is queued at a time, so a value that
    // changes twice before it runs is applied once, at its latest.
    uint16_t input_limit_ma;
    uint16_t input_limit_ico_ma; // what ICO may look up to, 0 with ICO off
    uint16_t input_voltage_limit_mv;
    UcsiPpmSinkLimitSource input_limits_source;
    uint32_t input_limits_seq; // the stack's set they come from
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

// A limit the charger did not take is written again, at a doubling interval:
// the stack reports a limit once and the charger would keep the old one.
#define PD_INPUT_LIMITS_RETRY_MIN_MS (100u)
#define PD_INPUT_LIMITS_RETRY_MAX_MS (5000u)

// The hooks run on the UsbPd worker and log through usb_pd_log, which holds
// a line until the end of the tick instead of holding PD on the UART.

static bool pd_vbus_source_prepare(void* context) {
    Pd* instance = context;
    // 3 A, what our Rp advertises; a partner's Request retunes it via
    // pd_power_supply_set. Not enabled on parameters that were not written:
    // the register may hold the voltage of an earlier contract.
    if(!power_bq2579x_set_otg_params(instance->power, 5000, 3000)) {
        usb_pd_log(instance->usb_pd, FuriLogLevelWarn, TAG, "otg params 5V/3A failed, otg stays off");
        return false;
    }
    return true;
}

static bool pd_vbus_source_set(void* context, bool enable) {
    Pd* instance = context;
    // Logged on purpose: an OTG boost that comes up while a charger holds
    // VBUS fights it, and nothing else in the trace would show who asked.
    usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "vbus source %s", enable ? "on" : "off");
    if(enable) {
        if(!power_bq2579x_otg_enable(instance->power, true)) {
            usb_pd_log(instance->usb_pd, FuriLogLevelWarn, TAG, "otg enable failed");
            // The enable bit may have been written all the same.
            (void)power_bq2579x_otg_enable(instance->power, false);
            return false;
        }
        return true;
    }
    return power_bq2579x_otg_enable(instance->power, false);
}

// A loss of VBUS is short (tErrorRecovery plus the partner's re-attach), so
// this is a margin against the fuel gauge's accuracy near empty, not a
// capacity budget.
#define PD_ALT_POWER_MIN_SOC_PERCENT (5u)

// State of charge moves a percent in minutes at most.
#define PD_ALT_POWER_REFRESH_MS (10000u)

// The answer has_alt_power gives (integration.md §6), refreshed on this
// service's thread because the reads block on the power service. The gauge
// sits inside the pack, so its presence is the battery's.
static void pd_alt_power_refresh(void* context) {
    Pd* instance = context;

    bool ok = false;
    uint8_t soc = 0;
    bool fully_discharged = false;

    PowerDevice devices = 0;
    (void)power_is_device_initialized(instance->power, &devices);
    const char* failure = NULL;
    if(!(devices & PowerDeviceBq28z620)) {
        failure = "no fuel gauge";
    } else if(!power_bq28z620_get_relative_state_of_charge(instance->power, &soc)) {
        failure = "soc read failed";
    } else {
        Bq28z620StdCmdBatteryStatusRegBits status = {0};
        if(!power_bq28z620_get_battery_status(instance->power, &status)) {
            failure = "battery status read failed";
        } else {
            fully_discharged = status.fully_discharged;
            ok = soc >= PD_ALT_POWER_MIN_SOC_PERCENT && !fully_discharged;
        }
    }

    // Once per failure, not on every refresh.
    if(failure && failure != instance->alt_power_failure) {
        FURI_LOG_W(TAG, "alt power: %s, assuming no battery", failure);
    }
    instance->alt_power_failure = failure;
    if(ok != instance->alt_power_ok) {
        FURI_LOG_I(TAG, "alt power: soc %u%%%s -> %s", soc, fully_discharged ? ", fully discharged" : "", ok ? "yes" : "no");
    }
    instance->alt_power_ok = ok;
}

// Only the cached flag: no bus on the worker.
static bool pd_has_alt_power(void* context) {
    Pd* instance = context;
    return instance->alt_power_ok;
}

static bool pd_pdos_accept(void* context, bool source, const UcsiPpmPdoList* pdos) {
    Pd* instance = context;
    const uint16_t max_mv = source ? PD_SOURCE_MAX_MV : PD_SINK_MAX_MV;
    const uint32_t max_mw = source ? PD_SOURCE_MAX_MW : PD_SINK_MAX_MW;
    const uint16_t min_ma = source ? PD_SOURCE_MIN_MA : 0u;
    for(uint8_t i = 0; i < pdos->count; ++i) {
        const uint16_t mv = ucsi_ppm_pdo_fixed_voltage_mv(pdos->pdos[i]);
        const uint16_t ma = ucsi_ppm_pdo_fixed_current_ma(pdos->pdos[i]);
        const uint32_t mw = (uint32_t)mv * ma / 1000u;
        if(mv < PD_PDO_MIN_MV || mv > max_mv || ma < min_ma || ma > PD_PDO_MAX_MA || mw > max_mw) {
            usb_pd_log(
                instance->usb_pd,
                FuriLogLevelWarn,
                TAG,
                "%s pdo%u %u mV %u mA refused, the limits are %u..%u mV, %u..%u mA, %lu mW",
                source ? "source" : "sink",
                i + 1u,
                mv,
                ma,
                PD_PDO_MIN_MV,
                max_mv,
                min_ma,
                PD_PDO_MAX_MA,
                (unsigned long)max_mw);
            return false;
        }
    }
    return true;
}

// Blocks on the power service; called only while VBUS drains to vSafe0V,
// when no frame is due (integration.md §6).
static bool pd_vbus_discharge_set(void* context, bool enable) {
    Pd* instance = context;
    usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "vbus discharge %s", enable ? "on" : "off");
    return power_bq2579x_vbus_pulldown_enable(instance->power, enable);
}

// The charger's ADC converts its 11 channels in turn, 3 ms each at the 12-bit
// rate the driver leaves it at (BQ25798 tADC_CONV): a VBUS value is up to a
// round old, 33-36 ms measured on the bench. Follows any change to the ADC's
// rate or channels.
#define PD_VBUS_READ_AGE_MS 50u

// Blocks on the power service; called only before our supply goes on and while
// VBUS drains, when no frame is due (integration.md §6).
static bool pd_vbus_read_mv(void* context, uint16_t* mv) {
    Pd* instance = context;
    return power_bq2579x_get_vbus_mv(instance->power, mv);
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

// One message at a time: a queued one reads the slots when it runs. A queue
// full of reset requests leaves the slots dirty for the next message of any
// kind to apply.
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

// Input Current Optimization raises the draw, up to the limit, until the
// source sags: a partner that is still negotiating sees corrupted BMC on CC
// and Hard Resets. So ICO only for a Type-C-only partner.
// At USB default Rp a strong charger and a 500 mA PC port look the same (D+/D-
// are not wired to the BQ25798): both get the whole limit, on purpose, for ICO
// to find what the source gives (lib/usb/docs/type-c.md §3).
// VINDPM follows the voltage the limit is for: left at vSafe5V's under a
// higher contract the charger would not back off a collapsing source; left at
// a high contract's after a drop to 5 V it would cut the input to nothing.
// While VBUS moves the stack gives no voltage and the floor applies.
static void pd_sink_limits_set(void* context, const UcsiPpmSinkLimits* limits) {
    Pd* instance = context;

    uint16_t current_ma = limits->current_ma > 0u ? limits->current_ma : PD_SINK_MIN_INPUT_MA;
    // The charger driver asserts on more than its register holds.
    if(current_ma > FURI_POWER_CONFIG_BQ2579X_BAT_MAX_INPUT_CURRENT) {
        current_ma = FURI_POWER_CONFIG_BQ2579X_BAT_MAX_INPUT_CURRENT;
    }
    uint16_t ico_ma = 0u;
    if(limits->source == UcsiPpmSinkLimitTypeCOnly) {
        ico_ma = current_ma == PD_SINK_USB_DEFAULT_MA ? FURI_POWER_CONFIG_BQ2579X_BAT_MAX_INPUT_CURRENT : current_ma;
    }
    uint32_t vindpm_mv = ((uint32_t)limits->voltage_mv * PD_SINK_VINDPM_PERCENT) / 100u;
    if(vindpm_mv < PD_SINK_VINDPM_MIN_MV) {
        vindpm_mv = PD_SINK_VINDPM_MIN_MV;
    }

    static const char* const source_names[] = {"none", "type-c Rp", "type-c only", "pd contract"};
    usb_pd_log(
        instance->usb_pd,
        FuriLogLevelInfo,
        TAG,
        "input limit: %u mA, vindpm %lu mV (%s, ico up to %u mA)",
        current_ma,
        (unsigned long)vindpm_mv,
        source_names[limits->source],
        ico_ma);

    // The charger is set on the service thread: the power service call
    // blocks and uses the FUSB302's I2C bus while frames may need servicing.
    FURI_CRITICAL_ENTER();
    instance->input_limit_ma = current_ma;
    instance->input_limit_ico_ma = ico_ma;
    // A VINDPM write only when it moves, as the bus is the FUSB302's too, or
    // when the limit changes its ground: the charger sets VINDPM itself at
    // every plug-in, an attach or the partner's VBUS in a PR_Swap.
    if(instance->input_voltage_limit_mv != vindpm_mv || instance->input_limits_source != limits->source) {
        instance->input_voltage_limit_mv = (uint16_t)vindpm_mv;
        instance->input_limits_dirty |= PD_INPUT_LIMIT_VOLTAGE;
    }
    instance->input_limits_source = limits->source;
    instance->input_limits_seq = limits->seq;
    instance->input_limits_dirty |= PD_INPUT_LIMIT_CURRENT;
    FURI_CRITICAL_EXIT();
    pd_queue_apply_input_limits(instance);
}

// The host reads the image from the I2C slave ISR, which FURI_CRITICAL does
// not mask: the register lock keeps it from seeing half a field.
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

    // A concurrent pd_set_ucsi_alert_callback must not pair a new callback
    // with a stale context.
    FURI_CRITICAL_ENTER();
    const FuriCallback callback = instance->ucsi_alert_callback;
    void* callback_context = instance->ucsi_alert_context;
    FURI_CRITICAL_EXIT();

    if(callback) {
        callback(callback_context);
    }
}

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

static void pd_usb_pd_event(const void* message, void* context) {
    Pd* instance = context;
    const UsbPdEvent* event = message;

    switch(event->type) {
    case UsbPdEventTypeConnectorStateChanged:
        usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "connector: %s", pd_connector_state_str(event->connector_state));
        break;
    case UsbPdEventTypeContractChanged:
        if(event->contract.voltage_in_transition) {
            usb_pd_log(instance->usb_pd, FuriLogLevelInfo, TAG, "contract: voltage in transition");
        } else if(event->contract.contract_in_place) {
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
        break;
    }
}

// Without a PD stack nobody raises the charger's boot-time input limit after
// a negotiation: charge as a board without PD would. Again after every
// charger reset, which puts the boot-time limit back.
static void pd_no_stack_input_limit(Pd* instance) {
    // ICO first: the raised limit is only for it to look up to.
    if(!power_bq2579x_ico_enable(instance->power, true) ||
       !power_bq2579x_set_input_current_limit_ma(instance->power, FURI_POWER_CONFIG_BQ2579X_BAT_MAX_INPUT_CURRENT)) {
        FURI_LOG_W(TAG, "charger input limit fallback failed");
    }
}

static bool pd_handle_reset_config(Pd* instance) {
    if(!instance->usb_pd) {
        pd_no_stack_input_limit(instance);
        return false;
    }
    usb_pd_reset(instance->usb_pd);
    // The charger was reset before us (the host's power cut) and is back at
    // its defaults, while the stack publishes a limit only when it changes:
    // with no partner the reset changes none. What it last gave is written
    // again, by the apply that follows every message; a limit the reset does
    // change follows as any other.
    FURI_CRITICAL_ENTER();
    if(instance->input_limit_ma != 0u) {
        instance->input_limits_dirty |= PD_INPUT_LIMIT_CURRENT | PD_INPUT_LIMIT_VOLTAGE;
    }
    FURI_CRITICAL_EXIT();
    return true;
}

// A set published since the slots were taken: the one being written is not
// this source's any more, and the new set's apply is on its way.
static bool pd_input_limits_replaced(Pd* instance) {
    FURI_CRITICAL_ENTER();
    const bool replaced = instance->input_limits_dirty != 0u;
    FURI_CRITICAL_EXIT();
    return replaced;
}

// The source's own limit first, and more than that only once ICO is on to look
// for it, VINDPM set: refused either, the charger stays at the limit. The
// raise starts ICO's search, as any change of the limit does.
static void pd_apply_input_limits(Pd* instance) {
    FURI_CRITICAL_ENTER();
    const uint8_t dirty = instance->input_limits_dirty;
    const uint16_t limit_ma = instance->input_limit_ma;
    const uint16_t ico_ma = instance->input_limit_ico_ma;
    const uint16_t vindpm_mv = instance->input_voltage_limit_mv;
    const uint32_t seq = instance->input_limits_seq;
    instance->input_limits_dirty = 0u;
    instance->input_limits_queued = false;
    FURI_CRITICAL_EXIT();

    uint8_t failed = 0u;
    if(dirty & PD_INPUT_LIMIT_CURRENT) {
        // ICO off before the limit changes, so it cannot be mid-probe with
        // the new number.
        if(ico_ma == 0u && !power_bq2579x_ico_enable(instance->power, false)) {
            FURI_LOG_W(TAG, "ico disable failed");
            failed |= PD_INPUT_LIMIT_CURRENT;
        }
        if(pd_input_limits_replaced(instance)) {
            failed |= PD_INPUT_LIMIT_CURRENT;
        } else if(!power_bq2579x_set_input_current_limit_ma(instance->power, limit_ma)) {
            FURI_LOG_W(TAG, "input limit %u mA failed", limit_ma);
            failed |= PD_INPUT_LIMIT_CURRENT;
        }
        // No read-back: two more transactions on the FUSB302's bus on every
        // contract change delay PD until the partner's SenderResponseTimer
        // expires and it Soft_Resets, dropping the contract.
    }
    if(dirty & PD_INPUT_LIMIT_VOLTAGE) {
        if(!power_bq2579x_set_input_voltage_limit_mv(instance->power, vindpm_mv)) {
            FURI_LOG_W(TAG, "vindpm %u mV failed", vindpm_mv);
            failed |= PD_INPUT_LIMIT_VOLTAGE;
        }
    }
    // The charger calls above and the enable wait for its bus, a detach may
    // come meanwhile: looked at before each step up.
    if((dirty & PD_INPUT_LIMIT_CURRENT) && ico_ma != 0u) {
        if(failed || pd_input_limits_replaced(instance)) {
            failed |= PD_INPUT_LIMIT_CURRENT;
        } else if(!power_bq2579x_ico_enable(instance->power, true)) {
            FURI_LOG_W(TAG, "ico enable failed, input limit stays at %u mA", limit_ma);
            failed |= PD_INPUT_LIMIT_CURRENT;
        } else if(ico_ma != limit_ma && pd_input_limits_replaced(instance)) {
            failed |= PD_INPUT_LIMIT_CURRENT;
        } else if(ico_ma != limit_ma && !power_bq2579x_set_input_current_limit_ma(instance->power, ico_ma)) {
            FURI_LOG_W(TAG, "input limit %u mA for ico failed", ico_ma);
            failed |= PD_INPUT_LIMIT_CURRENT;
        }
    }

    if(dirty && !failed) {
        instance->input_limits_retry_ms = PD_INPUT_LIMITS_RETRY_MIN_MS;
        // The stack times a step-down by this (integration.md §6).
        if(instance->usb_pd) {
            usb_pd_notify_sink_limits_applied(instance->usb_pd, seq);
        }
    }
    if(failed) {
        // Back into the slots: the retry writes whatever is latest by then.
        FURI_CRITICAL_ENTER();
        instance->input_limits_dirty |= failed;
        FURI_CRITICAL_EXIT();
        furi_event_loop_timer_start(instance->input_limits_retry_timer, instance->input_limits_retry_ms);
        instance->input_limits_retry_ms = MIN(instance->input_limits_retry_ms * 2u, PD_INPUT_LIMITS_RETRY_MAX_MS);
    }
}

static void pd_input_limits_retry(void* context) {
    pd_apply_input_limits(context);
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

    // After every message, not only the one that asked: the slots hold the
    // latest values whichever message got here first. Before the caller of a
    // reset goes on.
    pd_apply_input_limits(instance);

    if(msg.result) {
        *msg.result = result;
    }
    if(msg.lock) {
        api_lock_unlock(msg.lock);
    }
}

static void pd_send_message(Pd* instance, const PdMessage* message) {
    furi_check(furi_message_queue_put(instance->message_queue, message, FuriWaitForever) == FuriStatusOk);
    if(message->lock) {
        api_lock_wait_unlock_and_free(message->lock);
    }
}

// Policy is set even where it matches the default (integration.md §7).
static void pd_config_fill(Pd* instance, UsbPdConfig* config) {
    usb_pd_config_init_default(config);

    config->callback_context = instance;
    config->vbus_source_set = pd_vbus_source_set;
    config->vbus_source_prepare = pd_vbus_source_prepare;
    config->vbus_discharge_set = pd_vbus_discharge_set;
    config->vbus_read_mv = pd_vbus_read_mv;
    config->vbus_read_age_ms = PD_VBUS_READ_AGE_MS;
    config->power_supply_set = pd_power_supply_set;
    config->source_supply_settle_ms = PD_SUPPLY_SETTLE_MS;
    config->sink_limits_set = pd_sink_limits_set;
    config->has_alt_power = pd_has_alt_power;
    config->pdos_accept = pd_pdos_accept;
    // No sink_path_set: the power service has no input-disable (HIZ) call
    // yet, so UCSI SET_SINK_PATH answers Not Supported. See lib/usb/docs/todo.md.
    config->ucsi_alert = pd_ucsi_alert;
    config->ucsi_lock = pd_ucsi_lock;
    config->ucsi_unlock = pd_ucsi_unlock;

    // INT_N also reaches the main expander; the direct line saves an I2C
    // round trip to learn who interrupted. The pin is named after a headset
    // interrupt and is otherwise unused.
    config->irq_gpio = &gpio_cpu_audio_hp_int;

    config->cc_operation_mode = UcsiPpmCcModeDrp;
    // The VIF's PD_Power_As_Source_Guaranteed, 15 W at 5 V.
    config->source_rp_current = UcsiPpmRpCurrent3A;

    // The VIF's list less PPS, 20 W PDP: 9 V at the current the Power Rules
    // allow (PD R3.2 §3.2.4, Table 3.1), cut to the 40 mA step of the
    // BQ2579x OTG current limit so the PDO promises what the charger sets.
    // Unconstrained Power (4th arg) is false: we run off one cell (PD R3.2
    // Table 6.8). The flags are reserved past the first PDO (PD R3.2 Table
    // 6.10).
    config->source_caps.pdos[0] = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    config->source_caps.pdos[1] = ucsi_ppm_pdo_fixed_source(9000, 2200, false, false, false, false);
    config->source_caps.count = 2;
    config->source_current_step_ma = PD_SOURCE_STEP_MA;

    // The VIF's list less PPS, 25 W at most (PD_Power_As_Sink). 12 V is the
    // charger's best operating point (policy-engine.md §2).
    config->sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    config->sink_caps.pdos[1] = ucsi_ppm_pdo_fixed_sink(9000, 2220, false, false, false, false, false);
    config->sink_caps.pdos[2] = ucsi_ppm_pdo_fixed_sink(12000, 1800, false, false, false, false, false);
    config->sink_caps.pdos[3] = ucsi_ppm_pdo_fixed_sink(15000, 1660, false, false, false, false, false);
    config->sink_caps.pdos[4] = ucsi_ppm_pdo_fixed_sink(20000, 1250, false, false, false, false, false);
    config->sink_caps.count = 5;
    config->sink_preferred_mv = 12000;
    // The charger's IINDPM goes no lower.
    config->sink_min_current_ma = PD_SINK_MIN_INPUT_MA;

    // XID is USB-IF assigned with a certification we do not have. The
    // firmware version is not counted yet; the hardware version is 0 when the
    // OTP is blank.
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

    // First answer before the stack exists, so the stack never asks before
    // the flag is set.
    instance->alt_power_ok = false;
    pd_alt_power_refresh(instance);
    instance->input_limits_dirty = 0u;
    instance->input_limits_queued = false;
    instance->input_limits_retry_ms = PD_INPUT_LIMITS_RETRY_MIN_MS;
    instance->input_limits_retry_timer = furi_event_loop_timer_alloc(instance->event_loop, pd_input_limits_retry, FuriEventLoopTimerTypeOnce, instance);
    instance->alt_power_timer = furi_event_loop_timer_alloc(instance->event_loop, pd_alt_power_refresh, FuriEventLoopTimerTypePeriodic, instance);
    furi_event_loop_timer_start(instance->alt_power_timer, PD_ALT_POWER_REFRESH_MS);

    UsbPdConfig config;
    pd_config_fill(instance, &config);

    // Known and subscribed to before the worker runs its first tick. Never
    // unsubscribed: the service lives as long as the system.
    instance->usb_pd = usb_pd_alloc(&config);
    FuriPubSub* pubsub = usb_pd_get_pubsub(instance->usb_pd);
    FuriPubSubSubscription* subscription = furi_pubsub_subscribe(pubsub, pd_usb_pd_event, instance);
    if(!usb_pd_start(instance->usb_pd)) {
        FURI_LOG_E(TAG, "Failed to initialize PD stack");
        furi_pubsub_unsubscribe(pubsub, subscription);
        usb_pd_free(instance->usb_pd);
        instance->usb_pd = NULL;
        pd_no_stack_input_limit(instance);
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
