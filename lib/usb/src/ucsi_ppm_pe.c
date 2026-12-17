#include "ucsi_ppm_pe.h"

#include "ucsi_ppm_prl.h"
#include "ucsi_ppm_tc.h"

#include <stdio.h>
#include <string.h>

#include <furi.h>

#define TAG "UcsiPe"

// --- PD message types (PD R3.0 Table 6.4 / 6.5) ----------------------------

#define PD_MSG_TYPE_GOODCRC          0x01u
#define PD_MSG_TYPE_PING             0x05u
#define PD_MSG_TYPE_ACCEPT           0x03u
#define PD_MSG_TYPE_REJECT           0x04u
#define PD_MSG_TYPE_PS_RDY           0x06u
#define PD_MSG_TYPE_WAIT             0x0Cu
#define PD_MSG_TYPE_SOFT_RESET       0x0Du
#define PD_MSG_TYPE_NOT_SUPPORTED    0x10u
#define PD_MSG_TYPE_DR_SWAP          0x09u
#define PD_MSG_TYPE_PR_SWAP          0x0Au
#define PD_MSG_TYPE_VCONN_SWAP       0x0Bu
#define PD_MSG_TYPE_GET_SOURCE_CAP   0x07u
#define PD_MSG_TYPE_GET_SINK_CAP     0x08u
#define PD_MSG_TYPE_GET_SOURCE_CAP_EXT 0x11u
#define PD_MSG_TYPE_GET_STATUS         0x12u
#define PD_MSG_TYPE_SOURCE_CAPS_DATA 0x01u // also 0x01, but distinguished by NDO>0
#define PD_MSG_TYPE_REQUEST_DATA     0x02u
#define PD_MSG_TYPE_SINK_CAPS_DATA   0x04u
#define PD_MSG_TYPE_VENDOR_DEFINED   0x0Fu

// Extended Message types (PD R3.2 Table 6.47). A namespace of its own — these
// numbers collide with Control and Data types and mean something else.
#define PD_EXT_MSG_TYPE_SOURCE_CAPS 0x01u
#define PD_EXT_MSG_TYPE_STATUS      0x02u

// Extended Message Header (PD R3.2 Table 6.48).
#define PD_EXT_HDR_CHUNKED_BIT     (1u << 15)
#define PD_EXT_HDR_DATA_SIZE_MASK  0x01FFu

// PD R3.2 Table 6.72. A chunk carries at most 26 payload bytes, which with the
// 2-byte extended header fills exactly 7 data objects — the most the 3-bit
// Number of Data Objects field can express.
#define PD_EXT_MAX_CHUNK_LEN 26u

// --- Structured VDM header layout (PD R3.0 Table 6-27) ---------------------

#define VDM_HDR_STRUCTURED_BIT   (1u << 15)
#define VDM_HDR_CMD_TYPE_SHIFT   6u
#define VDM_HDR_CMD_TYPE_MASK    (0x3u << VDM_HDR_CMD_TYPE_SHIFT)
#define VDM_CMD_TYPE_REQ         0x0u
#define VDM_CMD_TYPE_NAK         0x2u

// --- PD header layout (PD R3.0 §6.2.1.1) -----------------------------------

#define PD_HDR_MSG_TYPE_MASK  0x001Fu
#define PD_HDR_EXTENDED_BIT   (1u << 15)
#define PD_HDR_DATA_ROLE_BIT  (1u << 5)
#define PD_HDR_SPEC_REV_SHIFT 6u
#define PD_HDR_POWER_ROLE_BIT (1u << 8)
#define PD_HDR_NUM_OBJ_SHIFT  12u
#define PD_HDR_NUM_OBJ_MASK   (0x07u << PD_HDR_NUM_OBJ_SHIFT)

// Revision values live in ucsi_ppm_i.h (UCSI_PPM_SPEC_REV_*) — PRL owns which
// one is current, PE only stamps it.

// --- Source Fixed PDO field layout (PD R3.0 Table 6-9) ---------------------

#define PDO_TYPE_SHIFT            30u
#define PDO_TYPE_MASK             (0x3u << PDO_TYPE_SHIFT)
#define PDO_TYPE_FIXED            0x0u
#define PDO_FIXED_VOLTAGE_SHIFT   10u
#define PDO_FIXED_VOLTAGE_MASK    (0x3FFu << PDO_FIXED_VOLTAGE_SHIFT)
#define PDO_FIXED_VOLTAGE_UNIT_MV 50u
#define PDO_FIXED_CURRENT_MASK    0x3FFu
#define PDO_FIXED_CURRENT_UNIT_MA 10u
// Fixed 5V Sink PDO (PD R3.2 Table 6.9): the partner can source too.
#define PDO_SINK_FIXED_DUAL_ROLE_POWER_BIT (1u << 29)

// --- Request RDO layout (PD R3.0 §6.4.2 Fixed/Variable RDO) ----------------

#define RDO_OBJ_POSITION_SHIFT 28u
#define RDO_CAP_MISMATCH_BIT   (1u << 26)
#define RDO_USB_COMMS_BIT      (1u << 25)
#define RDO_NO_USB_SUSPEND_BIT (1u << 24)
#define RDO_OP_CURRENT_SHIFT   10u

// --- Timers (PD R3.0 §7.9) -------------------------------------------------

#define UCSI_PPM_PE_SINK_WAIT_CAP_MS   465u // tTypeCSinkWaitCap nominal
// tSenderResponse, 27..33 ms (PD R3.2 §6.6.2), measured from the GoodCRC the
// partner answers our frame with — see UcsiPpmPhyEventTxSuccess below. The
// partner has tReceiverResponse (15 ms) to reply, so the window already holds
// the slack; a reply later than this is a Protocol Error and a Hard Reset.
#define UCSI_PPM_PE_SENDER_RESPONSE_MS 30u
#define UCSI_PPM_PE_PS_TRANSITION_MS   500u // tPSTransition SPR nominal
#define UCSI_PPM_PE_SOURCE_CAP_MS      150u // tTypeCSendSourceCap nominal
// PD R3.2 §6.6.4: a Sink told to Wait sends its Request again no sooner than
// tSinkRequest (100 ms min) after the Wait.
#define UCSI_PPM_PE_SINK_REQUEST_MS    100u
#define UCSI_PPM_PE_CAPS_COUNT_MAX     50u // nCapsCount
#define UCSI_PPM_PE_HARD_RESET_MAX     2u // nHardResetCount (PD R3.0 Table 7.12)
// How long a Hard Reset we asked the chip to send may go without I_HARDSENT.
// tHardResetComplete is 5 ms (PD R3.0 Table 6-68); the rest is tick latency.
// Seen on the bench (2026-12-10): the request landed between failed I2C
// transactions, the chip never reported the reset, and PE waited for it for
// good — a dead port that a replug does not revive.
#define UCSI_PPM_PE_HARD_RESET_COMPLETE_MS 20u
#define UCSI_PPM_PE_PS_SOURCE_OFF_MS   800u // tPSSourceOff, 750..920 ms from the Accept's GoodCRC
#define UCSI_PPM_PE_PS_SOURCE_ON_MS    480u // tPSSourceOn
// Empirical settle delay after the sink→source SWITCHES0 flip + OTG enable
// before the chip's FUSB302 BMC modulator reliably accepts the first source-
// role TX. Spec doesn't quote a value — picked low enough that VBUSOK
// debounce dominates, high enough that the post-flip NACK we observed in
// bring-up doesn't recur.
#define UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS 50u

// PrSwapSnkSourceOn is the one PE state that has to poll the chip (VBUSOK
// over I2C — see ucsi_ppm_pe_tick for why the IRQ can't be trusted there),
// so next_timeout_ms asks the host to wake us this often while in it.
#define UCSI_PPM_PE_SOURCE_ON_POLL_MS 10u

// PR_Swap source→sink: how long a Source may take to bring VBUS down to
// vSafe0V after the swap is agreed (tSafe0V, PD R3.0 Table 7-24, 650 ms max).
// The partner's PSSourceOffTimer runs 750-920 ms from its Accept, so this
// plus the settle window below still leaves it waiting on our PS_RDY rather
// than giving up on us. vSafe0V itself is 0..0.8 V (Table 7-23).
#define UCSI_PPM_PE_SAFE0V_MS          650u
#define UCSI_PPM_PE_VSAFE0V_MV         800u
// The drain is polled over I2C the same way SourceOn polls VBUSOK.
#define UCSI_PPM_PE_SOURCE_OFF_POLL_MS 10u
// tSrcRecover (PD R3.2 Table 6-68: 0.66..1 s), from vSafe0V to VBUS back on
// after our Hard Reset as source; the value Linux tcpm uses.
#define UCSI_PPM_PE_SRC_RECOVER_MS 760u
// tPSHardReset (PD R3.2 Table 6-68: 25..35 ms) from the Hard Reset signalling
// to VBUS starting down: the sink's time to get ready for the loss (§7.1.5).
#define UCSI_PPM_PE_PS_HARD_RESET_MS          30u
// How often SrcTransitionSupply polls VBUS for the requested voltage once the
// product has reported its supply ready; the regulator takes tens of ms.
#define UCSI_PPM_PE_VBUS_AT_POLL_MS 10u
// tSrcTransition (PD R3.2 Table 6.68: 25..35 ms) from the Accept's GoodCRC to
// the supply starting to move. A few ms of tick latency fit in the window.
#define UCSI_PPM_PE_SRC_TRANSITION_MS         27u
// How long the chip's verdict on a frame may take (the protocol layer's
// window, docs/protocol.md §3); past it the Accept is taken as delivered.
#define UCSI_PPM_PE_TX_VERDICT_MS             15u
// tChunkingNotSupported (PD R3.2 Table 6.68: 40..50 ms) from a chunk of a
// multi-chunk message to the Not_Supported for it.
#define UCSI_PPM_PE_CHUNKING_NOT_SUPPORTED_MS 45u

// How long we hold a Sink-initiated AMS waiting for the Source to move its Rp
// back to SinkTxOk. The spec gives no timer here — the Source is simply
// expected to release its licence at the end of its own AMS — but a Source that
// parks Rp at 1.5 A would otherwise keep the request queued for the life of the
// connection. A Source AMS, even one carrying chunked extended messages, is
// finished well inside this; past it, the licence is not coming.
#define UCSI_PPM_PE_SINK_TX_WAIT_MS 500u

// tSinkTx, Table 6.70: 16..20 ms. The Source side of the same mechanism —
// §7.31.13.1 says a Source "Shall wait a minimum of tSinkTx after changing Rp
// from SinkTxOK to SinkTxNG before initiating an AMS". Take the max: this is a
// floor we must clear, and our wakeups are not that fine-grained.
#define UCSI_PPM_PE_SINK_TX_MS 20u

// Which ucsi_ppm_pe_request_* call is parked in ppm->pe_deferred_ams.
typedef enum {
    PeDeferredAmsNone = 0,
    PeDeferredAmsRenegotiate,
    PeDeferredAmsDrSwap,
    PeDeferredAmsPrSwapToSource,
    PeDeferredAmsPrSwapToSink,
    PeDeferredAmsRequestRetry, // the Request a Wait put off, see pe_snk_retry_request
    PeDeferredAmsSrcCaps, // a re-advertisement after SET_POWER_LEVEL or SET_PDOS, see pe_src_readvertise
    PeDeferredAmsSnkReselect, // a new Request after SET_PDOS replaced our sink caps
    PeDeferredAmsPartnerCaps, // the partner's capabilities asked for after a contract, see pe_query_partner_caps
} PeDeferredAms;

// For the log: which request is parked.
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
    case PeDeferredAmsRequestRetry:
        return "Request retry";
    case PeDeferredAmsSrcCaps:
        return "re-advertisement";
    case PeDeferredAmsSnkReselect:
        return "re-selection";
    case PeDeferredAmsPartnerCaps:
        return "partner caps query";
    }
    return "?";
}

static bool pe_ams_start_allowed(const UcsiPpm* ppm);
static UcsiPpmStatus pe_defer_ams(UcsiPpm* ppm, PeDeferredAms kind, uint16_t current_ma, bool to_dfp);
static UcsiPpmStatus pe_src_readvertise(UcsiPpm* ppm);
static UcsiPpmStatus pe_query_partner_caps(UcsiPpm* ppm);
static uint8_t pe_partner_query_next(const UcsiPpm* ppm);

// --- helpers ---------------------------------------------------------------

static uint16_t pe_build_header(uint8_t msg_type, uint8_t num_objects, bool power_role_src, bool data_role_dfp, uint8_t spec_rev) {
    uint16_t hdr = (uint16_t)(msg_type & PD_HDR_MSG_TYPE_MASK);
    if(data_role_dfp) hdr |= PD_HDR_DATA_ROLE_BIT;
    hdr |= (uint16_t)((uint32_t)(spec_rev & 0x3u) << PD_HDR_SPEC_REV_SHIFT);
    if(power_role_src) hdr |= PD_HDR_POWER_ROLE_BIT;
    hdr |= (uint16_t)(((uint32_t)num_objects & 0x07u) << PD_HDR_NUM_OBJ_SHIFT);
    return hdr;
}

static bool pdo_is_fixed(uint32_t pdo) {
    return ((pdo & PDO_TYPE_MASK) >> PDO_TYPE_SHIFT) == PDO_TYPE_FIXED;
}

static uint16_t pdo_fixed_voltage_mv(uint32_t pdo) {
    const uint32_t units = (pdo & PDO_FIXED_VOLTAGE_MASK) >> PDO_FIXED_VOLTAGE_SHIFT;
    return (uint16_t)(units * PDO_FIXED_VOLTAGE_UNIT_MV);
}

static uint16_t pdo_fixed_current_ma(uint32_t pdo) {
    const uint32_t units = pdo & PDO_FIXED_CURRENT_MASK;
    return (uint16_t)(units * PDO_FIXED_CURRENT_UNIT_MA);
}

