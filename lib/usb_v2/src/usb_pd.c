#include "usb_pd.h"
#include "usb_pd_doorbell.h"

#include <furi.h>
#include <furi_hal_gpio.h>
#include <furi_hal_i2c.h>
#include <furi_hal_i2c_config.h>
#include <pico/time.h>

#include <stdio.h>
#include <string.h>

#define TAG "UsbPd"

#define USB_PD_DEFAULT_FUSB302_ADDR 0x22u
#define USB_PD_DEFAULT_PHY_POLL_MS  250u
#define USB_PD_DEFAULT_STACK_SIZE   2048u
#define USB_PD_LOG_LINE_MAX         160u

#define USB_PD_IRQ_LATE_US  1000u
#define USB_PD_TICK_LONG_US 8000u

#define USB_PD_LOG_RING 32u
// INT_N low with this long to the next tick: time to print.
#define USB_PD_LOG_STUCK_MS 50u

typedef struct {
    FuriLogLevel level;
    const char* module;
    char text[USB_PD_LOG_LINE_MAX];
} UsbPdLogLine;

typedef enum {
    UsbPdLoopEventPhyIrq = (1u << 0),
    UsbPdLoopEventUcsiControl = (1u << 2),
    UsbPdLoopEventReset = (1u << 3),
    UsbPdLoopEventStop = (1u << 4),
    UsbPdLoopEventTick = (1u << 5), // the core reported a deadline of 0
    UsbPdLoopEventSinkLimitsApplied = (1u << 6),
} UsbPdLoopEvent;

#define USB_PD_INIT_FLAG_DONE (1u << 0)

struct UsbPd {
    UsbPdConfig config; // with the defaults resolved

    FuriThread* thread;
    FuriEventFlag* init_flag;
    bool init_ok;

    // Worker-owned; other contexts only post custom events to it.
    FuriEventLoop* event_loop;
    FuriEventLoopTimer* sm_timer;
    FuriEventLoopTimer* phy_poll_timer;

    UcsiPpm* ppm;

    // PPM-owned fields come from the core in the epilogue, OPM-owned ones
    // from usb_pd_ucsi_write; the sets do not overlap (docs/integration.md
    // §5). A core reset leaves CONTROL and MESSAGE_OUT here as the OPM wrote
    // them: it rewrites both before every command.
    uint8_t ucsi_regfile[USB_PD_UCSI_REGFILE_SIZE];
    // MESSAGE_OUT copied under the image lock, pushed to the core outside it.
    uint8_t ucsi_staging[USB_PD_UCSI_SIZE_MESSAGE_OUT];
    // Under the image lock: a command written before usb_pd_reset never runs
    // after it, one written after it never before.
    UsbPdDoorbell doorbell;

    bool alert_pending;

    // The last sink limits set the product put in force, for the core.
    volatile uint32_t sink_limits_applied_seq;

    // When INT_N fell while the worker slept, to time the wake-up. Edges that
    // land mid-tick are caught by the tick's pin check and not timed.
    volatile bool in_tick;
    volatile bool irq_pending;
    volatile uint32_t irq_at_us;

    // A tick's I2C time, for the long-tick warning. Worker only.
    uint32_t tick_i2c_wait_us;
    uint32_t tick_i2c_busy_us;
    uint32_t tick_i2c_txns;

    // Held until the tick is over (docs/integration.md §4). Worker only; the
    // thread id is how usb_pd_log tells the worker from the rest.
    FuriThreadId worker_id;
    UsbPdLogLine log_ring[USB_PD_LOG_RING];
    uint8_t log_head;
    uint8_t log_count;
    uint32_t log_dropped;

    // Written under FURI_CRITICAL for the getters.
    UcsiPpmConnectorState state_snapshot;
    UcsiPpmContractInfo contract_snapshot;

    FuriPubSub* pubsub;
};

static void usb_pd_worker_ucsi_control(UsbPd* instance);
static void usb_pd_log_pushf(UsbPd* instance, FuriLogLevel level, const char* fmt, ...) __attribute__((__format__(__printf__, 3, 4)));

typedef struct {
    uint32_t user;
    __FuriCriticalInfo furi;
} UsbPdUcsiLockState;

static inline UsbPdUcsiLockState usb_pd_ucsi_lock(UsbPd* instance) {
    UsbPdUcsiLockState state = {0};
    if(instance->config.ucsi_lock) {
        state.user = instance->config.ucsi_lock(instance->config.callback_context);
    } else {
        state.furi = __furi_critical_enter();
    }
    return state;
}

static inline void usb_pd_ucsi_unlock(UsbPd* instance, UsbPdUcsiLockState state) {
    if(instance->config.ucsi_lock) {
        instance->config.ucsi_unlock(instance->config.callback_context, state.user);
    } else {
        __furi_critical_exit(state.furi);
    }
}

