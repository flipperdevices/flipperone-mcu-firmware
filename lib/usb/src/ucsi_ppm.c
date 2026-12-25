#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_phy.h"
#include "ucsi_ppm_tc.h"
#include "ucsi_ppm_prl.h"
#include "ucsi_ppm_pe.h"
#include "ucsi_ppm_pwr.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define TAG "UcsiPpm"

// Real traffic settles in two or three pumps; the bound keeps a pin wedged
// low from hanging the worker.
#define UCSI_PPM_PHY_IRQ_DRAIN_LIMIT 8u

void ucsi_ppm_log(const UcsiPpm* ppm, UcsiPpmLogLevel level, const char* module, const char* fmt, ...) {
    if(!ppm || !ppm->config.log) return;
    va_list args;
    va_start(args, fmt);
    ppm->config.log(ppm->config.hal_ctx, level, module, fmt, args);
    va_end(args);
}

static bool ranges_overlap(uint16_t a_begin, uint16_t a_end, uint16_t b_begin, uint16_t b_end) {
    return a_begin < b_end && b_begin < a_end;
}

// The fields the PPM owns. A write to a reserved byte is dropped, not
// refused (docs/ucsi-commands.md §1).
static bool range_touches_readonly(uint16_t offset, uint16_t length) {
    const uint16_t end = (uint16_t)(offset + length);

    if(ranges_overlap(offset, end, UCSI_PPM_OFFSET_VERSION, UCSI_PPM_OFFSET_VERSION + UCSI_PPM_SIZE_VERSION)) {
        return true;
    }
    if(ranges_overlap(offset, end, UCSI_PPM_OFFSET_CCI, UCSI_PPM_OFFSET_CCI + UCSI_PPM_SIZE_CCI)) {
        return true;
    }
    if(ranges_overlap(offset, end, UCSI_PPM_OFFSET_MESSAGE_IN, UCSI_PPM_OFFSET_MESSAGE_IN + UCSI_PPM_SIZE_MESSAGE_IN)) {
        return true;
    }
    return false;
}

static bool config_is_valid(const UcsiPpmConfig* c) {
    // What init refuses: docs/integration.md §2.
    if(!c->time_ms) return false;
    if(!c->alert) return false;
    if(!c->i2c_read) return false;
    if(!c->i2c_write) return false;
    if(!c->gpio_write_vbus_source) return false;
    if(!c->power_supply_set) return false;
    if(!c->has_alt_power) return false;

    // The four FUSB302 address variants (datasheet Table 15).
    if(c->fusb302_i2c_addr < 0x22 || c->fusb302_i2c_addr > 0x25) return false;

    if(c->source_caps.count == 0 || c->source_caps.count > UCSI_PPM_MAX_PDOS) return false;
    if(c->sink_caps.count == 0 || c->sink_caps.count > UCSI_PPM_MAX_PDOS) return false;
    uint8_t at;
    if(ucsi_ppm_pdo_list_fault(&c->source_caps, &at) || ucsi_ppm_pdo_list_fault(&c->sink_caps, &at)) {
        return false;
    }
    // A Request carries currents in 10 mA.
    if(c->sink_min_current_ma % 10u != 0u || !ucsi_ppm_pdo_currents_at_least(&c->sink_caps, c->sink_min_current_ma)) {
        return false;
    }
    if(!ucsi_ppm_pdo_source_voltages_separable(&c->source_caps)) {
        return false;
    }
    if(!ucsi_ppm_pdo_fixed_voltages_ascending(&c->source_caps) || !ucsi_ppm_pdo_fixed_voltages_ascending(&c->sink_caps)) {
        return false;
    }
    if(!ucsi_ppm_pdo_source_currents_on_step(&c->source_caps, c->source_current_step_ma)) {
        return false;
    }

    // A Source_Capabilities_Extended with VID 0 names nobody.
    if(c->identity.vid == 0u || c->identity.pid == 0u) {
        return false;
    }

    if(c->initial_cc_operation_mode == UcsiPpmCcModeDisabled && !c->supports_disabled_state) {
        return false;
    }

    // Features GET_CAPABILITY would offer and nothing here does.
    if(c->supports_alt_mode_details || c->supports_alt_mode_override || c->supports_external_supply_notif || c->supports_get_pd_message ||
       c->supports_get_attention_vdo || c->supports_fw_update_request || c->supports_security_request || c->supports_set_retimer_mode || c->supports_chunking) {
        return false;
    }

    // GET_CAPABILITY's bmPowerSource needs at least one bit.
    if(!c->power_source_ac && !c->power_source_other && !c->power_source_vbus) {
        return false;
    }

    return true;
}