static uint32_t pe_build_rdo(uint8_t obj_position, uint16_t operating_current_ma, bool usb_comms) {
    uint32_t rdo = 0u;
    rdo |= ((uint32_t)(obj_position & 0x07u) << RDO_OBJ_POSITION_SHIFT);
    if(usb_comms) rdo |= RDO_USB_COMMS_BIT;
    rdo |= RDO_NO_USB_SUSPEND_BIT; // PD-managed devices typically refuse USB suspend
    rdo |= ((uint32_t)((operating_current_ma / 10u) & 0x3FFu) << RDO_OP_CURRENT_SHIFT);
    rdo |= ((uint32_t)(operating_current_ma / 10u) & 0x3FFu); // max = op for simplicity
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

// Single funnel for PE state changes — every transition shows up in the log
// with both ends named. Silent when the state does not actually change.
static void pe_set_state(UcsiPpm* ppm, int new_state) {
    if(ppm->pe_state == new_state) return;
    UCSI_LOG_I(ppm, "%s -> %s", pe_state_str(ppm->pe_state), pe_state_str(new_state));
    ppm->pe_state = new_state;
    ppm->pe_ams_started = false;
    // PE_SRC_Wait_New_Capabilities is a posture of SrcSendCapabilities and
    // ends with it.
    ppm->pe_src_wait_new_caps = false;
}

static void pe_arm_timer(UcsiPpm* ppm) {
    ppm->pe_timer_start_ms = ppm->config.time_ms(ppm->config.hal_ctx);
}

static bool pe_timer_expired(const UcsiPpm* ppm, uint32_t timeout_ms) {
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    return (uint32_t)(now - ppm->pe_timer_start_ms) >= timeout_ms;
}

static uint32_t pe_timer_remaining_ms(const UcsiPpm* ppm, uint32_t timeout_ms) {
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    const uint32_t elapsed = (uint32_t)(now - ppm->pe_timer_start_ms);
    return elapsed >= timeout_ms ? 0u : timeout_ms - elapsed;
}

// --- state-machine actions -------------------------------------------------

// Connector Status Change bits a finished PR_Swap still owes the OPM, cleared
// on the way out. Added to the notification that announces the first contract
// in the new role — that is the moment the Linux ucsi driver expects: it
// treats Power Direction Changed as "swap done" and wants PD mode behind it.
static uint16_t pe_take_pr_swap_notify_bits(UcsiPpm* ppm) {
    if(!ppm->pe_pr_swap_notify_pending) return 0u;
    ppm->pe_pr_swap_notify_pending = false;
    return UCSI_PPM_CSC_POWER_DIRECTION_CHANGED | UCSI_PPM_CSC_PARTNER_CHANGED;
}

// Same debt paid without a contract to attach it to: the partner turned out
// not to speak PD in the new role. Later than ideal, but the OPM's swap wait
// is 5 s and silence would leave it believing the old direction.
static void pe_flush_pr_swap_notify(UcsiPpm* ppm) {
    const uint16_t bits = pe_take_pr_swap_notify_bits(ppm);
    if(bits) ucsi_ppm_notify_connector_change(ppm, bits);
}

static void pe_to_error(UcsiPpm* ppm) {
    // Terminal state — only used for internal errors (config/I-O) or when
    // HardResetCounter exhausts. Recoverable protocol errors go through
    // pe_request_hard_reset instead.
    pe_set_state(ppm, (int)UcsiPpmPeStateError);
}

// Forward declarations (Soft Reset can escalate to Hard Reset on failure).
static void pe_request_hard_reset(UcsiPpm* ppm);
static void pe_restart_after_reset(UcsiPpm* ppm, bool hard_reset);
static void pe_error_recovery(UcsiPpm* ppm, const char* why);
static void pe_drop_deferred_ams(UcsiPpm* ppm, const char* why);
static void pe_report_error(UcsiPpm* ppm, uint16_t error_bits);
static void pe_opm_ams_refused(UcsiPpm* ppm, uint16_t error_bits);
static bool pe_send_control(UcsiPpm* ppm, uint8_t msg_type);

// Triggers a self-initiated Soft_Reset per PD R3.0 §6.3.13 / §8.3.3.4. Resets
// PRL state (so msg_id=0 goes out, partner's stale dedup state is cleared on
// arrival), transmits Soft_Reset, arms SenderResponseTimer waiting for Accept.
// Used when TX retries are exhausted — soft is the first escalation step
// before falling back to Hard Reset.
static void pe_request_soft_reset(UcsiPpm* ppm) {
    UCSI_LOG_W(ppm, "soft reset (state=%d)", ppm->pe_state);
    // PRL state must be reset *before* sending so the Soft_Reset frame goes
    // out with MessageID = 0 (§6.8.1.2). The chip is not touched: a software
    // GoodCRC it is still clocking out is waited for as for any frame.
    (void)ucsi_ppm_prl_soft_reset(ppm);
    if(!pe_send_control(ppm, PD_MSG_TYPE_SOFT_RESET)) {
        // Couldn't even enqueue — escalate immediately.
        pe_request_hard_reset(ppm);
        return;
    }
    pe_set_state(ppm, (int)UcsiPpmPeWaitForSoftResetAccept);
    pe_arm_timer(ppm);
}

// Triggers a self-initiated Hard Reset: tells PHY to drive the BMC pattern
// and waits for the HARDSENT event. Bounded by nHardResetCount — past that
// we give up to Error per PD R3.0 §8.3.3.6.
static void pe_request_hard_reset(UcsiPpm* ppm) {
    UCSI_LOG_W(ppm, "hard reset (state=%d, counter=%u)", ppm->pe_state, (unsigned)ppm->pe_hard_reset_counter);
    if(ppm->pe_hard_reset_counter >= UCSI_PPM_PE_HARD_RESET_MAX) {
        if(ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities) {
            // PD R3.0 §8.3.3.4.1: a sink that spends its whole Hard Reset
            // budget waiting for Source_Capabilities concludes the partner is
            // not PD capable and settles for Type-C power. Stay where we are
            // with the timer disarmed — Error would be wrong (a plain USB
            // host is a perfectly good power source), and hard-resetting a
            // Type-C-only source achieves nothing while costing it a VBUS
            // cycle. Rp still governs how much we may draw.
            UCSI_LOG_I(ppm, "partner is not PD capable, staying a type-c only sink");
            ppm->pe_typec_only = true;
            // No contract is coming; if a swap brought us here the OPM still
            // has to learn the direction changed, PD mode or not.
            pe_flush_pr_swap_notify(ppm);
            return;
        }
        if(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities) {
            // The source's mirror image: a partner that acknowledges our
            // advertisements and never Requests, twice reset for it, is
            // Type-C only, the same conclusion nCapsCount reaches
            // (docs/policy-engine.md §3).
            UCSI_LOG_I(ppm, "partner is not PD capable, staying a type-c only source");
            ppm->pe_typec_only = true;
            pe_flush_pr_swap_notify(ppm);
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
    // Completion arrives as HardResetSent from the chip; the timer is the
    // bound on that, see UCSI_PPM_PE_HARD_RESET_COMPLETE_MS.
    pe_arm_timer(ppm);
}

// Header for a PD message we originate. Power role tracks tc_role_is_src;
// data role tracks pe_data_role_is_dfp (so DR_Swap can flip data role
// without touching power role).
static uint16_t pe_make_header(const UcsiPpm* ppm, uint8_t msg_type, uint8_t num_objects) {
    return pe_build_header(
        msg_type, num_objects, ppm->tc_role_is_src, ppm->pe_data_role_is_dfp, ppm->prl_our_spec_rev);
}

// Sends a Control (NDO=0) message via PRL. Returns true on enqueue success.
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

// A control message that opens an AMS of ours (a swap): see UcsiPpmPhyPdMsg.
static bool pe_send_control_first(UcsiPpm* ppm, uint8_t msg_type) {
    return pe_send_control_ex(ppm, msg_type, true);
}

// The Source_Capabilities we advertise: config.source_caps under the
// SET_POWER_LEVEL caps. The current cap trims a Fixed PDO, the power cap
// drops one that is still over it after the trim. Returns false when the
// first PDO — the 5 V supply PD R3.2 §6.4.1.2 requires — would be dropped;
// the caller decides what to do with a cap that leaves nothing to offer.
static bool pe_src_advertised_caps(const UcsiPpm* ppm, UcsiPpmPdoList* out) {
    const UcsiPpmPdoList* list = &ppm->config.source_caps;
    out->count = 0u;
    for(uint8_t i = 0; i < list->count; ++i) {
        uint32_t pdo = list->pdos[i];
        if(pdo_is_fixed(pdo)) {
            if(ppm->pe_src_max_current_ma && pdo_fixed_current_ma(pdo) > ppm->pe_src_max_current_ma) {
                pdo &= ~(uint32_t)PDO_FIXED_CURRENT_MASK;
                pdo |= (uint32_t)(ppm->pe_src_max_current_ma / PDO_FIXED_CURRENT_UNIT_MA) & PDO_FIXED_CURRENT_MASK;
            }
            const uint32_t mw = ((uint32_t)pdo_fixed_voltage_mv(pdo) * pdo_fixed_current_ma(pdo)) / 1000u;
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

// The Device Flags (bits 29..22) belong to the 5 V Fixed PDO in position 1
// alone; in every later Fixed PDO they are reserved (PD R3.2 Table 6.10),
// whatever the list configured or installed with SET_PDOS carries there.
static uint32_t pe_pdo_on_wire(uint32_t pdo, uint8_t position) {
    if(position == 0u || !pdo_is_fixed(pdo)) {
        return pdo;
    }
    return pdo & ~(0xFFu << 22);
}

// Sends Source_Capabilities advertising config.source_caps PDOs. An
// advertisement opens an AMS of ours; the answer to a Get_Source_Cap is a
// message inside the partner's.
static bool pe_src_send_caps(UcsiPpm* ppm, bool ams_first) {
    UcsiPpmPdoList caps;
    if(!pe_src_advertised_caps(ppm, &caps)) {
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
    // An advertisement, whoever asked for it, is what PE_SRC_Wait_New_Capabilities waits for.
    ppm->pe_src_wait_new_caps = false;
    return ucsi_ppm_prl_send_message(ppm, &msg) == UcsiPpmStatusOk;
}

// Sends Sink_Capabilities advertising config.sink_caps PDOs. Answering
// Get_Sink_Cap is mandatory for a Sink (PD R3.0 §6.4.1.3) — a partner that
// asks and is refused has no way to learn what we can take.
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

// Sends an Extended Message whose Data Block fits in a single chunk.
//
// Multi-chunk is deliberately absent: sending a Data Block longer than
// MaxExtendedMsgChunkLen means holding it while the receiver asks for each
// following chunk with Request Chunk, which needs ChunkSenderResponseTimer and
// a retransmit buffer. Nothing we answer comes close — the largest is SCEDB at
// 25 bytes — so refuse loudly rather than grow that machinery on speculation
// or, worse, truncate.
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
    // PD R3.2 §6.5.1.1: with Unchunked Extended Messages Supported clear in our
    // PDOs — which it is — the pair is chunked-only and the Chunked bit Shall be
    // set in every Extended Message, single chunk or not.
    const uint16_t ext_hdr =
        (uint16_t)(PD_EXT_HDR_CHUNKED_BIT | ((uint32_t)len & PD_EXT_HDR_DATA_SIZE_MASK));
    bytes[0] = (uint8_t)(ext_hdr & 0xFFu);
    bytes[1] = (uint8_t)(ext_hdr >> 8);
    memcpy(&bytes[2], data, len);

    // Number of Data Objects counts the extended header and is padded to the
    // 4-byte boundary with zeros (Table 6.48, Data Size).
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

// --- Source_Capabilities_Extended (PD R3.2 §6.5.2, Table 6.50) -------------
//
// Bytes 0..9 — VID, PID, XID, FW and HW version — come from config.identity:
// product identity is the platform's, not the protocol layer's. The rest
// describes what any product built on this stack is: a bus-powered handheld
// sourcing from its own cell.

// Byte 10, Voltage Regulation. Bits 1:0 load step (00b = 150 mA/us default,
// 01b = 500 mA/us), bit 2 IoC (0b = 25% default, 1b = 90%), bits 7:3 reserved.
#define SCEDB_VOLTAGE_REGULATION 0x00u
// Byte 11, Holdup Time. 0 = unsupported, else milliseconds the output stays in
// regulation after AC is removed. We have no AC input, so the field is moot.
#define SCEDB_HOLDUP_TIME 0x00u
// Byte 12, Compliance. Bit 0 LPS, bit 1 PS1, bit 2 PS2 — claims about an
// external power supply, which we are not.
#define SCEDB_COMPLIANCE 0x00u
// Byte 13, Touch Current. Bit 0 low touch current EPS, bit 1 ground pin
// present, bit 2 ground pin is protective earth. Bus-powered handheld: none.
#define SCEDB_TOUCH_CURRENT 0x00u
// Bytes 14..19, Peak Current 1..3, 16 bit each. Bits 4:0 percent overload in
// 10% steps (max 25), bits 10:5 overload period in 20 ms steps, bits 14:11
// duty cycle in 5% steps, bit 15 VBUS droop allowed. Zero means we permit no
// overload at all, which is the honest answer for a battery-fed OTG path.
#define SCEDB_PEAK_CURRENT 0x0000u
// Byte 20, Touch Temp. 0 = IEC 60950-1 (default), 1 = IEC 62368-1 TS1,
// 2 = TS2. Anything else is invalid and read as 0.
#define SCEDB_TOUCH_TEMP 0x00u
// Byte 21, Source Inputs. Bit 0 external supply present, bit 1 that supply is
// unconstrained (ignored when bit 0 is clear), bit 2 internal battery present.
// We source from the internal cell with nothing external behind it.
#define SCEDB_SOURCE_INPUTS 0x04u
// Byte 22, Batteries. Bits 3:0 count of fixed batteries (0..4 valid), bits 7:4
// hot swappable slots (0..4 valid). Must match Battery Info in SKEDB.
#define SCEDB_BATTERIES 0x01u
// Byte 24, EPR Source PDP Rating, added in r3.1. Only ever sent once we
// negotiate a revision that defines it — see SCEDB_LEN. An SPR-only Source
// Shall report 0 in it.
#define SCEDB_EPR_PDP 0x00u

// Byte 23 is the SPR Source PDP Rating in whole watts, valid 0..100. Derived
// rather than written down so it cannot drift away from what we actually
// advertise in source_caps, and rounded: a 9 V 2.22 A PDO is the 20 W rating
// it was cut from, not 19.
static uint8_t scedb_spr_pdp_watts(const UcsiPpm* ppm) {
    uint32_t best_mw = 0u;
    for(uint8_t i = 0; i < ppm->config.source_caps.count; ++i) {
        const uint32_t pdo = ppm->config.source_caps.pdos[i];
        if(!pdo_is_fixed(pdo)) continue;
        const uint32_t mw =
            ((uint32_t)pdo_fixed_voltage_mv(pdo) * pdo_fixed_current_ma(pdo)) / 1000u;
        if(mw > best_mw) best_mw = mw;
    }
    const uint32_t watts = (best_mw + 500u) / 1000u;
    return (uint8_t)(watts > 100u ? 100u : watts);
}

// The r3.0 block is bytes 0..23; r3.1 appended EPR Source PDP Rating at 24.
// Length follows the negotiated revision. Sending the longer form to a partner
// we told we speak r3.0 would be advertising a field out of a revision we just
// disclaimed — §6.5's "Ignore bytes added by a later revision" is a receiver's
// obligation, not a licence for the sender to send them early.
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

// --- Status (PD R3.2 §6.5.3, Table 6.51) -----------------------------------
//
// Byte 0, Internal Temp: 0 = feature unsupported, 1 = below 2 C, 2..255 = the
// temperature in whole C. The charger and the fuel gauge both measure one, but
// getting either here needs a HAL hook the core does not have, so we declare
// it unsupported rather than invent a number.
#define SDB_INTERNAL_TEMP 0x00u
// Byte 1, Present Input. Bit 0 reserved; bits 2:1 are 00b internally powered,
// 01b DC external present, 11b AC external present; bit 3 internal power from a
// battery; bit 4 internal power from something other than a battery.
#define SDB_PRESENT_INPUT_DC_EXTERNAL (1u << 1)
#define SDB_PRESENT_INPUT_BATTERY     (1u << 3)
// Byte 2, Present Battery Input, a bitmap of which batteries are supplying:
// bits 3:0 fixed batteries 0..3, bits 7:4 hot swappable 0..3. Reserved unless
// Present Input bit 3 is set, so it is only meaningful when we run off the cell.
#define SDB_PRESENT_BATTERY_FIXED0 (1u << 0)
// Byte 3, Event Flags: bit 1 OCP, bit 2 OTP, bit 3 OVP — each Shall be cleared
// once reported — and bit 4 current-limit mode, PPS only. We latch none of
// these yet, so nothing to report.
#define SDB_EVENT_FLAGS 0x00u
// Byte 4, Temperature Status. Bits 2:1: 00b not supported, 01b normal,
// 10b warning, 11b over-temperature. Kept at not-supported to agree with
// Internal Temp above; claiming "normal" without measuring would be a guess.
#define SDB_TEMPERATURE_STATUS 0x00u
// Byte 5, Power Status: reasons a Source is limiting power. "Sinks Shall set
// this field to 0", and as a Source our limit is the configured PDO set rather
// than any of the listed conditions.
#define SDB_POWER_STATUS 0x00u

// The r3.0 block is bytes 0..5; r3.1 appended Power State Change at 6. Same
// reasoning as SCEDB_LEN_R30 — length follows the negotiated revision.
#define SDB_LEN_R30 6u

static bool pe_send_status(UcsiPpm* ppm) {
    uint8_t b[SDB_LEN_R30] = {0};
    b[0] = SDB_INTERNAL_TEMP;
    // Which supply is actually carrying us right now. As a Sink with VBUS from
    // the partner that is external DC; otherwise we are running off the cell.
    if(!ppm->tc_role_is_src && ppm->pe_explicit_contract) {
        b[1] = SDB_PRESENT_INPUT_DC_EXTERNAL;
        b[2] = 0u; // Reserved while Present Input bit 3 is clear.
    } else {
        b[1] = SDB_PRESENT_INPUT_BATTERY;
        b[2] = SDB_PRESENT_BATTERY_FIXED0;
    }
    b[3] = SDB_EVENT_FLAGS;
    b[4] = SDB_TEMPERATURE_STATUS;
    b[5] = SDB_POWER_STATUS;
    return pe_send_extended(ppm, PD_EXT_MSG_TYPE_STATUS, b, SDB_LEN_R30);
}

// Our own Sink capability at exactly this voltage, or 0 if we never published
// one. Requesting a voltage we did not advertise, or more current than we said
// we would draw at it, contradicts the Sink_Capabilities the partner may have
// asked us for.
static uint16_t pe_sink_allowance_ma(const UcsiPpm* ppm, uint16_t voltage_mv) {
    for(uint8_t i = 0; i < ppm->config.sink_caps.count; ++i) {
        const uint32_t snk = ppm->config.sink_caps.pdos[i];
        if(!pdo_is_fixed(snk)) continue;
        if(pdo_fixed_voltage_mv(snk) != voltage_mv) continue;
        return pdo_fixed_current_ma(snk);
    }
    return 0u;
}

// Chooses which Source_Capabilities entry to Request: the product's preferred
// voltage when it is offered with the full current our sink_caps ask for at
// it, otherwise the most power we are allowed to take. Object positions are
// 1-based; returns 0 only if the source published nothing we can use at all.
//
// Only Fixed PDOs are considered. Variable and Battery supplies do not
// guarantee a voltage, and Augmented (PPS) needs a different RDO and a periodic
// re-Request we do not implement — selecting one would promise behaviour we do
// not have. If none of the offered voltages appear in our own sink caps we fall
// back to position 1, which PD R3.0 §6.4.1 requires every Source to publish as
// vSafe5V Fixed.
static uint8_t pe_select_pdo(const UcsiPpm* ppm, uint16_t* out_current_ma) {
    uint8_t best_pos = 0u;
    uint32_t best_power_mw = 0u;

    for(uint8_t i = 0; i < ppm->pe_received_pdo_count; ++i) {
        const uint32_t pdo = ppm->pe_received_pdos[i];
        if(!pdo_is_fixed(pdo)) continue;

        const uint16_t voltage_mv = pdo_fixed_voltage_mv(pdo);
        const uint16_t allowed_ma = pe_sink_allowance_ma(ppm, voltage_mv);
        if(allowed_ma == 0u) continue;

        const uint16_t offered_ma = pdo_fixed_current_ma(pdo);
        const uint16_t current_ma = offered_ma < allowed_ma ? offered_ma : allowed_ma;
        const uint32_t power_mw = ((uint32_t)voltage_mv * current_ma) / 1000u;

        // The preferred voltage at the full current we ask for at it: the
        // charger's best operating point beats a few watts more elsewhere.
        if(voltage_mv == ppm->config.sink_preferred_mv && offered_ma >= allowed_ma) {
            *out_current_ma = current_ma;
            return (uint8_t)(i + 1u);
        }

        // Strictly greater, so an equal-power tie keeps the entry found first.
        // PD R3.0 §6.4.1.2 orders Fixed PDOs by ascending voltage, so that is
        // the lower one — less step-down for the charger, less heat.
        if(power_mw > best_power_mw) {
            best_power_mw = power_mw;
            best_pos = (uint8_t)(i + 1u);
            *out_current_ma = current_ma;
        }
    }

    if(best_pos == 0u && pdo_is_fixed(ppm->pe_received_pdos[0])) {
        best_pos = 1u;
        *out_current_ma = pdo_fixed_current_ma(ppm->pe_received_pdos[0]);
    }
    return best_pos;
}

// PE_SNK_Select_Capability: puts a Request for `rdo` on the wire, arms the
// SenderResponseTimer. The object position the RDO names becomes the one on
// record; the contract itself changes only with the partner's PS_RDY. Returns
// false when the PRL refused the message.
static bool pe_transmit_request(UcsiPpm* ppm, uint32_t rdo) {
    UcsiPpmPhyPdMsg msg = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = pe_make_header(ppm, PD_MSG_TYPE_REQUEST_DATA, 1u),
        .object_count = 1u,
        // A renegotiation opens an AMS of ours; the Request that answers an
        // advertisement is inside the source's.
        .ams_first = ppm->pe_state == (int)UcsiPpmPeSnkReady,
    };
    msg.objects[0] = rdo;
    if(ucsi_ppm_prl_send_message(ppm, &msg) != UcsiPpmStatusOk) {
        return false;
    }

    ppm->pe_requested_pdo_index = (uint8_t)((rdo >> RDO_OBJ_POSITION_SHIFT) & 0x07u);
    ppm->pe_current_rdo = rdo;
    // Whatever Wait we were serving out is overtaken by this Request.
    ppm->pe_snk_request_retry_pending = false;
    pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForAccept);
    pe_arm_timer(ppm);
    return true;
}

// Picks the best offered PDO, builds a matching RDO, transmits Request, arms
// SenderResponseTimer.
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
    const uint32_t rdo = pe_build_rdo(pos, max_current_ma, true);
    // The number we commit to draw, next to the raw object it came from —
    // taking more than the source offered is indistinguishable from the
    // source being weak unless both are on the record.
    UCSI_LOG_I(
        ppm,
        "request pdo%u %u mV %u mA (pdo=%08lX rdo=%08lX)",
        (unsigned)pos,
        (unsigned)pdo_fixed_voltage_mv(pdo),
        (unsigned)max_current_ma,
        (unsigned long)pdo,
        (unsigned long)rdo);

    // A Request that collided with the advertisement we are now answering is
    // obsolete: it was built from the previous one, and the Source is waiting
    // for exactly one Request.
    ucsi_ppm_prl_discard_retry(ppm);
    if(!pe_transmit_request(ppm, rdo)) {
        pe_to_error(ppm);
    }
}

// The Request the Source answered with Wait, sent again once tSinkRequest has
// passed (PD R3.2 §8.3.3.3.4). Like every AMS we open from Ready it waits for
// the Source's SinkTxOk first.
static UcsiPpmStatus pe_snk_retry_request(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSnkReady) {
        return UcsiPpmStatusInvalidArg;
    }
    if(!pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsRequestRetry, 0u, false);
    }
    UCSI_LOG_I(ppm, "request again after wait (rdo=%08lX)", (unsigned long)ppm->pe_snk_request_retry_rdo);
    if(!pe_transmit_request(ppm, ppm->pe_snk_request_retry_rdo)) {
        pe_to_error(ppm);
        return UcsiPpmStatusHalError;
    }
    ucsi_ppm_prl_flush_tx(ppm);
    return UcsiPpmStatusOk;
}

// PE_SRC_Capability_Response after the Reject went out (PD R3.2 §9.2.3.8).
static void pe_src_after_reject(UcsiPpm* ppm) {
    // A re-advertisement the Sink answered badly: PD R3.2 §8.3.3.2.4
    // keeps the Explicit Contract, so back to Ready on the old terms.
    if(ppm->pe_state == (int)UcsiPpmPeSrcReadvertise) {
        pe_set_state(ppm, (int)UcsiPpmPeSrcReady);
        pe_opm_ams_refused(ppm, UCSI_PPM_ERR_CONTRACT_NEGOTIATION);
        return;
    }
    // No contract: PE_SRC_Wait_New_Capabilities. The advertisement's
    // SenderResponse stops here; the sink's own timer, a Request of its
    // own or new capabilities from the OPM (SET_PDOS) move things on.
    if(ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities) {
        UCSI_LOG_I(ppm, "no contract after the reject, waiting for new capabilities");
        ppm->pe_src_wait_new_caps = true;
    }
}

// PE_SRC_Negotiate_Capability: the partner sent a Request, from
// SrcSendCapabilities for its first contract or from SrcReady to change it.
// Validate the object position, send Accept, kick off the PSU transition.
//
// A Request we cannot serve gets Reject and leaves us where we were
// (PE_SRC_Capability_Response): in SrcReady the old contract stands, in
// SrcSendCapabilities there is none, and PD R3.2 §9.2.3.8 takes the source
// to PE_SRC_Wait_New_Capabilities: no timer of its own, the Sink's
// SinkWaitCapTimer or new capabilities from the OPM decide what happens next.
// The SenderResponse the advertisement started must not run on into a Hard
// Reset. Not an error state of ours either way — a partner must not be able
// to park the port with one bad message.
static void pe_src_handle_request(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    if(msg->object_count != 1u) return; // malformed — ignore in v1

    const uint32_t rdo = msg->objects[0];
    const uint8_t obj_pos = (uint8_t)((rdo >> RDO_OBJ_POSITION_SHIFT) & 0x07u);
    UcsiPpmPdoList caps;
    (void)pe_src_advertised_caps(ppm, &caps);
    if(obj_pos == 0u || obj_pos > caps.count) {
        UCSI_LOG_W(ppm, "request for pdo%u, we advertise %u: reject", (unsigned)obj_pos, (unsigned)caps.count);
        if(!pe_send_control(ppm, PD_MSG_TYPE_REJECT)) {
            pe_to_error(ppm);
            return;
        }
        pe_src_after_reject(ppm);
        return;
    }

    const uint32_t pdo = caps.pdos[obj_pos - 1u];
    if(!pdo_is_fixed(pdo)) {
        // We only advertise Fixed PDOs in v1; anything else is a bug.
        (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
        pe_to_error(ppm);
        return;
    }
    const uint16_t voltage_mv = pdo_fixed_voltage_mv(pdo);
    const uint16_t current_ma = pdo_fixed_current_ma(pdo);
    // The operating current is what the sink will draw; more than the PDO
    // offers cannot be met (PD R3.0 §8.3.3.2.5: Reject). The maximum current
    // field is a wish, flagged as a capability mismatch, not a demand.
    const uint16_t op_current_ma = (uint16_t)(((rdo >> RDO_OP_CURRENT_SHIFT) & 0x3FFu) * PDO_FIXED_CURRENT_UNIT_MA);
    if(op_current_ma > current_ma) {
        UCSI_LOG_W(ppm, "request for %u mA from a %u mA pdo: reject", (unsigned)op_current_ma, (unsigned)current_ma);
        if(!pe_send_control(ppm, PD_MSG_TYPE_REJECT)) {
            pe_to_error(ppm);
            return;
        }
        pe_src_after_reject(ppm);
        return;
    }

    // Cache the agreed contract so PS_RDY commits the right values.
    ppm->pe_requested_pdo_index = obj_pos;
    ppm->pe_current_rdo = rdo;
    ppm->pe_negotiated_voltage_mv = voltage_mv;
    ppm->pe_negotiated_current_ma = current_ma;
    // The Request the acknowledged advertisement was waiting for.
    ppm->pe_src_caps_acked = false;

    if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
        pe_to_error(ppm);
        return;
    }

    // The supply moves tSrcTransition after the Accept is acknowledged, from
    // the tick (pe_src_command_supply), never with the Accept: a sink that
    // has not yet heard it is still drawing on the old terms.
    ppm->pe_src_supply_ready = false;
    ppm->pe_src_supply_commanded = false;
    ppm->pe_src_accept_acked = false;
    pe_set_state(ppm, (int)UcsiPpmPeSrcTransitionSupply);
    pe_arm_timer(ppm); // PSTransitionTimer
}

// Tells the product's supply to move once tSrcTransition has passed since
// the Accept was acknowledged, or since the verdict window closed on it for
// an acknowledgement the chip never reported. It reports completion through
// ucsi_ppm_notify_power_supply_ready (docs/integration.md §6). A refusal is
// a Hard Reset at once: the Accept is out, and the partner is waiting for a
// PS_RDY that cannot come.
static void pe_src_command_supply(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply || ppm->pe_src_supply_commanded) {
        return;
    }
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    if(!ppm->pe_src_accept_acked) {
        if(!pe_timer_expired(ppm, UCSI_PPM_PE_TX_VERDICT_MS)) {
            return;
        }
        ppm->pe_src_accept_acked = true;
        // From the end of the window, not from the tick that noticed it.
        ppm->pe_src_accept_acked_at_ms = ppm->pe_timer_start_ms + UCSI_PPM_PE_TX_VERDICT_MS;
    }
    if((uint32_t)(now - ppm->pe_src_accept_acked_at_ms) < UCSI_PPM_PE_SRC_TRANSITION_MS) {
        return;
    }
    ppm->pe_src_supply_commanded = true;
    const uint16_t voltage_mv = ppm->pe_negotiated_voltage_mv;
    const uint16_t current_ma = ppm->pe_negotiated_current_ma;
    if(ppm->config.power_supply_set(ppm->config.hal_ctx, voltage_mv, current_ma) != UcsiPpmStatusOk) {
        UCSI_LOG_W(ppm, "supply refused %u mV %u mA", (unsigned)voltage_mv, (unsigned)current_ma);
        pe_request_hard_reset(ppm);
    }
}

// PS_RDY once both hold: the product has reported its supply ready, and VBUS
// as the chip's comparator sees it is at the voltage the Request asked for.
// The first alone is a promise about the regulator; the second is the wire,
// and PS_RDY is a statement about the wire (PD R3.0 §8.3.3.2.6).
static void pe_src_try_ps_rdy(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply) return;
    if(!ppm->pe_src_supply_commanded || !ppm->pe_src_supply_ready) {
        return;
    }
    if(!ucsi_ppm_tc_src_vbus_at(ppm, ppm->pe_negotiated_voltage_mv)) return;
    // Contract values were latched in pe_src_handle_request.
    if(!pe_send_control(ppm, PD_MSG_TYPE_PS_RDY)) {
        pe_to_error(ppm);
        return;
    }
    ppm->pe_contract_pdo_index = ppm->pe_requested_pdo_index;
    ppm->pe_contract_rdo = ppm->pe_current_rdo;
    ppm->pe_explicit_contract = true;
    ppm->pe_ams_opm = false;
    pe_set_state(ppm, (int)UcsiPpmPeSrcReady);
    ppm->pe_hard_reset_counter = 0u;
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_POWER_OP_MODE_CHANGE | UCSI_PPM_CSC_NEGOTIATED_PL_CHANGE | pe_take_pr_swap_notify_bits(ppm));
}