// The chip holds INT_N low until its interrupt registers read back clear, so
// an event raised mid-pump gives no second edge: the core re-reads the pin
// (gpio_read_fusb302_int) instead of taking one edge for one event.
static void __isr __not_in_flash_func(usb_pd_fusb302_isr)(void* context) {
    UsbPd* instance = context;
    if(!instance->in_tick && !instance->irq_pending) {
        instance->irq_at_us = time_us_32();
        instance->irq_pending = true;
    }
    furi_event_loop_set_custom_event(instance->event_loop, UsbPdLoopEventPhyIrq);
}

static uint32_t usb_pd_hal_time_ms(void* context) {
    UNUSED(context);
    return furi_get_tick();
}

// 0 for an edge that came mid-tick, which the pin check inside it serves.
static uint32_t usb_pd_hal_irq_age_us(void* context) {
    UsbPd* instance = context;
    return instance->irq_pending ? time_us_32() - instance->irq_at_us : 0u;
}

// INT_N is active low, so a high level means the chip has nothing pending.
static bool usb_pd_hal_read_irq_pin(void* context) {
    UsbPd* instance = context;
    return furi_hal_gpio_read(instance->config.irq_gpio);
}

static void usb_pd_hal_alert(void* context) {
    UsbPd* instance = context;
    instance->alert_pending = true;
}

// With `by`: nothing is written when the bus came at or past `deadline_ms`.
static UcsiPpmStatus usb_pd_hal_i2c_write_at(UsbPd* instance, uint8_t addr, const uint8_t* data, size_t len, bool by, uint32_t deadline_ms) {
    const uint32_t t0 = time_us_32();
    furi_hal_i2c_acquire(instance->config.i2c_bus);
    const uint32_t t1 = time_us_32();
    instance->tick_i2c_wait_us += t1 - t0;
    if(by && (int32_t)(furi_get_tick() - deadline_ms) >= 0) {
        furi_hal_i2c_release(instance->config.i2c_bus);
        return UcsiPpmStatusBusy;
    }
    const int rc = furi_hal_i2c_master_tx_blocking(instance->config.i2c_bus, addr, data, len, FURI_HAL_I2C_TIMEOUT_US);
    furi_hal_i2c_release(instance->config.i2c_bus);
    instance->tick_i2c_busy_us += time_us_32() - t1;
    instance->tick_i2c_txns++;
    if(rc < 0) {
        usb_pd_log_pushf(instance, FuriLogLevelWarn, "i2c write failed: addr=0x%02X len=%u rc=%d", addr, (unsigned)len, rc);
        return UcsiPpmStatusHalError;
    }
    return UcsiPpmStatusOk;
}

static UcsiPpmStatus usb_pd_hal_i2c_write(void* context, uint8_t addr, const uint8_t* data, size_t len) {
    return usb_pd_hal_i2c_write_at(context, addr, data, len, false, 0u);
}

// The wait for the shared bus is not bounded, but a frame late once the bus
// is ours does not start.
static UcsiPpmStatus usb_pd_hal_i2c_write_by(void* context, uint8_t addr, const uint8_t* data, size_t len, uint32_t deadline_ms) {
    return usb_pd_hal_i2c_write_at(context, addr, data, len, true, deadline_ms);
}

static UcsiPpmStatus usb_pd_hal_i2c_read(void* context, uint8_t addr, uint8_t* data, size_t len) {
    UsbPd* instance = context;
    const uint32_t t0 = time_us_32();
    furi_hal_i2c_acquire(instance->config.i2c_bus);
    const uint32_t t1 = time_us_32();
    const int rc = furi_hal_i2c_master_rx_blocking(instance->config.i2c_bus, addr, data, len, FURI_HAL_I2C_TIMEOUT_US);
    furi_hal_i2c_release(instance->config.i2c_bus);
    instance->tick_i2c_wait_us += t1 - t0;
    instance->tick_i2c_busy_us += time_us_32() - t1;
    instance->tick_i2c_txns++;
    if(rc < 0) {
        usb_pd_log_pushf(instance, FuriLogLevelWarn, "i2c read failed: addr=0x%02X len=%u rc=%d", addr, (unsigned)len, rc);
        return UcsiPpmStatusHalError;
    }
    return UcsiPpmStatusOk;
}

static UcsiPpmStatus usb_pd_hal_i2c_write_read(void* context, uint8_t addr, const uint8_t* tx, size_t tx_len, uint8_t* rx, size_t rx_len) {
    UsbPd* instance = context;
    const uint32_t t0 = time_us_32();
    furi_hal_i2c_acquire(instance->config.i2c_bus);
    const uint32_t t1 = time_us_32();
    // The two halves of furi_hal_i2c_master_trx_blocking, to tell a failure
    // before the read from one inside it.
    int rc = furi_hal_i2c_master_tx_blocking_nostop(instance->config.i2c_bus, addr, tx, tx_len, FURI_HAL_I2C_TIMEOUT_US);
    const bool read_begun = rc >= 0;
    if(read_begun) {
        rc = furi_hal_i2c_master_rx_blocking(instance->config.i2c_bus, addr, rx, rx_len, FURI_HAL_I2C_TIMEOUT_US);
    }
    furi_hal_i2c_release(instance->config.i2c_bus);
    instance->tick_i2c_wait_us += t1 - t0;
    instance->tick_i2c_busy_us += time_us_32() - t1;
    instance->tick_i2c_txns++;
    if(rc < 0) {
        usb_pd_log_pushf(instance, FuriLogLevelWarn, "i2c trx failed: addr=0x%02X tx=%u rx=%u rc=%d", addr, (unsigned)tx_len, (unsigned)rx_len, rc);
        return read_begun ? UcsiPpmStatusHalError : UcsiPpmStatusBusy;
    }
    return UcsiPpmStatusOk;
}

