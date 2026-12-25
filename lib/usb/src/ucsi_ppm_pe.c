#include "ucsi_ppm_pe.h"

#include "ucsi_ppm_pwr.h"
#include "ucsi_ppm_cmp.h"
#include "ucsi_ppm_prl.h"
#include "ucsi_ppm_tc.h"

#include <stdio.h>
#include <string.h>


#define TAG "UcsiPe"

// Extended Message Header (PD R3.2 Table 6.48).
#define PD_EXT_HDR_CHUNKED_BIT     (1u << 15)
#define PD_EXT_HDR_DATA_SIZE_MASK  0x01FFu

// MaxExtendedMsgChunkLen (PD R3.2 Table 6.65).
#define PD_EXT_MAX_CHUNK_LEN 26u

#define PD_HDR_MSG_TYPE_MASK  0x001Fu
#define PD_HDR_EXTENDED_BIT   (1u << 15)
#define PD_HDR_DATA_ROLE_BIT  (1u << 5)
#define PD_HDR_SPEC_REV_SHIFT 6u
#define PD_HDR_POWER_ROLE_BIT (1u << 8)
#define PD_HDR_NUM_OBJ_SHIFT  12u
#define PD_HDR_NUM_OBJ_MASK   (0x07u << PD_HDR_NUM_OBJ_SHIFT)

#define PDO_FIXED_CURRENT_MASK    0x3FFu
#define PDO_FIXED_CURRENT_UNIT_MA 10u
// Fixed 5V Sink PDO (PD R3.2 Table 6.9).
#define PDO_SINK_FIXED_DUAL_ROLE_POWER_BIT (1u << 29)

#define RDO_OBJ_POSITION_SHIFT 28u
#define RDO_CAP_MISMATCH_BIT   (1u << 26)
#define RDO_USB_COMMS_BIT      (1u << 25)
#define RDO_NO_USB_SUSPEND_BIT (1u << 24)
#define RDO_OP_CURRENT_SHIFT   10u
#define RDO_OBJ_POSITION_MASK  0x0Fu
#define RDO_CURRENT_MASK       0x3FFu
// vSafe5V, what the first PDO of every Source_Capabilities offers (PD R3.2
// §6.4.1.1).
#define PE_VSAFE5V_MV          5000u
// iSnkStdby and tSnkStdby (PD R3.2 Table 7.24); tSnkNewPower is the same
// 15 ms.
#define PE_SNK_STANDBY_MA      500u
#define PE_SNK_STANDBY_MS      15u

#define UCSI_PPM_PE_SINK_WAIT_CAP_MS   465u // tTypeCSinkWaitCap nominal
// tSenderResponse (PD R3.2 Table 7.9), from the GoodCRC to our frame.
// The partner answers within tReceiverResponse (15 ms), so no slack on top.
#define UCSI_PPM_PE_SENDER_RESPONSE_MS 30u
#define UCSI_PPM_PE_PS_TRANSITION_MS   500u // tPSTransition SPR nominal
// tSrcTransReq (PD R3.2 §7.3, Table 7.23), a maximum: a source's PS_RDY starts
// within it of the Accept's GoodCRC. Ours is written no later than a write's
// way to the wire before it.
#define UCSI_PPM_PE_SRC_TRANS_REQ_MS   325u
// What the write may take after the last look at the clock: the wait for
// the bus the chip shares, 17 ms at the longest measured, and the frame's
// start on the wire.
#define UCSI_PPM_PE_TX_WIRE_MS         20u
#define UCSI_PPM_PE_SOURCE_CAP_MS      150u // tTypeCSendSourceCap nominal
// tSinkRequest (PD R3.2 §7.31.4.1), a minimum.
#define UCSI_PPM_PE_SINK_REQUEST_MS    100u
#define UCSI_PPM_PE_CAPS_COUNT_MAX     50u // nCapsCount
#define UCSI_PPM_PE_HARD_RESET_MAX         2u // nHardResetCount (PD R3.2 Table 7.11)
// Bound on the wait for I_HARDSENT: tHardResetComplete (PD R3.2 Table 7.9)
// plus tick latency. After failed I2C transactions the chip may never report
// it, and an unbounded wait leaves a port that a replug does not revive.
#define UCSI_PPM_PE_HARD_RESET_COMPLETE_MS 20u
#define UCSI_PPM_PE_PS_SOURCE_OFF_MS   800u // tPSSourceOff, 750..920 ms from the Accept's GoodCRC
#define UCSI_PPM_PE_PS_SOURCE_ON_MS    480u // tPSSourceOn
// Empirical: right after a termination flip (SWITCHES0) the FUSB302 NACKs
// FIFOS writes, and a PD_RESET does not cure it. The spec has no value.
#define UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS 50u

#define UCSI_PPM_PE_SOURCE_ON_POLL_MS 10u

// tSafe0V (PD R3.2 Table 4.8). In a PR_Swap the drain plus the settle must
// stay inside the partner's tPSSourceOff.
#define UCSI_PPM_PE_SAFE0V_MS          650u
#define UCSI_PPM_PE_SOURCE_OFF_POLL_MS 10u
// How long the partner's VBUS may stay above vSafe0V after its PS_RDY said it
// was off. Inside tNewSRC (275 ms), which also has to hold our supply's start.
#define UCSI_PPM_PE_PR_SWAP_VBUS_OFF_MS       150u
// The end of all the switch-on's checks after the partner's PS_RDY, start-
// overs included: the VBUS wait and one measurement's grace, still inside
// tNewSRC, and the product's VBUS reading's age (pe_pr_swap_on_limit_ms).
#define UCSI_PPM_PE_PR_SWAP_ON_LIMIT_MS       (UCSI_PPM_PE_PR_SWAP_VBUS_OFF_MS + UCSI_PPM_CMP_GRACE_MS)
// tNewSRC: from the partner's PS_RDY to our VBUS at vSafe5V.
#define UCSI_PPM_PE_NEW_SRC_MS                275u
// tNewSRC less 50 ms taken for our supply to rise: the latest it may go on.
#define UCSI_PPM_PE_PR_SWAP_ON_BUDGET_MS      (UCSI_PPM_PE_NEW_SRC_MS - 50u)
// tSrcRecover (PD R3.2 Table 4.6), from vSafe0V to VBUS back on.
#define UCSI_PPM_PE_SRC_RECOVER_MS 760u
// tSrcRecover's maximum: the switch-on's checks after it, start-overs and
// all, end by then.
#define UCSI_PPM_PE_SRC_RECOVER_MAX_MS        1000u
// tPSHardReset (PD R3.2 Table 7.9, §4.4.1), from the Hard Reset signalling to
// VBUS starting down.
#define UCSI_PPM_PE_PS_HARD_RESET_MS          30u
// tSrcTransition (PD R3.2 Table 4.6) from the Accept's GoodCRC to the supply
// starting to move; a few ms of tick latency fit in the window.
#define UCSI_PPM_PE_SRC_TRANSITION_MS         27u
// The protocol layer's verdict wait (docs/protocol.md §8); past it the Accept
// is taken as delivered.
#define UCSI_PPM_PE_TX_VERDICT_MS             15u
// tChunkingNotSupported (PD R3.2 Table 7.9).
#define UCSI_PPM_PE_CHUNKING_NOT_SUPPORTED_MS 45u

// Give-up for a parked sink AMS waiting for SinkTxOk; no spec timer
// (docs/policy-engine.md §6). Any source AMS ends well inside it.
#define UCSI_PPM_PE_SINK_TX_WAIT_MS 500u

// tSinkTx (PD R3.2 Table 7.9), the source's wait after Rp goes to SinkTxNG
// (§7.31.13.1). The maximum: it is a floor, and our wakeups are coarse.
#define UCSI_PPM_PE_SINK_TX_MS 20u

// The values of ppm->pe_deferred_ams.
typedef enum {
    PeDeferredAmsNone = 0,
    PeDeferredAmsRenegotiate,
    PeDeferredAmsDrSwap,
    PeDeferredAmsPrSwapToSource,
    PeDeferredAmsPrSwapToSink,
    PeDeferredAmsSrcCaps,
    PeDeferredAmsSnkReselect,
    PeDeferredAmsPartnerCaps,
} PeDeferredAms;

static const char* pe_deferred_ams_name(PeDeferredAms kind) {
    switch(kind) {
    case PeDeferredAmsNone:
        return "none";
    case PeDeferredAmsRenegotiate:
        return "renegotiation";
    case PeDeferredAmsDrSwap:
        return "DR_Swap";
    case PeDeferredAmsPrSwapToSource:
        return "PR_Swap to source";
    case PeDeferredAmsPrSwapToSink:
        return "PR_Swap to sink";
    case PeDeferredAmsSrcCaps:
        return "re-advertisement";
    case PeDeferredAmsSnkReselect:
        return "re-selection";
    case PeDeferredAmsPartnerCaps:
        return "partner caps query";
    }
    return "?";
}

static bool pe_ams_free(const UcsiPpm* ppm);
static bool pe_ams_start_allowed(const UcsiPpm* ppm);
static UcsiPpmStatus pe_defer_ams(UcsiPpm* ppm, PeDeferredAms kind, uint16_t current_ma, bool to_dfp);
static void pe_park_begun_ams(UcsiPpm* ppm, PeDeferredAms kind);
static UcsiPpmStatus pe_src_readvertise(UcsiPpm* ppm);
static UcsiPpmStatus pe_query_partner_caps(UcsiPpm* ppm);
static uint8_t pe_partner_query_next(const UcsiPpm* ppm);

static uint16_t pe_build_header(uint8_t msg_type, uint8_t num_objects, bool power_role_src, bool data_role_dfp, uint8_t spec_rev) {
    uint16_t hdr = (uint16_t)(msg_type & PD_HDR_MSG_TYPE_MASK);
    if(data_role_dfp) hdr |= PD_HDR_DATA_ROLE_BIT;
    hdr |= (uint16_t)((uint32_t)(spec_rev & 0x3u) << PD_HDR_SPEC_REV_SHIFT);
    if(power_role_src) hdr |= PD_HDR_POWER_ROLE_BIT;
    hdr |= (uint16_t)(((uint32_t)num_objects & 0x07u) << PD_HDR_NUM_OBJ_SHIFT);
    return hdr;
}

// Maximum Current is the Operating Current, but for a source that offers
// less than the product can hold its input to (config.sink_min_current_ma):
// that minimum then, with Capability Mismatch (PD R3.2 §6.4.2).
static uint32_t pe_build_rdo(const UcsiPpm* ppm, uint8_t obj_position, uint16_t operating_current_ma, bool usb_comms) {
    uint32_t rdo = 0u;
    rdo |= ((uint32_t)(obj_position & 0x07u) << RDO_OBJ_POSITION_SHIFT);
    if(usb_comms) rdo |= RDO_USB_COMMS_BIT;
    rdo |= RDO_NO_USB_SUSPEND_BIT; // PD-managed devices typically refuse USB suspend
    rdo |= ((uint32_t)((operating_current_ma / 10u) & 0x3FFu) << RDO_OP_CURRENT_SHIFT);
    uint16_t max_current_ma = operating_current_ma;
    if(operating_current_ma < ppm->config.sink_min_current_ma) {
        max_current_ma = ppm->config.sink_min_current_ma;
        rdo |= RDO_CAP_MISMATCH_BIT;
    }
    rdo |= ((uint32_t)(max_current_ma / 10u) & 0x3FFu);
    return rdo;
}

static const char* pe_state_str(int state) {
    switch((UcsiPpmPeState)state) {
    case UcsiPpmPeStateIdle: return "Idle";
    case UcsiPpmPeSnkWaitForCapabilities: return "SnkWaitForCaps";
    case UcsiPpmPeSnkWaitForAccept: return "SnkWaitForAccept";
    case UcsiPpmPeSnkWaitForPsRdy: return "SnkWaitForPsRdy";
    case UcsiPpmPeSnkReady: return "SnkReady";
    case UcsiPpmPeSrcSendCapabilities: return "SrcSendCaps";
    case UcsiPpmPeSrcTransitionSupply: return "SrcTransitionSupply";
    case UcsiPpmPeSrcReady: return "SrcReady";
    case UcsiPpmPeSrcReadvertise: return "SrcReadvertise";
    case UcsiPpmPeSrcRecover: return "SrcRecover";
    case UcsiPpmPePendingHardResetSent: return "PendingHardResetSent";
    case UcsiPpmPeWaitForSoftResetAccept: return "WaitForSoftResetAccept";
    case UcsiPpmPeWaitForDrSwapResponse: return "WaitForDrSwapResponse";
    case UcsiPpmPeWaitForPartnerSinkCaps:
        return "WaitForPartnerSinkCaps";
    case UcsiPpmPeWaitForPartnerSourceCaps:
        return "WaitForPartnerSourceCaps";
    case UcsiPpmPePrSwapSnkSendSwap: return "PrSwapSnkSendSwap";
    case UcsiPpmPePrSwapSnkWaitForSourceOff: return "PrSwapSnkWaitSourceOff";
    case UcsiPpmPePrSwapSnkSourceOn: return "PrSwapSnkSourceOn";
    case UcsiPpmPePrSwapSrcSendSwap: return "PrSwapSrcSendSwap";
    case UcsiPpmPePrSwapSrcTransitionToOff: return "PrSwapSrcTransitionToOff";
    case UcsiPpmPePrSwapSrcAssertRd: return "PrSwapSrcAssertRd";
    case UcsiPpmPePrSwapSrcWaitSourceOn: return "PrSwapSrcWaitSourceOn";
    case UcsiPpmPeStateError: return "Error";
    }
    return "?";
}

// The only place pe_state is written: the per-state flags reset here.
static void pe_set_state(UcsiPpm* ppm, int new_state) {
    if(ppm->pe_state == new_state) return;
    UCSI_LOG_I(ppm, "%s -> %s", pe_state_str(ppm->pe_state), pe_state_str(new_state));
    if(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply && ppm->pe_src_ps_rdy_sent && !ppm->pe_src_ps_rdy_written) {
        // The transition's PS_RDY the chip has not taken ends with it,
        // whatever ends it: outside this state nothing holds it back.
        (void)ucsi_ppm_prl_drop_unsent(ppm, PD_MSG_TYPE_PS_RDY, false);
        ppm->pe_src_ps_rdy_sent = false;
    }
    ppm->pe_state = new_state;
    ppm->pe_ams_started = false;
    // PE_SRC_Wait_New_Capabilities is a posture of SrcSendCapabilities and
    // ends with it.
    ppm->pe_src_wait_new_caps = false;
}

static void pe_arm_timer(UcsiPpm* ppm) {
    ppm->pe_timer_start_ms = ppm->config.time_ms(ppm->config.hal_ctx);
}

// PE_SRC_Startup (PD R3.2 §9.2.3.1), the way into every source session: an
// attach, the supply back after a Hard Reset, a PR_Swap. The advertising
// starts from nothing: no advertisement counted, none acknowledged, both
// MessageIDs from 0. `after_tx` when our PS_RDY that ends a swap is queued.
static void pe_src_startup(UcsiPpm* ppm, bool after_tx) {
    ucsi_ppm_prl_restart_ids(ppm, after_tx);
    ppm->pe_caps_counter = 0u;
    ppm->pe_src_caps_acked = false;
    pe_set_state(ppm, (int)UcsiPpmPeSrcSendCapabilities);
    pe_arm_timer(ppm); // SourceCapabilityTimer
}

// PE_SNK_Startup (§9.2.4.1), the way into every sink session.
static void pe_snk_startup(UcsiPpm* ppm) {
    ucsi_ppm_prl_restart_ids(ppm, false);
    pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForCapabilities);
    pe_arm_timer(ppm); // SinkWaitCapTimer
}

static bool pe_timer_expired(const UcsiPpm* ppm, uint32_t timeout_ms) {
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    return (uint32_t)(now - ppm->pe_timer_start_ms) >= timeout_ms;
}

// A poll of VBUS gives up at `timeout_ms` on an answer; a measurement still
// under way gets the rest of its grace (ucsi_ppm_cmp_grace_left_ms), and no
// longer.
static bool pe_vbus_poll_expired(const UcsiPpm* ppm, bool pending, UcsiPpmCmpOwner owner, uint32_t timeout_ms) {
    if(!pe_timer_expired(ppm, timeout_ms)) {
        return false;
    }
    return !pending || ucsi_ppm_cmp_grace_left_ms(ppm, owner) == 0u;
}

// SenderResponseTimer, re-armed at the GoodCRC to our frame. It does not
// run out while the frame is still unwritten: the protocol layer's own
// give-up (docs/protocol.md §5) ends that wait, and a frame written after the
// AMS timed out would start an exchange nobody waits for.
static bool pe_sender_response_expired(UcsiPpm* ppm) {
    uint32_t written_at_ms;
    if(!ucsi_ppm_prl_tx_written(ppm, &written_at_ms)) {
        ppm->pe_timer_start_ms = ppm->config.time_ms(ppm->config.hal_ctx);
        return false;
    }
    return pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS);
}

static uint32_t pe_timer_remaining_ms(const UcsiPpm* ppm, uint32_t timeout_ms) {
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    const uint32_t elapsed = (uint32_t)(now - ppm->pe_timer_start_ms);
    return elapsed >= timeout_ms ? 0u : timeout_ms - elapsed;
}

// Connector Status Change bits a finished PR_Swap still owes the OPM, sent
// with the first contract in the new role (docs/policy-engine.md §5).
static uint16_t pe_take_pr_swap_notify_bits(UcsiPpm* ppm) {
    if(!ppm->pe_pr_swap_notify_pending) return 0u;
    ppm->pe_pr_swap_notify_pending = false;
    return UCSI_PPM_CSC_POWER_DIRECTION_CHANGED | UCSI_PPM_CSC_PARTNER_CHANGED;
}

// The same bits when the partner turns out Type-C only in the new role.
static void pe_flush_pr_swap_notify(UcsiPpm* ppm) {
    const uint16_t bits = pe_take_pr_swap_notify_bits(ppm);
    if(bits) ucsi_ppm_notify_connector_change(ppm, bits);
}

static void pe_drop_deferred_ams(UcsiPpm* ppm, const char* why);

// A partner that does not speak PD: no AMS of ours can start. A parked
// advertisement is moot, the list stays for the next one; anything else
// parked is lost.
static void pe_enter_typec_only(UcsiPpm* ppm) {
    ppm->pe_typec_only = true;
    pe_flush_pr_swap_notify(ppm);
    if(ppm->pe_deferred_ams == (uint8_t)PeDeferredAmsSrcCaps) {
        ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
    }
    pe_drop_deferred_ams(ppm, "the partner does not speak pd");
}

static void pe_snk_bound_add_mv(UcsiPpmPeSnkBound* bound, uint16_t mv) {
    for(uint8_t i = 0; i < bound->count; ++i) {
        if(bound->mv[i] == mv) {
            return;
        }
    }
    if(bound->count == UCSI_PPM_PE_SNK_BOUND_VOLTAGES) {
        bound->overflow = true;
        return;
    }
    bound->mv[bound->count++] = mv;
}

static UcsiPpmPeSnkBound pe_snk_bound_at(uint16_t mv, uint16_t ma) {
    UcsiPpmPeSnkBound bound = {.active = true, .ma = ma};
    pe_snk_bound_add_mv(&bound, mv);
    return bound;
}

// Both bounds at once: the lower current, VBUS at any of their voltages.
static void pe_snk_bound_merge(UcsiPpmPeSnkBound* into, const UcsiPpmPeSnkBound* bound) {
    if(!into->active) {
        *into = *bound;
        return;
    }
    for(uint8_t i = 0; i < bound->count; ++i) {
        pe_snk_bound_add_mv(into, bound->mv[i]);
    }
    into->overflow = into->overflow || bound->overflow;
    into->ma = into->ma < bound->ma ? into->ma : bound->ma;
}

// The contract is about to end with VBUS still at its voltage.
static void pe_snk_hold_limit(UcsiPpm* ppm) {
    if(ppm->tc_role_is_src || ppm->tc_vbus_lost || !ppm->pe_contract.in_place) {
        return;
    }
    const UcsiPpmPeSnkBound terms = pe_snk_bound_at(ppm->pe_contract.voltage_mv, ppm->pe_contract.current_ma);
    pe_snk_bound_merge(&ppm->pe_snk_held, &terms);
}

// VBUS went away, or the port stopped sinking: nothing bounds the draw now.
static void pe_snk_bounds_clear(UcsiPpm* ppm) {
    ppm->pe_snk_moving.active = false;
    ppm->pe_snk_held.active = false;
    ppm->pe_snk_transition_check_due = false;
}

// Ends the contract and the Request behind it. The OPM reads the contract
// back on a Power Operation Mode change; a PR_Swap tells it together with the
// next contract instead (docs/policy-engine.md §5).
static void pe_snk_waiting_request_lost(UcsiPpm* ppm, const char* why);

static void pe_contract_end(UcsiPpm* ppm, bool tell_opm) {
    pe_snk_waiting_request_lost(ppm, "its contract is over");
    const bool was_in_place = ppm->pe_contract.in_place;
    memset(&ppm->pe_contract, 0, sizeof(ppm->pe_contract));
    ppm->pe_requested_pdo_index = 0u;
    ppm->pe_current_rdo = 0u;
    if(was_in_place && tell_opm) {
        ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_POWER_OP_MODE_CHANGE | UCSI_PPM_CSC_NEGOTIATED_PL_CHANGE);
    }
}

static void pe_to_error(UcsiPpm* ppm) {
    // Terminal until detach for a sink; a source leaves it for Error Recovery
    // in the next tick, its VBUS being a contract's with no contract left.
    // Recoverable errors go through pe_request_hard_reset.
    pe_snk_hold_limit(ppm);
    pe_set_state(ppm, (int)UcsiPpmPeStateError);
    ppm->pe_dr_swap_accept_pending = false;
    // Ready never comes back, and a parked request waits for Ready.
    pe_drop_deferred_ams(ppm, "policy engine error");
    // Nor is the contract kept by anything from here on: the partner's Hard
    // Reset would go unnoticed and the old terms be reported until detach.
    pe_contract_end(ppm, true);
}

static void pe_request_hard_reset(UcsiPpm* ppm);
static void pe_restart_after_reset(UcsiPpm* ppm, bool hard_reset);
static void pe_error_recovery(UcsiPpm* ppm, const char* why);
static void pe_report_error(UcsiPpm* ppm, uint16_t error_bits);
static void pe_opm_ams_refused(UcsiPpm* ppm, uint16_t error_bits);
static bool pe_send_control(UcsiPpm* ppm, uint8_t msg_type);

static void pe_request_soft_reset(UcsiPpm* ppm) {
    UCSI_LOG_W(ppm, "soft reset (state=%d)", ppm->pe_state);
    // PRL is reset first so the Soft_Reset goes out with MessageID 0 (PD R3.2
    // §7.7). The chip is not touched: a software GoodCRC it is still clocking
    // out is waited for as for any frame.
    (void)ucsi_ppm_prl_soft_reset(ppm);
    if(!pe_send_control(ppm, PD_MSG_TYPE_SOFT_RESET)) {
        pe_request_hard_reset(ppm);
        return;
    }
    pe_set_state(ppm, (int)UcsiPpmPeWaitForSoftResetAccept);
    pe_arm_timer(ppm);
}