static void pe_commit_contract(UcsiPpm* ppm) {
    // Voltage comes from the selected PDO; operating current comes from the
    // RDO we actually sent (bits 19:10, 10 mA units). These diverge after a
    // SET_POWER_LEVEL renegotiate — the PDO advertises max while the contract
    // is for a lower op_current.
    const uint8_t idx = ppm->pe_requested_pdo_index;
    if(idx == 0u || idx > ppm->pe_received_pdo_count) {
        pe_to_error(ppm);
        return;
    }
    const uint32_t pdo = ppm->pe_received_pdos[idx - 1u];
    ppm->pe_negotiated_voltage_mv = pdo_fixed_voltage_mv(pdo);
    const uint16_t op_units = (uint16_t)((ppm->pe_current_rdo >> RDO_OP_CURRENT_SHIFT) & 0x3FFu);
    ppm->pe_negotiated_current_ma = (uint16_t)(op_units * PDO_FIXED_CURRENT_UNIT_MA);
    ppm->pe_contract_pdo_index = ppm->pe_requested_pdo_index;
    ppm->pe_contract_rdo = ppm->pe_current_rdo;
    ppm->pe_explicit_contract = true;
    ppm->pe_ams_opm = false;
    pe_set_state(ppm, (int)UcsiPpmPeSnkReady);
    ppm->pe_hard_reset_counter = 0u; // clean contract — fresh budget
    // Let OPM observe the new PD contract via GET_CONNECTOR_STATUS.
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_POWER_OP_MODE_CHANGE | UCSI_PPM_CSC_NEGOTIATED_PL_CHANGE | pe_take_pr_swap_notify_bits(ppm));
}

// --- message dispatcher ----------------------------------------------------

// PD R3.0 §6.3.17: a PD 3.0 device answers every message it does not
// implement with Not_Supported. Silence is a protocol violation, not a
// polite no-op — the partner's SenderResponseTimer expires, it escalates to
// Soft_Reset and then Hard Reset, and the connection collapses in a loop.
// Talkative partners make this immediate: a phone asks Get_Sink_Cap,
// Get_Revision, Get_Status and sends VDMs within milliseconds of the
// contract.
// Declines a message we do not implement. Not_Supported only exists from PD
// R3.0 on — in R2.0 that opcode is Reserved, so a partner we have stepped down
// to R2.0 for gets Reject instead (PD R2.0 §6.3.9), which is the refusal it
// knows how to read.
static void pe_reply_not_supported(UcsiPpm* ppm, uint8_t type, bool extended) {
    const bool pd3 = ppm->prl_our_spec_rev >= UCSI_PPM_SPEC_REV_3_0;
    // The "extended" prefix matters in a trace: Control, Data and Extended
    // message types are three separate namespaces, so the same number means
    // three different things.
    UCSI_LOG_I(
        ppm,
        "%smsg type 0x%02X unsupported, replying %s",
        extended ? "extended " : "",
        (unsigned)type,
        pd3 ? "Not_Supported" : "Reject");
    (void)pe_send_control(ppm, pd3 ? PD_MSG_TYPE_NOT_SUPPORTED : PD_MSG_TYPE_REJECT);
}

// True for messages that must never draw a Not_Supported: replies to our own
// requests (answering them would ping-pong forever), the ones handled
// explicitly above, and Ping, which PD R3.0 §6.3.6 says needs no reply.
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