static bool usb_pd_hal_vbus_source(void* context, bool enable) {
    UsbPd* instance = context;
    return instance->config.vbus_source_set(instance->config.callback_context, enable);
}

static bool usb_pd_hal_vbus_source_prepare(void* context) {
    UsbPd* instance = context;
    return instance->config.vbus_source_prepare(instance->config.callback_context);
}

static bool usb_pd_hal_vbus_discharge(void* context, bool enable) {
    UsbPd* instance = context;
    return instance->config.vbus_discharge_set(instance->config.callback_context, enable);
}

static bool usb_pd_hal_vbus_read_mv(void* context, uint16_t* mv) {
    UsbPd* instance = context;
    return instance->config.vbus_read_mv(instance->config.callback_context, mv);
}

static UcsiPpmStatus usb_pd_hal_power_supply_set(void* context, uint16_t voltage_mv, uint16_t current_limit_ma) {
    UsbPd* instance = context;
    if(!instance->config.power_supply_set(instance->config.callback_context, voltage_mv, current_limit_ma)) {
        return UcsiPpmStatusHalError;
    }
    // The core counts the settle time from here.
    ucsi_ppm_notify_power_supply_ready(instance->ppm);
    return UcsiPpmStatusOk;
}

static void usb_pd_hal_sink_limits(void* context, const UcsiPpmSinkLimits* limits) {
    UsbPd* instance = context;
    if(!instance->config.sink_limits_set) {
        return;
    }
    instance->config.sink_limits_set(instance->config.callback_context, limits);
}

static bool usb_pd_hal_pdos_accept(void* context, bool source, const UcsiPpmPdoList* pdos) {
    UsbPd* instance = context;
    return instance->config.pdos_accept(instance->config.callback_context, source, pdos);
}

static bool usb_pd_hal_sink_path_set(void* context, bool enable) {
    UsbPd* instance = context;
    return instance->config.sink_path_set(instance->config.callback_context, enable);
}

static bool usb_pd_hal_has_alt_power(void* context) {
    UsbPd* instance = context;
    if(!instance->config.has_alt_power) return false;
    return instance->config.has_alt_power(instance->config.callback_context);
}

static FuriLogLevel usb_pd_furi_log_level(UcsiPpmLogLevel level) {
    switch(level) {
    case UcsiPpmLogLevelError:
        return FuriLogLevelError;
    case UcsiPpmLogLevelWarn:
        return FuriLogLevelWarn;
    case UcsiPpmLogLevelInfo:
        return FuriLogLevelInfo;
    case UcsiPpmLogLevelDebug:
        return FuriLogLevelDebug;
    case UcsiPpmLogLevelTrace:
    default:
        return FuriLogLevelTrace;
    }
}

static void usb_pd_log_push(UsbPd* instance, FuriLogLevel level, const char* module, const char* fmt, va_list args) {
    if(level > furi_log_get_level()) {
        return;
    }
    if(instance->log_count >= USB_PD_LOG_RING) {
        instance->log_dropped++;
        return;
    }
    UsbPdLogLine* line = &instance->log_ring[(instance->log_head + instance->log_count) % USB_PD_LOG_RING];
    line->level = level;
    line->module = module;
    vsnprintf(line->text, sizeof(line->text), fmt, args);
    instance->log_count++;
}

static void usb_pd_log_pushf(UsbPd* instance, FuriLogLevel level, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    usb_pd_log_push(instance, level, TAG, fmt, args);
    va_end(args);
}

static void usb_pd_hal_log(void* context, UcsiPpmLogLevel level, const char* module, const char* fmt, va_list args) {
    usb_pd_log_push(context, usb_pd_furi_log_level(level), module, fmt, args);
}

static bool usb_pd_hal_log_enabled(void* context, UcsiPpmLogLevel level) {
    UNUSED(context);
    return usb_pd_furi_log_level(level) <= furi_log_get_level();
}

void usb_pd_log(UsbPd* instance, FuriLogLevel level, const char* tag, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    if(instance && furi_thread_get_current_id() == instance->worker_id) {
        usb_pd_log_push(instance, level, tag, fmt, args);
    } else {
        // furi_log has no va_list entry.
        char text[USB_PD_LOG_LINE_MAX];
        vsnprintf(text, sizeof(text), fmt, args);
        furi_log_print_format(level, tag, "%s", text);
    }
    va_end(args);
}