static void pe_request_hard_reset(UcsiPpm* ppm) {
    UCSI_LOG_W(ppm, "hard reset (state=%d, counter=%u)", ppm->pe_state, (unsigned)ppm->pe_hard_reset_counter);
    // Nothing of the exchange being reset may follow, the signalling sent
    // or the budget for it spent.
    ucsi_ppm_prl_cancel_unsent(ppm);
    if(ppm->pe_hard_reset_counter > UCSI_PPM_PE_HARD_RESET_MAX) {
        if(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities) {
            // The source is non-responsive (PD R3.2 §9.2.4.8). Not Error: a
            // plain USB host is a good power source at what Rp allows.
            UCSI_LOG_I(ppm, "partner is not PD capable, staying a type-c only sink");
            pe_enter_typec_only(ppm);
            return;
        }
        if(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities) {
            // Type-C only, as after nCapsCount (docs/policy-engine.md §3).
            UCSI_LOG_I(ppm, "partner is not PD capable, staying a type-c only source");
            pe_enter_typec_only(ppm);
            return;
        }
        UCSI_LOG_E(ppm, "hard reset counter exhausted → Error");
        pe_to_error(ppm);
        return;
    }
    if(ucsi_ppm_phy_send_hard_reset(ppm) != UcsiPpmStatusOk) {
        pe_to_error(ppm);
        return;
    }
    ppm->pe_hard_reset_counter++;
    pe_set_state(ppm, (int)UcsiPpmPePendingHardResetSent);
    pe_arm_timer(ppm); // UCSI_PPM_PE_HARD_RESET_COMPLETE_MS
}

static uint16_t pe_make_header(const UcsiPpm* ppm, uint8_t msg_type, uint8_t num_objects) {
    return pe_build_header(
        msg_type, num_objects, ppm->tc_role_is_src, ppm->pe_data_role_is_dfp, ppm->prl_our_spec_rev);
}

static bool pe_send_control_ex(UcsiPpm* ppm, uint8_t msg_type, bool ams_first) {
    UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = pe_make_header(ppm, msg_type, 0u),
        .object_count = 0u,
        .ams_first = ams_first,
    };
    return ucsi_ppm_prl_send_message(ppm, &msg) == UcsiPpmStatusOk;
}

static bool pe_send_control(UcsiPpm* ppm, uint8_t msg_type) {
    return pe_send_control_ex(ppm, msg_type, false);
}

// The first message of an AMS of ours: see UcsiPpmPhyPdMsg.
static bool pe_send_control_first(UcsiPpm* ppm, uint8_t msg_type) {
    return pe_send_control_ex(ppm, msg_type, true);
}

// config.source_caps under the SET_POWER_LEVEL caps. False when the list is
// empty, the power cap would drop the vSafe5V PDO, which must come first
// (PD R3.2 §6.4.1.1), or the current cap leaves no current our supply can set.
static bool pe_src_build_caps(const UcsiPpm* ppm, UcsiPpmPdoList* out) {
    const UcsiPpmPdoList* list = &ppm->config.source_caps;
    out->count = 0u;
    for(uint8_t i = 0; i < list->count; ++i) {
        uint32_t pdo = list->pdos[i];
        if(ucsi_ppm_pdo_is_fixed(pdo)) {
            if(ppm->pe_src_max_current_ma && ucsi_ppm_pdo_fixed_current_ma(pdo) > ppm->pe_src_max_current_ma) {
                // Down to a current our supply can set: never above the cap.
                uint16_t cap_ma = ppm->pe_src_max_current_ma;
                const uint16_t step_ma = ppm->config.source_current_step_ma;
                if(step_ma) {
                    cap_ma = (uint16_t)(cap_ma / step_ma * step_ma);
                }
                if(cap_ma < PDO_FIXED_CURRENT_UNIT_MA) {
                    return false;
                }
                pdo &= ~(uint32_t)PDO_FIXED_CURRENT_MASK;
                pdo |= (uint32_t)(cap_ma / PDO_FIXED_CURRENT_UNIT_MA) & PDO_FIXED_CURRENT_MASK;
            }
            const uint32_t mw = ((uint32_t)ucsi_ppm_pdo_fixed_voltage_mv(pdo) * ucsi_ppm_pdo_fixed_current_ma(pdo)) / 1000u;
            if(ppm->pe_src_max_power_mw && mw > ppm->pe_src_max_power_mw) {
                if(i == 0u) {
                    return false;
                }
                continue;
            }
        }
        out->pdos[out->count++] = pdo;
    }
    return out->count != 0u;
}

// The Device Flags (bits 29..22) belong to the 5 V PDO alone; in every later
// Fixed PDO they are reserved (PD R3.2 Table 6.10), whatever the list holds.
static uint32_t pe_pdo_on_wire(uint32_t pdo, uint8_t position) {
    if(position == 0u || !ucsi_ppm_pdo_is_fixed(pdo)) {
        return pdo;
    }
    return pdo & ~(0xFFu << 22);
}

// An advertisement opens an AMS of ours (ams_first); the answer to a
// Get_Source_Cap is inside the partner's.
static bool pe_src_send_caps(UcsiPpm* ppm, bool ams_first) {
    UcsiPpmPdoList caps;
    if(!pe_src_build_caps(ppm, &caps)) {
        return false;
    }
    const UcsiPpmPdoList* list = &caps;

    UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = pe_make_header(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, list->count),
        .object_count = list->count,
        .ams_first = ams_first,
    };
    for(uint8_t i = 0; i < list->count; ++i) {
        msg.objects[i] = pe_pdo_on_wire(list->pdos[i], i);
    }
    // Any advertisement ends PE_SRC_Wait_New_Capabilities.
    ppm->pe_src_wait_new_caps = false;
    if(ucsi_ppm_prl_send_message(ppm, &msg) != UcsiPpmStatusOk) {
        return false;
    }
    ppm->pe_src_caps_sent = caps;
    ppm->pe_src_caps_sent_unseen = true;
    return true;
}

static bool pe_send_sink_caps(UcsiPpm* ppm) {
    const UcsiPpmPdoList* list = &ppm->config.sink_caps;
    if(list->count == 0u) return false;

    UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = pe_make_header(ppm, PD_MSG_TYPE_SINK_CAPS_DATA, list->count),
        .object_count = list->count,
    };
    for(uint8_t i = 0; i < list->count; ++i) {
        msg.objects[i] = pe_pdo_on_wire(list->pdos[i], i);
    }
    return ucsi_ppm_prl_send_message(ppm, &msg) == UcsiPpmStatusOk;
}

// Single chunk only (docs/policy-engine.md §4): a longer Data Block is
// refused, never truncated.
static bool pe_send_extended(UcsiPpm* ppm, uint8_t ext_type, const uint8_t* data, uint16_t len) {
    if(len > PD_EXT_MAX_CHUNK_LEN) {
        UCSI_LOG_E(
            ppm,
            "extended msg type 0x%02X needs %u bytes, chunking not implemented",
            (unsigned)ext_type,
            (unsigned)len);
        return false;
    }

    uint8_t bytes[2u + PD_EXT_MAX_CHUNK_LEN] = {0};
    // Unchunked Extended Messages Supported is clear in our PDOs, so the
    // Chunked bit is set even in a single chunk (PD R3.2 §6.5.1.1).
    const uint16_t ext_hdr =
        (uint16_t)(PD_EXT_HDR_CHUNKED_BIT | ((uint32_t)len & PD_EXT_HDR_DATA_SIZE_MASK));
    bytes[0] = (uint8_t)(ext_hdr & 0xFFu);
    bytes[1] = (uint8_t)(ext_hdr >> 8);
    memcpy(&bytes[2], data, len);

    // Number of Data Objects counts the extended header and is padded to the
    // 4-byte boundary with zeros (PD R3.2 Table 6.48, Data Size).
    const uint8_t words = (uint8_t)((2u + len + 3u) / 4u);

    UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = (uint16_t)(pe_make_header(ppm, ext_type, words) | PD_HDR_EXTENDED_BIT),
        .object_count = words,
    };
    for(uint8_t i = 0; i < words; ++i) {
        const uint8_t* b = &bytes[i * 4u];
        msg.objects[i] = (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
                         ((uint32_t)b[3] << 24);
    }
    UCSI_LOG_I(
        ppm,
        "tx extended type=0x%02X size=%u ndo=%u",
        (unsigned)ext_type,
        (unsigned)len,
        (unsigned)words);
    return ucsi_ppm_prl_send_message(ppm, &msg) == UcsiPpmStatusOk;
}

// Source_Capabilities_Extended (PD R3.2 Table 6.50). Bytes 0..9 come from
// config.identity; the rest describes a handheld sourcing from its own cell.

// Byte 10, Voltage Regulation: default load step and IoC.
#define SCEDB_VOLTAGE_REGULATION 0x00u
// Byte 11, Holdup Time: unsupported, we have no AC input.
#define SCEDB_HOLDUP_TIME 0x00u
// Byte 12, Compliance: claims about an external power supply, which we are not.
#define SCEDB_COMPLIANCE 0x00u
// Byte 13, Touch Current: no ground pin, not an EPS.
#define SCEDB_TOUCH_CURRENT 0x00u
// Bytes 14..19, Peak Current 1..3: no overload permitted.
#define SCEDB_PEAK_CURRENT 0x0000u
// Byte 20, Touch Temp: IEC 60950-1, the default.
#define SCEDB_TOUCH_TEMP 0x00u
// Byte 21, Source Inputs: internal battery only (bit 2).
#define SCEDB_SOURCE_INPUTS 0x04u
// Byte 22, Batteries: one fixed battery. Must match Battery Info in SKEDB.
#define SCEDB_BATTERIES 0x01u
// Byte 24, EPR Source PDP Rating (R3.1), never sent: see SCEDB_LEN_R30.
#define SCEDB_EPR_PDP 0x00u

// Byte 23, SPR Source PDP Rating in whole watts, 0..100. Rounded to nearest:
// a PDO's current is cut down to 10 mA units, so its power falls just short
// of the rating it came from.
static uint8_t scedb_spr_pdp_watts(const UcsiPpm* ppm) {
    uint32_t best_mw = 0u;
    for(uint8_t i = 0; i < ppm->config.source_caps.count; ++i) {
        const uint32_t pdo = ppm->config.source_caps.pdos[i];
        if(!ucsi_ppm_pdo_is_fixed(pdo)) {
            continue;
        }
        const uint32_t mw = ((uint32_t)ucsi_ppm_pdo_fixed_voltage_mv(pdo) * ucsi_ppm_pdo_fixed_current_ma(pdo)) / 1000u;
        if(mw > best_mw) best_mw = mw;
    }
    const uint32_t watts = (best_mw + 500u) / 1000u;
    return (uint8_t)(watts > 100u ? 100u : watts);
}

// The R3.0 block is bytes 0..23; R3.1 appended byte 24. We never claim more
// than R3.0, so the R3.0 length goes out.
#define SCEDB_LEN_R30 24u
#define SCEDB_LEN_R31 25u

static bool pe_send_source_caps_extended(UcsiPpm* ppm) {
    uint8_t b[SCEDB_LEN_R31] = {0};
    const uint16_t len = SCEDB_LEN_R30;
    const UcsiPpmProductIdentity* id = &ppm->config.identity;
    b[0] = (uint8_t)(id->vid & 0xFFu);
    b[1] = (uint8_t)(id->vid >> 8);
    b[2] = (uint8_t)(id->pid & 0xFFu);
    b[3] = (uint8_t)(id->pid >> 8);
    b[4] = (uint8_t)(id->xid & 0xFFu);
    b[5] = (uint8_t)((id->xid >> 8) & 0xFFu);
    b[6] = (uint8_t)((id->xid >> 16) & 0xFFu);
    b[7] = (uint8_t)((id->xid >> 24) & 0xFFu);
    b[8] = id->fw_version;
    b[9] = id->hw_version;
    b[10] = SCEDB_VOLTAGE_REGULATION;
    b[11] = SCEDB_HOLDUP_TIME;
    b[12] = SCEDB_COMPLIANCE;
    b[13] = SCEDB_TOUCH_CURRENT;
    b[14] = (uint8_t)(SCEDB_PEAK_CURRENT & 0xFFu);
    b[15] = (uint8_t)(SCEDB_PEAK_CURRENT >> 8);
    b[16] = b[14];
    b[17] = b[15];
    b[18] = b[14];
    b[19] = b[15];
    b[20] = SCEDB_TOUCH_TEMP;
    b[21] = SCEDB_SOURCE_INPUTS;
    b[22] = SCEDB_BATTERIES;
    b[23] = scedb_spr_pdp_watts(ppm);
    if(len > SCEDB_LEN_R30) b[24] = SCEDB_EPR_PDP;
    return pe_send_extended(ppm, PD_EXT_MSG_TYPE_SOURCE_CAPS, b, len);
}

// Status (PD R3.2 Table 6.51).

// Byte 0, Internal Temp: unsupported, the core has no HAL hook to read one.
#define SDB_INTERNAL_TEMP 0x00u
// Byte 1, Present Input (bits 2:1 01b DC external, bit 3 battery).
#define SDB_PRESENT_INPUT_DC_EXTERNAL (1u << 1)
#define SDB_PRESENT_INPUT_BATTERY     (1u << 3)
// Byte 2, Present Battery Input: reserved unless Present Input bit 3 is set.
#define SDB_PRESENT_BATTERY_FIXED0 (1u << 0)
// Byte 3, Event Flags: we latch no OCP, OTP or OVP events.
#define SDB_EVENT_FLAGS 0x00u
// Byte 4, Temperature Status: not supported, to agree with Internal Temp.
#define SDB_TEMPERATURE_STATUS 0x00u
// Byte 5, Power Status: a sink sends 0, and as a source our limit is the PDO
// set, none of the listed conditions.
#define SDB_POWER_STATUS 0x00u

// The R3.0 block is bytes 0..5; R3.1 appended byte 6. Sent at the R3.0 length,
// as SCEDB_LEN_R30.
#define SDB_LEN_R30 6u

static bool pe_send_status(UcsiPpm* ppm) {
    uint8_t b[SDB_LEN_R30] = {0};
    b[0] = SDB_INTERNAL_TEMP;
    if(!ppm->tc_role_is_src && ppm->pe_contract.in_place) {
        b[1] = SDB_PRESENT_INPUT_DC_EXTERNAL;
        b[2] = 0u;
    } else {
        b[1] = SDB_PRESENT_INPUT_BATTERY;
        b[2] = SDB_PRESENT_BATTERY_FIXED0;
    }
    b[3] = SDB_EVENT_FLAGS;
    b[4] = SDB_TEMPERATURE_STATUS;
    b[5] = SDB_POWER_STATUS;
    return pe_send_extended(ppm, PD_EXT_MSG_TYPE_STATUS, b, SDB_LEN_R30);
}

// Our sink current at exactly this voltage, 0 if our sink caps lack it: a
// Request must not contradict the Sink_Capabilities the partner may have seen.
static uint16_t pe_sink_allowance_ma(const UcsiPpm* ppm, uint16_t voltage_mv) {
    for(uint8_t i = 0; i < ppm->config.sink_caps.count; ++i) {
        const uint32_t snk = ppm->config.sink_caps.pdos[i];
        if(!ucsi_ppm_pdo_is_fixed(snk)) {
            continue;
        }
        if(ucsi_ppm_pdo_fixed_voltage_mv(snk) != voltage_mv) {
            continue;
        }
        return ucsi_ppm_pdo_fixed_current_ma(snk);
    }
    return 0u;
}

// PE_SNK_Transition_Sink (PD R3.2 §7.2.3, §7.3, docs/type-c.md §3): the
// source may move as soon as it has our Request, and its Accept may be lost
// on the bus, so from the Request on we draw iSnkStdby before a rise in
// voltage and the lower of the old and the new current otherwise. Nothing
// ever raises the limit here.
static void pe_snk_moving_begin(UcsiPpm* ppm) {
    const uint16_t old_mv = ppm->pe_contract.in_place ? ppm->pe_contract.voltage_mv : PE_VSAFE5V_MV;
    uint16_t new_mv = old_mv;
    const uint8_t pos = ppm->pe_requested_pdo_index;
    if(pos != 0u && pos <= ppm->pe_received_pdo_count) {
        new_mv = ucsi_ppm_pdo_fixed_voltage_mv(ppm->pe_received_pdos[pos - 1u]);
    }
    uint16_t new_ma = (uint16_t)(((ppm->pe_current_rdo >> RDO_OP_CURRENT_SHIFT) & RDO_CURRENT_MASK) * PDO_FIXED_CURRENT_UNIT_MA);
    if(new_mv > old_mv && PE_SNK_STANDBY_MA < new_ma) {
        new_ma = PE_SNK_STANDBY_MA;
    }
    const uint16_t now_ma = ppm->sink_limits_valid ? ppm->sink_limits.current_ma : new_ma;
    // A Request still unanswered may have been taken: its bound stays.
    if(ppm->pe_snk_moving.active) {
        pe_snk_bound_merge(&ppm->pe_snk_held, &ppm->pe_snk_moving);
    }
    ppm->pe_snk_moving = pe_snk_bound_at(old_mv, new_ma < now_ma ? new_ma : now_ma);
    pe_snk_bound_add_mv(&ppm->pe_snk_moving, new_mv);
    ppm->pe_snk_transition_check_due = ppm->config.sink_limits != NULL && ppm->pe_snk_moving.ma < now_ma;
}

// The product owes its acknowledgement of the lower limit by tSnkStdby from
// the Accept; the source does not wait for it, so all we can do is say it
// came late.
static void pe_snk_transition_check(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSnkWaitForPsRdy || !ppm->pe_snk_transition_check_due) {
        return;
    }
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    if((uint32_t)(now - ppm->pe_snk_transition_at_ms) < PE_SNK_STANDBY_MS) {
        return;
    }
    ppm->pe_snk_transition_check_due = false;
    if(__atomic_load_n(&ppm->sink_limits_applied_seq, __ATOMIC_SEQ_CST) != ppm->sink_limits.seq) {
        UCSI_LOG_W(ppm, "sink limit %u mA not in force %u ms after the accept", (unsigned)ppm->sink_limits.current_ma, (unsigned)PE_SNK_STANDBY_MS);
    }
}

static uint32_t pe_snk_transition_check_remaining_ms(const UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSnkWaitForPsRdy || !ppm->pe_snk_transition_check_due) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    const uint32_t since = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_snk_transition_at_ms);
    return since >= PE_SNK_STANDBY_MS ? 0u : PE_SNK_STANDBY_MS - since;
}

// The position to Request, 1-based, 0 when nothing is usable
// (docs/policy-engine.md §2). Fixed PDOs only: Variable and Battery supplies
// do not guarantee a voltage, and PPS needs another RDO and periodic
// re-Requests we do not implement. Position 1 is vSafe5V Fixed in every
// source's list (PD R3.2 §6.4.1.1).
static uint8_t pe_select_pdo(const UcsiPpm* ppm, uint16_t* out_current_ma) {
    uint8_t best_pos = 0u;
    uint32_t best_power_mw = 0u;

    for(uint8_t i = 0; i < ppm->pe_received_pdo_count; ++i) {
        const uint32_t pdo = ppm->pe_received_pdos[i];
        if(!ucsi_ppm_pdo_is_fixed(pdo)) {
            continue;
        }

        const uint16_t voltage_mv = ucsi_ppm_pdo_fixed_voltage_mv(pdo);
        const uint16_t allowed_ma = pe_sink_allowance_ma(ppm, voltage_mv);
        if(allowed_ma == 0u) continue;

        const uint16_t offered_ma = ucsi_ppm_pdo_fixed_current_ma(pdo);
        const uint16_t current_ma = offered_ma < allowed_ma ? offered_ma : allowed_ma;
        const uint32_t power_mw = ((uint32_t)voltage_mv * current_ma) / 1000u;

        // The preferred voltage at the full current we ask for at it: the
        // charger's best operating point beats a few watts more elsewhere.
        if(voltage_mv == ppm->config.sink_preferred_mv && offered_ma >= allowed_ma) {
            *out_current_ma = current_ma;
            return (uint8_t)(i + 1u);
        }

        // Strictly greater: on a tie the first, lower voltage wins (Fixed PDOs
        // ascend, PD R3.2 §6.4.1.1), less step-down for the charger.
        if(power_mw > best_power_mw) {
            best_power_mw = power_mw;
            best_pos = (uint8_t)(i + 1u);
            *out_current_ma = current_ma;
        }
    }

    if(best_pos == 0u && ucsi_ppm_pdo_is_fixed(ppm->pe_received_pdos[0]) && ucsi_ppm_pdo_fixed_voltage_mv(ppm->pe_received_pdos[0]) == PE_VSAFE5V_MV) {
        // vSafe5V is always requested; no more of it than our own list holds.
        const uint32_t pdo = ppm->pe_received_pdos[0];
        const uint16_t offered_ma = ucsi_ppm_pdo_fixed_current_ma(pdo);
        const uint16_t allowed_ma = pe_sink_allowance_ma(ppm, ucsi_ppm_pdo_fixed_voltage_mv(pdo));
        best_pos = 1u;
        *out_current_ma = offered_ma < allowed_ma ? offered_ma : allowed_ma;
    }
    return best_pos;
}

// PE_SNK_Select_Capability.
static bool pe_transmit_request(UcsiPpm* ppm, uint32_t rdo, bool ams_first) {
    UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = pe_make_header(ppm, PD_MSG_TYPE_REQUEST_DATA, 1u),
        .object_count = 1u,
        // A renegotiation opens an AMS of ours; the Request that answers an
        // advertisement is inside the source's.
        .ams_first = ams_first,
    };
    msg.objects[0] = rdo;
    ppm->pe_snk_request_orphaned = false;
    // One Request is out at a time, and the contract is made on its RDO: an
    // earlier one the chip has not taken would be answered in its place.
    (void)ucsi_ppm_prl_drop_unsent(ppm, PD_MSG_TYPE_REQUEST_DATA, true);
    if(ucsi_ppm_prl_send_message(ppm, &msg) != UcsiPpmStatusOk) {
        return false;
    }

    ppm->pe_requested_pdo_index = (uint8_t)((rdo >> RDO_OBJ_POSITION_SHIFT) & 0x07u);
    ppm->pe_current_rdo = rdo;
    pe_snk_moving_begin(ppm);
    // A Request waiting to go again is overtaken by this one: its RDO names
    // the list this one may have replaced. The OPM that asked for it hears how
    // this one ends.
    if(ppm->pe_snk_request_retry_pending) {
        ppm->pe_ams_opm = ppm->pe_ams_opm || ppm->pe_snk_request_retry_opm;
        ppm->pe_snk_request_retry_pending = false;
    }
    pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForAccept);
    pe_arm_timer(ppm);
    return true;
}

static void pe_send_request(UcsiPpm* ppm) {
    if(ppm->pe_received_pdo_count == 0u) {
        pe_to_error(ppm);
        return;
    }

    uint16_t max_current_ma = 0u;
    const uint8_t pos = pe_select_pdo(ppm, &max_current_ma);
    if(pos == 0u) {
        pe_to_error(ppm);
        return;
    }

    const uint32_t pdo = ppm->pe_received_pdos[pos - 1u];
    const uint32_t rdo = pe_build_rdo(ppm, pos, max_current_ma, true);
    UCSI_LOG_I(
        ppm,
        "request pdo%u %u mV %u mA (pdo=%08lX rdo=%08lX)",
        (unsigned)pos,
        (unsigned)ucsi_ppm_pdo_fixed_voltage_mv(pdo),
        (unsigned)max_current_ma,
        (unsigned long)pdo,
        (unsigned long)rdo);

    // A Request still being retried was built from the previous advertisement,
    // and the source waits for exactly one.
    ucsi_ppm_prl_discard_retry(ppm);
    if(!pe_transmit_request(ppm, rdo, false)) {
        pe_to_error(ppm);
    }
}