// Answers a Structured VDM we do not implement. PD R3.0 §6.4.4.3 wants the
// same header back with Command Type flipped to NAK — SVID, Structured VDM
// Version, Object Position and Command all preserved, so the initiator can
// match the response to its request. Not_Supported is the answer for a
// message the port does not implement at all, and a partner that gets it
// where a NAK belongs cannot tell "no, not this command" from "no PD 3.0
// here". Returns false if this was not a Structured VDM request, leaving the
// caller to fall back.
static bool pe_reply_vdm_nak(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    if(msg->object_count == 0u) return false;

    // SOP' / SOP'' address the cable plug, not us. We never enable them on RX,
    // but if one ever arrives, silence is the only correct answer — a port
    // answering for a cable would be worse than not answering.
    if(msg->sop_type != UcsiPpmPhySopTypeSop) return true;

    const uint32_t vdm_hdr = msg->objects[0];
    if(!(vdm_hdr & VDM_HDR_STRUCTURED_BIT)) return false; // Unstructured: owes Not_Supported.

    // ACK / NAK / BUSY are responses. One arriving unsolicited answers a
    // request we never sent, and replying to it would ping-pong forever.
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

// The partner's sink list is settled, filled or empty: as a source the
// Source_Capabilities are asked for only from a partner whose first sink PDO
// says Dual-Role Power (PD R3.2 §7.17); any other outcome leaves the source
// list empty with nothing more asked.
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

// A query ends with its list as it is; the engine is back in Ready.
static void pe_partner_query_done(UcsiPpm* ppm) {
    if(ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps) {
        pe_partner_sink_list_settled(ppm);
    }
    pe_set_state(ppm, ppm->tc_role_is_src ? (int)UcsiPpmPeSrcReady : (int)UcsiPpmPeSnkReady);
}

static void pe_handle_data_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    const uint8_t type = (uint8_t)(msg->header & PD_HDR_MSG_TYPE_MASK);

    // The answers to our capability queries (docs/policy-engine.md §5). As a
    // source the partner's Source_Capabilities are an answer, not an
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

    // Source_Capabilities arriving at sink-side WaitForCapabilities, at
    // SnkReady — a Source may re-advertise at any time to renegotiate — or at
    // WaitForAccept, where PE_SNK_Select_Capability sends it straight back to
    // Evaluate (PD R3.0 §8.3.3.3.4). All three go through
    // PE_SNK_Evaluate_Capability. Refusing the second case is what made a
    // partner Soft_Reset us mid-contract; the third is the everyday collision:
    // our Request went out just as the Source repeated its advertisement, so
    // it never heard the Request and the fresh one below is the answer.
    //
    // A Source may also re-advertise while a swap of ours is on the wire —
    // the everyday case is its advertisement repeated just as our DR_Swap or
    // PR_Swap went out, so it never heard the swap. The Source's AMS wins (PD
    // R3.2 §6.9 / §8.3.3.3.3: Source_Capabilities in any sink state with a
    // contract leads to Evaluate_Capability); ours is parked and replayed from
    // Ready once the new contract is in place, see pe_run_deferred_ams.
    // Answering Not_Supported here, as this used to, leaves the Source
    // without the Request it is waiting for and ends in its Soft_Reset.
    const bool our_snk_swap_in_flight =
        !ppm->tc_role_is_src && (ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse ||
                                 ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap);
    // Our Get_Sink_Cap as a sink is simply asked again after the new contract.
    const bool our_snk_query_in_flight = !ppm->tc_role_is_src && ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps;
    if((ppm->pe_state == (int)UcsiPpmPeSnkWaitForCapabilities || ppm->pe_state == (int)UcsiPpmPeSnkReady || ppm->pe_state == (int)UcsiPpmPeSnkWaitForAccept ||
        our_snk_swap_in_flight || our_snk_query_in_flight) &&
       type == PD_MSG_TYPE_SOURCE_CAPS_DATA) {
        if(our_snk_query_in_flight) {
            UCSI_LOG_I(ppm, "source re-advertised during our Get_Sink_Cap, asked again after the new contract");
            ppm->pe_partner_snk_known = false;
            ppm->pe_partner_snk_pdo_count = 0u;
        }
        if(our_snk_swap_in_flight) {
            const bool dr_swap = ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse;
            UCSI_LOG_I(ppm, "source re-advertised during our %s, swap parked until the new contract", dr_swap ? "DR_Swap" : "PR_Swap");
            if(dr_swap) {
                (void)pe_defer_ams(ppm, PeDeferredAmsDrSwap, 0u, !ppm->pe_data_role_is_dfp);
            } else {
                (void)pe_defer_ams(ppm, PeDeferredAmsPrSwapToSource, 0u, false);
            }
        }
        // Inside a contract a list other than the one the contract was made
        // on is a change of the partner's provider capabilities for the OPM
        // (UCSI 3.0 Table 6-44 bit 5); the first list, and the same list
        // again, are not.
        const uint8_t count = (uint8_t)(msg->object_count <= UCSI_PPM_MAX_PDOS ? msg->object_count : UCSI_PPM_MAX_PDOS);
        const bool changed = ppm->pe_explicit_contract &&
                             (count != ppm->pe_received_pdo_count || memcmp(ppm->pe_received_pdos, msg->objects, sizeof(uint32_t) * count) != 0);
        if(changed) {
            ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_SUPPORTED_PROVIDER_CAPS);
        }
        ppm->pe_received_pdo_count = count;
        for(uint8_t i = 0; i < ppm->pe_received_pdo_count; ++i) {
            ppm->pe_received_pdos[i] = msg->objects[i];
            const uint32_t p = msg->objects[i];
            if(pdo_is_fixed(p)) {
                UCSI_LOG_I(
                    ppm,
                    "src pdo%u: %u mV %u mA",
                    (unsigned)(i + 1u),
                    (unsigned)pdo_fixed_voltage_mv(p),
                    (unsigned)pdo_fixed_current_ma(p));
            } else {
                UCSI_LOG_I(ppm, "src pdo%u: non-fixed (%08lX)", (unsigned)(i + 1u), (unsigned long)p);
            }
        }
        pe_send_request(ppm);
        return;
    }

    // Request arriving at the source side: the first one in SrcSendCapabilities,
    // a renegotiation in SrcReady. In between (supply in transition, a swap
    // under way) the Sink has no business sending one.
    if((ppm->pe_state == (int)UcsiPpmPeSrcSendCapabilities || ppm->pe_state == (int)UcsiPpmPeSrcReady || ppm->pe_state == (int)UcsiPpmPeSrcReadvertise) &&
       type == PD_MSG_TYPE_REQUEST_DATA) {
        pe_src_handle_request(ppm, msg);
        return;
    }

    if(type == PD_MSG_TYPE_VENDOR_DEFINED) {
        if(pe_reply_vdm_nak(ppm, msg)) {
            return;
        }
        // An Unstructured VDM at R2.0 is ignored (PD R2.0 §6.4.4.1 has no
        // answer for one); the Reject that stands in for Not_Supported there
        // would answer a message that asked for nothing.
        if(ppm->prl_our_spec_rev < UCSI_PPM_SPEC_REV_3_0) {
            UCSI_LOG_I(ppm, "unstructured vdm from an R2.0 partner ignored");
            return;
        }
    }

    // Anything else — Alert, Sink_Capabilities and the rest of PD 3.0's
    // catalogue, plus Unstructured VDMs. See pe_reply_not_supported: staying
    // silent is what makes a talkative partner tear the connection down.
    pe_reply_not_supported(ppm, type, false);
}

// Pushes our current roles and revision into SWITCHES1, which is where the
// chip reads them from when it builds auto-GoodCRC headers on its own. Must
// follow every change to either role, or our acknowledgements start describing
// a port we no longer are.
static void pe_sync_phy_header_bits(UcsiPpm* ppm) {
    (void)ucsi_ppm_phy_set_msg_header_bits(ppm, ppm->tc_role_is_src, ppm->pe_data_role_is_dfp);
}

static bool pe_in_ready(const UcsiPpm* ppm) {
    return ppm->pe_state == (int)UcsiPpmPeSnkReady || ppm->pe_state == (int)UcsiPpmPeSrcReady;
}

bool ucsi_ppm_pe_has_contract(const UcsiPpm* ppm) {
    return ppm->pe_explicit_contract;
}

// Stores the reason for GET_ERROR_STATUS and raises the Error connector
// change (docs/ucsi-commands.md §4). The bits add up until the OPM reads them.
static void pe_report_error(UcsiPpm* ppm, uint16_t error_bits) {
    ppm->error_info |= error_bits;
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_ERROR);
}

// The AMS in flight ended without what it asked for. The OPM was told the
// command that started it completed, so this is where it learns otherwise;
// an AMS of our own, or the partner's, ends quietly.
static void pe_opm_ams_refused(UcsiPpm* ppm, uint16_t error_bits) {
    if(!ppm->pe_ams_opm) return;
    ppm->pe_ams_opm = false;
    pe_report_error(ppm, error_bits);
}

// A parked AMS that will never go out (docs/ucsi-commands.md §5): the OPM
// was told the command completed, so it is told now that nothing came of it.
static void pe_drop_deferred_ams(UcsiPpm* ppm, const char* why) {
    if(ppm->pe_deferred_ams == (uint8_t)PeDeferredAmsNone) return;
    UCSI_LOG_W(ppm, "parked %s dropped: %s", pe_deferred_ams_name((PeDeferredAms)ppm->pe_deferred_ams), why);
    const bool ours = ppm->pe_deferred_ams == (uint8_t)PeDeferredAmsPartnerCaps;
    ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
    if(ours) {
        // A query of our own, not asked for by the OPM: the list it was for
        // stays empty rather than being asked for again and again.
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

// --- PR_Swap source→sink (PD R3.0 §8.3.3.7.2) --------------------------------
//
// Initiator (partner Accepted our PR_Swap) and responder (we Accepted the
// partner's) meet in PE_PRS_SRC_SNK_Transition_to_off and share the rest:
// supply off → vSafe0V → Assert_Rd → our PS_RDY → Wait_Source_on → partner's
// PS_RDY → PE_SNK_Startup.

static void pe_pr_swap_src_begin_transition_to_off(UcsiPpm* ppm) {
    // The source contract is over whichever way the swap ends.
    ppm->pe_received_pdo_count = 0u;
    ppm->pe_requested_pdo_index = 0u;
    ppm->pe_current_rdo = 0u;
    ppm->pe_contract_pdo_index = 0u;
    ppm->pe_contract_rdo = 0u;
    ppm->pe_negotiated_voltage_mv = 0u;
    ppm->pe_negotiated_current_ma = 0u;
    ppm->pe_explicit_contract = false;

    ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, false);
    // Nothing on our side pulls VBUS down once the supply is off; the partner
    // may, a discharge path of our own does for sure. Optional in the config.
    if(ppm->config.gpio_write_vbus_discharge) {
        ppm->config.gpio_write_vbus_discharge(ppm->config.hal_ctx, true);
    }
    pe_set_state(ppm, (int)UcsiPpmPePrSwapSrcTransitionToOff);
    pe_arm_timer(ppm); // tSafe0V
}

static void pe_pr_swap_src_discharge_done(UcsiPpm* ppm) {
    if(ppm->config.gpio_write_vbus_discharge) {
        ppm->config.gpio_write_vbus_discharge(ppm->config.hal_ctx, false);
    }
}

// Our Hard Reset as source (docs/policy-engine.md §7): tPSHardReset with
// VBUS still on, then VBUS off and drained to vSafe0V as in a PR_Swap,
// tSrcRecover, then VBUS back and the advertising starts over. VCONN we
// never drive.
static void pe_src_begin_recover(UcsiPpm* ppm) {
    ppm->pe_src_recover_vbus_off = false;
    ppm->pe_src_recover_drained = false;
    pe_set_state(ppm, (int)UcsiPpmPeSrcRecover);
    pe_arm_timer(ppm); // tPSHardReset, then tSafe0V, then tSrcRecover
}

// tPSHardReset over: the supply goes off and the drain starts.
static void pe_src_recover_vbus_off(UcsiPpm* ppm) {
    ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, false);
    if(ppm->config.gpio_write_vbus_discharge) {
        ppm->config.gpio_write_vbus_discharge(ppm->config.hal_ctx, true);
    }
    ppm->pe_src_recover_vbus_off = true;
    pe_arm_timer(ppm); // tSafe0V
}

// vSafe0V reached (or tSafe0V spent): the recovery clock starts.
static void pe_src_recover_drained(UcsiPpm* ppm) {
    pe_pr_swap_src_discharge_done(ppm);
    ppm->pe_src_recover_drained = true;
    pe_arm_timer(ppm);
}

// tSrcRecover over: VBUS back, and the advertising starts with the first
// SourceCapability tick, once the supply reads as up (PE_SRC_Startup).
static void pe_src_recover_done(UcsiPpm* ppm) {
    ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, true);
    pe_set_state(ppm, (int)UcsiPpmPeSrcSendCapabilities);
    ppm->pe_caps_counter = 0u;
    ppm->pe_src_caps_acked = false;
    pe_arm_timer(ppm);
}

// PE_PRS_SRC_SNK_Assert_Rd. The role flips here, before any register write:
// the COMP-based source detach and the source-side Rp policy both key off
// tc_state, and from the moment Rd goes on the pin neither applies.
static void pe_pr_swap_src_assert_rd(UcsiPpm* ppm) {
    ppm->tc_role_is_src = false;
    // Written straight rather than through tc_set_state, which is private to
    // the TC layer — log it here so the trace still shows every Type-C change.
    UCSI_LOG_I(ppm, "Attached.SRC -> Attached.SNK (pr_swap)");
    ppm->tc_state = (int)UcsiPpmTcStateAttachedSnk;
    ppm->tc_source_rp_applied_valid = false;
    // Whatever CC level the source side had cached means nothing to a sink.
    // Re-read once the line has settled, in the AssertRd tick.
    ppm->tc_last_bc_lvl = 0u;
    ppm->tc_bc_lvl_pending_valid = false;
    // Until the partner powers us we are a sink without VBUS. Marking it lost
    // now means that if its PS_RDY never comes, TC's tSrcRecover eventually
    // declares the detach instead of leaving us attached to nothing, and the
    // I_VBUSOK that follows a real PS_RDY clears it the normal way.
    ppm->tc_vbus_lost = true;
    ppm->tc_vbus_lost_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);

    (void)ucsi_ppm_phy_set_sink_termination(ppm, (UcsiPpmPhyCc)ppm->tc_orientation);
    // SWITCHES1.POWER_ROLE → sink, so the chip's own GoodCRC headers agree
    // with the PS_RDY we are about to build.
    pe_sync_phy_header_bits(ppm);

    pe_set_state(ppm, (int)UcsiPpmPePrSwapSrcAssertRd);
    pe_arm_timer(ppm); // settle window, see PrSwapSnkSourceOn for why
}