// Stops as soon as INT_N is low again: the chip comes first, the rest waits
// for the next tick.
static void usb_pd_log_flush(UsbPd* instance) {
    // INT_N already low with no tick due soon: the core pumps a chip it
    // cannot drain on a timer (docs/protocol.md §3), and the lines saying so
    // must not wait for the pin.
    const bool stuck = instance->config.irq_gpio && !furi_hal_gpio_read(instance->config.irq_gpio) && ucsi_ppm_next_timeout_ms(instance->ppm) >= USB_PD_LOG_STUCK_MS;
    while(instance->log_count > 0u) {
        if(!stuck && instance->config.irq_gpio && !furi_hal_gpio_read(instance->config.irq_gpio)) {
            return;
        }
        const UsbPdLogLine* line = &instance->log_ring[instance->log_head];
        furi_log_print_format(line->level, line->module, "%s", line->text);
        instance->log_head = (uint8_t)((instance->log_head + 1u) % USB_PD_LOG_RING);
        instance->log_count--;
    }
    if(instance->log_dropped) {
        FURI_LOG_W(TAG, "%lu log lines dropped", (unsigned long)instance->log_dropped);
        instance->log_dropped = 0u;
    }
}

static void usb_pd_fill_ppm_config(UsbPd* instance, UcsiPpmConfig* out) {
    const UsbPdConfig* cfg = &instance->config;
    memset(out, 0, sizeof(*out));

    out->hal_ctx = instance;
    out->time_ms = usb_pd_hal_time_ms;
    out->irq_age_us = usb_pd_hal_irq_age_us;
    out->alert = usb_pd_hal_alert;
    out->i2c_read = usb_pd_hal_i2c_read;
    out->i2c_write = usb_pd_hal_i2c_write;
    out->i2c_write_by = usb_pd_hal_i2c_write_by;
    out->i2c_write_read = usb_pd_hal_i2c_write_read;
    out->gpio_write_vbus_source = usb_pd_hal_vbus_source;
    out->vbus_source_prepare = instance->config.vbus_source_prepare ? usb_pd_hal_vbus_source_prepare : NULL;
    out->gpio_write_vbus_discharge = instance->config.vbus_discharge_set ? usb_pd_hal_vbus_discharge : NULL;
    out->vbus_read_mv = instance->config.vbus_read_mv ? usb_pd_hal_vbus_read_mv : NULL;
    out->vbus_read_age_ms = instance->config.vbus_read_age_ms;
    out->power_supply_set = usb_pd_hal_power_supply_set;
    out->has_alt_power = usb_pd_hal_has_alt_power;
    out->sink_limits = usb_pd_hal_sink_limits;
    out->pdos_accept = cfg->pdos_accept ? usb_pd_hal_pdos_accept : NULL;
    out->sink_path_set = cfg->sink_path_set ? usb_pd_hal_sink_path_set : NULL;
    // Without it an event raised mid-pump waits for the poll (see the ISR).
    if(cfg->irq_gpio) out->gpio_read_fusb302_int = usb_pd_hal_read_irq_pin;
    out->log = usb_pd_hal_log;
    out->log_enabled = usb_pd_hal_log_enabled;
    out->fusb302_i2c_addr = cfg->fusb302_i2c_addr;

    out->initial_cc_operation_mode = cfg->cc_operation_mode;
    out->drp_advertise_first = cfg->drp_advertise_first;
    out->source_rp_current = cfg->source_rp_current;
    out->source_caps = cfg->source_caps;
    out->sink_caps = cfg->sink_caps;
    out->sink_preferred_mv = cfg->sink_preferred_mv;
    out->sink_min_current_ma = cfg->sink_min_current_ma;
    out->source_current_step_ma = cfg->source_current_step_ma;
    out->source_supply_settle_ms = cfg->source_supply_settle_ms;
    out->identity = cfg->identity;

    out->supports_disabled_state = cfg->supports_disabled_state;
    out->supports_battery_charging = cfg->supports_battery_charging;
    out->supports_usb_pd = cfg->supports_usb_pd;
    out->supports_typec_current = cfg->supports_typec_current;
    out->power_source_ac = cfg->power_source_ac;
    out->power_source_other = cfg->power_source_other;
    out->power_source_vbus = cfg->power_source_vbus;

    out->supports_set_ccom = cfg->supports_set_ccom;
    out->supports_alt_mode_details = cfg->supports_alt_mode_details;
    out->supports_alt_mode_override = cfg->supports_alt_mode_override;
    out->supports_pdo_details = cfg->supports_pdo_details;
    out->supports_cable_details = cfg->supports_cable_details;
    out->supports_external_supply_notif = cfg->supports_external_supply_notif;
    out->supports_pd_reset_notif = cfg->supports_pd_reset_notif;
    out->supports_get_pd_message = cfg->supports_get_pd_message;
    out->supports_get_attention_vdo = cfg->supports_get_attention_vdo;
    out->supports_fw_update_request = cfg->supports_fw_update_request;
    out->supports_negotiated_pl_notif = cfg->supports_negotiated_pl_notif;
    out->supports_security_request = cfg->supports_security_request;
    out->supports_set_retimer_mode = cfg->supports_set_retimer_mode;
    out->supports_chunking = cfg->supports_chunking;

    out->connector_usb2_capable = cfg->connector_usb2_capable;
    out->connector_usb3_capable = cfg->connector_usb3_capable;
}