// Our Request comes to nothing and the contract stands: back to it.
static void pe_snk_request_undone(UcsiPpm* ppm) {
    // The source stays where it was.
    ppm->pe_snk_moving.active = false;
    ppm->pe_snk_transition_check_due = false;
    ppm->pe_requested_pdo_index = ppm->pe_contract.pdo_index;
    ppm->pe_current_rdo = ppm->pe_contract.rdo;
    pe_set_state(ppm, (int)UcsiPpmPeSnkReady);
}

// The same, and its RDO is asked again, `wait_ms` from now at the earliest.
static void pe_snk_request_again(UcsiPpm* ppm, uint32_t wait_ms) {
    ppm->pe_snk_request_retry_pending = true;
    ppm->pe_snk_request_retry_opm = ppm->pe_ams_opm;
    ppm->pe_snk_request_retry_rdo = ppm->pe_current_rdo;
    ppm->pe_snk_request_retry_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    ppm->pe_snk_request_retry_wait_ms = wait_ms;
    ppm->pe_ams_opm = false;
    pe_snk_request_undone(ppm);
}

// A Request waiting to go again never will (docs/ucsi-commands.md §5).
static void pe_snk_waiting_request_lost(UcsiPpm* ppm, const char* why) {
    if(!ppm->pe_snk_request_retry_pending) {
        return;
    }
    UCSI_LOG_W(ppm, "waiting request dropped: %s", why);
    ppm->pe_snk_request_retry_pending = false;
    if(ppm->pe_snk_request_retry_opm) {
        pe_report_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
    }
}

// Whether the waiting Request is due; *ms is by how much, or how much is left.
// One look at the clock for both.
static bool pe_snk_waiting_request_due(const UcsiPpm* ppm, uint32_t* ms) {
    const uint32_t waited = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_snk_request_retry_at_ms);
    const bool due = waited >= ppm->pe_snk_request_retry_wait_ms;
    *ms = due ? waited - ppm->pe_snk_request_retry_wait_ms : ppm->pe_snk_request_retry_wait_ms - waited;
    return due;
}

// The Request waiting to go again, from the tick after the parked AMS, which
// goes first (docs/policy-engine.md §6).
static void pe_snk_run_waiting_request(UcsiPpm* ppm) {
    uint32_t since_ms;
    if(!ppm->pe_snk_request_retry_pending || !pe_ams_free(ppm) || !pe_snk_waiting_request_due(ppm, &since_ms)) {
        return;
    }
    if(!pe_ams_start_allowed(ppm)) {
        if(since_ms >= UCSI_PPM_PE_SINK_TX_WAIT_MS) {
            pe_snk_waiting_request_lost(ppm, "sink tx never became ok");
        }
        return;
    }
    UCSI_LOG_I(ppm, "request again (rdo=%08lX)", (unsigned long)ppm->pe_snk_request_retry_rdo);
    if(!pe_transmit_request(ppm, ppm->pe_snk_request_retry_rdo, true)) {
        pe_to_error(ppm);
        return;
    }
    ucsi_ppm_prl_send_now(ppm);
}

// Mirrors pe_snk_run_waiting_request.
static uint32_t pe_snk_waiting_request_timeout_ms(const UcsiPpm* ppm) {
    uint32_t ms;
    // Outside Ready the event that brings it back wakes us.
    if(!ppm->pe_snk_request_retry_pending || !pe_ams_free(ppm)) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    if(!pe_snk_waiting_request_due(ppm, &ms)) {
        return ms;
    }
    if(pe_ams_start_allowed(ppm) || ms >= UCSI_PPM_PE_SINK_TX_WAIT_MS) {
        return 0u;
    }
    return UCSI_PPM_PE_SINK_TX_WAIT_MS - ms;
}

// A source without a contract stays so only at vSafe5V. One a Soft_Reset left
// at a contract's higher voltage, whose new negotiation fails, is brought
// back by the Hard Reset's supply cycle rather than left there.
static bool pe_src_above_vsafe5v(const UcsiPpm* ppm) {
    if(ucsi_ppm_pwr_source_mv(ppm) <= PE_VSAFE5V_MV) {
        return false;
    }
    UCSI_LOG_W(ppm, "no contract at %u mV: hard reset to vSafe5V", (unsigned)ucsi_ppm_pwr_source_mv(ppm));
    return true;
}

// Our VBUS read up now, before a Source_Capabilities. The read goes to the
// Power Path as an edge does, so a rise whose interrupt was lost is known
// there too; a VBUS that had been up and reads down is our supply lost,
// and Error Recovery.
static bool pe_src_vbus_up(UcsiPpm* ppm) {
    bool vbus_ok = false;
    if(ucsi_ppm_phy_read_vbusok(ppm, &vbus_ok) != UcsiPpmStatusOk) {
        return false;
    }
    if(!ucsi_ppm_pwr_on_vbus(ppm, vbus_ok)) {
        pe_error_recovery(ppm, "our vbus lost");
        return false;
    }
    return vbus_ok;
}

// Another first advertisement in PE_SRC_Send_Capabilities, the old one or its
// Reject behind it: counted and acknowledged on its own.
static bool pe_src_advertise_anew(UcsiPpm* ppm, bool ams_first) {
    ppm->pe_src_caps_acked = false;
    ppm->pe_caps_counter = 0u;
    if(!pe_src_send_caps(ppm, ams_first)) {
        return false;
    }
    ppm->pe_caps_counter = 1u;
    pe_arm_timer(ppm);
    return true;
}

// PE_SRC_Capability_Response after the Reject went out (PD R3.2 §9.2.3.8).
static void pe_src_after_reject(UcsiPpm* ppm) {
    // The Explicit Contract stands: back to Ready on the old terms.
    if(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise) {
        pe_set_state(ppm, (int)UcsiPpmPeSrcReady);
        pe_opm_ams_refused(ppm, UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
        return;
    }
    // No contract: PE_SRC_Wait_New_Capabilities (docs/policy-engine.md §3),
    // at vSafe5V only.
    if(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities) {
        if(pe_src_above_vsafe5v(ppm)) {
            pe_request_hard_reset(ppm);
            return;
        }
        if(ppm->pe_deferred_ams == (uint8_t)PeDeferredAmsSrcCaps) {
            // The new capabilities are here already: the list set while the
            // partner held the one it asked wrongly of.
            ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
            UCSI_LOG_I(ppm, "no contract after the reject, the list set meanwhile goes out");
            if(!pe_src_advertise_anew(ppm, true)) {
                pe_to_error(ppm);
            }
            return;
        }
        UCSI_LOG_I(ppm, "no contract after the reject, waiting for new capabilities");
        ppm->pe_src_wait_new_caps = true;
    }
}

// A transmit verdict is about one frame, and the state alone does not say
// which: an answer may sit in the queue behind an earlier frame of ours, and
// a frame the chip never took has a verdict too.
static bool pe_tx_verdict_is_for(const UcsiPpm* ppm, uint8_t msg_type, bool data) {
    return ucsi_ppm_prl_tx_verdict_is_for(ppm, msg_type, data);
}

// Whether the verdict is for the message the state waits for an answer to.
static bool pe_tx_verdict_is_for_the_awaited(const UcsiPpm* ppm) {
    switch(ppm->pe_state) {
    case(int)UcsiPpmPeSnkWaitForAccept:
        return pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_REQUEST_DATA, true);
    case(int)UcsiPpmPeWaitForSoftResetAccept:
        return pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_SOFT_RESET, false);
    case(int)UcsiPpmPeWaitForDrSwapResponse:
        return pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_DR_SWAP, false);
    case(int)UcsiPpmPePrSwapSnkSendSwap:
    case(int)UcsiPpmPePrSwapSrcSendSwap:
        return pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_PR_SWAP, false);
    case(int)UcsiPpmPeSrcReadvertise:
        return pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, true);
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
        return pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_GET_SINK_CAP, false);
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        return pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_GET_SOURCE_CAP, false);
    default:
        return false;
    }
}

// An acknowledged advertisement is the list the partner holds; with no
// verdict from the chip the Request settles it (pe_src_handle_request).
static void pe_src_caps_acknowledged(UcsiPpm* ppm) {
    const bool caps = pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, true);
    if(caps && ppm->pe_src_caps_sent_unseen) {
        ppm->pe_src_caps_seen = ppm->pe_src_caps_sent;
        ppm->pe_src_caps_sent_unseen = false;
    }
}

// PE_SRC_Negotiate_Capability. A Request we cannot serve gets Reject and
// leaves the state as it was (docs/policy-engine.md §3): a partner must not
// be able to park the port with one bad message.
static void pe_src_handle_request(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    if(msg->object_count != 1u) {
        return;
    }

    const uint32_t rdo = msg->objects[0];
    // All four bits: a position past 7 must not alias one we advertised.
    const uint8_t obj_pos = (uint8_t)((rdo >> RDO_OBJ_POSITION_SHIFT) & RDO_OBJ_POSITION_MASK);
    // An advertisement still queued or parked for a retry is not what this
    // Request answers.
    uint32_t written_at;
    if(ppm->pe_src_caps_sent_unseen && ucsi_ppm_prl_tx_written(ppm, &written_at)) {
        ppm->pe_src_caps_seen = ppm->pe_src_caps_sent;
        ppm->pe_src_caps_sent_unseen = false;
    }
    const UcsiPpmPdoList* caps = &ppm->pe_src_caps_seen;
    if(obj_pos == 0u || obj_pos > caps->count) {
        UCSI_LOG_W(ppm, "request for pdo%u, the partner holds %u: reject", (unsigned)obj_pos, (unsigned)caps->count);
        if(!pe_send_control(ppm, PD_MSG_TYPE_REJECT)) {
            pe_to_error(ppm);
            return;
        }
        pe_src_after_reject(ppm);
        return;
    }

    const uint32_t pdo = caps->pdos[obj_pos - 1u];
    if(!ucsi_ppm_pdo_is_fixed(pdo)) {
        // We advertise Fixed PDOs only; anything else is a bug.
        (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
        pe_to_error(ppm);
        return;
    }
    const uint16_t voltage_mv = ucsi_ppm_pdo_fixed_voltage_mv(pdo);
    const uint16_t current_ma = ucsi_ppm_pdo_fixed_current_ma(pdo);
    // The operating current is what the sink will draw. The maximum current
    // may exceed the PDO only as a wish flagged by Capability Mismatch
    // (PD R3.2 §6.4.2).
    const uint16_t op_current_ma = (uint16_t)(((rdo >> RDO_OP_CURRENT_SHIFT) & RDO_CURRENT_MASK) * PDO_FIXED_CURRENT_UNIT_MA);
    const uint16_t max_current_ma = (uint16_t)((rdo & RDO_CURRENT_MASK) * PDO_FIXED_CURRENT_UNIT_MA);
    const bool mismatch = (rdo & RDO_CAP_MISMATCH_BIT) != 0u;
    if(op_current_ma > current_ma || (!mismatch && max_current_ma > current_ma)) {
        UCSI_LOG_W(
            ppm,
            "request for %u mA (max %u, mismatch %u) from a %u mA pdo: reject",
            (unsigned)op_current_ma,
            (unsigned)max_current_ma,
            mismatch ? 1u : 0u,
            (unsigned)current_ma);
        if(!pe_send_control(ppm, PD_MSG_TYPE_REJECT)) {
            pe_to_error(ppm);
            return;
        }
        pe_src_after_reject(ppm);
        return;
    }
    // A list replaced under a contract may hold a voltage the comparator
    // cannot tell from the one on the bus: PS_RDY could not be honest.
    if(!ucsi_ppm_pwr_can_confirm(ppm, voltage_mv)) {
        UCSI_LOG_W(ppm, "request for %u mV, the bus is at %u mV: reject", (unsigned)voltage_mv, (unsigned)ucsi_ppm_pwr_source_mv(ppm));
        if(!pe_send_control(ppm, PD_MSG_TYPE_REJECT)) {
            pe_to_error(ppm);
            return;
        }
        pe_src_after_reject(ppm);
        return;
    }

    ppm->pe_requested_pdo_index = obj_pos;
    ppm->pe_current_rdo = rdo;
    ppm->pe_src_pending_voltage_mv = voltage_mv;
    ppm->pe_src_pending_current_ma = current_ma;
    // The Request the acknowledged advertisement was waiting for.
    ppm->pe_src_caps_acked = false;

    // An advertisement the partner has not seen, queued or parked for a retry,
    // would go out in the middle of the transition and draw a second Request:
    // it is taken back and advertised again from Ready.
    if(ppm->pe_src_caps_sent_unseen) {
        ppm->pe_src_caps_sent_unseen = false;
        (void)ucsi_ppm_prl_drop_unsent(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, true);
        UCSI_LOG_I(ppm, "request for the list before the last: that advertisement waits for ready");
        (void)pe_defer_ams(ppm, PeDeferredAmsSrcCaps, 0u, false);
    }

    if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
        pe_to_error(ppm);
        return;
    }

    // The supply moves from the tick (pe_src_command_supply), never with the
    // Accept: a sink that has not heard it yet still draws on the old terms.
    ppm->pe_src_supply_commanded = false;
    ppm->pe_src_accept_acked = false;
    ppm->pe_src_ps_rdy_sent = false;
    ppm->pe_src_ps_rdy_written = false;
    ppm->pe_src_ps_rdy_go = false;
    pe_set_state(ppm, (int)UcsiPpmPeSrcTransitionSupply);
    pe_arm_timer(ppm); // PSTransitionTimer
}

// Milliseconds until the supply may move: tSrcTransition after the Accept's
// GoodCRC, or, when the chip reports no verdict, after the verdict window that
// opens with the write of the Accept (docs/policy-engine.md §3).
// UCSI_PPM_NO_TIMEOUT while the Accept is unwritten: the send point has its
// own deadline. One time read, so no stamp is ahead of it.
static uint32_t pe_src_transition_remaining_ms(const UcsiPpm* ppm) {
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    uint32_t from = ppm->pe_src_accept_acked_at_ms;
    uint32_t wait = UCSI_PPM_PE_SRC_TRANSITION_MS;
    if(!ppm->pe_src_accept_acked) {
        if(!ucsi_ppm_prl_tx_written(ppm, &from)) {
            return UCSI_PPM_NO_TIMEOUT;
        }
        wait += UCSI_PPM_PE_TX_VERDICT_MS;
    }
    const uint32_t since = (uint32_t)(now - from);
    return since >= wait ? 0u : wait - since;
}

// When a write of our PS_RDY must have begun by: tSrcTransReq from the
// Accept's write to the chip, the earliest its GoodCRC can have ended (the
// GoodCRC's own interrupt may be served late), less the write's way to
// the wire.
static uint32_t pe_src_ps_rdy_write_by_ms(const UcsiPpm* ppm) {
    return ppm->pe_src_accept_at_ms + UCSI_PPM_PE_SRC_TRANS_REQ_MS - UCSI_PPM_PE_TX_WIRE_MS;
}

static uint32_t pe_src_ps_rdy_write_remaining_ms(const UcsiPpm* ppm) {
    const int32_t left = (int32_t)(pe_src_ps_rdy_write_by_ms(ppm) - ppm->config.time_ms(ppm->config.hal_ctx));
    return left > 0 ? (uint32_t)left : 0u;
}

// Milliseconds the supply may still be told to move in: what is left for
// the PS_RDY's write less the least the move takes to be confirmed, its
// settle and the VBUS window's measurement after it.
// UCSI_PPM_NO_TIMEOUT while the Accept is unwritten, or taken back by a
// collision: tSrcTransReq has not begun.
static uint32_t pe_src_move_remaining_ms(const UcsiPpm* ppm) {
    uint32_t at;
    if(!ppm->pe_src_accept_acked && !ucsi_ppm_prl_tx_written(ppm, &at)) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    const uint32_t left = pe_src_ps_rdy_write_remaining_ms(ppm);
    const uint32_t confirm = ucsi_ppm_pwr_supply_confirm_min_ms(ppm);
    return left > confirm ? left - confirm : 0u;
}

static void pe_src_command_supply(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply || ppm->pe_src_supply_commanded) {
        return;
    }
    // Not for a transition there is no time left to finish, the settle
    // after the move included (a worker that came back late): the supply
    // stays where it is. Before the wait for tSrcTransition, which a late
    // GoodCRC would start only now.
    if(pe_src_move_remaining_ms(ppm) == 0u) {
        UCSI_LOG_W(ppm, "no time left in tSrcTransReq for the supply to move and settle");
        pe_request_hard_reset(ppm);
        return;
    }
    if(pe_src_transition_remaining_ms(ppm) != 0u) {
        return;
    }
    ppm->pe_src_supply_commanded = true;
    const uint16_t voltage_mv = ppm->pe_src_pending_voltage_mv;
    const uint16_t current_ma = ppm->pe_src_pending_current_ma;
    if(ucsi_ppm_pwr_source_set(ppm, voltage_mv, current_ma) != UcsiPpmStatusOk) {
        UCSI_LOG_W(ppm, "supply refused %u mV %u mA", (unsigned)voltage_mv, (unsigned)current_ma);
        pe_request_hard_reset(ppm);
    }
}

// PS_RDY needs our supply confirmed at the new voltage by the Power Path:
// it is a statement about the wire, made when the chip takes the write. So
// the confirmation is for one worker pass: a write the chip refuses, or
// that waits for the wire, is let through again only on VBUS read in the
// window anew (ucsi_ppm_pe_tx_may_write). No write by tSrcTransReq is a Hard
// Reset, which takes the queued PS_RDY with it.
static void pe_src_try_ps_rdy(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply) return;
    if(!ppm->pe_src_supply_commanded || ppm->pe_src_ps_rdy_written || ppm->pe_src_ps_rdy_go) {
        return;
    }
    if(pe_src_ps_rdy_write_remaining_ms(ppm) == 0u) {
        UCSI_LOG_W(ppm, "no PS_RDY within tSrcTransReq of the accept");
        pe_request_hard_reset(ppm);
        return;
    }
    uint32_t read_at_ms;
    if(!ucsi_ppm_pwr_supply_confirmed(ppm, ppm->pe_src_pending_voltage_mv, &read_at_ms)) {
        return;
    }
    // This try's write begins while the reading is the bus still: within a
    // measurement's span of it, and inside the transition's own deadline.
    uint32_t write_by_ms = read_at_ms + UCSI_PPM_CMP_SPAN_MS;
    if((int32_t)(write_by_ms - pe_src_ps_rdy_write_by_ms(ppm)) > 0) {
        write_by_ms = pe_src_ps_rdy_write_by_ms(ppm);
    }
    ucsi_ppm_phy_set_write_by(ppm, write_by_ms);
    if(!ppm->pe_src_ps_rdy_sent) {
        // Marked as a frame with a deadline: the PHY looks at the clock
        // again with the chip's transmit FIFO flushed, before the write.
        UcsiPpmPhyPdMsg msg = {
            .sop_type = UcsiPpmPhySopTypeSop,
            .header = pe_make_header(ppm, PD_MSG_TYPE_PS_RDY, 0u),
            .write_by = true,
        };
        if(ucsi_ppm_prl_send_message(ppm, &msg) != UcsiPpmStatusOk) {
            pe_to_error(ppm);
            return;
        }
        ppm->pe_src_ps_rdy_sent = true;
    }
    ppm->pe_src_ps_rdy_go = true;
}

// Our PS_RDY of a supply transition, queued and not taken by the chip yet.
static bool pe_is_src_ps_rdy(const UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    const bool ps_rdy = (msg->header & PD_HDR_MSG_TYPE_MASK) == PD_MSG_TYPE_PS_RDY && (msg->header & (PD_HDR_NUM_OBJ_MASK | PD_HDR_EXTENDED_BIT)) == 0u;
    return ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply && ppm->pe_src_ps_rdy_sent && ps_rdy;
}

bool ucsi_ppm_pe_tx_may_write(const UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    // The source may have gone to SinkTxNG since the message was queued; this
    // pass takes it back (pe_take_back_first_message).
    if(msg->ams_first && !ucsi_ppm_tc_sink_tx_allowed(ppm)) {
        return false;
    }
    if(!pe_is_src_ps_rdy(ppm, msg)) {
        return true;
    }
    return ppm->pe_src_ps_rdy_go && pe_src_ps_rdy_write_remaining_ms(ppm) != 0u;
}

void ucsi_ppm_pe_pass_end(UcsiPpm* ppm) {
    ppm->pe_src_ps_rdy_go = false;
}

// Milliseconds until a PS_RDY with no verdict from the chip counts as
// delivered: the verdict window from its write. UCSI_PPM_NO_TIMEOUT while it
// is unwritten, or not sent at all.
static uint32_t pe_src_ps_rdy_remaining_ms(const UcsiPpm* ppm) {
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    uint32_t written_at;
    if(!ppm->pe_src_ps_rdy_written || !ucsi_ppm_prl_tx_written(ppm, &written_at)) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    const uint32_t since = (uint32_t)(now - written_at);
    return since >= UCSI_PPM_PE_TX_VERDICT_MS ? 0u : UCSI_PPM_PE_TX_VERDICT_MS - since;
}

// The contract is in place once the partner has PS_RDY, not once it is
// queued: until then the OPM and the product are shown the old terms.
static void pe_src_contract_in_place(UcsiPpm* ppm) {
    ppm->pe_src_ps_rdy_sent = false;
    ppm->pe_src_ps_rdy_written = false;
    ppm->pe_contract.voltage_mv = ppm->pe_src_pending_voltage_mv;
    ppm->pe_contract.current_ma = ppm->pe_src_pending_current_ma;
    ppm->pe_contract.pdo_index = ppm->pe_requested_pdo_index;
    ppm->pe_contract.rdo = ppm->pe_current_rdo;
    ppm->pe_contract.in_place = true;
    ppm->pe_ams_opm = false;
    pe_set_state(ppm, (int)UcsiPpmPeSrcReady);
    ppm->pe_hard_reset_counter = 0u;
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_POWER_OP_MODE_CHANGE | UCSI_PPM_CSC_NEGOTIATED_PL_CHANGE | pe_take_pr_swap_notify_bits(ppm));
}

static void pe_commit_contract(UcsiPpm* ppm) {
    // The current comes from the RDO we sent, not the PDO: after a
    // SET_POWER_LEVEL renegotiation it is below the PDO's maximum.
    const uint8_t idx = ppm->pe_requested_pdo_index;
    if(idx == 0u || idx > ppm->pe_received_pdo_count) {
        pe_to_error(ppm);
        return;
    }
    const uint32_t pdo = ppm->pe_received_pdos[idx - 1u];
    pe_snk_bounds_clear(ppm);
    ppm->pe_contract.voltage_mv = ucsi_ppm_pdo_fixed_voltage_mv(pdo);
    const uint16_t op_units = (uint16_t)((ppm->pe_current_rdo >> RDO_OP_CURRENT_SHIFT) & 0x3FFu);
    ppm->pe_contract.current_ma = (uint16_t)(op_units * PDO_FIXED_CURRENT_UNIT_MA);
    ppm->pe_contract.pdo_index = ppm->pe_requested_pdo_index;
    ppm->pe_contract.rdo = ppm->pe_current_rdo;
    ppm->pe_contract.in_place = true;
    ppm->pe_ams_opm = false;
    pe_set_state(ppm, (int)UcsiPpmPeSnkReady);
    ppm->pe_hard_reset_counter = 0u;
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_POWER_OP_MODE_CHANGE | UCSI_PPM_CSC_NEGOTIATED_PL_CHANGE | pe_take_pr_swap_notify_bits(ppm));
}