static void pe_handle_control_message(UcsiPpm* ppm, uint8_t type) {
    // Incoming Soft_Reset is processed regardless of current state — PRL has
    // already reset MessageID counters on detecting the SOFT_RESET frame
    // (§6.8.1.2); we Accept and restart contract negotiation.
    if(type == PD_MSG_TYPE_SOFT_RESET) {
        if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
            pe_request_hard_reset(ppm);
            return;
        }
        pe_restart_after_reset(ppm, false);
        return;
    }

    // Capability queries. Both are mandatory for the role that owns the
    // answer (PD R3.0 §6.4.1.3) and neither depends on PE state: a partner may
    // ask at any point once PD comms are up. Only if we have nothing
    // configured to say does this fall through to Not_Supported.
    if(type == PD_MSG_TYPE_GET_SINK_CAP && ppm->config.sink_caps.count) {
        (void)pe_send_sink_caps(ppm);
        return;
    }
    if(type == PD_MSG_TYPE_GET_SOURCE_CAP && ppm->config.source_caps.count) {
        if(!pe_src_send_caps(ppm, false)) {
            return;
        }
        // As the source this is PE_SRC_Send_Capabilities inside a contract
        // (PD R3.2 §9.2.3.3): the sink owes a Request within tSenderResponse
        // and a miss is a Hard Reset. A sink that answers (a DRP may) only
        // answers.
        if(ppm->pe_state == (int)UcsiPpmPeSrcReady) {
            pe_set_state(ppm, (int)UcsiPpmPeSrcReadvertise);
            pe_arm_timer(ppm);
        }
        return;
    }
    // PD R3.2 §6.5.2: answered by a Source or a DRP, so our being the Sink right
    // now is no reason to refuse. Refusing is what had two different partners
    // re-asking every 23 ms for as long as they stayed plugged in.
    if(type == PD_MSG_TYPE_GET_SOURCE_CAP_EXT) {
        if(pe_send_source_caps_extended(ppm)) return;
        // Fall through to the refusal if the send failed — silence would stall
        // the partner's SenderResponseTimer.
    }
    // PD R3.2 §6.5.3: informational, and answered by whichever side was asked.
    if(type == PD_MSG_TYPE_GET_STATUS) {
        if(pe_send_status(ppm)) return;
    }

    // Swap requests are only processed from an established contract (*Ready).
    // PR_Swap / VCONN_Swap aren't implemented in v1 (require VBUS-handover /
    // VCONN HAL hooks that don't exist yet) — we Reject per PD §6.3.x so the
    // partner can fall back. DR_Swap is fully wired: gated by accept_dr_swap
    // policy, Accept flips data role on both ends.
    if(type == PD_MSG_TYPE_DR_SWAP) {
        if(!pe_in_ready(ppm)) return;
        if(!ppm->accept_dr_swap) {
            (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
            return;
        }
        if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
            pe_request_hard_reset(ppm);
            return;
        }
        // PD §6.3.10: data role flips after Accept is on the wire.
        ppm->pe_data_role_is_dfp = !ppm->pe_data_role_is_dfp;
        pe_sync_phy_header_bits(ppm);
        ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_PARTNER_CHANGED);
        return;
    }
    if(type == PD_MSG_TYPE_VCONN_SWAP) {
        // We never source VCONN (no cable communication) — Reject per §6.3.x
        // so the partner can fall back.
        if(!pe_in_ready(ppm)) return;
        (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
        return;
    }
    if(type == PD_MSG_TYPE_PR_SWAP) {
        // PE_PRS_*_Evaluate_Swap. Outside *Ready we are mid-AMS and the
        // request is dropped; inside, the OPM's SET_PDR accept flag decides.
        if(!pe_in_ready(ppm)) return;
        if(!ppm->accept_pr_swap) {
            (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
            return;
        }
        if(ppm->pe_state == (int)UcsiPpmPeSrcReady) {
            // Accept goes on the wire before the supply goes off: a sink
            // that loses VBUS before it hears Accept has no reason to wait.
            if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
                pe_request_hard_reset(ppm);
                return;
            }
            ucsi_ppm_prl_flush_tx(ppm);
            pe_pr_swap_src_begin_transition_to_off(ppm);
            return;
        }
        // SnkReady: the partner wants us to source. Only with something to
        // source from — as a sink the partner's VBUS may be all we have.
        if(!ppm->config.has_alt_power(ppm->config.hal_ctx)) {
            (void)pe_send_control(ppm, PD_MSG_TYPE_REJECT);
            return;
        }
        if(!pe_send_control(ppm, PD_MSG_TYPE_ACCEPT)) {
            pe_request_hard_reset(ppm);
            return;
        }
        // From here the responder path is the initiator's after its Accept:
        // the partner turns its VBUS off and tells us with PS_RDY.
        pe_set_state(ppm, (int)UcsiPpmPePrSwapSnkWaitForSourceOff);
        pe_arm_timer(ppm);
        return;
    }

    switch(ppm->pe_state) {
    case(int)UcsiPpmPeSnkWaitForAccept:
        if(type == PD_MSG_TYPE_ACCEPT) {
            pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForPsRdy);
            pe_arm_timer(ppm);
        } else if(type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT || type == PD_MSG_TYPE_NOT_SUPPORTED) {
            // PD R3.2 §8.3.3.3.4. A Not_Supported in the place of the Accept
            // is a refusal too: the partner does not take the Request
            // (§6.12.3). Without an Explicit Contract there is
            // nothing to fall back on: PE_SNK_Wait_for_Capabilities, where the
            // SinkWaitCapTimer Hard Resets unless the Source advertises again.
            if(!ppm->pe_explicit_contract) {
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
            // With one, it stands: back to Ready on the old terms. Wait also
            // means "ask again": the same Request goes out after tSinkRequest.
            const uint32_t asked_rdo = ppm->pe_current_rdo;
            ppm->pe_requested_pdo_index = ppm->pe_contract_pdo_index;
            ppm->pe_current_rdo = ppm->pe_contract_rdo;
            pe_set_state(ppm, (int)UcsiPpmPeSnkReady);
            if(type == PD_MSG_TYPE_WAIT) {
                UCSI_LOG_I(ppm, "wait: request again in %u ms", (unsigned)UCSI_PPM_PE_SINK_REQUEST_MS);
                ppm->pe_snk_request_retry_pending = true;
                ppm->pe_snk_request_retry_rdo = asked_rdo;
                pe_arm_timer(ppm);
            } else {
                UCSI_LOG_I(
                    ppm,
                    "%s: contract stays at %u mV %u mA",
                    type == PD_MSG_TYPE_REJECT ? "reject" : "not supported",
                    (unsigned)ppm->pe_negotiated_voltage_mv,
                    (unsigned)ppm->pe_negotiated_current_ma);
                // A Wait is asked again after tSinkRequest and the OPM hears
                // how that goes; a Reject or Not_Supported is the answer.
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
            // Soft reset acknowledged — restart contract negotiation from
            // wait-caps / send-caps (same as post-Hard-Reset).
            pe_restart_after_reset(ppm, false);
        } else if(type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT) {
            pe_request_hard_reset(ppm);
        }
        break;
    case(int)UcsiPpmPeWaitForDrSwapResponse:
        if(type == PD_MSG_TYPE_ACCEPT) {
            ppm->pe_data_role_is_dfp = !ppm->pe_data_role_is_dfp;
            pe_sync_phy_header_bits(ppm);
            ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_PARTNER_CHANGED);
        }
        // Accept / Reject / Wait / Not_Supported all return to *Ready —
        // only Accept flips the role. Partner can refuse via Reject or
        // Wait (PD §8.3.3.8) or declare DR_Swap unsupported (PD §6.5);
        // either way we just stay as we were.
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
        // A partner with no such list says so: Not_Supported from an R3.0
        // partner (PD R3.2 §6.3.16), Reject from an R2.0 one. The spec's
        // states end only on the answer or the timer; a refusal is taken as
        // the answer "none". The list stays empty, nothing is told to the
        // OPM. An Accept or a Wait is no answer to a Get_*_Cap: a Protocol
        // Error, handled before this (pe_unexpected_message).
        if(type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_NOT_SUPPORTED) {
            UCSI_LOG_I(ppm, "partner has no %s caps", ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps ? "sink" : "source");
            pe_partner_query_done(ppm);
        }
        break;
    case(int)UcsiPpmPePrSwapSnkSendSwap:
        if(type == PD_MSG_TYPE_ACCEPT) {
            // Partner committed to the swap. Now wait for partner's PS_RDY
            // signalling its VBUS has dropped to vSafe0V.
            pe_set_state(ppm, (int)UcsiPpmPePrSwapSnkWaitForSourceOff);
            pe_arm_timer(ppm);
        } else if(
            type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT ||
            type == PD_MSG_TYPE_NOT_SUPPORTED) {
            // Partner refused — contract stays intact, we go back to SnkReady.
            pe_set_state(ppm, (int)UcsiPpmPeSnkReady);
            pe_opm_ams_refused(ppm, UCSI_PPM_ERR_PARTNER_REJECTED_SWAP);
        }
        break;
    case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
        if(type == PD_MSG_TYPE_PS_RDY) {
            // Partner's VBUS is now off. Commit the role flip and bring our
            // VBUS up. tc_role_is_src must flip BEFORE handle_vbus_changed
            // sees the partner's VBUS=0 (which it will any moment now via
            // I_VBUSOK), otherwise the AttachedSnk detach handler would
            // tear us down. We also flip tc_state so the CC handlers and
            // GET_CONNECTOR_STATUS reflect the new role.
            ppm->tc_role_is_src = true;
            // Written straight rather than through tc_set_state, which is
            // private to the TC layer — log it here so the trace still shows
            // every Type-C state change.
            UCSI_LOG_I(ppm, "Attached.SNK -> Attached.SRC (pr_swap)");
            ppm->tc_state = (int)UcsiPpmTcStateAttachedSrc;
            // The partner's Source_Capabilities were ours to evaluate as a
            // sink; as a source they are asked for (docs/policy-engine.md §5).
            ppm->pe_partner_src_known = false;
            ppm->pe_partner_src_pdo_count = 0u;
            // Drop the old sink contract first — we'll start fresh as source.
            // The Rp policy below reads "contract in place" off the negotiated
            // voltage, and with the sink contract still on record it would
            // put SinkTxOk (3.0 A) on the pin for a partner we have no
            // contract with yet. Rp must be the honest Type-C Current here.
            ppm->pe_received_pdo_count = 0u;
            ppm->pe_requested_pdo_index = 0u;
            ppm->pe_current_rdo = 0u;
            ppm->pe_contract_pdo_index = 0u;
            ppm->pe_contract_rdo = 0u;
            ppm->pe_negotiated_voltage_mv = 0u;
            ppm->pe_negotiated_current_ma = 0u;
            ppm->pe_explicit_contract = false;
            ucsi_ppm_tc_apply_source_rp(ppm);
            (void)ucsi_ppm_phy_set_source_termination(ppm, (UcsiPpmPhyCc)ppm->tc_orientation, false);
            ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, true);
            pe_set_state(ppm, (int)UcsiPpmPePrSwapSnkSourceOn);
            pe_arm_timer(ppm);
        }
        break;
    case(int)UcsiPpmPePrSwapSrcSendSwap:
        if(type == PD_MSG_TYPE_ACCEPT) {
            pe_pr_swap_src_begin_transition_to_off(ppm);
        } else if(
            type == PD_MSG_TYPE_REJECT || type == PD_MSG_TYPE_WAIT ||
            type == PD_MSG_TYPE_NOT_SUPPORTED) {
            // Partner refused — we stay the source, contract intact.
            pe_set_state(ppm, (int)UcsiPpmPeSrcReady);
            pe_opm_ams_refused(ppm, UCSI_PPM_ERR_PARTNER_REJECTED_SWAP);
        }
        break;
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
        if(type == PD_MSG_TYPE_PS_RDY) {
            // The partner's VBUS is up: PE_SNK_Startup, fresh Hard Reset
            // budget, and the usual wait for its Source_Capabilities. VBUSOK
            // follows on its own and lifts tc_vbus_lost.
            ppm->pe_hard_reset_counter = 0u;
            pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForCapabilities);
            pe_arm_timer(ppm);
            // Told to the OPM with the first contract as a sink, not now — see
            // pe_pr_swap_notify_pending.
            ppm->pe_pr_swap_notify_pending = true;
        }
        break;
    default:
        break;
    }

    // Nothing above claimed it. Every branch that did either returned or
    // dealt with a response type, so anything reaching here is a request we
    // do not implement and owes the partner an answer.
    if(pe_control_needs_reply(type)) {
        pe_reply_not_supported(ppm, type, false);
    }
}

// --- public API ------------------------------------------------------------

UcsiPpmStatus ucsi_ppm_pe_init(UcsiPpm* ppm) {
    pe_set_state(ppm, (int)UcsiPpmPeStateIdle);
    ppm->pe_timer_start_ms = 0u;
    memset(ppm->pe_received_pdos, 0, sizeof(ppm->pe_received_pdos));
    ppm->pe_received_pdo_count = 0u;
    ppm->pe_partner_snk_pdo_count = 0u;
    ppm->pe_partner_snk_known = false;
    ppm->pe_partner_src_pdo_count = 0u;
    ppm->pe_partner_src_known = false;
    ppm->pe_requested_pdo_index = 0u;
    ppm->pe_negotiated_voltage_mv = 0u;
    ppm->pe_negotiated_current_ma = 0u;
    ppm->pe_caps_counter = 0u;
    ppm->pe_src_max_power_mw = 0u;
    ppm->pe_src_max_current_ma = 0u;
    ppm->pe_current_rdo = 0u;
    ppm->pe_contract_pdo_index = 0u;
    ppm->pe_contract_rdo = 0u;
    ppm->pe_snk_request_retry_pending = false;
    ppm->pe_snk_request_retry_rdo = 0u;
    ppm->pe_hard_reset_counter = 0u;
    ppm->pe_typec_only = false;
    ppm->pe_pr_swap_notify_pending = false;
    ppm->pe_data_role_is_dfp = false;
    ppm->pe_explicit_contract = false;
    ppm->pe_ams_opm = false;
    ppm->pe_src_caps_acked = false;
    ppm->pe_src_recover_drained = false;
    ppm->pe_src_supply_ready = false;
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
    // Type-C convention: sink is UFP, source is DFP at attach. DR_Swap can
    // later flip this independently of the power role.
    ppm->pe_data_role_is_dfp = false;
    pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForCapabilities);
    pe_arm_timer(ppm);
}

void ucsi_ppm_pe_on_attach_src(UcsiPpm* ppm) {
    (void)ucsi_ppm_pe_init(ppm);
    ppm->pe_data_role_is_dfp = true;
    pe_set_state(ppm, (int)UcsiPpmPeSrcSendCapabilities);
    ppm->pe_caps_counter = 0u;
    pe_arm_timer(ppm); // SourceCapabilityTimer

    // Advertise immediately only when the supply is already up. TC switched
    // VBUS on a millisecond ago and an external OTG regulator needs tens of
    // milliseconds to reach vSafe5V — PD R3.0 §8.3.3.2 has the source wait
    // for its power supply, and a partner that hears Source_Capabilities with
    // no VBUS behind them is entitled to ignore the whole exchange. When it
    // is not ready yet the SourceCapabilityTimer sends the first one, still
    // well inside tFirstSourceCap.
    bool vbus_ok = false;
    if(ucsi_ppm_phy_read_vbusok(ppm, &vbus_ok) != UcsiPpmStatusOk || !vbus_ok) {
        UCSI_LOG_I(ppm, "vbus not up yet, first source caps deferred");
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
    if(ppm->pe_state == (int)UcsiPpmPeSrcRecover || ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff) {
        // A drain in progress: the path is not left open on an empty port.
        pe_pr_swap_src_discharge_done(ppm);
    }
    (void)ucsi_ppm_pe_init(ppm);
}

void ucsi_ppm_pe_on_vbus_recovered(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSnkWaitForCapabilities) return;
    // PE_SNK_Discovery → PE_SNK_Wait_for_Capabilities: the source has come
    // through tSrcRecover and is about to advertise. Counting from when we
    // sent the Hard Reset instead would expire while VBUS was still down and
    // spend a second Hard Reset on a source doing exactly what it should.
    UCSI_LOG_I(ppm, "vbus back, sink wait cap timer restarted");
    pe_arm_timer(ppm);
}

void ucsi_ppm_pe_on_power_supply_ready(UcsiPpm* ppm) {
    if(ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply) return;
    if(!ppm->pe_src_supply_commanded) {
        // About the rail as it was: the supply has not been told to move yet.
        UCSI_LOG_W(ppm, "supply ready before it was told to move, ignored");
        return;
    }
    ppm->pe_src_supply_ready = true;
    // VBUS may be there already (a 5 V contract on a 5 V rail); if not, the
    // tick polls for it until PSTransition runs out.
    pe_src_try_ps_rdy(ppm);
}

