#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_phy.h"
#include "ucsi_ppm_tc.h"
#include "ucsi_ppm_prl.h"
#include "ucsi_ppm_pe.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#define TAG "UcsiPpm"

// Bound on the level-drain loop in ucsi_ppm_tick. Only a pin wedged low can
// reach it — real back-to-back traffic settles in two or three passes — so it
// exists to keep a hardware fault from hanging the worker, not to ration work.
#define UCSI_PPM_PHY_IRQ_DRAIN_LIMIT 8u

void ucsi_ppm_log(const UcsiPpm* ppm, UcsiPpmLogLevel level, const char* module, const char* fmt, ...) {
    if(!ppm || !ppm->config.log) return;
    va_list args;
    va_start(args, fmt);
    ppm->config.log(ppm->config.hal_ctx, level, module, fmt, args);
    va_end(args);
}

// Two byte ranges [a_begin, a_end) and [b_begin, b_end) overlap
// iff a_begin < b_end && b_begin < a_end.
static bool ranges_overlap(uint16_t a_begin, uint16_t a_end, uint16_t b_begin, uint16_t b_end) {
    return a_begin < b_end && b_begin < a_end;
}

// Check whether a write range touches an OPM-read-only region (docs/integration.md §5):
// VERSION, CCI, MESSAGE_IN. RESERVED is not read-only — writes to it are
// silently dropped, not rejected.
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

// Fixed Supply PDO at vSafe5V: bits 31:30 == 00b, voltage field == 100
// (5000 mV / 50 mV unit). See docs/policy-engine.md §9, Table 6-9 / Table 6-14 (PD R3.0).
#define PDO_TYPE_MASK             0xC0000000u
#define PDO_TYPE_FIXED            0x00000000u
#define PDO_FIXED_VOLTAGE_FIELD   0x000FFC00u
#define PDO_FIXED_VOLTAGE_5V_BITS (100u << 10)

static bool pdo_is_fixed_5v(UcsiPpmPdo pdo) {
    if((pdo & PDO_TYPE_MASK) != PDO_TYPE_FIXED) return false;
    if((pdo & PDO_FIXED_VOLTAGE_FIELD) != PDO_FIXED_VOLTAGE_5V_BITS) return false;
    return true;
}

static bool config_is_valid(const UcsiPpmConfig* c) {
    // Required callbacks must be non-NULL (docs/integration.md §2).
    if(!c->time_ms) return false;
    if(!c->alert) return false;
    if(!c->i2c_read) return false;
    if(!c->i2c_write) return false;
    if(!c->gpio_write_vbus_source) return false;
    if(!c->power_supply_set) return false;
    if(!c->has_alt_power) return false;

    // FUSB302 I2C address (the datasheet: 0x22..0x25).
    if(c->fusb302_i2c_addr < 0x22 || c->fusb302_i2c_addr > 0x25) return false;

    // PDO lists: at least one entry, no more than max, first is Fixed 5V.
    if(c->source_caps.count == 0 || c->source_caps.count > UCSI_PPM_MAX_PDOS) return false;
    if(c->sink_caps.count == 0 || c->sink_caps.count > UCSI_PPM_MAX_PDOS) return false;
    if(!pdo_is_fixed_5v(c->source_caps.pdos[0])) return false;
    if(!pdo_is_fixed_5v(c->sink_caps.pdos[0])) return false;

    // A Source_Capabilities_Extended with VID 0 names nobody.
    if(c->identity.vid == 0u || c->identity.pid == 0u) {
        return false;
    }

    // Disabled CC mode requires the device to advertise Disabled State Support.
    if(c->initial_cc_operation_mode == UcsiPpmCcModeDisabled && !c->supports_disabled_state) {
        return false;
    }

    // bmPowerSource: at least one of AC / Other / VBUS must be set
    // (docs/ucsi-commands.md §7 GET_CAPABILITY bmAttributes).
    if(!c->power_source_ac && !c->power_source_other && !c->power_source_vbus) {
        return false;
    }

    return true;
}

// Fill regfile with initial values (docs/integration.md §2):
// VERSION = UCSI_PPM_VERSION_UCSI (BCD, little-endian 24 bits),
// everything else zero.
static void regfile_reset(UcsiPpm* ppm) {
    memset(ppm->regfile, 0, sizeof(ppm->regfile));
    ppm->regfile[UCSI_PPM_OFFSET_VERSION + 0] = (uint8_t)(UCSI_PPM_VERSION_UCSI & 0xFFu);
    ppm->regfile[UCSI_PPM_OFFSET_VERSION + 1] = (uint8_t)((UCSI_PPM_VERSION_UCSI >> 8) & 0xFFu);
    ppm->regfile[UCSI_PPM_OFFSET_VERSION + 2] = 0u;
}