// An R2.0 partner gets Reject: Not_Supported is a Reserved opcode there (PD
// R3.2 §6.3.16, docs/policy-engine.md §4).
static void pe_reply_not_supported(UcsiPpm* ppm, uint8_t type, bool extended) {
    const bool pd3 = ppm->prl_our_spec_rev >= UCSI_PPM_SPEC_REV_3_0;
    // Control, Data and Extended message types share numbers.
    UCSI_LOG_I(
        ppm,
        "%smsg type 0x%02X unsupported, replying %s",
        extended ? "extended " : "",
        (unsigned)type,
        pd3 ? "Not_Supported" : "Reject");
    (void)pe_send_control(ppm, pd3 ? PD_MSG_TYPE_NOT_SUPPORTED : PD_MSG_TYPE_REJECT);
}

// False for messages that must never draw a Not_Supported: replies to our own
// requests (answering them would ping-pong), the ones handled elsewhere, and
// Ping, which may be ignored (PD R3.2 §6.3.5).
static bool pe_control_needs_reply(uint8_t type) {
    switch(type) {
    case PD_MSG_TYPE_GOODCRC:
    case PD_MSG_TYPE_ACCEPT:
    case PD_MSG_TYPE_REJECT:
    case PD_MSG_TYPE_WAIT:
    case PD_MSG_TYPE_PS_RDY:
    case PD_MSG_TYPE_NOT_SUPPORTED:
    case PD_MSG_TYPE_SOFT_RESET:
    case PD_MSG_TYPE_DR_SWAP:
    case PD_MSG_TYPE_PR_SWAP:
    case PD_MSG_TYPE_VCONN_SWAP:
    case PD_MSG_TYPE_PING:
        return false;
    default:
        return true;
    }
}

// NAKs a Structured VDM request with its own header, Command Type set to NAK,
// so the initiator can match it (PD R3.2 §6.4.12.2.3, Table 7.2). True when
// the message needs nothing more: answered, or one to stay silent to. False
// for an Unstructured VDM, which the caller declines.
static bool pe_reply_vdm_nak(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    if(msg->object_count == 0u) return false;

    // SOP'/SOP'' address the cable plug. Not enabled on RX, but should one
    // arrive, silence: we must not answer for a cable.
    if(msg->sop_type != UcsiPpmPhySopTypeSop) return true;

    const uint32_t vdm_hdr = msg->objects[0];
    if(!(vdm_hdr & VDM_HDR_STRUCTURED_BIT)) {
        return false;
    }

    // An unsolicited ACK, NAK or BUSY: replying would ping-pong.
    const uint32_t cmd_type = (vdm_hdr & VDM_HDR_CMD_TYPE_MASK) >> VDM_HDR_CMD_TYPE_SHIFT;
    if(cmd_type != VDM_CMD_TYPE_REQ) return true;

    const uint32_t nak_hdr = (vdm_hdr & ~(uint32_t)VDM_HDR_CMD_TYPE_MASK) |
                             ((uint32_t)VDM_CMD_TYPE_NAK << VDM_HDR_CMD_TYPE_SHIFT);
    UCSI_LOG_I(
        ppm,
        "vdm cmd 0x%02X svid %04lX, replying NAK",
        (unsigned)(vdm_hdr & 0x1Fu),
        (unsigned long)(vdm_hdr >> 16));

    UcsiPpmPhyPdMsg reply = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = pe_make_header(ppm, PD_MSG_TYPE_VENDOR_DEFINED, 1u),
        .object_count = 1u,
    };
    reply.objects[0] = nak_hdr;
    (void)ucsi_ppm_prl_send_message(ppm, &reply);
    return true;
}

// The partner's list, kept for GET_PDOS (docs/ucsi-commands.md §7).
static void pe_store_partner_pdos(uint32_t* dst, uint8_t* dst_count, const UcsiPpmPhyPdMsg* msg) {
    const uint8_t count = (uint8_t)(msg->object_count <= UCSI_PPM_MAX_PDOS ? msg->object_count : UCSI_PPM_MAX_PDOS);
    for(uint8_t i = 0; i < count; ++i) {
        dst[i] = msg->objects[i];
    }
    *dst_count = count;
}

// The partner's sink list is settled, filled or empty. As a source, its
// Source_Capabilities are asked for only when the first sink PDO says
// Dual-Role Power (PD R3.2 §7.17); otherwise that list stays empty.
static void pe_partner_sink_list_settled(UcsiPpm* ppm) {
    if(!ppm->tc_role_is_src || ppm->pe_partner_src_known) {
        return;
    }
    const bool drp = ppm->pe_partner_snk_pdo_count > 0u && (ppm->pe_partner_snk_pdos[0] & PDO_SINK_FIXED_DUAL_ROLE_POWER_BIT) != 0u;
    if(!drp) {
        ppm->pe_partner_src_known = true;
        ppm->pe_partner_src_pdo_count = 0u;
    }
}

static void pe_partner_query_done(UcsiPpm* ppm) {
    if(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps) {
        pe_partner_sink_list_settled(ppm);
    }
    pe_set_state(ppm, ppm->tc_role_is_src ? (int)UcsiPpmPeSrcReady : (int)UcsiPpmPeSnkReady);
}

static void pe_handle_data_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    const uint8_t type = (uint8_t)(msg->header & PD_HDR_MSG_TYPE_MASK);

    // Answers to our capability queries (docs/policy-engine.md §5). As a
    // source, the partner's Source_Capabilities are an answer, not an
    // advertisement: nothing is requested from them.
    if(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps && type == PD_MSG_TYPE_SINK_CAPS_DATA) {
        pe_store_partner_pdos(ppm->pe_partner_snk_pdos, &ppm->pe_partner_snk_pdo_count, msg);
        UCSI_LOG_I(ppm, "partner sink caps: %u pdos", (unsigned)ppm->pe_partner_snk_pdo_count);
        pe_partner_query_done(ppm);
        return;
    }
    if(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSourceCaps && type == PD_MSG_TYPE_SOURCE_CAPS_DATA) {
        pe_store_partner_pdos(ppm->pe_partner_src_pdos, &ppm->pe_partner_src_pdo_count, msg);
        UCSI_LOG_I(ppm, "partner source caps: %u pdos", (unsigned)ppm->pe_partner_src_pdo_count);
        pe_set_state(ppm, (int)UcsiPpmPeSrcReady);
        return;
    }

    // PE_SNK_Evaluate_Capability (docs/policy-engine.md §2, §6). The source's
    // AMS wins over a Request, swap or query of ours in flight: anything but
    // a Request here ends in the source's Soft_Reset.
    const bool our_snk_swap_in_flight =
        !ppm->tc_role_is_src && (ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse ||
                                 ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);
    const bool our_snk_query_in_flight = !ppm->tc_role_is_src && ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps;
    if((ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities || ppm->pe_state == (int)UcsiPpmPeSnkReady || ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept ||
        our_snk_swap_in_flight || our_snk_query_in_flight) &&
       type == PD_MSG_TYPE_SOURCE_CAPS_DATA) {
        // A list without vSafe5V Fixed first breaks the one rule a sink can
        // always fall back on (PD R3.2 §6.4.1.1): nothing in it is taken, and
        // the source is reset as one that does not follow the protocol.
        if(msg->object_count == 0u || !ucsi_ppm_pdo_is_fixed(msg->objects[0]) || ucsi_ppm_pdo_fixed_voltage_mv(msg->objects[0]) != PE_VSAFE5V_MV) {
            UCSI_LOG_W(ppm, "source caps without vSafe5V first (%08lX): hard reset", msg->object_count ? (unsigned long)msg->objects[0] : 0ul);
            pe_request_hard_reset(ppm);
            return;
        }
        // What we were sending may not have left: written after the Request
        // below, it would draw the answer that Request waits for.
        if(our_snk_query_in_flight) {
            (void)ucsi_ppm_prl_drop_unsent(ppm, PD_MSG_TYPE_GET_SINK_CAP, false);
            UCSI_LOG_I(ppm, "source re-advertised during our Get_Sink_Cap, asked again after the new contract");
            ppm->pe_partner_snk_known = false;
            ppm->pe_partner_snk_pdo_count = 0u;
        }
        if(our_snk_swap_in_flight) {
            const bool dr_swap = ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse;
            UCSI_LOG_I(ppm, "source re-advertised during our %s, swap parked until the new contract", dr_swap ? "DR_Swap" : "PR_Swap");
            (void)ucsi_ppm_prl_drop_unsent(ppm, dr_swap ? PD_MSG_TYPE_DR_SWAP : PD_MSG_TYPE_PR_SWAP, false);
            pe_park_begun_ams(ppm, dr_swap ? PeDeferredAmsDrSwap : PeDeferredAmsPrSwapToSource);
        }
        // Inside a contract a different list is a Supported Provider
        // Capabilities Change for the OPM (UCSI 3.0 Table 6-44 bit 5).
        const uint8_t count = (uint8_t)(msg->object_count <= UCSI_PPM_MAX_PDOS ? msg->object_count : UCSI_PPM_MAX_PDOS);
        const bool changed = ppm->pe_contract.in_place &&
                             (count != ppm->pe_received_pdo_count || memcmp(ppm->pe_received_pdos, msg->objects, sizeof(uint32_t) * count) != 0);
        if(changed) {
            ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_SUPPORTED_PROVIDER_CAPS);
        }
        ppm->pe_received_pdo_count = count;
        for(uint8_t i = 0; i < ppm->pe_received_pdo_count; ++i) {
            ppm->pe_received_pdos[i] = msg->objects[i];
            const uint32_t p = msg->objects[i];
            if(ucsi_ppm_pdo_is_fixed(p)) {
                UCSI_LOG_I(
                    ppm, "src pdo%u: %u mV %u mA", (unsigned)(i + 1u), (unsigned)ucsi_ppm_pdo_fixed_voltage_mv(p), (unsigned)ucsi_ppm_pdo_fixed_current_ma(p));
            } else {
                UCSI_LOG_I(ppm, "src pdo%u: non-fixed (%08lX)", (unsigned)(i + 1u), (unsigned long)p);
            }
        }
        pe_send_request(ppm);
        return;
    }

    if((ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities || ppm->pe_state == (int)UcsiPpmPeSrcReady || ppm->pe_state == (int)UcsiPpmPeSrcReadvertise) &&
       type == PD_MSG_TYPE_REQUEST_DATA) {
        pe_src_handle_request(ppm, msg);
        return;
    }

    if(type == PD_MSG_TYPE_VENDOR_DEFINED) {
        if(pe_reply_vdm_nak(ppm, msg)) {
            return;
        }
        // An Unstructured VDM at R2.0 has no answer; the Reject that stands
        // in for Not_Supported would answer nothing asked.
        if(ppm->prl_our_spec_rev < UCSI_PPM_SPEC_REV_3_0) {
            UCSI_LOG_I(ppm, "unstructured vdm from an R2.0 partner ignored");
            return;
        }
    }

    pe_reply_not_supported(ppm, type, false);
}

// The data role flips once the swap's Accept is through (PD R3.2 §6.3.9).
static void pe_dr_swap_commit(UcsiPpm* ppm) {
    ppm->pe_dr_swap_accept_pending = false;
    ppm->pe_data_role_is_dfp = !ppm->pe_data_role_is_dfp;
    // A failed write is retried by TC (docs/type-c.md §7).
    (void)ucsi_ppm_tc_apply_header_roles(ppm);
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_PARTNER_CHANGED);
}

// Milliseconds until our DR_Swap Accept with no verdict from the chip counts
// as delivered; UCSI_PPM_NO_TIMEOUT while it is unwritten or none is out.
static uint32_t pe_dr_swap_accept_remaining_ms(const UcsiPpm* ppm) {
    if(!ppm->pe_dr_swap_accept_pending || !ppm->pe_dr_swap_accept_written) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    const uint32_t since = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_dr_swap_accept_written_ms);
    return since >= UCSI_PPM_PE_TX_VERDICT_MS ? 0u : UCSI_PPM_PE_TX_VERDICT_MS - since;
}

static bool pe_in_ready(const UcsiPpm* ppm) {
    return ppm->pe_state == (int)UcsiPpmPeSnkReady || ppm->pe_state == (int)UcsiPpmPeSrcReady;
}

// Whether an AMS of ours may begin: Ready, with no answer of ours that ends
// the partner's AMS still owed or on its way: the Not_Supported to a chunk,
// or our DR_Swap Accept, which flips the role only once it is through, and a
// swap started before that would undo it.
static bool pe_ams_free(const UcsiPpm* ppm) {
    return pe_in_ready(ppm) && !ppm->pe_dr_swap_accept_pending && !ppm->pe_chunk_pending;
}

bool ucsi_ppm_pe_has_contract(const UcsiPpm* ppm) {
    return ppm->pe_contract.in_place;
}

bool ucsi_ppm_pe_snk_voltage_in_transition(const UcsiPpm* ppm) {
    if(!ppm->pe_contract.in_place || ppm->pe_state != (int)UcsiPpmPeSnkWaitForPsRdy) {
        return false;
    }
    const uint8_t pos = ppm->pe_requested_pdo_index;
    if(pos == 0u || pos > ppm->pe_received_pdo_count) {
        return false;
    }
    return ucsi_ppm_pdo_fixed_voltage_mv(ppm->pe_received_pdos[pos - 1u]) != ppm->pe_contract.voltage_mv;
}

// The reason for GET_ERROR_STATUS (docs/ucsi-commands.md §4); bits add up
// until the OPM reads them.
static void pe_report_error(UcsiPpm* ppm, uint16_t error_bits) {
    ppm->error_info |= error_bits;
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_ERROR);
}

// The AMS in flight ended without what it asked for. The OPM, told its command
// completed, learns otherwise here; any other AMS ends quietly.
static void pe_opm_ams_refused(UcsiPpm* ppm, uint16_t error_bits) {
    if(!ppm->pe_ams_opm) return;
    ppm->pe_ams_opm = false;
    pe_report_error(ppm, error_bits);
}

// A parked AMS that will never go out (docs/ucsi-commands.md §5).
static void pe_drop_deferred_ams(UcsiPpm* ppm, const char* why) {
    if(ppm->pe_deferred_ams == (uint8_t)PeDeferredAmsNone) return;
    UCSI_LOG_W(ppm, "parked %s dropped: %s", pe_deferred_ams_name((PeDeferredAms)ppm->pe_deferred_ams), why);
    const bool ours = ppm->pe_deferred_ams == (uint8_t)PeDeferredAmsPartnerCaps;
    if(ppm->pe_deferred_ams == (uint8_t)PeDeferredAmsSnkReselect) {
        // A retry held back for it names the list it replaced.
        ppm->pe_snk_request_retry_pending = false;
    }
    ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
    if(ours) {
        // A query of our own: its list stays empty, not asked again.
        const uint8_t next = pe_partner_query_next(ppm);
        if(next == PD_MSG_TYPE_GET_SINK_CAP) {
            ppm->pe_partner_snk_known = true;
            ppm->pe_partner_snk_pdo_count = 0u;
            pe_partner_sink_list_settled(ppm);
        } else if(next == PD_MSG_TYPE_GET_SOURCE_CAP) {
            ppm->pe_partner_src_known = true;
            ppm->pe_partner_src_pdo_count = 0u;
        }
        return;
    }
    pe_report_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
}

// PE_PRS_SRC_SNK_Transition_to_off (PD R3.2 §9.2.20.3), where our PR_Swap as
// a source and the partner's meet.
static void pe_pr_swap_src_begin_transition_to_off(UcsiPpm* ppm, bool accept_is_ours) {
    // The source contract is over whichever way the swap ends.
    ppm->pe_received_pdo_count = 0u;
    pe_contract_end(ppm, false);

    // The supply goes off from the tick (pe_pr_swap_src_supply_off),
    // tSrcTransition after the Accept: a sink that has not heard it would
    // take the loss of VBUS for a detach. An Accept of ours counts from its
    // GoodCRC, the partner's from now.
    ppm->pe_src_supply_commanded = false;
    ppm->pe_src_accept_acked = !accept_is_ours;
    ppm->pe_src_accept_acked_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    pe_set_state(ppm, (int)UcsiPpmPePrSwapSrcTransitionToOff);
}

// True once the supply is off and VBUS is draining.
static bool pe_pr_swap_src_supply_off(UcsiPpm* ppm) {
    if(ppm->pe_src_supply_commanded) {
        return true;
    }
    if(pe_src_transition_remaining_ms(ppm) != 0u) {
        return false;
    }
    ppm->pe_src_supply_commanded = true;
    if(!ucsi_ppm_pwr_source_off(ppm)) {
        pe_error_recovery(ppm, "pr_swap: the supply did not go off");
        return false;
    }
    // Nothing else of ours pulls VBUS down once the supply is off.
    (void)ucsi_ppm_pwr_discharge(ppm, true);
    pe_arm_timer(ppm); // tSafe0V
    return true;
}

static void pe_pr_swap_src_discharge_done(UcsiPpm* ppm) {
    (void)ucsi_ppm_pwr_discharge(ppm, false);
}

// Our Hard Reset as source: the supply cycle of docs/policy-engine.md §7.
static void pe_src_begin_recover(UcsiPpm* ppm) {
    ppm->pe_src_recover_vbus_off = false;
    ppm->pe_src_recover_drained = false;
    pe_set_state(ppm, (int)UcsiPpmPeSrcRecover);
    pe_arm_timer(ppm); // tPSHardReset, then tSafe0V, then tSrcRecover
}

// False with the port already in Error Recovery: a source with no supply
// has nothing to offer the partner, one with VBUS already on the bus must
// not add its own, and one with no Rd on CC has no partner. False too, with
// nothing done, while the checks are under way (`*pending`): the tick asks
// again.
static bool pe_vbus_source_on(UcsiPpm* ppm, bool* pending) {
    *pending = false;
    const char* cc_reason = NULL;
    // The checks before the supply, start-overs and all, end inside
    // tSrcRecover's maximum: a pass woken later has no supply to give.
    const uint32_t deadline_ms = ppm->pe_timer_start_ms + UCSI_PPM_PE_SRC_RECOVER_MAX_MS;
    switch(ucsi_ppm_pwr_source_on(ppm, UcsiPpmPwrOnRecover, NULL, &deadline_ms, &cc_reason)) {
    case UcsiPpmPwrOk:
        return true;
    case UcsiPpmPwrPending:
        *pending = true;
        return false;
    case UcsiPpmPwrVbusPresent:
        pe_error_recovery(ppm, "vbus not at vSafe0V before our supply");
        return false;
    case UcsiPpmPwrExpired:
        pe_error_recovery(ppm, "hard reset: supply checks timed out");
        return false;
    case UcsiPpmPwrCcInvalid:
        pe_error_recovery(ppm, cc_reason != NULL ? cc_reason : "no Rd before our supply");
        return false;
    case UcsiPpmPwrFailed:
    default:
        pe_error_recovery(ppm, "the supply did not start");
        return false;
    }
}

static void pe_src_recover_vbus_off(UcsiPpm* ppm) {
    if(!ucsi_ppm_pwr_source_off(ppm)) {
        pe_error_recovery(ppm, "hard reset: the supply did not go off");
        return;
    }
    (void)ucsi_ppm_pwr_discharge(ppm, true);
    ppm->pe_src_recover_vbus_off = true;
    pe_arm_timer(ppm); // tSafe0V
}

// The discharge stays on through tSrcRecover: a sink leaking onto the open
// bus would lift it off vSafe0V again. The switch-on takes it off just
// before our supply goes on.
static void pe_src_recover_drained(UcsiPpm* ppm) {
    ppm->pe_src_recover_drained = true;
    pe_arm_timer(ppm); // tSrcRecover
}

// The advertising starts with the first SourceCapability tick that finds the
// supply up (PE_SRC_Startup).
static void pe_src_recover_done(UcsiPpm* ppm) {
    bool pending;
    if(!pe_vbus_source_on(ppm, &pending)) {
        return;
    }
    pe_src_startup(ppm, false);
}

// PE_PRS_SRC_SNK_Assert_Rd.
static void pe_pr_swap_src_assert_rd(UcsiPpm* ppm) {
    if(!ucsi_ppm_tc_pr_swap_to_sink(ppm)) {
        // Our PS_RDY would call a port still showing Rp, or GoodCRCs still
        // signed as a source, a sink.
        pe_error_recovery(ppm, "pr_swap: Rd or roles not in the chip");
        return;
    }

    pe_set_state(ppm, (int)UcsiPpmPePrSwapSrcAssertRd);
    pe_arm_timer(ppm); // UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS
}

// PE_PRS_SNK_SRC_Assert_Rp: the Power Path's switch-on calls it once it has
// seen the partner's VBUS at vSafe0V, right before our supply goes on.
static bool pe_pr_swap_snk_assert_rp(UcsiPpm* ppm) {
    pe_snk_bounds_clear(ppm);
    // The partner's Source_Capabilities were ours to evaluate as a
    // sink; as a source they are asked for (docs/policy-engine.md §5).
    ppm->pe_partner_src_known = false;
    ppm->pe_partner_src_pdo_count = 0u;
    // The old sink contract goes before the Rp below: with a contract
    // on record that would be SinkTxOk (3.0 A) instead of the Type-C
    // Current owed a partner we have no contract with.
    ppm->pe_received_pdo_count = 0u;
    pe_contract_end(ppm, false);
    if(!ucsi_ppm_tc_pr_swap_to_source(ppm)) {
        // No supply from a port still showing Rd.
        pe_error_recovery(ppm, "pr_swap: Rp not asserted");
        return false;
    }
    // The partner knew another list, if any, in an earlier role.
    ppm->pe_src_caps_seen.count = 0u;
    ppm->pe_src_caps_sent_unseen = false;
    return true;
}

// Whatever the reading's age, our supply goes on in time to be up within
// tNewSRC: a later pass gives none.
static uint32_t pe_pr_swap_on_limit_ms(const UcsiPpm* ppm) {
    const uint32_t limit = UCSI_PPM_PE_PR_SWAP_ON_LIMIT_MS + (ppm->config.vbus_read_mv != NULL ? ppm->config.vbus_read_age_ms : 0u);
    return limit < UCSI_PPM_PE_PR_SWAP_ON_BUDGET_MS ? limit : UCSI_PPM_PE_PR_SWAP_ON_BUDGET_MS;
}

// The partner's word that its VBUS is off is checked on the wire before our
// supply goes on against it, as at a source attach (Type-C R2.5 §4.5.2.2.8.2):
// PE_PRS_SNK_SRC_Assert_Rp and Source_On in one switch-on, polled from the
// tick until tPRSwapVbusOff.
static void pe_pr_swap_snk_try_source_on(UcsiPpm* ppm) {
    const uint32_t deadline_ms = ppm->pe_timer_start_ms + pe_pr_swap_on_limit_ms(ppm);
    const UcsiPpmPwrResult r = ucsi_ppm_pwr_source_on(ppm, UcsiPpmPwrOnPrSwap, pe_pr_swap_snk_assert_rp, &deadline_ms, NULL);
    switch(r) {
    case UcsiPpmPwrOk:
        ppm->pe_pr_swap_snk_source_off = false;
        // The wait's timer ran from the partner's PS_RDY.
        ppm->pe_pr_swap_ps_rdy_at_ms = ppm->pe_timer_start_ms;
        pe_set_state(ppm, (int)UcsiPpmPePrSwapSnkSourceOn);
        pe_arm_timer(ppm);
        return;
    case UcsiPpmPwrPending:
    case UcsiPpmPwrVbusPresent:
        if(pe_vbus_poll_expired(ppm, r == UcsiPpmPwrPending, UcsiPpmCmpOwnerSourceOn, UCSI_PPM_PE_PR_SWAP_VBUS_OFF_MS)) {
            pe_error_recovery(ppm, "partner's vbus still up after its ps_rdy");
        }
        return;
    case UcsiPpmPwrExpired:
        pe_error_recovery(ppm, "pr_swap: supply checks timed out");
        return;
    case UcsiPpmPwrAborted:
        // The prepare step is in Error Recovery already.
        return;
    case UcsiPpmPwrCcInvalid:
    case UcsiPpmPwrFailed:
    default:
        pe_error_recovery(ppm, "the supply did not start");
        return;
    }
}