// USB Type-C Error Recovery, where the spec sends a PR_Swap that fails once
// the power has started to move (PD R3.2 §9.2.20): the session is torn down
// as at a detach and both terminations held open for tErrorRecovery
// (type-c.md §5). The OPM hears of an AMS it started before the teardown
// forgets it.
static void pe_error_recovery(UcsiPpm* ppm, const char* why) {
    UCSI_LOG_W(ppm, "error recovery: %s", why);
    pe_opm_ams_refused(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
    ucsi_ppm_tc_connector_reset(ppm);
}

// What a Protocol Error costs in the current state (PD R3.2 Table 7.1,
// §7.1.1, §9.2.20): a Soft_Reset as a rule, a Hard Reset while the power is
// in transition or during a Soft_Reset of ours, Type-C Error Recovery while
// the power roles are being swapped, where the spec allows no Soft_Reset.
typedef enum {
    PeProtocolErrorSoftReset,
    PeProtocolErrorHardReset,
    PeProtocolErrorRecovery,
} PeProtocolErrorResponse;

// What the current state makes of a message: whether it has a place in the
// AMS under way (`expected`), whether that AMS has started, i.e. the first
// message of ours in it was acknowledged (`started`), and what a Protocol
// Error here costs (`response`). False for a state that has no AMS to speak
// of.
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
        // Waiting for new capabilities there is no AMS of ours under way.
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
        // The answer or a refusal; the source's repeated advertisement has a
        // place here as a sink. An Accept or a Wait has none.
        *expected = refusal || (data && type == PD_MSG_TYPE_SINK_CAPS_DATA) || (caps && !ppm->tc_role_is_src);
        break;
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        *expected = refusal || caps;
        break;
    case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
        *started = true;
        *response = PeProtocolErrorRecovery;
        *expected = ps_rdy;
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
        // An answer with nothing asked (PD R3.2 §9.2.5: a recognised message
        // in the wrong state). Not_Supported is handled in Ready (§9.2.7).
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

// PD R3.2 Table 7.1 and §9.2.5: a message that has no place in the AMS under
// way is a Protocol Error. Before the first message of an AMS of ours is
// acknowledged the partner never saw it, and its own message is handled as
// from Ready (§9.2.5.1.1); the message a state waits for, Soft_Reset and a
// repeated advertisement are never unexpected. Returns true when a reset is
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

bool ucsi_ppm_pe_on_tx_preempted(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    // A message with a place in the AMS under way, if not the answer to our
    // frame: the frame is moot, the message is handled in its stead (a
    // Source_Capabilities over our Request, for one).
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
    // The AMS under way is cut short: a Protocol Error, at the price the
    // state sets; a Soft_Reset where the state sets none.
    if(!pe_message_place(ppm, msg, &expected, &started, &response)) {
        response = PeProtocolErrorSoftReset;
    }
    pe_protocol_error(ppm, response, "partner spoke over our frame");
    return true;
}

void ucsi_ppm_pe_handle_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    if(!msg || msg->sop_type != UcsiPpmPhySopTypeSop) return;

    // The partner just spoke PD, so any earlier conclusion that it could not
    // is void — go back to running the protocol timers.
    if(ppm->pe_typec_only) {
        UCSI_LOG_I(ppm, "partner started talking PD after all");
        ppm->pe_typec_only = false;
        ppm->pe_hard_reset_counter = 0u;
        // The clock that ran out while we concluded is started afresh: a
        // sink's wait for capabilities, a source's advertising budget and
        // spacing. Otherwise the next tick would conclude the same again.
        ppm->pe_caps_counter = 0u;
        ppm->pe_src_caps_acked = false;
        pe_arm_timer(ppm);
    }

    if(ppm->pe_state == (int)UcsiPpmPeStateIdle || ppm->pe_state == (int)UcsiPpmPeStateError) {
        return;
    }
    if(ppm->pe_state == (int)UcsiPpmPeSrcRecover) {
        // The partner is being reset: whatever it says before VBUS is back
        // belongs to the session the Hard Reset ended.
        UCSI_LOG_I(ppm, "message during source recovery ignored");
        return;
    }

    if(pe_unexpected_message(ppm, msg)) {
        return;
    }

    // PD R3.0 §6.5: an Extended Message sets bit 15 and its Message Type comes
    // from a namespace of its own. Falling through to the Data path would read
    // the number as a Data type — extended 0x01 is Source_Capabilities_Extended
    // and would be taken for Source_Capabilities, whose "PDOs" would then be a
    // slice of somebody's serial number. We implement none of them, so refuse
    // before the type is ever interpreted.
    if(msg->header & PD_HDR_EXTENDED_BIT) {
        const uint8_t type = (uint8_t)(msg->header & PD_HDR_MSG_TYPE_MASK);
        if(msg->object_count > 0u && pe_in_ready(ppm)) {
            const uint16_t ext_hdr = (uint16_t)(msg->objects[0] & 0xFFFFu);
            const uint16_t size = (uint16_t)(ext_hdr & PD_EXT_HDR_DATA_SIZE_MASK);
            if((ext_hdr & PD_EXT_HDR_CHUNKED_BIT) && size > PD_EXT_MAX_CHUNK_LEN) {
                // PE_*_Chunk_Received (PD R3.2 §9.2.7): a chunk of a message
                // we take no further chunks of. The Not_Supported waits for
                // tChunkingNotSupported, so the sender's chunking layer has
                // given up on the rest before it reads our refusal.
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

// Restarts the contract negotiation flow after a Hard Reset (ours or
// partner's). Sink waits for new Source_Capabilities; source resumes
// Source_Capabilities advertisement.
static void pe_restart_after_reset(UcsiPpm* ppm, bool hard_reset) {
    // What the OPM hears (docs/ucsi-commands.md §4): a Hard Reset as PD Reset
    // Complete, and, when either reset ended an AMS a command started, an
    // Error with the Hard Reset bit, or CC Communication Error for the
    // Soft_Reset. A parked AMS is lost the same way.
    pe_drop_deferred_ams(ppm, hard_reset ? "hard reset" : "soft reset");
    ppm->pe_chunk_pending = false;
    uint16_t change = hard_reset ? UCSI_PPM_CSC_PD_RESET_COMPLETE : 0u;
    if(ppm->pe_ams_opm) {
        ppm->pe_ams_opm = false;
        ppm->error_info |= hard_reset ? UCSI_PPM_ERR_HARD_RESET : UCSI_PPM_ERR_CC_COMMUNICATION;
        change |= UCSI_PPM_CSC_ERROR;
    }
    if(change != 0u) {
        ucsi_ppm_notify_connector_change(ppm, change);
    }
    // PRL counter is reset by the PRL handler that also sees the HardReset*
    // event — we just need to reposition the state machine. A Hard Reset
    // puts the data role back at the default (PD R3.0 §6.8.2); TC already
    // wrote it into the chip's GoodCRC header with the rebuild. A Soft_Reset
    // keeps the roles (§6.8.1), so a DR_Swap survives it.
    if(hard_reset) {
        ucsi_ppm_pe_data_role_to_default(ppm);
        // The partner starts over too: its capabilities are asked for again
        // after the new contract (docs/policy-engine.md §5).
        ppm->pe_partner_snk_known = false;
        ppm->pe_partner_snk_pdo_count = 0u;
        ppm->pe_partner_src_known = false;
        ppm->pe_partner_src_pdo_count = 0u;
    }
    if(ppm->tc_role_is_src && hard_reset) {
        // PE_SRC_Transition_to_default (PD R3.2 §8.3.3.2.9): the supply cycle
        // is what resets the partner. Advertising waits for VBUS to be back.
        pe_src_begin_recover(ppm);
    } else if(ppm->tc_role_is_src) {
        pe_set_state(ppm, (int)UcsiPpmPeSrcSendCapabilities);
        ppm->pe_caps_counter = 0u;
        ppm->pe_src_caps_acked = false;
        if(!pe_src_send_caps(ppm, true)) {
            pe_to_error(ppm);
            return;
        }
        ppm->pe_caps_counter = 1u;
        pe_arm_timer(ppm);
    } else {
        pe_set_state(ppm, (int)UcsiPpmPeSnkWaitForCapabilities);
        pe_arm_timer(ppm);
    }
    // Drop any half-formed contract details — partner state is wiped.
    ppm->pe_explicit_contract = false;
    ppm->pe_requested_pdo_index = 0u;
    ppm->pe_current_rdo = 0u;
    ppm->pe_contract_pdo_index = 0u;
    ppm->pe_contract_rdo = 0u;
    ppm->pe_snk_request_retry_pending = false;
    ppm->pe_negotiated_voltage_mv = 0u;
    ppm->pe_negotiated_current_ma = 0u;
    ppm->pe_received_pdo_count = 0u;
}

// True while an AMS we started is still ours to finish. Read by TC to decide
// whether the Source's Rp should say SinkTxNG.
bool ucsi_ppm_pe_src_ams_in_progress(const UcsiPpm* ppm) {
    // A parked request has already claimed the bus — Rp went to SinkTxNG the
    // moment it was armed, and the wait we are serving out is exactly tSinkTx.
    if(ppm->pe_deferred_ams != (uint8_t)PeDeferredAmsNone) return true;
    // The AMSs we initiate as a Source. Alert will belong here too once it
    // exists.
    return ppm->pe_state == (int)UcsiPpmPeWaitForDrSwapResponse || ppm->pe_state == (int)UcsiPpmPePrSwapSrcSendSwap ||
           ppm->pe_state == (int)UcsiPpmPeSrcReadvertise || ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSinkCaps ||
           ppm->pe_state == (int)UcsiPpmPeWaitForPartnerSourceCaps;
}

// True when the first Message of an AMS of ours may go on the wire right now.
//
// The two roles wait on different things. A Sink waits for a signal — the
// Source's Rp must read SinkTxOk (§7.2). A Source waits for a clock — it has to
// hold its own Rp at SinkTxNG for tSinkTx first, so the Sink has time to notice
// and stop talking (§7.31.13.1). Which is why the Source branch can only ever
// return true once a request has been parked: parking is what drops Rp.
static bool pe_ams_start_allowed(const UcsiPpm* ppm) {
    if(!ppm->tc_role_is_src) return ucsi_ppm_tc_sink_tx_allowed(ppm);

    // Outside idle-with-a-contract Rp is not a collision-avoidance signal at
    // all, so there is nothing to wait for.
    if(ppm->pe_state != (int)UcsiPpmPeSrcReady) return true;
    if(ppm->prl_our_spec_rev < UCSI_PPM_SPEC_REV_3_0) return true;

    if(ppm->pe_deferred_ams == (uint8_t)PeDeferredAmsNone) return false;
    const uint32_t waited =
        (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_deferred_ams_at_ms);
    return waited >= UCSI_PPM_PE_SINK_TX_MS;
}

// Parks the first Message of an AMS of ours until we are allowed to send it.
//
// The gate has to sit in front of the whole initiator, not in the transmit
// path: every one of these moves PE into a WaitFor* state and starts the
// SenderResponseTimer, so a message merely held back in the PRL queue would be
// declared lost and escalate to a Hard Reset while it was still waiting. Here
// nothing has been sent and no timer is running, which is exactly what
// PRL_Tx_Snk_Start_of_AMS and PRL_Tx_Src_Pending describe (Figures 9.8/9.9).
//
// Reports Ok: the request is accepted and will go out. Callers complete their
// UCSI command on send today, so this is not visible to the OPM.
static UcsiPpmStatus pe_defer_ams(UcsiPpm* ppm, PeDeferredAms kind, uint16_t current_ma, bool to_dfp) {
    ppm->pe_deferred_ams = (uint8_t)kind;
    ppm->pe_deferred_ams_current_ma = current_ma;
    ppm->pe_deferred_ams_to_dfp = to_dfp;
    ppm->pe_deferred_ams_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    UCSI_LOG_I(ppm, "%s parked until sink tx is ok", pe_deferred_ams_name(kind));
    // As a Source this is the step that claims the bus: Rp drops to SinkTxNG
    // now, and the tSinkTx we are about to wait out is measured from here.
    ucsi_ppm_tc_update_source_rp(ppm);
    return UcsiPpmStatusOk;
}

// Replays a parked AMS. Called from the tick: as a Sink that means the BC_LVL
// interrupt carrying the Source's Rp back to SinkTxOk, as a Source the
// tSinkTx wakeup.
static void pe_run_deferred_ams(UcsiPpm* ppm) {
    const PeDeferredAms kind = (PeDeferredAms)ppm->pe_deferred_ams;
    if(kind == PeDeferredAmsNone) {
        // Nothing of the OPM's waiting: a capability query of ours goes, or
        // is parked, from Ready with a contract (docs/policy-engine.md §5).
        if(ppm->pe_explicit_contract && pe_in_ready(ppm) && pe_partner_query_next(ppm) != 0u) {
            (void)pe_query_partner_caps(ppm);
        }
        return;
    }

    // Parked from Ready, or from a swap of ours the Source interrupted with
    // Source_Capabilities, or by a command that found an AMS in flight: the
    // replay waits for Ready. The initiators below refuse any other state,
    // and the record would be lost to that refusal. The give-up window and
    // tSinkTx count from Ready, not from the command.
    if(!pe_in_ready(ppm)) {
        ppm->pe_deferred_ams_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
        return;
    }

    if(!pe_ams_start_allowed(ppm)) {
        // Sink-side only in practice: the Source's own wait always ends.
        const uint32_t waited =
            (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_deferred_ams_at_ms);
        if(waited >= UCSI_PPM_PE_SINK_TX_WAIT_MS) {
            // The Source never released the bus: a CC communication failure,
            // not a refusal by the partner. Named in the log because the
            // symptom is otherwise mute: a source that holds Rp at 1.5 A for
            // the whole connection (docs/policy-engine.md §6) leaves the
            // partner's list in GET_PDOS empty, same as a partner with none.
            UCSI_LOG_W(ppm, "source held Rp at 1.5 A (SinkTxNG) for %u ms, our AMS cannot start", (unsigned)waited);
            pe_drop_deferred_ams(ppm, "sink tx never became ok");
        }
        return;
    }

    // Replayed before the record is cleared, not after: on the Source path
    // pe_ams_start_allowed reads pe_deferred_ams_at_ms to know tSinkTx has
    // elapsed, so it has to still be there when the initiator consults it. The
    // initiator cannot park itself again — the predicate it is about to call
    // just returned true.
    UcsiPpmStatus status = UcsiPpmStatusOk;
    switch(kind) {
    case PeDeferredAmsRenegotiate:
        status = ucsi_ppm_pe_request_renegotiate(ppm, ppm->pe_deferred_ams_current_ma);
        break;
    case PeDeferredAmsDrSwap:
        status = ucsi_ppm_pe_request_dr_swap(ppm, ppm->pe_deferred_ams_to_dfp);
        break;
    case PeDeferredAmsPrSwapToSource:
        status = ucsi_ppm_pe_request_pr_swap_to_source(ppm);
        break;
    case PeDeferredAmsPrSwapToSink:
        status = ucsi_ppm_pe_request_pr_swap_to_sink(ppm);
        break;
    case PeDeferredAmsRequestRetry:
        status = pe_snk_retry_request(ppm);
        break;
    case PeDeferredAmsSrcCaps:
        status = pe_src_readvertise(ppm);
        break;
    case PeDeferredAmsSnkReselect:
        status = ucsi_ppm_pe_snk_caps_changed(ppm);
        break;
    case PeDeferredAmsPartnerCaps:
        status = pe_query_partner_caps(ppm);
        break;
    case PeDeferredAmsNone:
        break;
    }
    // Losing the race is normal: the partner may have renegotiated or detached
    // while we waited, so the preconditions we checked on the way in are gone.
    // The OPM is told all the same (docs/ucsi-commands.md §5).
    if(status != UcsiPpmStatusOk) {
        UCSI_LOG_I(ppm, "parked %s no longer applies: %d", pe_deferred_ams_name(kind), (int)status);
        pe_drop_deferred_ams(ppm, "no longer applies");
    }
    ppm->pe_deferred_ams = (uint8_t)PeDeferredAmsNone;
}

// The list of the partner's still to ask for (docs/policy-engine.md §5):
// its Sink_Capabilities first, in either role; then, as a source, its
// Source_Capabilities when its sink PDO says Dual-Role Power. 0 when none.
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
// (§9.2.20.9.1), PE_DR_SRC_Get_Source_Cap (§9.2.20.7.1): an AMS of ours from
// Ready, gated like the swaps. Each list is asked for once: the answer fills
// it, a refusal or silence leaves it empty, and the OPM hears nothing of
// either.
static UcsiPpmStatus pe_query_partner_caps(UcsiPpm* ppm) {
    const uint8_t type = pe_partner_query_next(ppm);
    if(type == 0u || !ppm->pe_explicit_contract) {
        return UcsiPpmStatusInvalidArg;
    }
    if(!pe_in_ready(ppm) || !pe_ams_start_allowed(ppm)) {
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
    ucsi_ppm_prl_flush_tx(ppm);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_pe_request_renegotiate(UcsiPpm* ppm, uint16_t operating_current_ma) {
    // Only sink-side, only with a live explicit contract — otherwise we'd
    // have nothing to renegotiate against. An AMS in flight inside the
    // contract parks the request (docs/ucsi-commands.md §5).
    if(!ppm->pe_explicit_contract || ppm->tc_role_is_src) return UcsiPpmStatusInvalidArg;
    if(ppm->pe_received_pdo_count == 0u || ppm->pe_contract_pdo_index == 0u) {
        return UcsiPpmStatusInvalidArg;
    }
    const uint8_t pos = ppm->pe_contract_pdo_index;
    if(pos > ppm->pe_received_pdo_count) return UcsiPpmStatusInvalidArg;

    const uint32_t pdo = ppm->pe_received_pdos[pos - 1u];
    if(!pdo_is_fixed(pdo)) return UcsiPpmStatusInvalidArg;

    if(!pe_in_ready(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsRenegotiate, operating_current_ma, false);
    }
    ppm->pe_ams_opm = true;

    // Clamp to advertised max so we never request more than the source offers.
    const uint16_t max_ma = pdo_fixed_current_ma(pdo);
    const uint16_t req_ma = operating_current_ma > max_ma ? max_ma : operating_current_ma;

    const uint32_t rdo = pe_build_rdo(pos, req_ma, true);
    if(!pe_transmit_request(ppm, rdo)) {
        pe_to_error(ppm);
        return UcsiPpmStatusHalError;
    }
    // We start this exchange rather than answer one, so there is no receive in
    // progress to wait for: the message goes out before we return, and the
    // SenderResponseTimer just armed measures from the wire, not from a queue.
    ucsi_ppm_prl_flush_tx(ppm);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_pe_request_dr_swap(UcsiPpm* ppm, bool to_dfp) {
    if(ppm->pe_data_role_is_dfp == to_dfp) {
        // Already in the requested role: nothing to send, contract or not
        // (docs/ucsi-commands.md §7 SET_UOR).
        return UcsiPpmStatusOk;
    }
    if(!ppm->pe_explicit_contract) return UcsiPpmStatusInvalidArg;
    if(!pe_in_ready(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsDrSwap, 0u, to_dfp);
    }
    ppm->pe_ams_opm = true;
    if(!pe_send_control_first(ppm, PD_MSG_TYPE_DR_SWAP)) {
        return UcsiPpmStatusHalError;
    }
    pe_set_state(ppm, (int)UcsiPpmPeWaitForDrSwapResponse);
    pe_arm_timer(ppm);
    ucsi_ppm_prl_flush_tx(ppm);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_source(UcsiPpm* ppm) {
    // Only sink-to-source is wired in v1. Source-to-sink would mirror the
    // protocol but with us turning VBUS off first — needs more careful PSU
    // teardown ordering.
    if(!ppm->pe_explicit_contract || ppm->tc_role_is_src) return UcsiPpmStatusInvalidArg;
    if(!pe_in_ready(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsPrSwapToSource, 0u, false);
    }
    ppm->pe_ams_opm = true;
    if(!pe_send_control_first(ppm, PD_MSG_TYPE_PR_SWAP)) {
        return UcsiPpmStatusHalError;
    }
    pe_set_state(ppm, (int)UcsiPpmPePrSwapSnkSendSwap);
    pe_arm_timer(ppm);
    ucsi_ppm_prl_flush_tx(ppm);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_sink(UcsiPpm* ppm) {
    if(!ppm->pe_explicit_contract || !ppm->tc_role_is_src) return UcsiPpmStatusInvalidArg;
    if(!pe_in_ready(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsPrSwapToSink, 0u, false);
    }
    ppm->pe_ams_opm = true;
    if(!pe_send_control_first(ppm, PD_MSG_TYPE_PR_SWAP)) {
        return UcsiPpmStatusHalError;
    }
    pe_set_state(ppm, (int)UcsiPpmPePrSwapSrcSendSwap);
    pe_arm_timer(ppm);
    ucsi_ppm_prl_flush_tx(ppm);
    return UcsiPpmStatusOk;
}

// Re-sends Source_Capabilities from PE_SRC_Ready: PE_SRC_Send_Capabilities
// with an Explicit Contract behind it, which is a different animal from the
// one at attach. The Sink owes a Request within tSenderResponse and a miss
// — or a frame the partner never acknowledges — is a Hard Reset (PD R3.2
// §8.3.3.2.3), not another advertisement; the old contract is what is lost.
static UcsiPpmStatus pe_src_readvertise(UcsiPpm* ppm) {
    if(!ppm->pe_explicit_contract || !ppm->tc_role_is_src) return UcsiPpmStatusInvalidArg;
    if(!pe_in_ready(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsSrcCaps, 0u, false);
    }
    ppm->pe_ams_opm = true;
    if(!pe_src_send_caps(ppm, true)) {
        return UcsiPpmStatusHalError;
    }
    pe_set_state(ppm, (int)UcsiPpmPeSrcReadvertise);
    pe_arm_timer(ppm);
    ucsi_ppm_prl_flush_tx(ppm);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_pe_src_set_power_level(UcsiPpm* ppm, uint32_t max_power_mw, uint16_t max_current_ma) {
    if(!ppm->pe_explicit_contract || !ppm->tc_role_is_src) return UcsiPpmStatusInvalidArg;

    UcsiPpmPdoList before;
    (void)pe_src_advertised_caps(ppm, &before);
    const uint32_t old_power_mw = ppm->pe_src_max_power_mw;
    const uint16_t old_current_ma = ppm->pe_src_max_current_ma;
    ppm->pe_src_max_power_mw = max_power_mw;
    ppm->pe_src_max_current_ma = max_current_ma;

    UcsiPpmPdoList after;
    if(!pe_src_advertised_caps(ppm, &after)) {
        UCSI_LOG_W(ppm, "power level %lu mW / %u mA leaves no 5 V pdo, refused", (unsigned long)max_power_mw, (unsigned)max_current_ma);
        ppm->pe_src_max_power_mw = old_power_mw;
        ppm->pe_src_max_current_ma = old_current_ma;
        return UcsiPpmStatusInvalidConfig;
    }
    if(after.count == before.count && memcmp(after.pdos, before.pdos, sizeof(uint32_t) * after.count) == 0) {
        // The contract was negotiated on exactly this list already; the
        // UCSI command renegotiates only when there is something to change.
        UCSI_LOG_I(ppm, "power level %lu mW / %u mA changes nothing advertised", (unsigned long)max_power_mw, (unsigned)max_current_ma);
        return UcsiPpmStatusOk;
    }
    UCSI_LOG_I(ppm, "power level %lu mW / %u mA: %u of %u pdos stay, re-advertising", (unsigned long)max_power_mw, (unsigned)max_current_ma, (unsigned)after.count, (unsigned)ppm->config.source_caps.count);
    return pe_src_readvertise(ppm);
}

UcsiPpmStatus ucsi_ppm_pe_src_caps_changed(UcsiPpm* ppm) {
    // SET_PDOS cancels what SET_POWER_LEVEL did (docs/ucsi-commands.md §7): the caps
    // were cut from a list that no longer exists.
    ppm->pe_src_max_power_mw = 0u;
    ppm->pe_src_max_current_ma = 0u;
    if(ppm->pe_src_wait_new_caps) {
        // PE_SRC_Wait_New_Capabilities -> PE_SRC_Send_Capabilities (PD R3.2
        // §9.2.3.13): the new list goes out at once, as the first one did.
        UCSI_LOG_I(ppm, "source caps replaced, %u pdos, advertising again", (unsigned)ppm->config.source_caps.count);
        ppm->pe_src_caps_acked = false;
        ppm->pe_caps_counter = 0u;
        if(!pe_src_send_caps(ppm, true)) {
            return UcsiPpmStatusHalError;
        }
        ppm->pe_caps_counter = 1u;
        pe_arm_timer(ppm);
        ucsi_ppm_prl_flush_tx(ppm);
        return UcsiPpmStatusOk;
    }
    if(!ppm->pe_explicit_contract || !ppm->tc_role_is_src) {
        return UcsiPpmStatusOk;
    }
    UCSI_LOG_I(ppm, "source caps replaced, %u pdos, re-advertising", (unsigned)ppm->config.source_caps.count);
    return pe_src_readvertise(ppm);
}

UcsiPpmStatus ucsi_ppm_pe_snk_caps_changed(UcsiPpm* ppm) {
    if(!ppm->pe_explicit_contract || ppm->tc_role_is_src) {
        return UcsiPpmStatusOk;
    }
    if(ppm->pe_received_pdo_count == 0u) {
        return UcsiPpmStatusOk;
    }

    uint16_t current_ma = 0u;
    const uint8_t pos = pe_select_pdo(ppm, &current_ma);
    if(pos == 0u) {
        return UcsiPpmStatusOk;
    }
    const uint32_t rdo = pe_build_rdo(pos, current_ma, true);
    if(rdo == ppm->pe_contract_rdo) {
        UCSI_LOG_I(ppm, "sink caps replaced, the contract still fits");
        return UcsiPpmStatusOk;
    }
    if(!pe_in_ready(ppm) || !pe_ams_start_allowed(ppm)) {
        return pe_defer_ams(ppm, PeDeferredAmsSnkReselect, 0u, false);
    }
    ppm->pe_ams_opm = true;
    UCSI_LOG_I(ppm, "sink caps replaced, requesting pdo%u at %u mA", (unsigned)pos, (unsigned)current_ma);
    if(!pe_transmit_request(ppm, rdo)) {
        pe_to_error(ppm);
        return UcsiPpmStatusHalError;
    }
    ucsi_ppm_prl_flush_tx(ppm);
    return UcsiPpmStatusOk;
}

// True while a PR_Swap is mid-flight — used by TC to suppress the AttachedSnk
// "VBUS dropped → detach" path, since during PR_Swap VBUS is deliberately
// taken down as part of the protocol, by the partner or by us.
bool ucsi_ppm_pe_pr_swap_in_progress(const UcsiPpm* ppm) {
    return ppm->pe_state == (int)UcsiPpmPePrSwapSnkSendSwap ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSnkWaitForSourceOff ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSnkSourceOn ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcSendSwap ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcTransitionToOff ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcAssertRd ||
           ppm->pe_state == (int)UcsiPpmPePrSwapSrcWaitSourceOn;
}

void ucsi_ppm_pe_handle_phy_event(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    switch(event->kind) {
    case UcsiPpmPhyEventHardResetSent:
        // Our Hard Reset just completed BMC transmission. Counter was
        // already incremented in pe_request_hard_reset.
        if(ppm->pe_state == (int)UcsiPpmPePendingHardResetSent) {
            pe_restart_after_reset(ppm, true);
        }
        break;
    case UcsiPpmPhyEventHardResetRx:
        // Partner-initiated Hard Reset. Don't bump our counter (we didn't
        // send it); just restart the flow.
        if(ppm->pe_state != (int)UcsiPpmPeStateIdle && ppm->pe_state != (int)UcsiPpmPeStateError) {
            pe_restart_after_reset(ppm, true);
        }
        break;
    case UcsiPpmPhyEventTxSuccess:
        // SenderResponseTimer runs from the GoodCRC of our frame (PD R3.2
        // §6.6.2), and the frame left the slot later than PE queued it: PRL
        // holds it behind a verdict, a receive, a write the chip refused.
        // The timer was armed at the queueing so a frame that never gets a
        // verdict still times out; this moves its start to where the spec
        // puts it. Only the states that wait for an answer to our frame —
        // a PS_RDY or a VBUS the partner owes on its own clock is not moved.
        switch(ppm->pe_state) {
        case(int)UcsiPpmPeSnkWaitForAccept:
        case(int)UcsiPpmPeWaitForSoftResetAccept:
        case(int)UcsiPpmPeWaitForDrSwapResponse:
        case(int)UcsiPpmPePrSwapSnkSendSwap:
        case(int)UcsiPpmPePrSwapSrcSendSwap:
        case(int)UcsiPpmPeSrcReadvertise:
        case(int)UcsiPpmPeWaitForPartnerSinkCaps:
        case(int)UcsiPpmPeWaitForPartnerSourceCaps:
            // The partner has our message: the AMS is under way.
            ppm->pe_ams_started = true;
            pe_arm_timer(ppm);
            break;
        case(int)UcsiPpmPePrSwapSnkWaitForSourceOff: {
            // PSSourceOff runs from the GoodCRC of the Accept we sent to the
            // partner's PR_Swap (PD R3.2 §7.31.5.2); after an Accept we
            // received it was armed on the reception and nothing of ours
            // is in flight here but a GoodCRC.
            const uint16_t header = ppm->prl_tx_inflight_msg.header;
            const bool accept = (header & 0x1Fu) == PD_MSG_TYPE_ACCEPT && ((header >> 12) & 0x07u) == 0u;
            if(accept) {
                pe_arm_timer(ppm);
            }
            break;
        }
        case(int)UcsiPpmPeSrcTransitionSupply:
            // The Accept's GoodCRC starts tSrcTransition (pe_src_command_supply).
            if(!ppm->pe_src_accept_acked) {
                ppm->pe_src_accept_acked = true;
                ppm->pe_src_accept_acked_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
            }
            break;
        case(int)UcsiPpmPeSrcSendCapabilities: {
            // An acknowledged advertisement: the partner has a PD engine and
            // owes a Request within SenderResponse (docs/policy-engine.md §3).
            // Only the advertisement counts: the PS_RDY that ended a PR_Swap
            // into this state gets its GoodCRC here too, and a GoodCRC is for
            // the frame the protocol layer last put on the wire.
            const uint16_t header = ppm->prl_tx_inflight_msg.header;
            const bool caps = (header & 0x1Fu) == PD_MSG_TYPE_SOURCE_CAPS_DATA && ((header >> 12) & 0x07u) != 0u;
            if(!caps) break;
            ppm->pe_src_caps_acked = true;
            pe_arm_timer(ppm);
            break;
        }
        default:
            break;
        }
        break;
    case UcsiPpmPhyEventTxRetryFail:
        // PD R3.0 §6.7.1: TX retry exhausted → escalate. From an active
        // contract or mid-negotiation, the first step is Soft Reset; if the
        // failure happens during Soft Reset itself, go straight to Hard Reset.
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
            // The PS_RDY that ended a PR_Swap into this state draws its
            // verdict here: unacknowledged, it is Error Recovery (PD R3.2
            // §9.2.20.4.6), the partner does not know we source now.
            const uint16_t header = ppm->prl_tx_inflight_msg.header;
            if((header & 0x1Fu) == PD_MSG_TYPE_PS_RDY && ((header >> 12) & 0x07u) == 0u) {
                pe_error_recovery(ppm, "ps_rdy not acknowledged");
                break;
            }
            // PD R3.0 §8.3.3.2.3: no GoodCRC for Source_Capabilities is a
            // Protocol Error that sends PE_SRC_Send_Capabilities back to
            // PE_SRC_Discovery — retry the advertisement, do not reset. A
            // partner that never answers has no PD state to resynchronise, so
            // Soft_Reset draws another retry-fail and the escalation runs away
            // to Hard Reset and Error against a device that is merely not PD.
            // The nCapsCount retry in ucsi_ppm_pe_tick owns the outcome.
            ppm->pe_src_caps_acked = false;
            pe_arm_timer(ppm);
            break;
        }
        case(int)UcsiPpmPeWaitForSoftResetAccept:
            pe_request_hard_reset(ppm);
            break;
        case(int)UcsiPpmPeSrcReadvertise:
            // Unacknowledged inside a contract: the pair is Connected, and
            // PD R3.2 §7.1 makes that a Soft_Reset, unlike the first
            // advertisement (nothing to reset yet) and unlike a Request that
            // never comes (SenderResponse, a Hard Reset).
            pe_request_soft_reset(ppm);
            break;
        case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
            // Our PS_RDY, the one that hands the supply over, never
            // acknowledged: PD R3.2 §9.2.20.3.6 wants Error Recovery, not a
            // reset of a session whose power direction is now undefined.
            pe_error_recovery(ppm, "ps_rdy not acknowledged");
            break;
        case(int)UcsiPpmPePrSwapSnkSendSwap:
        case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
        case(int)UcsiPpmPePrSwapSnkSourceOn:
        case(int)UcsiPpmPePrSwapSrcSendSwap:
        case(int)UcsiPpmPePrSwapSrcTransitionToOff:
        case(int)UcsiPpmPePrSwapSrcAssertRd:
            // A frame lost at any other step of a PR_Swap: the two sides no
            // longer agree on who sources, and only a Hard Reset settles that
            // (docs/policy-engine.md §7). Waiting for the state's timer
            // would only delay the same outcome.
            pe_request_hard_reset(ppm);
            break;
        default:
            // Idle / WaitForCapabilities / PendingHardResetSent / Error —
            // either nothing was in flight, or recovery is already running.
            break;
        }
        break;
    default:
        break;
    }
}

void ucsi_ppm_pe_on_tx_retried(UcsiPpm* ppm) {
    switch(ppm->pe_state) {
    // SenderResponseTimer: runs from our message to the partner's reply.
    case(int)UcsiPpmPeSnkWaitForAccept:
    case(int)UcsiPpmPeWaitForSoftResetAccept:
    case(int)UcsiPpmPeWaitForDrSwapResponse:
    case(int)UcsiPpmPePrSwapSnkSendSwap:
    case(int)UcsiPpmPePrSwapSrcSendSwap:
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
    // PSSourceOnTimer: runs from our PS_RDY to the partner's.
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
    // PSTransitionTimer, source side: runs from the Accept we sent.
    case(int)UcsiPpmPeSrcTransitionSupply:
    // tTypeCSendSourceCap: spacing between advertisements, so from the one
    // that actually went out.
    case(int)UcsiPpmPeSrcSendCapabilities:
    case(int)UcsiPpmPeSrcReadvertise:
        pe_arm_timer(ppm);
        break;
    default:
        // The other timed states wait on something the partner does on its
        // own clock (PS_RDY after its Accept, VBUS after PR_Swap), not on an
        // answer to the retried frame.
        break;
    }
}

void ucsi_ppm_pe_tick(UcsiPpm* ppm) {
    // Orthogonal to pe_state: a parked AMS is only ever armed from *Ready, and
    // replaying it moves us out of Ready, so this runs before the switch.
    pe_run_deferred_ams(ppm);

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

    switch(ppm->pe_state) {
    case(int)UcsiPpmPeSnkWaitForCapabilities:
        // Nothing left to wait for once the partner is known to be Type-C
        // only; we stay here passively in case it ever starts talking PD.
        if(ppm->pe_typec_only) break;
        // No VBUS, no advertisement to wait for: this is PE_SNK_Discovery.
        // The timer resumes from ucsi_ppm_pe_on_vbus_recovered; if VBUS never
        // returns TC declares the detach after tSrcRecover.
        if(ppm->tc_vbus_lost) break;
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SINK_WAIT_CAP_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPeSnkWaitForAccept:
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPePendingHardResetSent:
        if(pe_timer_expired(ppm, UCSI_PPM_PE_HARD_RESET_COMPLETE_MS)) {
            // The chip owes us I_HARDSENT and is not paying. Whether the
            // pattern went out is unknowable from here; what is known is
            // that waiting longer gets nothing. Take the path the event
            // would have taken, in the order the PHY fan-out uses: TC
            // rebuilds the chip (a SW_RESET, which also recovers a chip
            // left with half-written registers by failed transactions),
            // PRL flushes, PE restarts. Counted as the Hard Reset it was.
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
    case(int)UcsiPpmPeSnkReady:
        // SinkRequestTimer: the Request a Wait put off goes out again.
        if(ppm->pe_snk_request_retry_pending && pe_timer_expired(ppm, UCSI_PPM_PE_SINK_REQUEST_MS)) {
            ppm->pe_snk_request_retry_pending = false;
            (void)pe_snk_retry_request(ppm);
        }
        break;
    case(int)UcsiPpmPeWaitForSoftResetAccept:
        // SenderResponseTimer also gates Soft_Reset Accept (PD §8.3.3.4).
        // No Accept in time → Hard Reset.
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPeWaitForDrSwapResponse:
        // Same SenderResponseTimer (§6.6.2). On timeout PD §8.3.3.8 takes
        // the initiator to PE_*_Hard_Reset.
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPePrSwapSnkSendSwap:
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        // No answer within SenderResponse: back to Ready, the list stays
        // empty (PD R3.2 §9.2.3.12, §9.2.20.7.1, §9.2.20.9.1), no reset.
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS)) {
            UCSI_LOG_I(ppm, "partner's caps not answered");
            pe_partner_query_done(ppm);
        }
        break;
    case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
        // The partner has tPSSourceOff to drop its VBUS and say so with
        // PS_RDY. Past it the swap is half done and nobody knows who sources:
        // Error Recovery (PD R3.2 §9.2.20.4.4), not a Hard Reset.
        if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_SOURCE_OFF_MS)) {
            pe_error_recovery(ppm, "partner's vbus not off within tPSSourceOff");
        }
        break;
    case(int)UcsiPpmPePrSwapSnkSourceOn: {
        // Wait for VBUSOK AND a settle window. The FUSB302 ends up in a
        // half-broken state after the sink→source SWITCHES0 flip — it
        // ACKs the address but NACKs FIFOS data writes. A full PD_RESET
        // alone wasn't enough; we need to wait for OTG ramp + chip to
        // re-acquire BMC framer state.
        bool vbus_ok = false;
        const uint32_t elapsed_ms =
            (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_timer_start_ms);
        const bool ready = elapsed_ms >= UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS &&
                           ucsi_ppm_phy_read_vbusok(ppm, &vbus_ok) == UcsiPpmStatusOk &&
                           vbus_ok;
        if(ready) {
            // Minimal post-PR_Swap re-arm: chip was in sink mode with AUTO_CRC
            // working, we only need to flip SWITCHES1.POWER_ROLE so any
            // auto-CRC the chip emits matches our new source role. The
            // termination flip already happened on PS_RDY (set_source_termination
            // covers SWITCHES0 + TX_CC in SWITCHES1). Avoid SW_RESET — it
            // tears down the working TX path and the chip NACKs the next
            // FIFOS push for reasons we don't fully understand (datasheet
            // doesn't spell out the post-reset TX prerequisites).
            // tc_role_is_src already flipped when the partner's PS_RDY arrived.
            pe_sync_phy_header_bits(ppm);
            if(!pe_send_control(ppm, PD_MSG_TYPE_PS_RDY)) {
                pe_request_hard_reset(ppm);
                break;
            }
            // Do NOT push Source_Capabilities right after PS_RDY — the
            // FUSB302 BMC modulator is still serialising PS_RDY (~330 µs)
            // and NACKs the very next FIFOS push. Move to SrcSendCapabilities
            // with caps_counter=0 and let its 150 ms tick fire the first
            // caps transmission, by which point I_TXSENT for PS_RDY has long
            // since landed.
            ppm->pe_caps_counter = 0u;
            // Whatever the acknowledgement flag says is about an earlier
            // advertisement, from before the swap; this state has not sent
            // one yet. Left set, the PS_RDY's GoodCRC read as "acknowledged
            // and no Request" and a Hard Reset followed 30 ms later.
            ppm->pe_src_caps_acked = false;
            pe_set_state(ppm, (int)UcsiPpmPeSrcSendCapabilities);
            pe_arm_timer(ppm);
            // Not yet: Power Direction Changed goes out with the first contract
            // as a source. Raised here, the Linux ucsi driver read the status
            // back 5 ms later, found no PD contract, declared the swap failed
            // and reset the connector — seen on the bench.
            ppm->pe_pr_swap_notify_pending = true;
        } else if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_SOURCE_ON_MS)) {
            // Our supply did not bring VBUS up in time: the partner's
            // PSSourceOnTimer has it do Error Recovery, and so do we rather
            // than Hard Reset a session we cannot power.
            pe_error_recovery(ppm, "our vbus not up within tPSSourceOn");
        }
        break;
    }
    case(int)UcsiPpmPePrSwapSrcSendSwap:
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPeSrcReadvertise:
        // No Request to our re-advertisement within tSenderResponse: PD R3.2
        // §8.3.3.2.3, PE_SRC_Hard_Reset.
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS)) {
            pe_request_hard_reset(ppm);
        }
        break;
    case(int)UcsiPpmPePrSwapSrcTransitionToOff: {
        // PE_PRS_SRC_SNK_Transition_to_off: poll VBUS until it has drained to
        // vSafe0V, then assert Rd. The comparator reads VBUS through the
        // chip's divider, 420 mV per step, so "below 840 mV" is what we get.
        bool above = true;
        const bool drained = ucsi_ppm_tc_src_vbus_look(ppm, UCSI_PPM_PE_VSAFE0V_MV, &above) && !above;
        if(drained) {
            pe_pr_swap_src_discharge_done(ppm);
            pe_pr_swap_src_assert_rd(ppm);
        } else if(pe_timer_expired(ppm, UCSI_PPM_PE_SAFE0V_MS)) {
            // VBUS would not come down — something is holding it up, or the
            // partner is. We are still the source on paper, so put the supply
            // back before the Hard Reset restarts us as one; the partner's
            // PSSourceOffTimer gives up on the swap on its own.
            UCSI_LOG_W(ppm, "pr_swap: vbus did not reach vSafe0V in time");
            pe_pr_swap_src_discharge_done(ppm);
            ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, true);
            pe_request_hard_reset(ppm);
        }
        break;
    }
    case(int)UcsiPpmPePrSwapSrcAssertRd: {
        // Same settle window as the sink→source direction: the chip's TX path
        // is not to be trusted right after a SWITCHES0 flip.
        if(!pe_timer_expired(ppm, UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS)) break;
        // The partner's Rp through our Rd, now that the line has settled —
        // the sink current limit is derived from it until a contract exists.
        uint8_t bc_lvl = 0u;
        if(ucsi_ppm_phy_read_bc_lvl(ppm, &bc_lvl) == UcsiPpmStatusOk) {
            ppm->tc_last_bc_lvl = bc_lvl;
        }
        // PE_PRS_SRC_SNK_Wait_Source_on: PS_RDY on entry, then the partner has
        // tPSSourceOn to bring VBUS up and say so.
        if(!pe_send_control(ppm, PD_MSG_TYPE_PS_RDY)) {
            pe_request_hard_reset(ppm);
            break;
        }
        pe_set_state(ppm, (int)UcsiPpmPePrSwapSrcWaitSourceOn);
        pe_arm_timer(ppm);
        break;
    }
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
        // The partner never powered us: Error Recovery (PD R3.2 §9.2.20.3.6).
        // A Hard Reset would restart us as a sink on a partner that may not
        // know it is the source.
        if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_SOURCE_ON_MS)) {
            pe_error_recovery(ppm, "partner's vbus not on within tPSSourceOn");
        }
        break;
    case(int)UcsiPpmPeSrcTransitionSupply:
        pe_src_command_supply(ppm);
        pe_src_try_ps_rdy(ppm);
        if(ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply) break;
        if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_TRANSITION_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPeSnkWaitForPsRdy:
        if(pe_timer_expired(ppm, UCSI_PPM_PE_PS_TRANSITION_MS)) pe_request_hard_reset(ppm);
        break;
    case(int)UcsiPpmPeSrcSendCapabilities:
        // Resend Source_Capabilities periodically until partner replies with
        // a Request, capped at nCapsCount (partner is Type-C only after that).
        if(ppm->pe_typec_only) break;
        // PE_SRC_Wait_New_Capabilities has no timer (PD R3.2 §9.2.3.13).
        if(ppm->pe_src_wait_new_caps) {
            break;
        }
        if(ppm->pe_src_caps_acked) {
            // Acknowledged and still no Request: a PD engine that is wedged,
            // and the Hard Reset, with its VBUS cycle, is what brings it back
            // (PD R3.2 §8.3.3.2.3).
            if(pe_timer_expired(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS)) {
                UCSI_LOG_W(ppm, "no request to acknowledged source caps");
                pe_request_hard_reset(ppm);
            }
            break;
        }
        if(pe_timer_expired(ppm, UCSI_PPM_PE_SOURCE_CAP_MS)) {
            // Advertising without a supply behind it is worse than staying
            // quiet — the partner may write us off as broken. Wait it out
            // without spending a retry.
            bool vbus_ok = false;
            if(ucsi_ppm_phy_read_vbusok(ppm, &vbus_ok) != UcsiPpmStatusOk || !vbus_ok) {
                UCSI_LOG_I(ppm, "vbus not up yet, holding off source caps");
                pe_arm_timer(ppm);
                break;
            }
            if(ppm->pe_caps_counter >= UCSI_PPM_PE_CAPS_COUNT_MAX) {
                // PD R3.0 §8.3.3.2.4: nCapsCount advertisements with no
                // Request means the partner does not do PD, which is
                // PE_SRC_Disabled — VBUS stays up and Rp keeps advertising
                // Type-C current. Mirrors the sink's conclusion in
                // pe_request_hard_reset; Error would disown a working
                // connection to something as ordinary as a flash drive.
                UCSI_LOG_I(ppm, "partner is not PD capable, staying a type-c only source");
                ppm->pe_typec_only = true;
                pe_flush_pr_swap_notify(ppm);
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
            bool above = true;
            const bool drained = ucsi_ppm_tc_src_vbus_look(ppm, UCSI_PPM_PE_VSAFE0V_MV, &above) && !above;
            if(drained) {
                pe_src_recover_drained(ppm);
            } else if(pe_timer_expired(ppm, UCSI_PPM_PE_SAFE0V_MS)) {
                // Nothing more to do about VBUS that will not come down;
                // the partner's own recovery clock runs regardless.
                UCSI_LOG_W(ppm, "hard reset: vbus did not reach vSafe0V in time");
                pe_src_recover_drained(ppm);
            }
        } else if(pe_timer_expired(ppm, UCSI_PPM_PE_SRC_RECOVER_MS)) {
            pe_src_recover_done(ppm);
        }
        break;
    default:
        break;
    }
}