// VERSION is BCD, little-endian.
static void regfile_reset(UcsiPpm* ppm) {
    memset(ppm->regfile, 0, sizeof(ppm->regfile));
    ppm->regfile[UCSI_PPM_OFFSET_VERSION + 0] = (uint8_t)(UCSI_PPM_VERSION_UCSI & 0xFFu);
    ppm->regfile[UCSI_PPM_OFFSET_VERSION + 1] = (uint8_t)((UCSI_PPM_VERSION_UCSI >> 8) & 0xFFu);
    ppm->regfile[UCSI_PPM_OFFSET_VERSION + 2] = 0u;
}

UcsiPpm* ucsi_ppm_alloc(void) {
    UcsiPpm* ppm = (UcsiPpm*)malloc(sizeof(UcsiPpm));
    ppm->lifecycle = UcsiPpmLifecycleAllocated;
    return ppm;
}

void ucsi_ppm_free(UcsiPpm* ppm) {
    if(!ppm) return;
    if(ppm->lifecycle == UcsiPpmLifecycleInitialized) {
        (void)ucsi_ppm_deinit(ppm);
    }
    free(ppm);
}

UcsiPpmStatus ucsi_ppm_init(UcsiPpm* ppm, const UcsiPpmConfig* config) {
    if(!ppm || !config) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle == UcsiPpmLifecycleInitialized) return UcsiPpmStatusAlreadyInitialized;
    if(!config_is_valid(config)) return UcsiPpmStatusInvalidConfig;

    ppm->config = *config;
    ppm->product_source_caps = config->source_caps;
    ppm->product_sink_caps = config->sink_caps;
    // The product's sink path is on at boot; the reset below only puts it
    // back when the OPM switched it off.
    ppm->sink_path_enabled = true;
    regfile_reset(ppm);
    ucsi_ppm_cmd_reset_state(ppm);
    ppm->pending_flags = 0u;
    ppm->phy_irq_undrained_ticks = 0u;
    ppm->phy_irq_retry_ms = 0u;

    UcsiPpmStatus s = ucsi_ppm_phy_init(ppm);
    if(s != UcsiPpmStatusOk) return UcsiPpmStatusHalError;

    s = ucsi_ppm_tc_init(ppm);
    if(s != UcsiPpmStatusOk) return UcsiPpmStatusHalError;

    (void)ucsi_ppm_prl_init(ppm);
    (void)ucsi_ppm_pe_init(ppm);

    ppm->lifecycle = UcsiPpmLifecycleInitialized;
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_deinit(UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;

    // Type-C first: it stops the toggle, which would otherwise fight the
    // termination writes of phy_deinit.
    (void)ucsi_ppm_tc_deinit(ppm);
    (void)ucsi_ppm_phy_deinit(ppm);

    ppm->lifecycle = UcsiPpmLifecycleAllocated;
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_reset(UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;

    // The command layer first: the notification mask goes to zero, so the
    // detach the teardown reports waits in the Connector Status Change
    // bitmap for the OPM's next GET_CONNECTOR_STATUS instead of an alert.
    ucsi_ppm_cmd_reset_state(ppm);

    // Type-C tears the session down as a detach would and re-inits the chip
    // on the way (docs/integration.md §5).
    // What the chip did not take the tick writes again; the rest is reset
    // all the same.
    const UcsiPpmStatus s = ucsi_ppm_tc_reset(ppm);

    (void)ucsi_ppm_prl_reset(ppm);
    ucsi_ppm_prl_reset_spec_rev(ppm);
    (void)ucsi_ppm_pe_reset(ppm);

    regfile_reset(ppm);
    ppm->pending_flags = 0u;
    ppm->phy_irq_undrained_ticks = 0u;
    ppm->phy_irq_retry_ms = 0u;
    return s == UcsiPpmStatusOk ? UcsiPpmStatusOk : UcsiPpmStatusHalError;
}

UcsiPpmStatus ucsi_ppm_register_read(UcsiPpm* ppm, uint16_t offset, uint16_t length, uint8_t* buf) {
    if(!ppm || !buf) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;
    if((uint32_t)offset + (uint32_t)length > UCSI_PPM_REGFILE_SIZE) {
        return UcsiPpmStatusInvalidArg;
    }
    if(length == 0) return UcsiPpmStatusOk;

    memcpy(buf, &ppm->regfile[offset], length);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_register_write(UcsiPpm* ppm, uint16_t offset, uint16_t length, const uint8_t* buf) {
    if(!ppm || !buf) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;
    if((uint32_t)offset + (uint32_t)length > UCSI_PPM_REGFILE_SIZE) {
        return UcsiPpmStatusInvalidArg;
    }
    if(length == 0) return UcsiPpmStatusOk;
    if(range_touches_readonly(offset, length)) return UcsiPpmStatusInvalidArg;

    const uint16_t end = (uint16_t)(offset + length);
    for(uint16_t i = offset; i < end; ++i) {
        const bool in_reserved1 = (i == UCSI_PPM_OFFSET_RESERVED1);
        const bool in_reserved2 = (i == UCSI_PPM_OFFSET_RESERVED2);
        const bool in_reserved3 = (i == UCSI_PPM_OFFSET_RESERVED3);
        if(in_reserved1 || in_reserved2 || in_reserved3) continue;
        ppm->regfile[i] = buf[i - offset];
    }

    if(offset == UCSI_PPM_OFFSET_CONTROL_COMMAND && ppm->regfile[UCSI_PPM_OFFSET_CONTROL_COMMAND] != 0) {
        ucsi_ppm_cmd_dispatch(ppm);
        // Nothing is being received here, so a message the command queued
        // goes out now rather than at the next tick.
        ucsi_ppm_prl_flush_tx(ppm);
    }

    return UcsiPpmStatusOk;
}

static void phy_event_sink_to_l3(void* ctx, const UcsiPpmPhyEvent* event) {
    UcsiPpm* ppm = (UcsiPpm*)ctx;
    ucsi_ppm_tc_handle_phy_event(ppm, event);
    ucsi_ppm_prl_handle_phy_event(ppm, event);
    ucsi_ppm_pe_handle_phy_event(ppm, event);
}

static uint32_t phy_irq_retry_left_ms(const UcsiPpm* ppm) {
    const uint32_t waited = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->phy_irq_undrained_at_ms);
    return waited >= ppm->phy_irq_retry_ms ? 0u : ppm->phy_irq_retry_ms - waited;
}

// The tick's pumping left INT_N low, or a frame unread: when to pump next
// (docs/protocol.md §3).
static void phy_irq_not_drained(UcsiPpm* ppm, bool fault, uint32_t pump_ms) {
    const uint32_t before = ppm->phy_irq_retry_ms;
    uint32_t retry;
    if(fault) {
        // Short, as a message may be waiting in the chip.
        retry = pump_ms >= UCSI_PPM_PHY_BUS_HUNG_MS ? UCSI_PPM_PHY_IRQ_STUCK_RETRY_MS : before * 2u;
        if(retry == 0u) {
            retry = 1u;
        }
        if(retry > UCSI_PPM_PHY_IRQ_STUCK_RETRY_MS) {
            retry = UCSI_PPM_PHY_IRQ_STUCK_RETRY_MS;
        }
    } else {
        if(ppm->phy_irq_undrained_ticks < UCSI_PPM_PHY_IRQ_STUCK_TICKS) {
            ppm->phy_irq_undrained_ticks++;
        }
        retry = ppm->phy_irq_undrained_ticks < UCSI_PPM_PHY_IRQ_STUCK_TICKS ? 0u : UCSI_PPM_PHY_IRQ_STUCK_RETRY_MS;
    }
    if(before != UCSI_PPM_PHY_IRQ_STUCK_RETRY_MS) {
        UCSI_LOG_W(ppm, "chip not drained, %s, next pump in %u ms", fault ? "the pump failed" : "all pumps used", (unsigned)retry);
    }
    ppm->phy_irq_retry_ms = retry;
    ppm->phy_irq_undrained_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    if(retry != 0u) {
        // What the send points between the pumps raised.
        (void)__atomic_fetch_and(&ppm->pending_flags, ~UCSI_PPM_PENDING_PHY_IRQ, __ATOMIC_SEQ_CST);
    }
}

UcsiPpmStatus ucsi_ppm_tick(UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;

    // INT_N is a level: pump while it stays low, with a send point after each
    // pump (docs/protocol.md §3). The flags are taken atomically, as the
    // notifications may run from an interrupt (docs/integration.md §2).
    uint32_t flags = __atomic_fetch_and(&ppm->pending_flags, ~UCSI_PPM_PENDING_PHY_IRQ, __ATOMIC_SEQ_CST);
    if(ppm->phy_irq_retry_ms != 0u) {
        // Pumped at once, a chip that cannot be drained would keep this
        // thread running for as long as INT_N stays low.
        if(phy_irq_retry_left_ms(ppm) == 0u) {
            flags |= UCSI_PPM_PENDING_PHY_IRQ;
        } else {
            flags &= ~UCSI_PPM_PENDING_PHY_IRQ;
        }
    }
    if(flags & UCSI_PPM_PENDING_PHY_IRQ) {
        bool drained = false;
        // A pump that failed is not repeated here: on a hung bus each one
        // waits for the bus's timeout.
        bool fault = false;
        uint32_t pump_ms = 0u;
        for(uint32_t i = 0u; i < UCSI_PPM_PHY_IRQ_DRAIN_LIMIT && !drained && !fault; i++) {
            const uint32_t start = ppm->config.time_ms(ppm->config.hal_ctx);
            fault = ucsi_ppm_phy_pump(ppm, phy_event_sink_to_l3, ppm) != UcsiPpmStatusOk;
            pump_ms = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - start);
            ucsi_ppm_prl_flush_tx(ppm);
            // Without an INT_N pin this reads false: one pump per tick.
            drained = !ucsi_ppm_phy_int_asserted(ppm) && !ppm->phy_rx_again;
        }
        if(drained) {
            ppm->phy_irq_undrained_ticks = 0u;
            ppm->phy_irq_retry_ms = 0u;
        } else {
            phy_irq_not_drained(ppm, fault, pump_ms);
        }
    }
    flags = __atomic_fetch_and(&ppm->pending_flags, ~UCSI_PPM_PENDING_POWER_SUPPLY_RDY, __ATOMIC_SEQ_CST);
    if(flags & UCSI_PPM_PENDING_POWER_SUPPLY_RDY) {
        ucsi_ppm_pe_on_power_supply_ready(ppm);
    }

    ucsi_ppm_tc_tick(ppm);
    ucsi_ppm_pe_tick(ppm);
    ucsi_ppm_pwr_tick(ppm);

    // After both state machines, so a contract that just came up is reported
    // instead of the Rp advertisement it replaces; our own Rp likewise
    // follows what PE just decided.
    ucsi_ppm_tc_update_sink_limits(ppm);
    ucsi_ppm_tc_update_source_rp(ppm);
    ucsi_ppm_cmp_pass_end(ppm);

    // What the tick itself queued; the loop above only sent what PE answered
    // while reading.
    ucsi_ppm_prl_flush_tx(ppm);
    ucsi_ppm_pe_pass_end(ppm);

    return UcsiPpmStatusOk;
}