// An AMS of ours whose first message has gone nowhere, back to the parking
// slot. A request the OPM made since holds the slot and stays: ours is
// reported lost, unless the later one asks for the same.
static void pe_park_begun_ams(UcsiPpm* ppm, PeDeferredAms kind) {
    const PeDeferredAms parked = (PeDeferredAms)ppm->pe_deferred_ams;
    if(parked == PeDeferredAmsNone || parked == PeDeferredAmsPartnerCaps) {
        ppm->pe_ams_opm = false;
        (void)pe_defer_ams(ppm, kind, 0u, kind == PeDeferredAmsDrSwap && !ppm->pe_data_role_is_dfp);
        return;
    }
    if(parked == kind) {
        ppm->pe_ams_opm = false;
        return;
    }
    UCSI_LOG_W(ppm, "%s dropped: %s waits already", pe_deferred_ams_name(kind), pe_deferred_ams_name(parked));
    pe_opm_ams_refused(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
}

// PRL_Tx_Discard_Message for the first message of an AMS of ours (PD R3.2
// §7.2, docs/policy-engine.md §6): one the partner has not been sent is taken
// back, the engine is in Ready, and the AMS begins anew under the rules of any
// other. False when there is none, or it may have been sent.
static bool pe_take_back_first_message(UcsiPpm* ppm) {
    if(!ppm->pe_contract.in_place || pe_in_ready(ppm) || ppm->pe_ams_started) {
        return false;
    }
    PeDeferredAms kind = PeDeferredAmsNone;
    switch(ppm->pe_state) {
    case(int)UcsiPpmPeWaitForDrSwapResponse:
        kind = PeDeferredAmsDrSwap;
        break;
    case(int)UcsiPpmPePrSwapSnkSendSwap:
        kind = PeDeferredAmsPrSwapToSource;
        break;
    case(int)UcsiPpmPePrSwapSrcSendSwap:
        kind = PeDeferredAmsPrSwapToSink;
        break;
    case(int)UcsiPpmPeSrcReadvertise:
        kind = PeDeferredAmsSrcCaps;
        break;
    case(int)UcsiPpmPeSnkWaitForAccept:
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        break;
    default:
        return false;
    }
    if(!ucsi_ppm_prl_drop_unsent_ams_first(ppm)) {
        return false;
    }
    UCSI_LOG_I(ppm, "first message of %s not sent, taken back", pe_state_str(ppm->pe_state));
    if(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept) {
        if(ppm->pe_snk_request_orphaned) {
            pe_snk_request_undone(ppm);
        } else {
            // The source refused nothing: no tSinkRequest to wait.
            pe_snk_request_again(ppm, 0u);
        }
        return true;
    }
    if(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps) {
        ppm->pe_partner_snk_known = false;
    } else if(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSourceCaps) {
        ppm->pe_partner_src_known = false;
    } else if(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise) {
        ppm->pe_src_caps_sent_unseen = false;
    }
    pe_set_state(ppm, ppm->tc_role_is_src ? (int)UcsiPpmPeSrcReady : (int)UcsiPpmPeSnkReady);
    if(kind != PeDeferredAmsNone) {
        pe_park_begun_ams(ppm, kind);
    }
    return true;
}

// A swap of the partner's that crossed the first message of an AMS of ours.
// Our own capability query gives way, to be asked again later, and the swap
// is handled from Ready. Any other AMS is still wanted and starts after the
// answer, which can then only be Wait, or Reject for a VCONN_Swap, refused in
// any case. True when answered here.
static bool pe_swap_crossed_ours(UcsiPpm* ppm, uint8_t type) {
    if(!ppm->pe_contract.in_place || pe_in_ready(ppm) || ppm->pe_ams_started) {
        return false;
    }
    switch(ppm->pe_state) {
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        if(pe_take_back_first_message(ppm)) {
            return false;
        }
        // Its verdict may be lost, and its answer with it.
        if(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps) {
            ppm->pe_partner_snk_known = false;
        } else {
            ppm->pe_partner_src_known = false;
        }
        break;
    case(int)UcsiPpmPeSnkWaitForAccept:
    case(int)UcsiPpmPeSrcReadvertise:
    case(int)UcsiPpmPeWaitForDrSwapResponse:
    case(int)UcsiPpmPePrSwapSnkSendSwap:
    case(int)UcsiPpmPePrSwapSrcSendSwap:
        // Before the answer: a frame at the head of the queue would go first.
        (void)pe_take_back_first_message(ppm);
        (void)pe_send_control(ppm, type == PD_MSG_TYPE_VCONN_SWAP ? PD_MSG_TYPE_REJECT : PD_MSG_TYPE_WAIT);
        return true;
    default:
        return false;
    }
    UCSI_LOG_I(ppm, "partner's swap crossed our capability query, asked again later");
    pe_set_state(ppm, ppm->tc_role_is_src ? (int)UcsiPpmPeSrcReady : (int)UcsiPpmPeSnkReady);
    return false;
}

static void pe_handle_control_message(UcsiPpm* ppm, uint8_t type) {
    // PRL has already reset its MessageID counters on this frame (PD R3.2 §7.7).
    if(type == PD_MSG_TYPE_SOFT_RESET && ucsi_ppm_pe_pr_swap_vbus_off_expected(ppm)) {
        // Past the swap's Accept the roles and VBUS are mid-change: no
        // negotiation can restart from there (PD R3.2 §9.2.20.3.6).
        pe_error_recovery(ppm, "soft reset during a power role swap");
        return;
    }
    if(type == PD_MSG_TYPE_SOFT_RESET) {
        if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
            pe_request_hard_reset(ppm);
            return;
        }
        pe_restart_after_reset(ppm, false);
        return;
    }

    // Answered in any state (docs/policy-engine.md §4); with nothing
    // configured, Not_Supported.
    if(type == PD_MSG_TYPE_GET_SINK_CAP && ppm->config.sink_caps.count) {
        (void)pe_send_sink_caps(ppm);
        return;
    }
    if(type == PD_MSG_TYPE_GET_SOURCE_CAP && ppm->config.source_caps.count) {
        if(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities) {
            (void)pe_src_advertise_anew(ppm, false);
            return;
        }
        if(!pe_src_send_caps(ppm, false)) {
            return;
        }
        // As the source in Ready this is PE_SRC_Send_Capabilities (PD R3.2
        // §9.2.3.3): the sink owes a Request within tSenderResponse.
        if(ppm->pe_state == (int)UcsiPpmPeSrcReady) {
            pe_set_state(ppm, (int)UcsiPpmPeSrcReadvertise);
            pe_arm_timer(ppm);
        }
        return;
    }
    // Answered as a sink too: a DRP may (PD R3.2 §6.5.2), and partners refused
    // it re-ask every 23 ms for as long as they stay plugged in.
    if(type == PD_MSG_TYPE_GET_SOURCE_CAP_EXT) {
        if(pe_send_source_caps_extended(ppm)) return;
        // On a failed send, the refusal: silence would run out the partner's
        // SenderResponseTimer.
    }
    if(type == PD_MSG_TYPE_GET_STATUS) {
        if(pe_send_status(ppm)) return;
    }

    // Swaps are answered in Ready, or over the first message of an AMS of
    // ours the partner has not seen (docs/policy-engine.md §4, §7).
    if((type == PD_MSG_TYPE_DR_SWAP || type == PD_MSG_TYPE_PR_SWAP || type == PD_MSG_TYPE_VCONN_SWAP) && pe_swap_crossed_ours(ppm, type)) {
        return;
    }
    if(type == PD_MSG_TYPE_DR_SWAP) {
        if(!pe_in_ready(ppm)) return;
        if(!ppm->accept_dr_swap) {
            (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
            return;
        }
        // Not yet: an Accept the chip never sends leaves the roles as they
        // were, and the Soft_Reset that follows keeps them.
        ppm->pe_dr_swap_accept_pending = true;
        ppm->pe_dr_swap_accept_written = false;
        if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
            ppm->pe_dr_swap_accept_pending = false;
            pe_request_hard_reset(ppm);
            return;
        }
        return;
    }
    if(type == PD_MSG_TYPE_VCONN_SWAP) {
        // We never source VCONN.
        if(!pe_in_ready(ppm)) return;
        (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
        return;
    }
    if(type == PD_MSG_TYPE_PR_SWAP) {
        // PE_PRS_*_Evaluate_Swap.
        if(!pe_in_ready(ppm)) return;
        if(!ppm->accept_pr_swap) {
            (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
            return;
        }
        if(ppm->pe_state == (int)UcsiPpmPeSrcReady) {
            // Accept goes out before the supply goes off: a sink that loses
            // VBUS before it hears Accept has no reason to wait.
            if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
                pe_request_hard_reset(ppm);
                return;
            }
            pe_pr_swap_src_begin_transition_to_off(ppm, true);
            ucsi_ppm_prl_send_now(ppm);
            return;
        }
        // As a sink the partner's VBUS may be all we have.
        if(!ppm->config.has_alt_power(ppm->config.hal_ctx)) {
            (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
            return;
        }
        if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
            pe_request_hard_reset(ppm);
            return;
        }
        // From here as after the Accept to our own PR_Swap.
        ppm->pe_pr_swap_snk_source_off = false;
        pe_set_state(ppm, (int)UcsiPpmPePrSwapSnkWaitForSourceOff);
        pe_arm_timer(ppm);
        return;
    }

    switch(ppm->pe_state) {
    case(int)UcsiPpmPeSnkWaitForAccept:
        if(type == PD_MSG_TYPE_ACCEPT) {
            pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForPsRdy);
            pe_arm_timer(ppm);
            ppm->pe_snk_transition_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
        } else if(type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT || type == PD_MSG_TYPE_NOT_SUPPORTED) {
            // The source stays where it was.
            ppm->pe_snk_moving.active = false;
            ppm->pe_snk_transition_check_due = false;
            // PD R3.2 §9.2.4.5; a Not_Supported is taken as a refusal too.
            // Without an Explicit Contract, PE_SNK_Wait_for_Capabilities,
            // where SinkWaitCapTimer decides.
            if(!ppm->pe_contract.in_place) {
                UCSI_LOG_I(
                    ppm,
                    "%s without a contract, waiting for capabilities",
                    type == PD_MSG_TYPE_WAIT   ? "wait" :
                    type == PD_MSG_TYPE_REJECT ? "reject" :
                                                 "not supported");
                ppm->pe_requested_pdo_index = 0u;
                ppm->pe_current_rdo = 0u;
                pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForCapabilities);
                pe_arm_timer(ppm);
                pe_opm_ams_refused(ppm, UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
                break;
            }
            // With one, it stands. After a Wait the same Request goes again
            // after tSinkRequest.
            const bool again = type == PD_MSG_TYPE_WAIT && !ppm->pe_snk_request_orphaned;
            if(again) {
                pe_snk_request_again(ppm, UCSI_PPM_PE_SINK_REQUEST_MS);
            } else {
                pe_snk_request_undone(ppm);
            }
            if(again) {
                UCSI_LOG_I(ppm, "wait: request again in %u ms", (unsigned)UCSI_PPM_PE_SINK_REQUEST_MS);
            } else if(type == PD_MSG_TYPE_WAIT) {
                UCSI_LOG_I(ppm, "wait: the opm that asked was reset, not asked again");
            } else {
                UCSI_LOG_I(
                    ppm,
                    "%s: contract stays at %u mV %u mA",
                    type == PD_MSG_TYPE_REJECT ? "reject" : "not supported",
                    (unsigned)ppm->pe_contract.voltage_mv,
                    (unsigned)ppm->pe_contract.current_ma);
                // After a Wait the OPM hears how the retry goes.
                pe_opm_ams_refused(ppm, UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
            }
        }
        break;
    case(int)UcsiPpmPeSnkWaitForPsRdy:
        if(type == PD_MSG_TYPE_PS_RDY) {
            pe_commit_contract(ppm);
        }
        break;
    case(int)UcsiPpmPeWaitForSoftResetAccept:
        if(type == PD_MSG_TYPE_ACCEPT) {
            pe_restart_after_reset(ppm, false);
        } else if(type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT) {
            pe_request_hard_reset(ppm);
        }
        break;
    case(int)UcsiPpmPeWaitForDrSwapResponse:
        if(type == PD_MSG_TYPE_ACCEPT) {
            pe_dr_swap_commit(ppm);
        }
        if(type == PD_MSG_TYPE_ACCEPT || type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT || type == PD_MSG_TYPE_NOT_SUPPORTED) {
            pe_set_state(ppm, ppm->tc_role_is_src ? (int)UcsiPpmPeSrcReady : (int)UcsiPpmPeSnkReady);
            if(type == PD_MSG_TYPE_ACCEPT) {
                ppm->pe_ams_opm = false;
            } else {
                pe_opm_ams_refused(ppm, UCSI_PPM_ERR_PARTNER_REJECTED_SWAP);
            }
        }
        break;
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        // A refusal means "no such list" (docs/policy-engine.md §5). An
        // Accept or a Wait is a Protocol Error, handled before this
        // (pe_unexpected_message).
        if(type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_NOT_SUPPORTED) {
            UCSI_LOG_I(ppm, "partner has no %s caps", ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps ? "sink" : "source");
            pe_partner_query_done(ppm);
        }
        break;
    case(int)UcsiPpmPePrSwapSnkSendSwap:
        if(type == PD_MSG_TYPE_ACCEPT) {
            ppm->pe_pr_swap_snk_source_off = false;
            pe_set_state(ppm, (int)UcsiPpmPePrSwapSnkWaitForSourceOff);
            ppm->pe_timer_start_ms = ppm->phy_heard_at_ms; // PSSourceOffTimer
        } else if(
            type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT ||
            type == PD_MSG_TYPE_NOT_SUPPORTED) {
            pe_set_state(ppm, (int)UcsiPpmPeSnkReady);
            pe_opm_ams_refused(ppm, UCSI_PPM_ERR_PARTNER_REJECTED_SWAP);
        }
        break;
    case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
        if(type == PD_MSG_TYPE_PS_RDY && !ppm->pe_pr_swap_snk_source_off) {
            // Too late when it came, whether or not a tick has seen the timer
            // out. Signed: what is read with our Accept's GoodCRC may be told
            // of before the timer started.
            if((int32_t)(ppm->phy_heard_at_ms - ppm->pe_timer_start_ms) >= (int32_t)UCSI_PPM_PE_PS_SOURCE_OFF_MS) {
                pe_error_recovery(ppm, "partner's ps_rdy past tPSSourceOff");
                break;
            }
            // The tick watches it the rest of the way down.
            ppm->pe_pr_swap_snk_source_off = true;
            // From when the PS_RDY came, not from when it was read: past
            // the time for it our supply does not go on.
            ppm->pe_timer_start_ms = ppm->phy_heard_at_ms; // UCSI_PPM_PE_PR_SWAP_VBUS_OFF_MS
            pe_pr_swap_snk_try_source_on(ppm);
        }
        break;
    case(int)UcsiPpmPePrSwapSrcSendSwap:
        if(type == PD_MSG_TYPE_ACCEPT) {
            pe_pr_swap_src_begin_transition_to_off(ppm, false);
        } else if(
            type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT ||
            type == PD_MSG_TYPE_NOT_SUPPORTED) {
            pe_set_state(ppm, (int)UcsiPpmPeSrcReady);
            pe_opm_ams_refused(ppm, UCSI_PPM_ERR_PARTNER_REJECTED_SWAP);
        }
        break;
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
        if(type == PD_MSG_TYPE_PS_RDY) {
            // PE_SNK_Startup with a fresh Hard Reset budget. VBUSOK follows on
            // its own and lifts tc_vbus_lost.
            ppm->pe_hard_reset_counter = 0u;
            pe_snk_startup(ppm);
            // Told to the OPM with the first contract as a sink, not now.
            ppm->pe_pr_swap_notify_pending = true;
        }
        break;
    default:
        break;
    }

    // Every branch that claimed a message returned or dealt with a response
    // type, so a request reaching here is one we do not implement.
    if(pe_control_needs_reply(type)) {
        pe_reply_not_supported(ppm, type, false);
    }
}

UcsiPpmStatus ucsi_ppm_pe_init(UcsiPpm* ppm) {
    pe_set_state(ppm, (int)UcsiPpmPeStateIdle);
    pe_snk_bounds_clear(ppm);
    ppm->pe_dr_swap_accept_pending = false;
    ppm->pe_timer_start_ms = 0u;
    memset(ppm->pe_received_pdos, 0, sizeof(ppm->pe_received_pdos));
    ppm->pe_received_pdo_count = 0u;
    ppm->pe_partner_snk_pdo_count = 0u;
    ppm->pe_partner_snk_known = false;
    ppm->pe_partner_src_pdo_count = 0u;
    ppm->pe_partner_src_known = false;
    ppm->pe_requested_pdo_index = 0u;
    ppm->pe_caps_counter = 0u;
    ppm->pe_src_max_power_mw = 0u;
    ppm->pe_src_max_current_ma = 0u;
    ppm->pe_src_caps_seen.count = 0u;
    ppm->pe_src_caps_sent_unseen = false;
    ppm->pe_current_rdo = 0u;
    ppm->pe_snk_request_retry_pending = false;
    ppm->pe_snk_request_retry_rdo = 0u;
    ppm->pe_snk_request_orphaned = false;
    ppm->pe_hard_reset_counter = 0u;
    ppm->pe_typec_only = false;
    ppm->pe_pr_swap_notify_pending = false;
    ppm->pe_data_role_is_dfp = false;
    memset(&ppm->pe_contract, 0, sizeof(ppm->pe_contract));
    ppm->pe_ams_opm = false;
    ppm->pe_src_caps_acked = false;
    ppm->pe_src_recover_drained = false;
    ppm->pe_src_supply_commanded = false;
    ppm->pe_src_accept_acked = false;
    ppm->pe_ams_started = false;
    ppm->pe_chunk_pending = false;
    ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
    ppm->pe_deferred_ams_current_ma = 0u;
    ppm->pe_deferred_ams_to_dfp = false;
    ppm->pe_deferred_ams_at_ms = 0u;
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_pe_reset(UcsiPpm* ppm) {
    return ucsi_ppm_pe_init(ppm);
}

void ucsi_ppm_pe_data_role_to_default(UcsiPpm* ppm) {
    ppm->pe_data_role_is_dfp = ppm->tc_role_is_src;
}

void ucsi_ppm_pe_on_attach_snk(UcsiPpm* ppm) {
    (void)ucsi_ppm_pe_init(ppm);
    ppm->pe_data_role_is_dfp = false;
    pe_snk_startup(ppm);
}

void ucsi_ppm_pe_on_attach_src(UcsiPpm* ppm) {
    (void)ucsi_ppm_pe_init(ppm);
    ppm->pe_data_role_is_dfp = true;
    pe_src_startup(ppm, false);

    // Only with VBUS up (docs/policy-engine.md §3): the regulator TC just
    // switched on needs tens of ms. Otherwise SourceCapabilityTimer sends the
    // first one, still inside tFirstSourceCap.
    if(!pe_src_vbus_up(ppm)) {
        if(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc) {
            UCSI_LOG_I(ppm, "vbus not up yet, first source caps deferred");
        }
        return;
    }
    if(!pe_src_send_caps(ppm, true)) {
        pe_to_error(ppm);
        return;
    }
    ppm->pe_caps_counter = 1u;
}

void ucsi_ppm_pe_on_detach(UcsiPpm* ppm) {
    pe_drop_deferred_ams(ppm, "detach");
    (void)ucsi_ppm_pe_init(ppm);
}

void ucsi_ppm_pe_on_vbus_recovered(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSnkWaitForCapabilities) return;
    // PE_SNK_Discovery to PE_SNK_Wait_for_Capabilities. Counting from our Hard
    // Reset would expire while VBUS was still down and spend a second Hard
    // Reset on a source doing what it should.
    UCSI_LOG_I(ppm, "vbus back, sink wait cap timer restarted");
    pe_arm_timer(ppm);
}

void ucsi_ppm_pe_on_power_supply_ready(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply) return;
    if(!ppm->pe_src_supply_commanded) {
        UCSI_LOG_W(ppm, "supply ready before it was told to move, ignored");
        return;
    }
    ucsi_ppm_pwr_on_supply_ready(ppm);
    // If VBUS is not there yet, the tick polls for it.
    pe_src_try_ps_rdy(ppm);
}