// Mirrors the ucsi_ppm_pe_tick switch: every state that checks a timer there
// reports the remaining time here. Keep the two in sync when adding states.
static uint32_t pe_state_timeout_ms(const UcsiPpm* ppm) {
    switch(ppm->pe_state) {
    case(int)UcsiPpmPeSnkWaitForCapabilities:
        if(ppm->pe_typec_only) return UCSI_PPM_NO_TIMEOUT;
        // Suspended while VBUS is down — TC's tSrcRecover is the deadline then.
        if(ppm->tc_vbus_lost) return UCSI_PPM_NO_TIMEOUT;
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SINK_WAIT_CAP_MS);
    case(int)UcsiPpmPeSnkWaitForAccept:
    case(int)UcsiPpmPeWaitForSoftResetAccept:
    case(int)UcsiPpmPeWaitForDrSwapResponse:
    case(int)UcsiPpmPePrSwapSnkSendSwap:
    case(int)UcsiPpmPeWaitForPartnerSinkCaps:
    case(int)UcsiPpmPeWaitForPartnerSourceCaps:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS);
    case(int)UcsiPpmPeSnkReady:
        if(!ppm->pe_snk_request_retry_pending) {
            return UCSI_PPM_NO_TIMEOUT;
        }
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SINK_REQUEST_MS);
    case(int)UcsiPpmPePrSwapSnkWaitForSourceOff:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_SOURCE_OFF_MS);
    case(int)UcsiPpmPePrSwapSnkSourceOn: {
        // tick polls VBUSOK over I2C in this state, so request short wakeups:
        // first until the settle window closes, then every SOURCE_ON_POLL
        // interval, never sleeping past the PSSourceOnTimer give-up.
        const uint32_t settle = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS);
        const uint32_t give_up = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_SOURCE_ON_MS);
        const uint32_t next = settle ? settle : UCSI_PPM_PE_SOURCE_ON_POLL_MS;
        return next < give_up ? next : give_up;
    }
    case(int)UcsiPpmPePrSwapSrcSendSwap:
    case(int)UcsiPpmPeSrcReadvertise:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SENDER_RESPONSE_MS);
    case(int)UcsiPpmPePrSwapSrcTransitionToOff: {
        // Polling VBUS over I2C, never sleeping past the tSafe0V give-up.
        const uint32_t give_up = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SAFE0V_MS);
        return UCSI_PPM_PE_SOURCE_OFF_POLL_MS < give_up ? UCSI_PPM_PE_SOURCE_OFF_POLL_MS : give_up;
    }
    case(int)UcsiPpmPePrSwapSrcAssertRd:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PR_SWAP_SRC_SETTLE_MS);
    case(int)UcsiPpmPePrSwapSrcWaitSourceOn:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_SOURCE_ON_MS);
    case(int)UcsiPpmPeSrcTransitionSupply: {
        const uint32_t give_up = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_TRANSITION_MS);
        if(!ppm->pe_src_supply_commanded) {
            // The verdict window on the Accept, then tSrcTransition from it.
            uint32_t wait = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_TX_VERDICT_MS);
            if(ppm->pe_src_accept_acked) {
                const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
                const uint32_t since = (uint32_t)(now - ppm->pe_src_accept_acked_at_ms);
                wait = since >= UCSI_PPM_PE_SRC_TRANSITION_MS ? 0u : UCSI_PPM_PE_SRC_TRANSITION_MS - since;
            }
            return wait < give_up ? wait : give_up;
        }
        if(!ppm->pe_src_supply_ready) return give_up;
        // Polling VBUS over I2C for the new voltage, never past the give-up.
        return UCSI_PPM_PE_VBUS_AT_POLL_MS < give_up ? UCSI_PPM_PE_VBUS_AT_POLL_MS : give_up;
    }
    case(int)UcsiPpmPeSnkWaitForPsRdy:
        return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_PS_TRANSITION_MS);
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
        if(ppm->pe_src_recover_drained) return pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SRC_RECOVER_MS);
        const uint32_t give_up = pe_timer_remaining_ms(ppm, UCSI_PPM_PE_SAFE0V_MS);
        return UCSI_PPM_PE_SOURCE_OFF_POLL_MS < give_up ? UCSI_PPM_PE_SOURCE_OFF_POLL_MS : give_up;
    }
    default:
        return UCSI_PPM_NO_TIMEOUT;
    }
}