// After every tick (docs/integration.md §3).
static void usb_pd_worker_epilogue(UsbPd* instance) {
    // PPM-owned fields only: CONTROL and MESSAGE_OUT may be mid-write.
    UsbPdUcsiLockState lock = usb_pd_ucsi_lock(instance);
    ucsi_ppm_register_read(instance->ppm, 0, USB_PD_UCSI_OFFSET_CONTROL, instance->ucsi_regfile);
    ucsi_ppm_register_read(
        instance->ppm,
        USB_PD_UCSI_OFFSET_MESSAGE_IN,
        USB_PD_UCSI_SIZE_MESSAGE_IN,
        &instance->ucsi_regfile[USB_PD_UCSI_OFFSET_MESSAGE_IN]);
    // The core has not seen a command written meanwhile.
    usb_pd_doorbell_mask_cci(&instance->doorbell, &instance->ucsi_regfile[USB_PD_UCSI_OFFSET_CCI]);
    usb_pd_ucsi_unlock(instance, lock);

    // After the refresh, so the callback can serve a CCI read.
    if(instance->alert_pending) {
        instance->alert_pending = false;
        if(instance->config.ucsi_alert) {
            instance->config.ucsi_alert(instance->config.callback_context);
        }
    }

    const UcsiPpmConnectorState state = ucsi_ppm_get_connector_state(instance->ppm);
    UcsiPpmContractInfo contract;
    if(ucsi_ppm_get_contract(instance->ppm, &contract) != UcsiPpmStatusOk) {
        memset(&contract, 0, sizeof(contract));
    }

    const bool state_changed = state != instance->state_snapshot;
    const UcsiPpmContractInfo* was = &instance->contract_snapshot;
    // Field by field: the padding of an assigned struct is not defined.
    const bool contract_changed = contract.contract_in_place != was->contract_in_place || contract.voltage_mv != was->voltage_mv ||
                                  contract.current_ma != was->current_ma || contract.is_source != was->is_source || contract.is_dfp != was->is_dfp ||
                                  contract.voltage_in_transition != was->voltage_in_transition;

    if(state_changed || contract_changed) {
        FURI_CRITICAL_ENTER();
        instance->state_snapshot = state;
        instance->contract_snapshot = contract;
        FURI_CRITICAL_EXIT();
    }

    if(state_changed) {
        const UsbPdEvent event = {
            .type = UsbPdEventTypeConnectorStateChanged,
            .connector_state = state,
            .contract = contract,
        };
        furi_pubsub_publish(instance->pubsub, (void*)&event);
    }
    if(contract_changed) {
        const UsbPdEvent event = {
            .type = UsbPdEventTypeContractChanged,
            .connector_state = state,
            .contract = contract,
        };
        furi_pubsub_publish(instance->pubsub, (void*)&event);
    }

    const uint32_t next_ms = ucsi_ppm_next_timeout_ms(instance->ppm);
    if(next_ms == UCSI_PPM_NO_TIMEOUT) {
        furi_event_loop_timer_stop(instance->sm_timer);
    } else if(next_ms == 0u) {
        // Work is already due: an event runs it on the next loop iteration,
        // a zero timer would fire only after it.
        furi_event_loop_timer_stop(instance->sm_timer);
        furi_event_loop_set_custom_event(instance->event_loop, UsbPdLoopEventTick);
    } else {
        furi_event_loop_timer_start(instance->sm_timer, next_ms);
    }
}

static void usb_pd_worker_run_tick(UsbPd* instance) {
    instance->in_tick = true;
    const uint32_t tick_start_us = time_us_32();
    instance->tick_i2c_wait_us = 0u;
    instance->tick_i2c_busy_us = 0u;
    instance->tick_i2c_txns = 0u;

    ucsi_ppm_tick(instance->ppm);

    const uint32_t tick_us = time_us_32() - tick_start_us;
    if(tick_us > USB_PD_TICK_LONG_US) {
        usb_pd_log_pushf(
            instance,
            FuriLogLevelWarn,
            "tick took %lu us: i2c %lu txn, %lu us on the bus, %lu us waiting for it",
            (unsigned long)tick_us,
            (unsigned long)instance->tick_i2c_txns,
            (unsigned long)instance->tick_i2c_busy_us,
            (unsigned long)instance->tick_i2c_wait_us);
    }
    usb_pd_worker_epilogue(instance);
    instance->irq_pending = false;
    instance->in_tick = false;
    usb_pd_log_flush(instance);
}