// Type-C Error Recovery, for a PR_Swap that fails once the power has started
// to move (PD R3.2 §9.2.20, docs/type-c.md §5). The OPM hears of its AMS
// before the teardown forgets it.
static void pe_error_recovery(UcsiPpm* ppm, const char* why) {
    UCSI_LOG_W(ppm, "error recovery: %s", why);
    pe_opm_ams_refused(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
    pe_snk_waiting_request_lost(ppm, "error recovery");
    ucsi_ppm_tc_connector_reset(ppm);
}

void ucsi_ppm_pe_error_recovery(UcsiPpm* ppm, const char* why) {
    pe_error_recovery(ppm, why);
}

// What a Protocol Error costs in the current state (PD R3.2 Table 7.1,
// §9.2.20, docs/policy-engine.md §7).
typedef enum {
    PeProtocolErrorSoftReset,
    PeProtocolErrorHardReset,
    PeProtocolErrorRecovery,
} PeProtocolErrorResponse;

// Whether the message has a place in the AMS under way (`expected`), whether
// the first message of ours in it was acknowledged (`started`), and what a
// Protocol Error costs (`response`). False for a state with no AMS.
static bool pe_message_place(const UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg, bool* expected, bool* started, PeProtocolErrorResponse* response) {
    const bool extended = (msg->header & PD_HDR_EXTENDED_BIT) != 0u;
    const bool data = !extended && msg->object_count > 0u;
    const bool control = !extended && msg->object_count == 0u;
    const uint8_t type = (uint8_t)(msg->header & PD_HDR_MSG_TYPE_MASK);
    const bool caps = data && type == PD_MSG_TYPE_SOURCE_CAPS_DATA;
    const bool request = data && type == PD_MSG_TYPE_REQUEST_DATA;
    const bool ps_rdy = control && type == PD_MSG_TYPE_PS_RDY;
    const bool answer = control && (type == PD_MSG_TYPE_ACCEPT || type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT || type == PD_MSG_TYPE_NOT_SUPPORTED);
    const bool refusal = control && (type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_NOT_SUPPORTED);
    *started = ppm->pe_ams_started;
    *response = PeProtocolErrorSoftReset;
    switch(ppm->pe_state) {
    case(int)UcsiPpmPeSrcSendCapabilities:
        // In PE_SRC_Wait_New_Capabilities no AMS of ours is under way.
        *started = ppm->pe_src_caps_acked && !ppm->pe_src_wait_new_caps;
        *expected = request;
        break;
    case(int)UcsiPpmPeSrcReadvertise:
        *expected = request;
        break;
    case(int)UcsiPpmPeSrcTransitionSupply:
        *started = true;
        *response = PeProtocolErrorHardReset;
        *expected = false;
        break;
    case(int)UcsiPpmPeSnkWaitForAccept:
        *expected = answer || caps;
        break;
    case(int)UcsiPpmPeSnkWaitForPsRdy:
        *started = true;
        *response = PeProtocolErrorHardReset;
        *expected = ps_rdy;
        break;
    case(int)UcsiPpmPeWaitForSoftResetAccept:
        *started = true;
        *response = PeProtocolErrorHardReset;
        *expected = control && type == PD_MSG_TYPE_ACCEPT;
        break;
    case(int)UcsiPpmPeWaitForDrSwapResponse:
    case(int)UcsiPpmPePrSwapSnkSendSwap:
        *expected = answer || caps;
        break;
    case(int)UcsiPpmPePrSwapSrcSendSwap:
        *expected = answer;
        break;
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
        // As a sink the source's repeated advertisement has a place here too.
        *expected = refusal || (data && type == PD_MSG_TYPE_SINK_CAPS_DATA) || (caps && !ppm->tc_role_is_src);
        break;
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        *expected = refusal || caps;
        break;
    case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
        *started = true;
        *response = PeProtocolErrorRecovery;
        // One PS_RDY: past the first, the swap is our switch-on's.
        *expected = ps_rdy && (ppm->pe_state != (int)UcsiPpmPePrSwapSnkWaitForSourceOff || !ppm->pe_pr_swap_snk_source_off);
        break;
    case(int)UcsiPpmPePrSwapSnkSourceOn:
    case(int)UcsiPpmPePrSwapSrcTransitionToOff:
    case(int)UcsiPpmPePrSwapSrcAssertRd:
        *started = true;
        *response = PeProtocolErrorRecovery;
        *expected = false;
        break;
    case(int)UcsiPpmPeSrcReady:
    case(int)UcsiPpmPeSnkReady:
        // An answer with nothing asked is a Protocol Error (PD R3.2 §9.2.5);
        // Not_Supported is handled in Ready (§9.2.7).
        *started = true;
        *expected = !(control && (type == PD_MSG_TYPE_ACCEPT || type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT || type == PD_MSG_TYPE_PS_RDY));
        break;
    default:
        return false;
    }
    return true;
}

bool ucsi_ppm_pe_tx_answered_by(const UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    const bool extended = (msg->header & PD_HDR_EXTENDED_BIT) != 0u;
    const bool data = !extended && msg->object_count > 0u;
    const bool control = !extended && msg->object_count == 0u;
    const uint8_t type = (uint8_t)(msg->header & PD_HDR_MSG_TYPE_MASK);
    switch(ppm->pe_state) {
    case(int)UcsiPpmPeSrcSendCapabilities:
    case(int)UcsiPpmPeSrcReadvertise:
        return data && type == PD_MSG_TYPE_REQUEST_DATA;
    case(int)UcsiPpmPeSnkWaitForAccept:
    case(int)UcsiPpmPeWaitForDrSwapResponse:
    case(int)UcsiPpmPePrSwapSnkSendSwap:
    case(int)UcsiPpmPePrSwapSrcSendSwap:
        return control && (type == PD_MSG_TYPE_ACCEPT || type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT || type == PD_MSG_TYPE_NOT_SUPPORTED);
    case(int)UcsiPpmPeSnkWaitForPsRdy:
    case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
        return control && type == PD_MSG_TYPE_PS_RDY;
    case(int)UcsiPpmPeWaitForSoftResetAccept:
        return control && type == PD_MSG_TYPE_ACCEPT;
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
        return (data && type == PD_MSG_TYPE_SINK_CAPS_DATA) || (control && (type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_NOT_SUPPORTED));
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        return (data && type == PD_MSG_TYPE_SOURCE_CAPS_DATA) || (control && (type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_NOT_SUPPORTED));
    default:
        return false;
    }
}

static void pe_protocol_error(UcsiPpm* ppm, PeProtocolErrorResponse response, const char* why) {
    switch(response) {
    case PeProtocolErrorHardReset:
        UCSI_LOG_W(ppm, "%s in %s: hard reset", why, pe_state_str(ppm->pe_state));
        pe_request_hard_reset(ppm);
        break;
    case PeProtocolErrorRecovery:
        pe_error_recovery(ppm, why);
        break;
    case PeProtocolErrorSoftReset:
    default:
        UCSI_LOG_W(ppm, "%s in %s: soft reset", why, pe_state_str(ppm->pe_state));
        pe_request_soft_reset(ppm);
        break;
    }
}

// A message with no place in the AMS under way is a Protocol Error (PD R3.2
// Table 7.1, §9.2.5); before the first message of an AMS of ours is
// acknowledged the partner never saw it (§9.2.5.1.1). True when a reset is
// under way.
static bool pe_unexpected_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    const bool extended = (msg->header & PD_HDR_EXTENDED_BIT) != 0u;
    const uint8_t type = (uint8_t)(msg->header & PD_HDR_MSG_TYPE_MASK);
    if(!extended && msg->object_count == 0u && type == PD_MSG_TYPE_SOFT_RESET) {
        return false;
    }
    bool expected, started;
    PeProtocolErrorResponse response;
    if(!pe_message_place(ppm, msg, &expected, &started, &response)) {
        return false;
    }
    if(expected || !started) {
        return false;
    }
    char why[40];
    snprintf(why, sizeof(why), "%smsg type 0x%02X unexpected", extended ? "extended " : "", (unsigned)type);
    pe_protocol_error(ppm, response, why);
    return true;
}

// A message with no place in an AMS of ours, that opens one of the partner's.
// A swap is told apart later (pe_swap_crossed_ours): its answer depends on
// what of ours it crossed.
static bool pe_begins_partner_ams(const UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    bool expected, started;
    PeProtocolErrorResponse response;
    if(!pe_message_place(ppm, msg, &expected, &started, &response) || expected) {
        return false;
    }
    const bool control = (msg->header & PD_HDR_EXTENDED_BIT) == 0u && msg->object_count == 0u;
    return !control || pe_control_needs_reply((uint8_t)(msg->header & PD_HDR_MSG_TYPE_MASK));
}

bool ucsi_ppm_pe_on_tx_preempted(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    // A message with a place in the AMS under way makes our frame moot and is
    // handled in its stead (Source_Capabilities over our Request, for one).
    bool expected, started;
    PeProtocolErrorResponse response;
    if(!pe_in_ready(ppm) && pe_message_place(ppm, msg, &expected, &started, &response) && expected) {
        UCSI_LOG_I(ppm, "the partner's message has a place in %s: our frame is moot", pe_state_str(ppm->pe_state));
        return false;
    }
    switch(ppm->pe_state) {
    case(int)UcsiPpmPeStateIdle:
    case(int)UcsiPpmPeStateError:
    case(int)UcsiPpmPeSrcRecover:
    case(int)UcsiPpmPePendingHardResetSent:
        return false;
    default:
        break;
    }
    // A Protocol Error at the state's price; a Soft_Reset where it sets none.
    if(!pe_message_place(ppm, msg, &expected, &started, &response)) {
        response = PeProtocolErrorSoftReset;
    }
    pe_protocol_error(ppm, response, "partner spoke over our frame");
    return true;
}

void ucsi_ppm_pe_handle_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    if(!msg || msg->sop_type != UcsiPpmPhySopTypeSop) return;

    // Any PD message withdraws the Type-C only conclusion.
    if(ppm->pe_typec_only) {
        UCSI_LOG_I(ppm, "partner started talking PD after all");
        ppm->pe_typec_only = false;
        ppm->pe_hard_reset_counter = 0u;
        // The clocks that ran out restart, or the next tick concludes the
        // same again.
        ppm->pe_caps_counter = 0u;
        ppm->pe_src_caps_acked = false;
        pe_arm_timer(ppm);
    }

    if(ppm->pe_state == (int)UcsiPpmPeStateIdle || ppm->pe_state == (int)UcsiPpmPeStateError) {
        return;
    }
    if(ppm->pe_state == (int)UcsiPpmPeSrcRecover) {
        // Anything said before VBUS is back belongs to the session the Hard
        // Reset ended.
        UCSI_LOG_I(ppm, "message during source recovery ignored");
        return;
    }
    if(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent) {
        // It belongs to the session our Hard Reset ends: a Soft_Reset taken
        // here would restart in place of it, a source's supply not cycled.
        UCSI_LOG_I(ppm, "message before our hard reset is out ignored");
        return;
    }

    // A PS_RDY past its verdict window is delivered whether or not the tick
    // has said so yet.
    if(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply && pe_src_ps_rdy_remaining_ms(ppm) == 0u) {
        pe_src_contract_in_place(ppm);
    }

    // Our DR_Swap Accept past its verdict window is delivered whether or not
    // the tick has said so yet: the message is taken in the new role.
    if(pe_dr_swap_accept_remaining_ms(ppm) == 0u) {
        pe_dr_swap_commit(ppm);
    }
    // One the chip has not taken yet goes with the AMS a new message ends
    // (PD R3.2 PRL_Tx_Discard_Message): the roles stay, and the message is
    // taken from Ready.
    if(ppm->pe_dr_swap_accept_pending && !ppm->pe_dr_swap_accept_written) {
        UCSI_LOG_W(ppm, "dr_swap accept not sent before the partner spoke: dropped, roles stay");
        (void)ucsi_ppm_prl_drop_unsent(ppm, PD_MSG_TYPE_ACCEPT, false);
        ppm->pe_dr_swap_accept_pending = false;
    }

    if(pe_unexpected_message(ppm, msg)) {
        return;
    }
    // The partner's AMS came first, and is answered before ours begins.
    if(pe_begins_partner_ams(ppm, msg)) {
        (void)pe_take_back_first_message(ppm);
    }

    // Extended Message types are a namespace of their own (PD R3.2 §6.5):
    // refused before the Data path could read one as a Data type.
    if(msg->header & PD_HDR_EXTENDED_BIT) {
        const uint8_t type = (uint8_t)(msg->header & PD_HDR_MSG_TYPE_MASK);
        if(msg->object_count > 0u && pe_in_ready(ppm)) {
            const uint16_t ext_hdr = (uint16_t)(msg->objects[0] & 0xFFFFu);
            const uint16_t size = (uint16_t)(ext_hdr & PD_EXT_HDR_DATA_SIZE_MASK);
            if((ext_hdr & PD_EXT_HDR_CHUNKED_BIT) && size > PD_EXT_MAX_CHUNK_LEN) {
                // PE_*_Chunk_Received (PD R3.2 §9.2.7): the Not_Supported
                // waits until the sender's chunking layer has given up.
                UCSI_LOG_I(
                    ppm,
                    "extended msg type 0x%02X: chunk of %u bytes, not supported after %u ms",
                    (unsigned)type,
                    (unsigned)size,
                    (unsigned)UCSI_PPM_PE_CHUNKING_NOT_SUPPORTED_MS);
                ppm->pe_chunk_pending = true;
                ppm->pe_chunk_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
                ppm->pe_chunk_type = type;
                return;
            }
        }
        pe_reply_not_supported(ppm, type, true);
        return;
    }

    if(msg->object_count > 0u) {
        pe_handle_data_message(ppm, msg);
    } else {
        const uint8_t type = (uint8_t)(msg->header & PD_HDR_MSG_TYPE_MASK);
        pe_handle_control_message(ppm, type);
    }
}

// The restart after a Soft_Reset accepted either way or a Hard Reset
// (docs/policy-engine.md §7).
static void pe_restart_after_reset(UcsiPpm* ppm, bool hard_reset) {
    // What the OPM hears: docs/ucsi-commands.md §4.
    pe_drop_deferred_ams(ppm, hard_reset ? "hard reset" : "soft reset");
    ppm->pe_chunk_pending = false;
    ppm->pe_dr_swap_accept_pending = false;
    // After a Hard Reset too: VBUS is the contract's until it is seen to go.
    pe_snk_hold_limit(ppm);
    uint16_t change = hard_reset ? UCSI_PPM_CSC_PD_RESET_COMPLETE : 0u;
    if(ppm->pe_ams_opm || (ppm->pe_snk_request_retry_pending && ppm->pe_snk_request_retry_opm)) {
        ppm->pe_ams_opm = false;
        ppm->error_info |= hard_reset ? UCSI_PPM_ERR_HARD_RESET : UCSI_PPM_ERR_CC_COMMUNICATION;
        change |= UCSI_PPM_CSC_ERROR;
    }
    ppm->pe_snk_request_retry_pending = false;
    if(change != 0u) {
        ucsi_ppm_notify_connector_change(ppm, change);
    }
    // A Hard Reset restores the default data role (PD R3.2 §7.1.3); TC
    // writes it into the chip's GoodCRC header with the rebuild. A Soft_Reset
    // keeps the roles (docs/policy-engine.md §7).
    if(hard_reset) {
        ucsi_ppm_pe_data_role_to_default(ppm);
        // A partner that Hard Resets speaks PD; one we gave up on gets the
        // advertisements again (docs/policy-engine.md §7).
        ppm->pe_typec_only = false;
        // Asked again after the new contract (docs/policy-engine.md §5).
        ppm->pe_partner_snk_known = false;
        ppm->pe_partner_snk_pdo_count = 0u;
        ppm->pe_partner_src_known = false;
        ppm->pe_partner_src_pdo_count = 0u;
    }
    if(ppm->tc_role_is_src && hard_reset) {
        // PE_SRC_Transition_to_default (PD R3.2 §9.2.3.11): the supply cycle
        // is what resets the partner.
        pe_src_begin_recover(ppm);
    } else if(ppm->tc_role_is_src) {
        pe_set_state(ppm, (int)UcsiPpmPeSrcSendCapabilities);
        if(!pe_src_advertise_anew(ppm, true)) {
            pe_to_error(ppm);
            return;
        }
    } else if(hard_reset) {
        pe_snk_startup(ppm);
    } else {
        pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForCapabilities);
        pe_arm_timer(ppm);
    }
    // A Soft_Reset leaves the OPM no other sign that the contract is gone
    // (a Hard Reset has PD Reset Complete as well).
    pe_contract_end(ppm, true);
    ppm->pe_received_pdo_count = 0u;
}

bool ucsi_ppm_pe_src_ams_in_progress(const UcsiPpm* ppm) {
    // A parked request has claimed the bus: tSinkTx runs from its parking.
    if(ppm->pe_deferred_ams != (uint8_t)PeDeferredAmsNone) return true;
    return ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse || ppm->pe_state == (int)UcsiPpmPePrSwapSrcSendSwap ||
           ppm->pe_state == (int)UcsiPpmPeSrcReadvertise || ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps ||
           ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSourceCaps;
}

// tSinkTx left before a source's own AMS may start. It counts from Ready and
// from the Rp write that put SinkTxNG on the pin, whichever came later: a
// failed write warned nobody. Until one lands the tick retries it.
#define PE_SRC_RP_RETRY_MS 5u
static uint32_t pe_src_sink_tx_remaining_ms(const UcsiPpm* ppm) {
    uint32_t ng_at;
    if(!ucsi_ppm_tc_source_sink_tx_ng_since(ppm, &ng_at)) {
        return PE_SRC_RP_RETRY_MS;
    }
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    uint32_t waited = (uint32_t)(now - ng_at);
    const uint32_t since_ready = (uint32_t)(now - ppm->pe_deferred_ams_at_ms);
    if(since_ready < waited) {
        waited = since_ready;
    }
    return waited >= UCSI_PPM_PE_SINK_TX_MS ? 0u : UCSI_PPM_PE_SINK_TX_MS - waited;
}

// Whether the first message of an AMS of ours may go now. A sink waits for
// the source's Rp to read SinkTxOk (PD R3.2 §7.2); a source holds its own Rp
// at SinkTxNG for tSinkTx first (§7.31.13.1), and only parking drops it, so
// the source branch is true only for a parked request.
static bool pe_ams_start_allowed(const UcsiPpm* ppm) {
    if(!ppm->tc_role_is_src) return ucsi_ppm_tc_sink_tx_allowed(ppm);

    // Outside SrcReady Rp is not a collision-avoidance signal.
    if(ppm->pe_state != (int)UcsiPpmPeSrcReady) return true;
    if(ppm->prl_our_spec_rev < UCSI_PPM_SPEC_REV_3_0) return true;

    if(ppm->pe_deferred_ams == (uint8_t)PeDeferredAmsNone) return false;
    return pe_src_sink_tx_remaining_ms(ppm) == 0u;
}

// Parks the first message of an AMS of ours before any state change or timer
// (docs/policy-engine.md §6): PRL_Tx_Src_Pending and PRL_Tx_Snk_Start_of_AMS
// (PD R3.2 Figures 9.8, 9.9). Ok: the request will go out.
static UcsiPpmStatus pe_defer_ams(UcsiPpm* ppm, PeDeferredAms kind, uint16_t current_ma, bool to_dfp) {
    if(ppm->pe_state == (int)UcsiPpmPeStateError) {
        return UcsiPpmStatusInvalidArg;
    }
    // One slot. Our own capability query gives way and is asked again later
    // (docs/policy-engine.md §5); any other request that loses the slot is
    // reported as lost.
    const PeDeferredAms parked = (PeDeferredAms)ppm->pe_deferred_ams;
    if(parked != PeDeferredAmsNone && parked != kind) {
        if(kind == PeDeferredAmsPartnerCaps) {
            return UcsiPpmStatusOk;
        }
        if(parked != PeDeferredAmsPartnerCaps) {
            pe_drop_deferred_ams(ppm, "replaced by a later request");
        }
    }
    ppm->pe_deferred_ams = (uint8_t)kind;
    ppm->pe_deferred_ams_current_ma = current_ma;
    ppm->pe_deferred_ams_to_dfp = to_dfp;
    ppm->pe_deferred_ams_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    UCSI_LOG_I(ppm, "%s parked until sink tx is ok", pe_deferred_ams_name(kind));
    // As a source, Rp drops to SinkTxNG here and tSinkTx runs from now.
    ucsi_ppm_tc_update_source_rp(ppm);
    return UcsiPpmStatusOk;
}

// Replays a parked AMS from the tick: as a sink on the BC_LVL interrupt that
// brings SinkTxOk back, as a source on the tSinkTx wakeup.
static void pe_run_deferred_ams(UcsiPpm* ppm) {
    const PeDeferredAms kind = (PeDeferredAms)ppm->pe_deferred_ams;
    if(kind == PeDeferredAmsNone) {
        // A capability query of ours goes, or is parked, from Ready with a
        // contract (docs/policy-engine.md §5).
        if(ppm->pe_contract.in_place && pe_ams_free(ppm) && pe_partner_query_next(ppm) != 0u) {
            (void)pe_query_partner_caps(ppm);
        }
        return;
    }

    // The replay waits for Ready with nothing of ours in flight; each
    // initiator checks its goal again, so one reached meanwhile sends
    // nothing. The give-up window and tSinkTx count from then.
    if(!pe_ams_free(ppm)) {
        ppm->pe_deferred_ams_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
        return;
    }

    if(!pe_ams_start_allowed(ppm)) {
        // Sink side only: the source's own wait always ends.
        const uint32_t waited =
            (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_deferred_ams_at_ms);
        if(waited >= UCSI_PPM_PE_SINK_TX_WAIT_MS) {
            // A CC communication failure, not a refusal. Logged because the
            // symptom is otherwise mute: an empty partner list in GET_PDOS.
            UCSI_LOG_W(ppm, "source held Rp at 1.5 A (SinkTxNG) for %u ms, our AMS cannot start", (unsigned)waited);
            pe_drop_deferred_ams(ppm, "sink tx never became ok");
        }
        return;
    }

    // Replayed before the record is cleared: as a source pe_ams_start_allowed
    // reads it in the initiator. The initiator cannot park again, the
    // predicate just returned true.
    UcsiPpmStatus status = UcsiPpmStatusOk;
    switch(kind) {
    case PeDeferredAmsRenegotiate:
        status = ucsi_ppm_pe_request_renegotiate(ppm, ppm->pe_deferred_ams_current_ma);
        break;
    case PeDeferredAmsDrSwap:
        status = ucsi_ppm_pe_request_dr_swap(ppm, ppm->pe_deferred_ams_to_dfp);
        break;
    case PeDeferredAmsPrSwapToSource:
        // SET_PDR checked this when it parked the swap; the battery may have
        // run down since.
        if(!ppm->config.has_alt_power(ppm->config.hal_ctx)) {
            UCSI_LOG_W(ppm, "parked pr_swap to source dropped: sink on partner VBUS with no other power");
            ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
            pe_report_error(ppm, UCSI_PPM_ERR_DEAD_BATTERY);
            return;
        }
        status = ucsi_ppm_pe_request_pr_swap_to_source(ppm);
        break;
    case PeDeferredAmsPrSwapToSink:
        status = ucsi_ppm_pe_request_pr_swap_to_sink(ppm);
        break;
    case PeDeferredAmsSrcCaps: {
        // The list may have reached the partner meanwhile, as the advertisement
        // it contracted on.
        UcsiPpmPdoList now;
        (void)pe_src_build_caps(ppm, &now);
        const UcsiPpmPdoList* held = &ppm->pe_src_caps_seen;
        if(!ppm->pe_src_caps_sent_unseen && held->count == now.count && memcmp(held->pdos, now.pdos, sizeof(uint32_t) * now.count) == 0) {
            UCSI_LOG_I(ppm, "parked source caps already with the partner");
            ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
            ucsi_ppm_tc_update_source_rp(ppm);
            return;
        }
        status = pe_src_readvertise(ppm);
        break;
    }
    case PeDeferredAmsSnkReselect:
        status = ucsi_ppm_pe_snk_caps_changed(ppm);
        break;
    case PeDeferredAmsPartnerCaps:
        status = pe_query_partner_caps(ppm);
        break;
    case PeDeferredAmsNone:
        break;
    }
    // Normal when the partner renegotiated or detached meanwhile; the OPM is
    // told all the same (docs/ucsi-commands.md §5).
    if(status != UcsiPpmStatusOk) {
        UCSI_LOG_I(ppm, "parked %s no longer applies: %d", pe_deferred_ams_name(kind), (int)status);
        pe_drop_deferred_ams(ppm, "no longer applies");
    }
    ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
}

// The query still to send (docs/policy-engine.md §5), 0 when none.
static uint8_t pe_partner_query_next(const UcsiPpm* ppm) {
    if(!ppm->pe_partner_snk_known) {
        return PD_MSG_TYPE_GET_SINK_CAP;
    }
    if(ppm->tc_role_is_src && !ppm->pe_partner_src_known) {
        return PD_MSG_TYPE_GET_SOURCE_CAP;
    }
    return 0u;
}

// PE_SRC_Get_Sink_Cap (PD R3.2 §9.2.3.12), PE_DR_SNK_Get_Sink_Cap
// (§9.2.20.9.1), PE_DR_SRC_Get_Source_Cap (§9.2.20.7.1); each list is asked
// for once (docs/policy-engine.md §5).
static UcsiPpmStatus pe_query_partner_caps(UcsiPpm* ppm) {
    const uint8_t type = pe_partner_query_next(ppm);
    if(type == 0u || !ppm->pe_contract.in_place) {
        return UcsiPpmStatusInvalidArg;
    }
    if(!pe_ams_free(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsPartnerCaps, 0u, false);
    }
    ppm->pe_ams_opm = false;
    if(!pe_send_control_first(ppm, type)) {
        return UcsiPpmStatusHalError;
    }
    if(type == PD_MSG_TYPE_GET_SINK_CAP) {
        ppm->pe_partner_snk_known = true;
        ppm->pe_partner_snk_pdo_count = 0u;
        pe_set_state(ppm, (int)UcsiPpmPeWaitForPartnerSinkCaps);
    } else {
        ppm->pe_partner_src_known = true;
        ppm->pe_partner_src_pdo_count = 0u;
        pe_set_state(ppm, (int)UcsiPpmPeWaitForPartnerSourceCaps);
    }
    pe_arm_timer(ppm);
    ucsi_ppm_prl_send_now(ppm);
    return UcsiPpmStatusOk;
}