uint32_t ucsi_ppm_next_timeout_ms(const UcsiPpm* ppm) {
    if(!ppm) return UCSI_PPM_NO_TIMEOUT;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UCSI_PPM_NO_TIMEOUT;

    // Unconsumed notify_* flags mean work is already due.
    if(ppm->pending_flags) return 0u;

    const uint32_t tc = ucsi_ppm_tc_next_timeout_ms(ppm);
    const uint32_t pe = ucsi_ppm_pe_next_timeout_ms(ppm);
    const uint32_t pwr = ucsi_ppm_pwr_next_timeout_ms(ppm);
    const uint32_t cmp = ucsi_ppm_cmp_next_timeout_ms(ppm);
    uint32_t next = tc < pe ? tc : pe;
    if(pwr < next) {
        next = pwr;
    }
    if(cmp < next) {
        next = cmp;
    }
    if(ppm->phy_irq_retry_ms == 0u || !ucsi_ppm_phy_int_asserted(ppm)) {
        const uint32_t prl = ucsi_ppm_prl_next_timeout_ms(ppm);
        if(prl < next) {
            next = prl;
        }
    }
    if(ppm->phy_irq_retry_ms != 0u) {
        // The send point does nothing while INT_N is low, so the protocol
        // layer's deadlines, once due, would ask for a tick every time.
        const uint32_t retry = phy_irq_retry_left_ms(ppm);
        if(retry < next) {
            next = retry;
        }
    }
    return next;
}