static void usb_pd_worker_sm_timer_callback(void* context) {
    UsbPd* instance = context;
    usb_pd_worker_run_tick(instance);
}

static void usb_pd_worker_phy_poll_callback(void* context) {
    UsbPd* instance = context;
    // Pump as if INT_N had fired; a quiet chip yields no events.
    ucsi_ppm_notify_fusb302_irq(instance->ppm);
    usb_pd_worker_run_tick(instance);
}

static void usb_pd_worker_custom_event_callback(uint32_t events, void* context) {
    UsbPd* instance = context;

    if(events & UsbPdLoopEventStop) {
        furi_event_loop_stop(instance->event_loop);
        return;
    }

    if(events & UsbPdLoopEventPhyIrq) {
        // The wake-up comes out of the partner's tReceive, 1.1 ms at most,
        // for the GoodCRC the core sends (docs/protocol.md §4).
        if(instance->irq_pending) {
            const uint32_t late_us = time_us_32() - instance->irq_at_us;
            if(late_us > USB_PD_IRQ_LATE_US) {
                usb_pd_log_pushf(instance, FuriLogLevelWarn, "irq served %lu us late", (unsigned long)late_us);
            }
        }
        ucsi_ppm_notify_fusb302_irq(instance->ppm);
    }
    if(events & UsbPdLoopEventSinkLimitsApplied) {
        ucsi_ppm_notify_sink_limits_applied(instance->ppm, instance->sink_limits_applied_seq);
    }
    if(events & UsbPdLoopEventReset) {
        const UsbPdUcsiLockState lock = usb_pd_ucsi_lock(instance);
        const bool reset = usb_pd_doorbell_take_reset(&instance->doorbell);
        usb_pd_ucsi_unlock(instance, lock);
        if(reset) {
            const UcsiPpmStatus status = ucsi_ppm_reset(instance->ppm);
            if(status != UcsiPpmStatusOk) {
                usb_pd_log_pushf(instance, FuriLogLevelError, "reset failed: %d", (int)status);
            }
        }
    }
    // After a reset also: a command that waited for it runs now.
    if(events & (UsbPdLoopEventUcsiControl | UsbPdLoopEventReset)) {
        usb_pd_worker_ucsi_control(instance);
    }
    usb_pd_worker_run_tick(instance);
}

// The doorbell (docs/integration.md §5): MESSAGE_OUT first, so the
// parameters are in place when the CONTROL write dispatches the command.
static void usb_pd_worker_ucsi_control(UsbPd* instance) {
    uint8_t control[USB_PD_UCSI_SIZE_CONTROL];

    const UsbPdUcsiLockState lock = usb_pd_ucsi_lock(instance);
    const bool pending = usb_pd_doorbell_take(&instance->doorbell);
    memcpy(control, &instance->ucsi_regfile[USB_PD_UCSI_OFFSET_CONTROL], sizeof(control));
    memcpy(instance->ucsi_staging, &instance->ucsi_regfile[USB_PD_UCSI_OFFSET_MESSAGE_OUT], USB_PD_UCSI_SIZE_MESSAGE_OUT);
    usb_pd_ucsi_unlock(instance, lock);
    if(!pending) {
        return;
    }

    UcsiPpmStatus status = ucsi_ppm_register_write(instance->ppm, USB_PD_UCSI_OFFSET_MESSAGE_OUT, USB_PD_UCSI_SIZE_MESSAGE_OUT, instance->ucsi_staging);
    if(status != UcsiPpmStatusOk) {
        usb_pd_log_pushf(instance, FuriLogLevelWarn, "ucsi MESSAGE_OUT write rejected: %d", (int)status);
    }
    status = ucsi_ppm_register_write(instance->ppm, USB_PD_UCSI_OFFSET_CONTROL, USB_PD_UCSI_SIZE_CONTROL, control);
    if(status != UcsiPpmStatusOk) {
        usb_pd_log_pushf(instance, FuriLogLevelWarn, "ucsi CONTROL write rejected: %d", (int)status);
    }
}