// A Request the partner said Wait to is on its way again after tSinkRequest:
// asking for the same thing anew does not go round the wait.
static bool pe_snk_wait_covers(const UcsiPpm* ppm, uint32_t rdo) {
    return ppm->pe_snk_request_retry_pending && rdo == ppm->pe_snk_request_retry_rdo;
}

UcsiPpmStatus ucsi_ppm_pe_request_renegotiate(UcsiPpm* ppm, uint16_t operating_current_ma) {
    if(!ppm->pe_contract.in_place || ppm->tc_role_is_src) {
        return UcsiPpmStatusInvalidArg;
    }
    if(ppm->pe_received_pdo_count == 0u || ppm->pe_contract.pdo_index == 0u) {
        return UcsiPpmStatusInvalidArg;
    }
    const uint8_t pos = ppm->pe_contract.pdo_index;
    if(pos > ppm->pe_received_pdo_count) return UcsiPpmStatusInvalidArg;

    const uint32_t pdo = ppm->pe_received_pdos[pos - 1u];
    if(!ucsi_ppm_pdo_is_fixed(pdo)) {
        return UcsiPpmStatusInvalidArg;
    }
    // After new Source_Capabilities whose Request was refused the contract
    // stands, but its position may name another voltage in the new list: a
    // change of current must not become a change of voltage.
    if(ucsi_ppm_pdo_fixed_voltage_mv(pdo) != ppm->pe_contract.voltage_mv) {
        return UcsiPpmStatusInvalidArg;
    }
    // The source's offer is not ours to take whole: our sink caps bound the
    // Request here as they do in pe_select_pdo.
    const uint16_t offered_ma = ucsi_ppm_pdo_fixed_current_ma(pdo);
    const uint16_t allowed_ma = pe_sink_allowance_ma(ppm, ucsi_ppm_pdo_fixed_voltage_mv(pdo));
    if(allowed_ma == 0u) {
        return UcsiPpmStatusInvalidArg;
    }

    uint16_t req_ma = operating_current_ma;
    if(req_ma > offered_ma) {
        req_ma = offered_ma;
    }
    if(req_ma > allowed_ma) {
        req_ma = allowed_ma;
    }
    const uint32_t rdo = pe_build_rdo(ppm, pos, req_ma, true);
    if(pe_snk_wait_covers(ppm, rdo)) {
        ppm->pe_snk_request_retry_opm = true;
        return UcsiPpmStatusOk;
    }

    if(!pe_ams_free(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsRenegotiate, operating_current_ma, false);
    }
    ppm->pe_ams_opm = true;

    if(!pe_transmit_request(ppm, rdo, true)) {
        pe_to_error(ppm);
        return UcsiPpmStatusHalError;
    }
    // An AMS of ours: no receive to wait for, so the frame goes out now.
    ucsi_ppm_prl_send_now(ppm);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_pe_request_dr_swap(UcsiPpm* ppm, bool to_dfp) {
    if(ppm->pe_data_role_is_dfp == to_dfp) {
        // Contract or not (docs/ucsi-commands.md §7, SET_UOR).
        return UcsiPpmStatusOk;
    }
    if(!ppm->pe_contract.in_place) {
        return UcsiPpmStatusInvalidArg;
    }
    if(!pe_ams_free(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsDrSwap, 0u, to_dfp);
    }
    ppm->pe_ams_opm = true;
    if(!pe_send_control_first(ppm, PD_MSG_TYPE_DR_SWAP)) {
        return UcsiPpmStatusHalError;
    }
    pe_set_state(ppm, (int)UcsiPpmPeWaitForDrSwapResponse);
    pe_arm_timer(ppm);
    ucsi_ppm_prl_send_now(ppm);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_source(UcsiPpm* ppm) {
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc) {
        return UcsiPpmStatusOk;
    }
    if(!ppm->pe_contract.in_place || ppm->tc_role_is_src) {
        return UcsiPpmStatusInvalidArg;
    }
    if(!pe_ams_free(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsPrSwapToSource, 0u, false);
    }
    ppm->pe_ams_opm = true;
    if(!pe_send_control_first(ppm, PD_MSG_TYPE_PR_SWAP)) {
        return UcsiPpmStatusHalError;
    }
    pe_set_state(ppm, (int)UcsiPpmPePrSwapSnkSendSwap);
    pe_arm_timer(ppm);
    ucsi_ppm_prl_send_now(ppm);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_sink(UcsiPpm* ppm) {
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk) {
        return UcsiPpmStatusOk;
    }
    if(!ppm->pe_contract.in_place || !ppm->tc_role_is_src) {
        return UcsiPpmStatusInvalidArg;
    }
    if(!pe_ams_free(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsPrSwapToSink, 0u, false);
    }
    ppm->pe_ams_opm = true;
    if(!pe_send_control_first(ppm, PD_MSG_TYPE_PR_SWAP)) {
        return UcsiPpmStatusHalError;
    }
    pe_set_state(ppm, (int)UcsiPpmPePrSwapSrcSendSwap);
    pe_arm_timer(ppm);
    ucsi_ppm_prl_send_now(ppm);
    return UcsiPpmStatusOk;
}

// PE_SRC_Send_Capabilities with an Explicit Contract (PD R3.2 §9.2.3.3): a
// missing Request is a Hard Reset, not another advertisement
// (docs/policy-engine.md §3).
static UcsiPpmStatus pe_src_readvertise(UcsiPpm* ppm) {
    if(!ppm->pe_contract.in_place || !ppm->tc_role_is_src) {
        return UcsiPpmStatusInvalidArg;
    }
    if(!pe_ams_free(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsSrcCaps, 0u, false);
    }
    ppm->pe_ams_opm = true;
    if(!pe_src_send_caps(ppm, true)) {
        return UcsiPpmStatusHalError;
    }
    pe_set_state(ppm, (int)UcsiPpmPeSrcReadvertise);
    pe_arm_timer(ppm);
    ucsi_ppm_prl_send_now(ppm);
    return UcsiPpmStatusOk;
}

// Whether the list is the last one the partner was sent. What we would
// advertise now is no answer: its advertisement may have lost its slot.
static bool pe_src_partner_has(const UcsiPpm* ppm, const UcsiPpmPdoList* list) {
    const UcsiPpmPdoList* held = ppm->pe_src_caps_sent_unseen ? &ppm->pe_src_caps_sent : &ppm->pe_src_caps_seen;
    return held->count == list->count && memcmp(held->pdos, list->pdos, sizeof(uint32_t) * list->count) == 0;
}

UcsiPpmStatus ucsi_ppm_pe_src_set_power_level(UcsiPpm* ppm, uint32_t max_power_mw, uint16_t max_current_ma) {
    if(!ppm->pe_contract.in_place || !ppm->tc_role_is_src) {
        return UcsiPpmStatusInvalidArg;
    }

    const uint32_t old_power_mw = ppm->pe_src_max_power_mw;
    const uint16_t old_current_ma = ppm->pe_src_max_current_ma;
    ppm->pe_src_max_power_mw = max_power_mw;
    ppm->pe_src_max_current_ma = max_current_ma;

    UcsiPpmPdoList after;
    if(!pe_src_build_caps(ppm, &after)) {
        UCSI_LOG_W(ppm, "power level %lu mW / %u mA leaves no 5 V pdo or no current, refused", (unsigned long)max_power_mw, (unsigned)max_current_ma);
        ppm->pe_src_max_power_mw = old_power_mw;
        ppm->pe_src_max_current_ma = old_current_ma;
        return UcsiPpmStatusInvalidConfig;
    }
    // A cap can cut a PDO below what the supply regulates at.
    if(ppm->config.pdos_accept && !ppm->config.pdos_accept(ppm->config.hal_ctx, true, &after)) {
        UCSI_LOG_W(ppm, "power level %lu mW / %u mA refused by the product", (unsigned long)max_power_mw, (unsigned)max_current_ma);
        ppm->pe_src_max_power_mw = old_power_mw;
        ppm->pe_src_max_current_ma = old_current_ma;
        return UcsiPpmStatusInvalidConfig;
    }
    if(pe_src_partner_has(ppm, &after)) {
        UCSI_LOG_I(ppm, "power level %lu mW / %u mA changes nothing advertised", (unsigned long)max_power_mw, (unsigned)max_current_ma);
        return UcsiPpmStatusOk;
    }
    UCSI_LOG_I(ppm, "power level %lu mW / %u mA: %u of %u pdos stay, re-advertising", (unsigned long)max_power_mw, (unsigned)max_current_ma, (unsigned)after.count, (unsigned)ppm->config.source_caps.count);
    return pe_src_readvertise(ppm);
}

UcsiPpmStatus ucsi_ppm_pe_src_caps_changed(UcsiPpm* ppm) {
    // SET_PDOS cancels SET_POWER_LEVEL (docs/ucsi-commands.md §7): the caps
    // were cut from a list that no longer exists.
    ppm->pe_src_max_power_mw = 0u;
    ppm->pe_src_max_current_ma = 0u;
    // Stored for the next advertisement, if the partner ever speaks PD.
    if(ppm->pe_typec_only) {
        return UcsiPpmStatusOk;
    }
    if(ppm->pe_src_wait_new_caps) {
        // PE_SRC_Wait_New_Capabilities -> PE_SRC_Send_Capabilities (PD R3.2
        // §9.2.3.13): the new list goes out at once, as the first one did.
        UCSI_LOG_I(ppm, "source caps replaced, %u pdos, advertising again", (unsigned)ppm->config.source_caps.count);
        if(!pe_src_advertise_anew(ppm, true)) {
            return UcsiPpmStatusHalError;
        }
        ucsi_ppm_prl_send_now(ppm);
        return UcsiPpmStatusOk;
    }
    if(!ppm->tc_role_is_src) {
        return UcsiPpmStatusOk;
    }
    if(!ppm->pe_contract.in_place) {
        // A partner that holds an earlier list may yet contract on it: the new
        // one goes out from Ready (docs/policy-engine.md §3). Otherwise the
        // next advertisement carries it.
        const bool partner_holds_one = ppm->pe_src_caps_seen.count > 0u || ppm->pe_src_caps_sent_unseen;
        if(partner_holds_one && (ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities || ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply)) {
            return pe_defer_ams(ppm, PeDeferredAmsSrcCaps, 0u, false);
        }
        return UcsiPpmStatusOk;
    }
    UCSI_LOG_I(ppm, "source caps replaced, %u pdos, re-advertising", (unsigned)ppm->config.source_caps.count);
    return pe_src_readvertise(ppm);
}

bool ucsi_ppm_pe_src_advertised(const UcsiPpm* ppm, UcsiPpmPdoList* out) {
    return pe_src_build_caps(ppm, out);
}

void ucsi_ppm_pe_src_power_level_clear(UcsiPpm* ppm) {
    ppm->pe_src_max_power_mw = 0u;
    ppm->pe_src_max_current_ma = 0u;
}

void ucsi_ppm_pe_opm_supersede(UcsiPpm* ppm, UcsiPpmPeOpmRequest request) {
    const PeDeferredAms parked = (PeDeferredAms)ppm->pe_deferred_ams;
    bool same = false;
    switch(request) {
    case UcsiPpmPeOpmRequestDataRole:
        same = parked == PeDeferredAmsDrSwap;
        break;
    case UcsiPpmPeOpmRequestPowerRole:
        same = parked == PeDeferredAmsPrSwapToSource || parked == PeDeferredAmsPrSwapToSink;
        break;
    case UcsiPpmPeOpmRequestSinkCurrent:
        same = parked == PeDeferredAmsRenegotiate;
        break;
    }
    if(!same) {
        return;
    }
    // The OPM replaced its own request: nothing to report.
    UCSI_LOG_I(ppm, "parked %s superseded by a later command", pe_deferred_ams_name(parked));
    ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
}

void ucsi_ppm_pe_opm_reset(UcsiPpm* ppm) {
    ucsi_ppm_pe_opm_supersede(ppm, UcsiPpmPeOpmRequestDataRole);
    ucsi_ppm_pe_opm_supersede(ppm, UcsiPpmPeOpmRequestPowerRole);
    ucsi_ppm_pe_opm_supersede(ppm, UcsiPpmPeOpmRequestSinkCurrent);
    // A Request of the OPM's already out finishes, its outcome unreported,
    // and is not sent again after a Wait. Left to the engine, it would be.
    if(ppm->pe_ams_opm && ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept) {
        ppm->pe_snk_request_orphaned = true;
        ppm->pe_ams_opm = false;
    }
    if(ppm->pe_snk_request_retry_pending && ppm->pe_snk_request_retry_opm) {
        UCSI_LOG_I(ppm, "waiting request dropped: the opm that asked for it is gone");
        ppm->pe_snk_request_retry_pending = false;
    }
}

UcsiPpmStatus ucsi_ppm_pe_snk_caps_changed(UcsiPpm* ppm) {
    if(ppm->tc_role_is_src) {
        return UcsiPpmStatusOk;
    }
    // A Request of ours in flight was cut to the old list, and whatever the
    // partner answers, Accept or Wait, would bind us to it: the selection
    // runs again from Ready, against the contract that answer leaves.
    if(ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept || ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy) {
        return pe_defer_ams(ppm, PeDeferredAmsSnkReselect, 0u, false);
    }
    if(!ppm->pe_contract.in_place || ppm->pe_received_pdo_count == 0u) {
        return UcsiPpmStatusOk;
    }
    // A Request waiting out a Wait was cut to the old list. The selection
    // below asks again if the new one still wants more than the contract;
    // if not, the AMS that Request served ends without what it asked for.
    const bool retry_cut_opm = ppm->pe_snk_request_retry_pending && ppm->pe_snk_request_retry_opm;

    uint16_t current_ma = 0u;
    const uint8_t pos = pe_select_pdo(ppm, &current_ma);
    if(pos != 0u && pe_snk_wait_covers(ppm, pe_build_rdo(ppm, pos, current_ma, true))) {
        return UcsiPpmStatusOk;
    }
    if(pos == 0u) {
        ppm->pe_snk_request_retry_pending = false;
        if(retry_cut_opm) {
            pe_report_error(ppm, UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
        }
        return UcsiPpmStatusOk;
    }
    const uint32_t rdo = pe_build_rdo(ppm, pos, current_ma, true);
    // A position names a voltage only with its list: after new
    // Source_Capabilities whose Request was refused the contract's RDO may
    // name another voltage now.
    const bool same_voltage = ucsi_ppm_pdo_fixed_voltage_mv(ppm->pe_received_pdos[pos - 1u]) == ppm->pe_contract.voltage_mv;
    if(rdo == ppm->pe_contract.rdo && same_voltage) {
        UCSI_LOG_I(ppm, "sink caps replaced, the contract still fits");
        ppm->pe_snk_request_retry_pending = false;
        if(retry_cut_opm) {
            pe_report_error(ppm, UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
        }
        return UcsiPpmStatusOk;
    }
    if(!pe_ams_free(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsSnkReselect, 0u, false);
    }
    ppm->pe_ams_opm = true;
    UCSI_LOG_I(ppm, "sink caps replaced, requesting pdo%u at %u mA", (unsigned)pos, (unsigned)current_ma);
    if(!pe_transmit_request(ppm, rdo, true)) {
        pe_to_error(ppm);
        return UcsiPpmStatusHalError;
    }
    ucsi_ppm_prl_send_now(ppm);
    return UcsiPpmStatusOk;
}

// Every bound in force, capped by our own sink list at every voltage VBUS
// may be at: a list replaced since binds us whether or not the partner
// granted the Request after it (docs/type-c.md §3).
bool ucsi_ppm_pe_sink_limits(const UcsiPpm* ppm, uint16_t* current_ma, uint16_t* voltage_mv) {
    UcsiPpmPeSnkBound all = {.active = false};
    if(ppm->pe_contract.in_place) {
        const UcsiPpmPeSnkBound terms = pe_snk_bound_at(ppm->pe_contract.voltage_mv, ppm->pe_contract.current_ma);
        pe_snk_bound_merge(&all, &terms);
    }
    if(ppm->pe_snk_held.active) {
        pe_snk_bound_merge(&all, &ppm->pe_snk_held);
    }
    if(ppm->pe_snk_moving.active) {
        pe_snk_bound_merge(&all, &ppm->pe_snk_moving);
    }
    if(!all.active) {
        return false;
    }
    uint16_t ma = all.ma;
    for(uint8_t i = 0; i < all.count; ++i) {
        const uint16_t allowed_ma = pe_sink_allowance_ma(ppm, all.mv[i]);
        ma = ma < allowed_ma ? ma : allowed_ma;
    }
    if(all.overflow && ma > PE_SNK_STANDBY_MA) {
        ma = PE_SNK_STANDBY_MA;
    }
    *current_ma = ma;
    // A voltage only when VBUS has one place to be.
    *voltage_mv = all.count == 1u && !all.overflow ? all.mv[0] : 0u;
    return true;
}

void ucsi_ppm_pe_on_vbus_lost(UcsiPpm* ppm) {
    pe_snk_bounds_clear(ppm);
    // Our own Hard Reset is on its way: its restart ends the contract.
    if(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent) {
        return;
    }
    // A Request in flight was made of a VBUS that is gone: whatever answer
    // to it comes later is stale (docs/policy-engine.md §7).
    const bool negotiating = ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept || ppm->pe_state == (int)UcsiPpmPeSnkWaitForPsRdy;
    if(!ppm->pe_contract.in_place && !negotiating) {
        return;
    }
    // No Hard Reset, no swap: the source dropped VBUS on its own, and the
    // contract and the negotiation went with it. Whatever comes back starts
    // from scratch.
    UCSI_LOG_W(ppm, "vbus lost under a contract or a request, no reset: dropped");
    (void)ucsi_ppm_prl_soft_reset(ppm);
    pe_restart_after_reset(ppm, false);
}

bool ucsi_ppm_pe_pr_swap_in_progress(const UcsiPpm* ppm) {
    return ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcSendSwap ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcAssertRd ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn;
}

bool ucsi_ppm_pe_pr_swap_vbus_off_expected(const UcsiPpm* ppm) {
    return ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff || ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff || ppm->pe_state == (int)UcsiPpmPePrSwapSrcAssertRd ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn;
}

void ucsi_ppm_pe_handle_phy_event(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    switch(event->kind) {
    case UcsiPpmPhyEventHardResetSent:
        if(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent) {
            pe_restart_after_reset(ppm, true);
        }
        break;
    case UcsiPpmPhyEventHardResetRx:
        // The partner's Hard Reset does not count against ours.
        if(ppm->pe_state != (int)UcsiPpmPeStateIdle && ppm->pe_state != (int)UcsiPpmPeStateError) {
            pe_restart_after_reset(ppm, true);
        }
        break;
    case UcsiPpmPhyEventTxSuccess:
        pe_src_caps_acknowledged(ppm);
        if(ppm->pe_dr_swap_accept_pending && pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_ACCEPT, false)) {
            pe_dr_swap_commit(ppm);
        }
        // SenderResponseTimer runs from the GoodCRC of our frame (PD R3.2
        // §7.31.2). Armed at the queueing too, so a frame with no verdict
        // still times out. Timers on the partner's own clock stay.
        switch(ppm->pe_state) {
        case(int)UcsiPpmPeSnkWaitForAccept:
        case(int)UcsiPpmPeWaitForSoftResetAccept:
        case(int)UcsiPpmPeWaitForDrSwapResponse:
        case(int)UcsiPpmPePrSwapSnkSendSwap:
        case(int)UcsiPpmPePrSwapSrcSendSwap:
        case(int)UcsiPpmPeSrcReadvertise:
        case(int)UcsiPpmPeWaitForPartnerSinkCaps:
        case(int)UcsiPpmPeWaitForPartnerSourceCaps:
            if(!pe_tx_verdict_is_for_the_awaited(ppm)) {
                break;
            }
            // The partner has our message: the AMS is under way.
            ppm->pe_ams_started = true;
            pe_arm_timer(ppm);
            break;
        case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
            // PSSourceOff runs from the GoodCRC of the Accept we sent (PD R3.2
            // §7.31.5.2); after an Accept we received it was armed on the
            // reception. From when the chip told of it, but not before the
            // Accept was queued.
            if(pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_ACCEPT, false) &&
               (int32_t)(ppm->phy_heard_at_ms - ppm->pe_timer_start_ms) > 0) {
                ppm->pe_timer_start_ms = ppm->phy_heard_at_ms;
            }
            break;
        case(int)UcsiPpmPeSrcTransitionSupply:
            if(ppm->pe_src_ps_rdy_written && pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_PS_RDY, false)) {
                pe_src_contract_in_place(ppm);
                break;
            }
            // fallthrough
        case(int)UcsiPpmPePrSwapSrcTransitionToOff:
            // The Accept's GoodCRC starts tSrcTransition (pe_src_command_supply,
            // pe_pr_swap_src_supply_off).
            if(!ppm->pe_src_accept_acked && pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_ACCEPT, false)) {
                ppm->pe_src_accept_acked = true;
                ppm->pe_src_accept_acked_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
            }
            break;
        case(int)UcsiPpmPeSrcSendCapabilities: {
            // An acknowledged advertisement starts SenderResponse
            // (docs/policy-engine.md §3). The PS_RDY that ended a PR_Swap into
            // this state gets its GoodCRC here too.
            if(!pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_SOURCE_CAPS_DATA, true)) {
                break;
            }
            ppm->pe_src_caps_acked = true;
            pe_arm_timer(ppm);
            break;
        }
        default:
            break;
        }
        break;
    case UcsiPpmPhyEventTxRetryFail:
        if(pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_ACCEPT, false)) {
            ppm->pe_dr_swap_accept_pending = false;
        }
        // Retries exhausted (docs/policy-engine.md §7, PD R3.2 §9.2.5).
        switch(ppm->pe_state) {
        case(int)UcsiPpmPeSnkReady:
        case(int)UcsiPpmPeSrcReady:
        case(int)UcsiPpmPeSnkWaitForAccept:
        case(int)UcsiPpmPeSnkWaitForPsRdy:
        case(int)UcsiPpmPeSrcTransitionSupply:
        case(int)UcsiPpmPeWaitForDrSwapResponse:
        case(int)UcsiPpmPeWaitForPartnerSinkCaps:
        case(int)UcsiPpmPeWaitForPartnerSourceCaps:
            pe_request_soft_reset(ppm);
            break;
        case(int)UcsiPpmPeSrcSendCapabilities: {
            // Our PS_RDY that ended a PR_Swap into this state, unacknowledged:
            // Error Recovery (PD R3.2 §9.2.20.4.6).
            if(pe_tx_verdict_is_for(ppm, PD_MSG_TYPE_PS_RDY, false)) {
                pe_error_recovery(ppm, "ps_rdy not acknowledged");
                break;
            }
            // No GoodCRC to Source_Capabilities sends PE_SRC_Send_Capabilities
            // back to PE_SRC_Discovery (PD R3.2 §9.2.5.1.1): repeated, not
            // reset (docs/policy-engine.md §3). nCapsCount in the tick decides.
            ppm->pe_src_caps_acked = false;
            pe_arm_timer(ppm);
            break;
        }
        case(int)UcsiPpmPeWaitForSoftResetAccept:
            pe_request_hard_reset(ppm);
            break;
        case(int)UcsiPpmPeSrcReadvertise:
            // Unacknowledged inside a contract: the pair is Connected, so a
            // Soft_Reset (PD R3.2 §7.1).
            pe_request_soft_reset(ppm);
            break;
        case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
            // Our PS_RDY that hands the supply over, unacknowledged: Error
            // Recovery (PD R3.2 §9.2.20.3.6).
            pe_error_recovery(ppm, "ps_rdy not acknowledged");
            break;
        case(int)UcsiPpmPePrSwapSnkSendSwap:
        case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
        case(int)UcsiPpmPePrSwapSnkSourceOn:
        case(int)UcsiPpmPePrSwapSrcSendSwap:
        case(int)UcsiPpmPePrSwapSrcTransitionToOff:
        case(int)UcsiPpmPePrSwapSrcAssertRd:
            // The two sides no longer agree on who sources; only a Hard Reset
            // settles that (docs/policy-engine.md §7).
            pe_request_hard_reset(ppm);
            break;
        default:
            // Nothing in flight, or recovery already running.
            break;
        }
        break;
    default:
        break;
    }
}