UcsiPpmStatus ucsi_ppm_notify_fusb302_irq(UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;
    // Safe from any context (docs/integration.md §2).
    (void)__atomic_fetch_or(&ppm->pending_flags, UCSI_PPM_PENDING_PHY_IRQ, __ATOMIC_SEQ_CST);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_notify_power_supply_ready(UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;
    (void)__atomic_fetch_or(&ppm->pending_flags, UCSI_PPM_PENDING_POWER_SUPPLY_RDY, __ATOMIC_SEQ_CST);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_notify_sink_limits_applied(UcsiPpm* ppm, uint32_t seq) {
    if(!ppm) {
        return UcsiPpmStatusInvalidArg;
    }
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) {
        return UcsiPpmStatusNotInitialized;
    }
    __atomic_store_n(&ppm->sink_limits_applied_seq, seq, __ATOMIC_SEQ_CST);
    return UcsiPpmStatusOk;
}

UcsiPpmConnectorState ucsi_ppm_get_connector_state(const UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStateDisabled;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStateDisabled;
    switch((UcsiPpmTcState)ppm->tc_state) {
    case UcsiPpmTcStateDisabled:
        return UcsiPpmStateDisabled;
    case UcsiPpmTcStateUnattached:
        return UcsiPpmStateUnattached;
    case UcsiPpmTcStateAttachWait:
        return UcsiPpmStateAttachWait;
    case UcsiPpmTcStateAttachedSrc:
        return UcsiPpmStateAttachedSrc;
    case UcsiPpmTcStateAttachedSnk:
        return UcsiPpmStateAttachedSnk;
    case UcsiPpmTcStateErrorRecovery:
        return UcsiPpmStateErrorRecovery;
    }
    return UcsiPpmStateUnattached;
}

UcsiPpmStatus ucsi_ppm_get_contract(const UcsiPpm* ppm, UcsiPpmContractInfo* out) {
    if(!ppm || !out) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;
    memset(out, 0, sizeof(*out));
    if(ppm->pe_contract.in_place) {
        out->contract_in_place = true;
        out->voltage_mv = ppm->pe_contract.voltage_mv;
        out->current_ma = ppm->pe_contract.current_ma;
        out->is_source = ppm->tc_role_is_src;
        out->is_dfp = ppm->pe_data_role_is_dfp;
        out->voltage_in_transition = ucsi_ppm_pe_snk_voltage_in_transition(ppm);
    }
    return UcsiPpmStatusOk;
}