UcsiPpm* ucsi_ppm_alloc(void) {
    UcsiPpm* ppm = (UcsiPpm*)malloc(sizeof(UcsiPpm));
    if(!ppm) return NULL;
    memset(ppm, 0, sizeof(*ppm));
    ppm->lifecycle = UcsiPpmLifecycleAllocated;
    return ppm;
}

void ucsi_ppm_free(UcsiPpm* ppm) {
    if(!ppm) return;
    if(ppm->lifecycle == UcsiPpmLifecycleInitialized) {
        // docs/integration.md §2: free auto-deinits if still initialized.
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

    // docs/integration.md §2: bring up L4 (FUSB302). Any I²C error stops init.
    UcsiPpmStatus s = ucsi_ppm_phy_init(ppm);
    if(s != UcsiPpmStatusOk) return UcsiPpmStatusHalError;

    // Step 5: kick L3 Type-C SM into initial Unattached.* (or Disabled).
    s = ucsi_ppm_tc_init(ppm);
    if(s != UcsiPpmStatusOk) return UcsiPpmStatusHalError;

    // PRL state (MessageID counters etc) starts clean.
    (void)ucsi_ppm_prl_init(ppm);
    (void)ucsi_ppm_pe_init(ppm);

    ppm->lifecycle = UcsiPpmLifecycleInitialized;
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_deinit(UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;

    // Tear down in reverse order: stop toggling first so SWITCHES0/1
    // resets in phy_deinit aren't fighting the toggle state machine.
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
    // on the way (docs/integration.md §5, docs/ucsi-commands.md §7 PPM_RESET).
    const UcsiPpmStatus s = ucsi_ppm_tc_reset(ppm);
    if(s != UcsiPpmStatusOk) return UcsiPpmStatusHalError;

    (void)ucsi_ppm_prl_reset(ppm);
    // The partner, if any, is gone with the session: the next one is met at
    // R3.0 (docs/protocol.md §7).
    ucsi_ppm_prl_reset_spec_rev(ppm);
    (void)ucsi_ppm_pe_reset(ppm);

    regfile_reset(ppm);
    ppm->pending_flags = 0u;
    return UcsiPpmStatusOk;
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

    // Apply byte-by-byte to skip the RESERVED zones silently
    // (docs/ucsi-commands.md §1).
    const uint16_t end = (uint16_t)(offset + length);
    for(uint16_t i = offset; i < end; ++i) {
        const bool in_reserved1 = (i == UCSI_PPM_OFFSET_RESERVED1);
        const bool in_reserved2 = (i == UCSI_PPM_OFFSET_RESERVED2);
        const bool in_reserved3 = (i == UCSI_PPM_OFFSET_RESERVED3);
        if(in_reserved1 || in_reserved2 || in_reserved3) continue;
        ppm->regfile[i] = buf[i - offset];
    }

    // A non-zero write to CONTROL[0] (Command opcode byte) triggers L2
    // command dispatch (docs/ucsi-commands.md §2).
    if(offset == UCSI_PPM_OFFSET_CONTROL_COMMAND && ppm->regfile[UCSI_PPM_OFFSET_CONTROL_COMMAND] != 0) {
        ucsi_ppm_cmd_dispatch(ppm);
        // A command that asked PE to talk to the partner — SET_PDR, SET_UOR,
        // SET_POWER_LEVEL — queued a message. Nothing is being received here,
        // so the half-duplex reason to wait does not apply: send it now rather
        // than leave it for whenever the next tick happens.
        ucsi_ppm_prl_flush_tx(ppm);
    }

    return UcsiPpmStatusOk;
}

// L4 → L3 event sink. Each event kind is meaningful to exactly one of the
// L3 layers in v1, but we fan out to all of them and let each filter what
// it cares about. Cheap (most handlers exit immediately on default branch).
static void phy_event_sink_to_l3(void* ctx, const UcsiPpmPhyEvent* event) {
    UcsiPpm* ppm = (UcsiPpm*)ctx;
    ucsi_ppm_tc_handle_phy_event(ppm, event);
    ucsi_ppm_prl_handle_phy_event(ppm, event);
    ucsi_ppm_pe_handle_phy_event(ppm, event);
}

UcsiPpmStatus ucsi_ppm_tick(UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;

    // Drain FUSB302 IRQ if the ISR-context caller flagged one.
    //
    // INT_N is a level, not a pulse: the chip holds it low until every
    // interrupt register reads back clear. A flag that gets set while we are
    // mid-pump therefore never produces a second falling edge, and an
    // edge-triggered caller goes deaf until its next fallback poll — long
    // enough for a chatty partner's Soft_Reset to time out and escalate to
    // Hard Reset. So keep pumping while the pin says there is more.
    //
    // Taken with an atomic read-modify-write: the notifications may run from
    // an interrupt, between this load and the store that would otherwise
    // follow it (docs/integration.md §2).
    uint32_t flags = __atomic_fetch_and(&ppm->pending_flags, ~UCSI_PPM_PENDING_PHY_IRQ, __ATOMIC_SEQ_CST);
    if(flags & UCSI_PPM_PENDING_PHY_IRQ) {
        bool drained = false;
        for(uint32_t i = 0u; i < UCSI_PPM_PHY_IRQ_DRAIN_LIMIT && !drained; i++) {
            (void)ucsi_ppm_phy_pump(ppm, phy_event_sink_to_l3, ppm);
            // The receive FIFO is empty as of this pass, so the half-duplex PHY
            // is free: now is when an answer PE queued while we were reading may
            // go out. Between passes rather than after the loop, so a partner
            // that keeps talking cannot hold our reply past SenderResponse.
            // The flush itself looks at the pin and defers to the next pass
            // while the chip has more to tell.
            ucsi_ppm_prl_flush_tx(ppm);
            // Nothing left to service, or no pin to read: the caller polls,
            // one pump is all we can do.
            drained = !ucsi_ppm_phy_int_asserted(ppm);
        }
        if(!drained) UCSI_LOG_W(ppm, "int still asserted after %u pumps", (unsigned)UCSI_PPM_PHY_IRQ_DRAIN_LIMIT);
    }
    // Power-supply settled signal from caller — drives PE source-side
    // PS_RDY emission.
    flags = __atomic_fetch_and(&ppm->pending_flags, ~UCSI_PPM_PENDING_POWER_SUPPLY_RDY, __ATOMIC_SEQ_CST);
    if(flags & UCSI_PPM_PENDING_POWER_SUPPLY_RDY) {
        ucsi_ppm_pe_on_power_supply_ready(ppm);
    }

    // Advance time-dependent TC state (AttachWait debounce expiry today).
    ucsi_ppm_tc_tick(ppm);
    ucsi_ppm_pe_tick(ppm);

    // After both state machines have settled, so a contract that just came up
    // is reported instead of the Rp advertisement it replaces.
    ucsi_ppm_tc_update_sink_current_limit(ppm);
    // Same reason, mirrored: our own Rp follows what PE just decided. Cheap
    // when nothing moved — the write is change-gated.
    ucsi_ppm_tc_update_source_rp(ppm);

    // Anything the tick itself queued — a source-capability retransmission, or a
    // message an OPM command asked for just before this tick — leaves here. The
    // drain loop above only flushes what PE answered while reading.
    ucsi_ppm_prl_flush_tx(ppm);

    return UcsiPpmStatusOk;
}

uint32_t ucsi_ppm_next_timeout_ms(const UcsiPpm* ppm) {
    if(!ppm) return UCSI_PPM_NO_TIMEOUT;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UCSI_PPM_NO_TIMEOUT;

    // Unconsumed notify_* flags mean work is already due.
    if(ppm->pending_flags) return 0u;

    const uint32_t tc = ucsi_ppm_tc_next_timeout_ms(ppm);
    const uint32_t pe = ucsi_ppm_pe_next_timeout_ms(ppm);
    const uint32_t prl = ucsi_ppm_prl_next_timeout_ms(ppm);
    uint32_t next = tc < pe ? tc : pe;
    return prl < next ? prl : next;
}

UcsiPpmStatus ucsi_ppm_notify_fusb302_irq(UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;
    // Safe from any context, the tick's own read-modify-write included
    // (docs/integration.md §2).
    (void)__atomic_fetch_or(&ppm->pending_flags, UCSI_PPM_PENDING_PHY_IRQ, __ATOMIC_SEQ_CST);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_notify_power_supply_ready(UcsiPpm* ppm) {
    if(!ppm) return UcsiPpmStatusInvalidArg;
    if(ppm->lifecycle != UcsiPpmLifecycleInitialized) return UcsiPpmStatusNotInitialized;
    (void)__atomic_fetch_or(&ppm->pending_flags, UCSI_PPM_PENDING_POWER_SUPPLY_RDY, __ATOMIC_SEQ_CST);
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
    if(ppm->pe_explicit_contract) {
        out->contract_in_place = true;
        out->voltage_mv = ppm->pe_negotiated_voltage_mv;
        out->current_ma = ppm->pe_negotiated_current_ma;
        out->is_source = ppm->tc_role_is_src;
        out->is_dfp = ppm->pe_data_role_is_dfp;
    }
    return UcsiPpmStatusOk;
}