// Nothing else queues an Accept while ours to a DR_Swap waits: a new message
// drops ours first.
static bool pe_is_dr_swap_accept(const UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    const bool accept = (msg->header & PD_HDR_MSG_TYPE_MASK) == PD_MSG_TYPE_ACCEPT && (msg->header & (PD_HDR_NUM_OBJ_MASK | PD_HDR_EXTENDED_BIT)) == 0u;
    return ppm->pe_dr_swap_accept_pending && accept;
}

void ucsi_ppm_pe_on_tx_unsent(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    // Unwritten again: the partner's message that collided with it drops it,
    // and a retry starts its own verdict window.
    if(pe_is_dr_swap_accept(ppm, msg)) {
        ppm->pe_dr_swap_accept_written = false;
    }
    if(pe_is_src_ps_rdy(ppm, msg)) {
        ppm->pe_src_ps_rdy_written = false;
    }
}

void ucsi_ppm_pe_on_tx_written(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    const bool accept = (msg->header & PD_HDR_MSG_TYPE_MASK) == PD_MSG_TYPE_ACCEPT && (msg->header & (PD_HDR_NUM_OBJ_MASK | PD_HDR_EXTENDED_BIT)) == 0u;
    if(ppm->pe_state == (int)UcsiPpmPeSrcTransitionSupply && accept) {
        // tSrcTransReq counts from here, a retry after a collision anew.
        ppm->pe_src_accept_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    }
    if(pe_is_src_ps_rdy(ppm, msg)) {
        ppm->pe_src_ps_rdy_written = true;
    }
    if(pe_is_dr_swap_accept(ppm, msg)) {
        ppm->pe_dr_swap_accept_written = true;
        ppm->pe_dr_swap_accept_written_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    }
}

void ucsi_ppm_pe_on_tx_retried(UcsiPpm* ppm) {
    switch(ppm->pe_state) {
    // SenderResponseTimer.
    case(int)UcsiPpmPeSnkWaitForAccept:
    case(int)UcsiPpmPeWaitForSoftResetAccept:
    case(int)UcsiPpmPeWaitForDrSwapResponse:
    case(int)UcsiPpmPePrSwapSnkSendSwap:
    case(int)UcsiPpmPePrSwapSrcSendSwap:
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
    // PSSourceOnTimer, from our PS_RDY.
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
    // PSTransitionTimer, from the Accept we sent.
    case(int)UcsiPpmPeSrcTransitionSupply:
    // tTypeCSendSourceCap, from the advertisement that went out.
    case(int)UcsiPpmPeSrcSendCapabilities:
    case(int)UcsiPpmPeSrcReadvertise:
        pe_arm_timer(ppm);
        break;
    default:
        // The other timed states run on the partner's own clock.
        break;
    }
}

void ucsi_ppm_pe_tick(UcsiPpm* ppm) {
    if(pe_dr_swap_accept_remaining_ms(ppm) == 0u) {
        pe_dr_swap_commit(ppm);
    }
    // Rp went to SinkTxNG with our first message still unsent: it waits for
    // SinkTxOk like one not begun.
    if(!ucsi_ppm_tc_sink_tx_allowed(ppm)) {
        (void)pe_take_back_first_message(ppm);
    }
    // First, the answer the start of an AMS of ours waits for.
    if(ppm->pe_chunk_pending) {
        const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
        if((uint32_t)(now - ppm->pe_chunk_at_ms) >= UCSI_PPM_PE_CHUNKING_NOT_SUPPORTED_MS) {
            ppm->pe_chunk_pending = false;
            // Only from Ready, where the chunk was taken: a reset meanwhile
            // ended the exchange it belonged to.
            if(pe_in_ready(ppm)) {
                pe_reply_not_supported(ppm, ppm->pe_chunk_type, true);
            }
        }
    }
    // Before the switch: an AMS begun here moves us out of Ready.
    pe_run_deferred_ams(ppm);
    pe_snk_run_waiting_request(ppm);

    if(ppm->pe_state == (int)UcsiPpmPeStateError && ppm->tc_role_is_src) {
        pe_error_recovery(ppm, "policy engine error as a source");
        return;
    }

    switch(ppm->pe_state) {
    case(int)UcsiPpmPeSnkWaitForCapabilities:
        if(ppm->pe_typec_only) break;
        // No VBUS: PE_SNK_Discovery, until ucsi_ppm_pe_on_vbus_recovered.
        if(ppm->tc_vbus_lost) break;
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SINK_WAIT_CAP_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPeSnkWaitForAccept:
        if(pe_sender_response_expired(ppm)) {
            pe_request_hard_reset(ppm);
        }
        break;
    case(int)UcsiPpmPePendingHardResetSent:
        if(pe_timer_expired(ppm, UCSI_PPM_PE_HARD_RESET_COMPLETE_MS)) {
            // The path the event would have taken, in the PHY fan-out's
            // order. TC's rebuild is a SW_RESET, which also recovers a chip
            // left with half-written registers by failed transactions.
            UCSI_LOG_W(
                ppm,
                "no I_HARDSENT within %u ms, treating the hard reset as sent",
                (unsigned)UCSI_PPM_PE_HARD_RESET_COMPLETE_MS);
            const UcsiPpmPhyEvent sent = {.kind = UcsiPpmPhyEventHardResetSent};
            ucsi_ppm_tc_handle_phy_event(ppm, &sent);
            ucsi_ppm_prl_handle_phy_event(ppm, &sent);
            pe_restart_after_reset(ppm, true);
        }
        break;
    case(int)UcsiPpmPeWaitForSoftResetAccept:
        if(pe_sender_response_expired(ppm)) {
            pe_request_hard_reset(ppm);
        }
        break;
    case(int)UcsiPpmPeWaitForDrSwapResponse:
        if(pe_sender_response_expired(ppm)) {
            pe_request_hard_reset(ppm);
        }
        break;
    case(int)UcsiPpmPePrSwapSnkSendSwap:
        if(pe_sender_response_expired(ppm)) {
            pe_request_hard_reset(ppm);
        }
        break;
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        // No answer: back to Ready, the list stays empty, no reset.
        if(pe_sender_response_expired(ppm)) {
            UCSI_LOG_I(ppm, "partner's caps not answered");
            pe_partner_query_done(ppm);
        }
        break;
    case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
        // Past tPSSourceOff nobody knows who sources: Error Recovery (PD R3.2
        // §9.2.20.4.4), not a Hard Reset.
        if(ppm->pe_pr_swap_snk_source_off) {
            pe_pr_swap_snk_try_source_on(ppm);
            break;
        }
        if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_SOURCE_OFF_MS)) {
            pe_error_recovery(ppm, "partner's vbus not off within tPSSourceOff");
        }
        break;
    case(int)UcsiPpmPePrSwapSnkSourceOn: {
        bool vbus_ok = false;
        const bool read = ucsi_ppm_phy_read_vbusok(ppm, &vbus_ok) == UcsiPpmStatusOk;
        // The read goes to Power Path as an edge does: one place keeps when
        // our VBUS was first seen up, timed once the read is in, and seen up
        // then down is the supply lost.
        if(read && !ucsi_ppm_pwr_on_vbus(ppm, vbus_ok)) {
            pe_error_recovery(ppm, "pr_swap: our vbus lost");
            break;
        }
        const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
        const uint32_t elapsed_ms = (uint32_t)(now - ppm->pe_timer_start_ms);
        // Our VBUS must be first seen up within tNewSRC of the partner's
        // PS_RDY, as the bus has it; our PS_RDY may follow past it, after
        // the settle and on a read that sees it up still.
        uint32_t up_at_ms;
        const bool up = ucsi_ppm_pwr_vbus_up_at(ppm, &up_at_ms);
        const uint32_t since = (uint32_t)((up ? up_at_ms : now) - ppm->pe_pr_swap_ps_rdy_at_ms);
        if(up ? since > UCSI_PPM_PE_NEW_SRC_MS : since >= UCSI_PPM_PE_NEW_SRC_MS) {
            pe_error_recovery(ppm, "pr_swap: our vbus not up within tNewSRC");
            break;
        }
        const bool ready = elapsed_ms >= UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS && read && vbus_ok;
        if(ready) {
            // Only the power role in SWITCHES1; the termination flipped at the
            // partner's PS_RDY. No SW_RESET here: after one the chip NACKs the
            // next FIFOS push, for reasons the datasheet does not give.
            if(!ucsi_ppm_tc_apply_header_roles(ppm)) {
                pe_error_recovery(ppm, "pr_swap: roles not in the chip");
                break;
            }
            if(!pe_send_control(ppm, PD_MSG_TYPE_PS_RDY)) {
                pe_request_hard_reset(ppm);
                break;
            }
            // No Source_Capabilities right behind PS_RDY: while it serialises
            // (~330 µs) the FUSB302 NACKs the next FIFOS push. The
            // SourceCapability tick sends the first one.
            pe_src_startup(ppm, true);
            // Told to the OPM with the first contract as a source, not now:
            // the Linux ucsi driver reads the status back at once and takes
            // "no PD contract" for a failed swap.
            ppm->pe_pr_swap_notify_pending = true;
        } else if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_SOURCE_ON_MS)) {
            // The partner's PSSourceOnTimer has it do Error Recovery; so do we.
            pe_error_recovery(ppm, "our vbus not up within tPSSourceOn");
        }
        break;
    }
    case(int)UcsiPpmPePrSwapSrcSendSwap:
        if(pe_sender_response_expired(ppm)) {
            pe_request_hard_reset(ppm);
        }
        break;
    case(int)UcsiPpmPeSrcReadvertise:
        // PE_SRC_Hard_Reset (PD R3.2 §9.2.3.3).
        if(pe_sender_response_expired(ppm)) {
            pe_request_hard_reset(ppm);
        }
        break;
    case(int)UcsiPpmPePrSwapSrcTransitionToOff: {
        // PE_PRS_SRC_SNK_Transition_to_off. The comparator's step
        // (docs/protocol.md §8) sets the real threshold.
        if(!pe_pr_swap_src_supply_off(ppm)) {
            break;
        }
        bool drained = false;
        const UcsiPpmCmpResult look = ucsi_ppm_pwr_vbus_safe0v(ppm, &drained);
        if(drained) {
            pe_pr_swap_src_discharge_done(ppm);
            pe_pr_swap_src_assert_rd(ppm);
        } else if(pe_vbus_poll_expired(ppm, look == UcsiPpmCmpPending, UcsiPpmCmpOwnerPeSafe0v, UCSI_PPM_PE_SAFE0V_MS)) {
            // Not a Hard Reset: that would put our supply back on a VBUS
            // nobody has seen at vSafe0V.
            pe_error_recovery(ppm, "pr_swap: vbus did not reach vSafe0V in time");
        }
        break;
    }
    case(int)UcsiPpmPePrSwapSrcAssertRd: {
        if(!pe_timer_expired(ppm, UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS)) break;
        // The partner's Rp sets our sink current until a contract exists.
        ucsi_ppm_tc_read_source_rp(ppm);
        // PE_PRS_SRC_SNK_Wait_Source_on sends PS_RDY on entry.
        if(!pe_send_control(ppm, PD_MSG_TYPE_PS_RDY)) {
            pe_request_hard_reset(ppm);
            break;
        }
        pe_set_state(ppm, (int)UcsiPpmPePrSwapSrcWaitSourceOn);
        pe_arm_timer(ppm);
        break;
    }
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
        // Error Recovery (PD R3.2 §9.2.20.3.6): a Hard Reset would restart us
        // as a sink on a partner that may not know it is the source.
        if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_SOURCE_ON_MS)) {
            pe_error_recovery(ppm, "partner's vbus not on within tPSSourceOn");
        }
        break;
    case(int)UcsiPpmPeSrcTransitionSupply:
        pe_src_command_supply(ppm);
        pe_src_try_ps_rdy(ppm);
        if(pe_src_ps_rdy_remaining_ms(ppm) == 0u) {
            pe_src_contract_in_place(ppm);
        }
        if(ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply) break;
        if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_TRANSITION_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPeSnkWaitForPsRdy:
        pe_snk_transition_check(ppm);
        if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_TRANSITION_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPeSrcSendCapabilities:
        if(ppm->pe_typec_only) break;
        // PE_SRC_Wait_New_Capabilities has no timer (PD R3.2 §9.2.3.13).
        if(ppm->pe_src_wait_new_caps) {
            break;
        }
        if(ppm->pe_src_caps_acked) {
            // A wedged PD engine; the Hard Reset's VBUS cycle brings it back
            // (PD R3.2 §9.2.3.3).
            if(pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS)) {
                UCSI_LOG_W(ppm, "no request to acknowledged source caps");
                pe_request_hard_reset(ppm);
            }
            break;
        }
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SOURCE_CAP_MS)) {
            // No advertisement without VBUS behind it, and no retry spent.
            if(!pe_src_vbus_up(ppm)) {
                if(ppm->pe_state != (int)UcsiPpmPeSrcSendCapabilities) {
                    break;
                }
                UCSI_LOG_I(ppm, "vbus not up yet, holding off source caps");
                pe_arm_timer(ppm);
                break;
            }
            if(ppm->pe_caps_counter >= UCSI_PPM_PE_CAPS_COUNT_MAX && pe_src_above_vsafe5v(ppm)) {
                pe_request_hard_reset(ppm);
            } else if(ppm->pe_caps_counter >= UCSI_PPM_PE_CAPS_COUNT_MAX) {
                // PE_SRC_Disabled (PD R3.2 §9.2.3.7, §7.32.6): VBUS stays up
                // and Rp keeps the Type-C current. Error would disown a
                // working connection to a flash drive.
                UCSI_LOG_I(ppm, "partner is not PD capable, staying a type-c only source");
                pe_enter_typec_only(ppm);
            } else {
                if(!pe_src_send_caps(ppm, true)) {
                    pe_to_error(ppm);
                } else {
                    ppm->pe_caps_counter++;
                    pe_arm_timer(ppm);
                }
            }
        }
        break;
    case(int)UcsiPpmPeSrcRecover:
        if(!ppm->pe_src_recover_vbus_off) {
            if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_HARD_RESET_MS)) {
                pe_src_recover_vbus_off(ppm);
            }
        } else if(!ppm->pe_src_recover_drained) {
            bool drained = false;
            const UcsiPpmCmpResult look = ucsi_ppm_pwr_vbus_safe0v(ppm, &drained);
            if(drained) {
                pe_src_recover_drained(ppm);
            } else if(pe_vbus_poll_expired(ppm, look == UcsiPpmCmpPending, UcsiPpmCmpOwnerPeSafe0v, UCSI_PPM_PE_SAFE0V_MS)) {
                pe_error_recovery(ppm, "hard reset: vbus did not reach vSafe0V in time");
            }
        } else if(pe_timer_expired(ppm, UCSI_PPM_PE_SRC_RECOVER_MS)) {
            pe_src_recover_done(ppm);
        }
        break;
    default:
        break;
    }
}

// A poll of VBUS against its give-up at `timeout_ms` (pe_vbus_poll_expired):
// past it a look under way wakes us with its own deadline, the grace's end
// at the latest.
static uint32_t pe_vbus_poll_timeout_ms(const UcsiPpm* ppm, UcsiPpmCmpOwner owner, uint32_t timeout_ms) {
    const uint32_t give_up = pe_timer_remaining_ms(ppm, timeout_ms);
    if(give_up == 0u && ucsi_ppm_cmp_waiting(ppm, owner)) {
        return ucsi_ppm_cmp_grace_left_ms(ppm, owner);
    }
    return UCSI_PPM_PE_SOURCE_OFF_POLL_MS < give_up ? UCSI_PPM_PE_SOURCE_OFF_POLL_MS : give_up;
}

// Mirrors the ucsi_ppm_pe_tick switch: keep the two in sync.
static uint32_t pe_state_timeout_ms(const UcsiPpm* ppm) {
    switch(ppm->pe_state) {
    case(int)UcsiPpmPeStateError:
        return ppm->tc_role_is_src ? 0u : UCSI_PPM_NO_TIMEOUT;
    case(int)UcsiPpmPeSnkWaitForCapabilities:
        if(ppm->pe_typec_only) return UCSI_PPM_NO_TIMEOUT;
        // Suspended while VBUS is down: TC's tSrcRecover is the deadline then.
        if(ppm->tc_vbus_lost) return UCSI_PPM_NO_TIMEOUT;
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SINK_WAIT_CAP_MS);
    case(int)UcsiPpmPeSnkWaitForAccept:
    case(int)UcsiPpmPeWaitForSoftResetAccept:
    case(int)UcsiPpmPeWaitForDrSwapResponse:
    case(int)UcsiPpmPePrSwapSnkSendSwap:
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS);
    case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
        if(ppm->pe_pr_swap_snk_source_off) {
            // The switch-on's own next pass, a start-over at once; past the
            // poll period the limit is all that is left of the wait.
            const uint32_t poll = pe_timer_expired(ppm, UCSI_PPM_PE_PR_SWAP_VBUS_OFF_MS) ?
                                      pe_timer_remaining_ms(ppm, pe_pr_swap_on_limit_ms(ppm)) :
                                      pe_vbus_poll_timeout_ms(ppm, UcsiPpmCmpOwnerSourceOn, UCSI_PPM_PE_PR_SWAP_VBUS_OFF_MS);
            const uint32_t on = ucsi_ppm_pwr_source_on_timeout_ms(ppm);
            return on < poll ? on : poll;
        }
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_SOURCE_OFF_MS);
    case(int)UcsiPpmPePrSwapSnkSourceOn: {
        const uint32_t settle = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS);
        const uint32_t give_up = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_SOURCE_ON_MS);
        uint32_t next = settle ? settle : UCSI_PPM_PE_SOURCE_ON_POLL_MS;
        uint32_t up_at_ms;
        if(!ucsi_ppm_pwr_vbus_up_at(ppm, &up_at_ms)) {
            // VBUS looked at by tNewSRC's end at the latest.
            const uint32_t since = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_pr_swap_ps_rdy_at_ms);
            const uint32_t due = since >= UCSI_PPM_PE_NEW_SRC_MS ? 0u : UCSI_PPM_PE_NEW_SRC_MS - since;
            if(next > due) {
                next = due;
            }
        }
        return next < give_up ? next : give_up;
    }
    case(int)UcsiPpmPePrSwapSrcSendSwap:
    case(int)UcsiPpmPeSrcReadvertise:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS);
    case(int)UcsiPpmPePrSwapSrcTransitionToOff: {
        if(!ppm->pe_src_supply_commanded) {
            return pe_src_transition_remaining_ms(ppm);
        }
        return pe_vbus_poll_timeout_ms(ppm, UcsiPpmCmpOwnerPeSafe0v, UCSI_PPM_PE_SAFE0V_MS);
    }
    case(int)UcsiPpmPePrSwapSrcAssertRd:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS);
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_SOURCE_ON_MS);
    case(int)UcsiPpmPeSrcTransitionSupply: {
        const uint32_t give_up = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_TRANSITION_MS);
        if(!ppm->pe_src_supply_commanded) {
            const uint32_t wait = pe_src_transition_remaining_ms(ppm);
            const uint32_t move = pe_src_move_remaining_ms(ppm);
            const uint32_t next = wait < move ? wait : move;
            return next < give_up ? next : give_up;
        }
        if(ppm->pe_src_ps_rdy_written) {
            const uint32_t wait = pe_src_ps_rdy_remaining_ms(ppm);
            return wait < give_up ? wait : give_up;
        }
        const uint32_t confirm = ucsi_ppm_pwr_supply_confirm_timeout_ms(ppm);
        const uint32_t write_by = pe_src_ps_rdy_write_remaining_ms(ppm);
        const uint32_t next = confirm < write_by ? confirm : write_by;
        return next < give_up ? next : give_up;
    }
    case(int)UcsiPpmPeSnkWaitForPsRdy: {
        const uint32_t ps = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_TRANSITION_MS);
        const uint32_t check = pe_snk_transition_check_remaining_ms(ppm);
        return check < ps ? check : ps;
    }
    case(int)UcsiPpmPePendingHardResetSent:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_HARD_RESET_COMPLETE_MS);
    case(int)UcsiPpmPeSrcSendCapabilities:
        if(ppm->pe_typec_only || ppm->pe_src_wait_new_caps) {
            return UCSI_PPM_NO_TIMEOUT;
        }
        return pe_timer_remaining_ms(ppm, ppm->pe_src_caps_acked ? UCSI_PPM_PE_SENDER_RESPONSE_MS : UCSI_PPM_PE_SOURCE_CAP_MS);
    case(int)UcsiPpmPeSrcRecover: {
        if(!ppm->pe_src_recover_vbus_off) {
            return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_HARD_RESET_MS);
        }
        if(ppm->pe_src_recover_drained) {
            const uint32_t recover = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SRC_RECOVER_MS);
            if(recover != 0u) {
                return recover;
            }
            // Past it the switch-on names its next pass, and the give-up
            // bounds it.
            const uint32_t give_up = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SRC_RECOVER_MAX_MS);
            const uint32_t next = ucsi_ppm_pwr_source_on_timeout_ms(ppm);
            return next < give_up ? next : give_up;
        }
        return pe_vbus_poll_timeout_ms(ppm, UcsiPpmCmpOwnerPeSafe0v, UCSI_PPM_PE_SAFE0V_MS);
    }
    default:
        return UCSI_PPM_NO_TIMEOUT;
    }
}

uint32_t ucsi_ppm_pe_next_timeout_ms(const UcsiPpm* ppm) {
    uint32_t next = pe_state_timeout_ms(ppm);
    const uint32_t request = pe_snk_waiting_request_timeout_ms(ppm);
    if(request < next) {
        next = request;
    }
    const uint32_t dr_swap = pe_dr_swap_accept_remaining_ms(ppm);
    if(dr_swap < next) {
        next = dr_swap;
    }

    if(ppm->pe_chunk_pending) {
        const uint32_t waited = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_chunk_at_ms);
        const uint32_t remaining = waited >= UCSI_PPM_PE_CHUNKING_NOT_SUPPORTED_MS ? 0u : UCSI_PPM_PE_CHUNKING_NOT_SUPPORTED_MS - waited;
        if(remaining < next) {
            next = remaining;
        }
    }

    // Until the AMS may begin, the event that frees it wakes us.
    if(ppm->pe_deferred_ams != (uint8_t)PeDeferredAmsNone && pe_ams_free(ppm)) {
        // As a source nothing else wakes us when tSinkTx runs out. As a sink
        // the BC_LVL interrupt releases it, but the give-up must be scheduled
        // too, or a source silent at SinkTxNG leaves the request forever.
        uint32_t remaining;
        if(ppm->tc_role_is_src && ppm->prl_our_spec_rev >= UCSI_PPM_SPEC_REV_3_0) {
            remaining = pe_src_sink_tx_remaining_ms(ppm);
        } else {
            const uint32_t window = ppm->tc_role_is_src ? UCSI_PPM_PE_SINK_TX_MS : UCSI_PPM_PE_SINK_TX_WAIT_MS;
            const uint32_t waited = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_deferred_ams_at_ms);
            remaining = waited >= window ? 0u : window - waited;
        }
        if(remaining < next) next = remaining;
    }

    return next;
}