static int32_t usb_pd_worker(void* context) {
    UsbPd* instance = context;

    instance->worker_id = furi_thread_get_current_id();
    instance->event_loop = furi_event_loop_alloc();

    instance->ppm = ucsi_ppm_alloc();

    UcsiPpmConfig ppm_config;
    usb_pd_fill_ppm_config(instance, &ppm_config);

    const UcsiPpmStatus status = ucsi_ppm_init(instance->ppm, &ppm_config);
    if(status != UcsiPpmStatusOk) {
        // The lines that say why, which nobody prints after this.
        usb_pd_log_flush(instance);
        FURI_LOG_E(TAG, "PPM init failed: %d", (int)status);
        ucsi_ppm_free(instance->ppm);
        instance->ppm = NULL;
        furi_event_loop_free(instance->event_loop);
        instance->event_loop = NULL;
        instance->init_ok = false;
        furi_event_flag_set(instance->init_flag, USB_PD_INIT_FLAG_DONE);
        return -1;
    }

    furi_event_loop_set_custom_event_callback(instance->event_loop, usb_pd_worker_custom_event_callback, instance);

    instance->sm_timer = furi_event_loop_timer_alloc(instance->event_loop, usb_pd_worker_sm_timer_callback, FuriEventLoopTimerTypeOnce, instance);

    if(instance->config.phy_poll_period_ms) {
        instance->phy_poll_timer = furi_event_loop_timer_alloc(instance->event_loop, usb_pd_worker_phy_poll_callback, FuriEventLoopTimerTypePeriodic, instance);
        furi_event_loop_timer_start(instance->phy_poll_timer, instance->config.phy_poll_period_ms);
    }

    // Fill the image and snapshots and arm the first deadline before anyone
    // can see us. The bring-up's log lines go out now, the first tick may be
    // a poll period away.
    usb_pd_worker_epilogue(instance);
    usb_pd_log_flush(instance);

    if(instance->config.irq_gpio) {
        furi_hal_gpio_init(instance->config.irq_gpio, GpioModeInput, GpioPullUp, GpioSpeedLow);
        furi_hal_gpio_add_int_callback(instance->config.irq_gpio, GpioConditionFall, usb_pd_fusb302_isr, instance);
        // INT_N that fell during the bring-up gives no edge.
        if(!furi_hal_gpio_read(instance->config.irq_gpio)) {
            furi_event_loop_set_custom_event(instance->event_loop, UsbPdLoopEventPhyIrq);
        }
    }

    FURI_LOG_I(TAG, "up: FUSB302 @ 0x%02X", instance->config.fusb302_i2c_addr);

    instance->init_ok = true;
    furi_event_flag_set(instance->init_flag, USB_PD_INIT_FLAG_DONE);

    furi_event_loop_run(instance->event_loop);

    // The interrupt goes first: the loop it posts to is freed below.
    if(instance->config.irq_gpio) {
        furi_hal_gpio_remove_int_callback(instance->config.irq_gpio);
    }

    furi_event_loop_timer_free(instance->sm_timer);
    instance->sm_timer = NULL;
    if(instance->phy_poll_timer) {
        furi_event_loop_timer_free(instance->phy_poll_timer);
        instance->phy_poll_timer = NULL;
    }

    ucsi_ppm_deinit(instance->ppm);
    ucsi_ppm_free(instance->ppm);
    instance->ppm = NULL;

    furi_event_loop_free(instance->event_loop);
    instance->event_loop = NULL;

    return 0;
}

void usb_pd_config_init_default(UsbPdConfig* config) {
    furi_check(config);
    memset(config, 0, sizeof(*config));

    config->fusb302_i2c_addr = USB_PD_DEFAULT_FUSB302_ADDR;
    config->phy_poll_period_ms = USB_PD_DEFAULT_PHY_POLL_MS;
    config->thread_stack_size = USB_PD_DEFAULT_STACK_SIZE;

    config->cc_operation_mode = UcsiPpmCcModeDrp;
    config->source_rp_current = UcsiPpmRpCurrent1A5;

    config->source_caps.pdos[0] = ucsi_ppm_pdo_fixed_source(5000, 3000, true, false, true, true);
    config->source_caps.count = 1;
    config->sink_caps.pdos[0] = ucsi_ppm_pdo_fixed_sink(5000, 3000, true, false, false, true, true);
    config->sink_caps.count = 1;

    config->supports_usb_pd = true;
    config->power_source_vbus = true;
    config->connector_usb2_capable = true;
}

UsbPd* usb_pd_alloc(const UsbPdConfig* config) {
    furi_check(config);
    furi_check(config->vbus_source_set);
    furi_check(config->power_supply_set);
    furi_check(config->irq_gpio || config->phy_poll_period_ms);
    // Both or neither.
    furi_check(!config->ucsi_lock == !config->ucsi_unlock);

    UsbPd* instance = malloc(sizeof(UsbPd));

    instance->config = *config;
    if(!instance->config.i2c_bus) instance->config.i2c_bus = &furi_hal_i2c_handle_main;
    if(!instance->config.fusb302_i2c_addr) {
        instance->config.fusb302_i2c_addr = USB_PD_DEFAULT_FUSB302_ADDR;
    }
    if(!instance->config.thread_stack_size) {
        instance->config.thread_stack_size = USB_PD_DEFAULT_STACK_SIZE;
    }

    instance->pubsub = furi_pubsub_alloc();
    instance->init_flag = furi_event_flag_alloc();

    instance->thread = furi_thread_alloc_ex("UsbPd", instance->config.thread_stack_size, usb_pd_worker, instance);
    // PD runs on millisecond deadlines (tReceive 1.1 ms for our GoodCRC); at
    // Normal the worker waits out the time slices of busy services.
    furi_thread_set_priority(instance->thread, FuriThreadPriorityHigh);

    return instance;
}