uint32_t ucsi_ppm_pe_next_timeout_ms(const UcsiPpm* ppm) {
    uint32_t next = pe_state_timeout_ms(ppm);

    if(ppm->pe_chunk_pending) {
        const uint32_t waited = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_chunk_at_ms);
        const uint32_t remaining = waited >= UCSI_PPM_PE_CHUNKING_NOT_SUPPORTED_MS ? 0u : UCSI_PPM_PE_CHUNKING_NOT_SUPPORTED_MS - waited;
        if(remaining < next) {
            next = remaining;
        }
    }

    if(ppm->pe_deferred_ams != (uint8_t)PeDeferredAmsNone) {
        // As a Source this is the real release deadline: nothing else will wake
        // us when tSinkTx runs out. As a Sink the release comes from the BC_LVL
        // interrupt and this is only the give-up — which still has to be
        // reported, or a Source that goes quiet while holding SinkTxNG would
        // leave the request armed with nothing scheduled to retire it.
        const uint32_t window =
            ppm->tc_role_is_src ? UCSI_PPM_PE_SINK_TX_MS : UCSI_PPM_PE_SINK_TX_WAIT_MS;
        const uint32_t waited =
            (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->pe_deferred_ams_at_ms);
        const uint32_t remaining = waited >= window ? 0u : window - waited;
        if(remaining < next) next = remaining;
    }

    return next;
}