bool usb_pd_start(UsbPd* instance) {
    furi_check(instance);
    furi_check(!instance->init_ok);

    furi_thread_start(instance->thread);
    furi_event_flag_wait(instance->init_flag, USB_PD_INIT_FLAG_DONE, FuriFlagWaitAny, FuriWaitForever);
    if(!instance->init_ok) {
        furi_thread_join(instance->thread);
    }
    return instance->init_ok;
}

void usb_pd_free(UsbPd* instance) {
    furi_check(instance);

    if(instance->init_ok) {
        furi_event_loop_set_custom_event(instance->event_loop, UsbPdLoopEventStop);
        furi_thread_join(instance->thread);
    }
    furi_thread_free(instance->thread);

    furi_event_flag_free(instance->init_flag);
    furi_pubsub_free(instance->pubsub);
    free(instance);
}

FuriPubSub* usb_pd_get_pubsub(UsbPd* instance) {
    furi_check(instance);
    return instance->pubsub;
}

UcsiPpmConnectorState usb_pd_get_connector_state(UsbPd* instance) {
    furi_check(instance);
    return instance->state_snapshot;
}

bool usb_pd_get_contract(UsbPd* instance, UcsiPpmContractInfo* out) {
    furi_check(instance);
    furi_check(out);
    FURI_CRITICAL_ENTER();
    *out = instance->contract_snapshot;
    FURI_CRITICAL_EXIT();
    return out->contract_in_place;
}

bool usb_pd_ucsi_read(UsbPd* instance, uint16_t offset, uint16_t length, uint8_t* data) {
    furi_check(instance);
    furi_check(data);
    if((uint32_t)offset + (uint32_t)length > USB_PD_UCSI_REGFILE_SIZE) return false;
    if(length == 0) return true;

    UsbPdUcsiLockState lock = usb_pd_ucsi_lock(instance);
    memcpy(data, &instance->ucsi_regfile[offset], length);
    usb_pd_ucsi_unlock(instance, lock);
    return true;
}

const volatile uint8_t* usb_pd_ucsi_image(const UsbPd* instance) {
    furi_check(instance);
    return instance->ucsi_regfile;
}

// CONTROL and MESSAGE_OUT are not adjacent, so a legal write is inside one.
static bool usb_pd_ucsi_is_opm_writable(uint32_t offset, uint32_t length) {
    const uint32_t end = offset + length;
    if(offset >= USB_PD_UCSI_OFFSET_CONTROL && end <= USB_PD_UCSI_OFFSET_CONTROL + USB_PD_UCSI_SIZE_CONTROL) {
        return true;
    }
    if(offset >= USB_PD_UCSI_OFFSET_MESSAGE_OUT && end <= USB_PD_UCSI_OFFSET_MESSAGE_OUT + USB_PD_UCSI_SIZE_MESSAGE_OUT) {
        return true;
    }
    return false;
}

bool usb_pd_ucsi_write(UsbPd* instance, uint16_t offset, uint16_t length, const uint8_t* data) {
    furi_check(instance);
    furi_check(data);
    if(length == 0) return true;
    if(!usb_pd_ucsi_is_opm_writable(offset, length)) return false;

    // Doorbell on the last byte of CONTROL: a host writing byte by byte puts
    // the opcode, CONTROL[0], first.
    const uint32_t control_end = USB_PD_UCSI_OFFSET_CONTROL + USB_PD_UCSI_SIZE_CONTROL;
    const bool doorbell = offset < control_end && (uint32_t)offset + length >= control_end;
    UsbPdUcsiLockState lock = usb_pd_ucsi_lock(instance);
    memcpy(&instance->ucsi_regfile[offset], data, length);
    if(doorbell) {
        usb_pd_doorbell_ring(&instance->doorbell);
        usb_pd_doorbell_mask_cci(&instance->doorbell, &instance->ucsi_regfile[USB_PD_UCSI_OFFSET_CCI]);
    }
    usb_pd_ucsi_unlock(instance, lock);

    if(doorbell) {
        furi_event_loop_set_custom_event(instance->event_loop, UsbPdLoopEventUcsiControl);
    }
    return true;
}

void usb_pd_reset(UsbPd* instance) {
    furi_check(instance);
    const UsbPdUcsiLockState lock = usb_pd_ucsi_lock(instance);
    usb_pd_doorbell_reset(&instance->doorbell);
    usb_pd_ucsi_unlock(instance, lock);
    furi_event_loop_set_custom_event(instance->event_loop, UsbPdLoopEventReset);
}

void usb_pd_notify_sink_limits_applied(UsbPd* instance, uint32_t seq) {
    furi_check(instance);
    instance->sink_limits_applied_seq = seq;
    furi_event_loop_set_custom_event(instance->event_loop, UsbPdLoopEventSinkLimitsApplied);
}
