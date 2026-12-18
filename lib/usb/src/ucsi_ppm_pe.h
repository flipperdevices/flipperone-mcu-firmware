#pragma once

// PD policy engine: docs/policy-engine.md.

#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_phy.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UcsiPpmPeStateIdle, // not attached or contract torn down
    UcsiPpmPeSnkWaitForCapabilities, // armed SinkWaitCapTimer
    UcsiPpmPeSnkWaitForAccept, // Request sent, armed SenderResponseTimer
    UcsiPpmPeSnkWaitForPsRdy, // Accept received, armed PSTransitionTimer
    UcsiPpmPeSnkReady, // explicit PD contract held (sink)
    UcsiPpmPeSrcSendCapabilities, // Source_Capabilities sent, awaiting Request
    UcsiPpmPeSrcTransitionSupply, // Request accepted, PSU ramping, armed PSTransitionTimer
    UcsiPpmPeSrcReady, // explicit PD contract held (source)
    UcsiPpmPeSrcReadvertise, // Source_Capabilities re-sent inside a contract, armed SenderResponseTimer
    UcsiPpmPeSrcRecover, // Hard Reset as source: VBUS off and drained, then tSrcRecover, then VBUS on
    UcsiPpmPePendingHardResetSent, // Hard Reset triggered, waiting for HARDSENT
    UcsiPpmPeWaitForSoftResetAccept, // Soft_Reset sent, armed SenderResponseTimer
    UcsiPpmPeWaitForDrSwapResponse, // DR_Swap sent, armed SenderResponseTimer
    // The partner's capabilities asked for inside a contract, armed
    // SenderResponseTimer (docs/policy-engine.md §5).
    UcsiPpmPeWaitForPartnerSinkCaps, // Get_Sink_Cap sent
    UcsiPpmPeWaitForPartnerSourceCaps, // Get_Source_Cap sent, as a source
    // PR_Swap we start as a sink (PD R3.2 §9.2.20.4).
    UcsiPpmPePrSwapSnkSendSwap, // PR_Swap sent, armed SenderResponseTimer
    UcsiPpmPePrSwapSnkWaitForSourceOff, // Accept received, armed PSSourceOffTimer
    UcsiPpmPePrSwapSnkSourceOn, // partner PS_RDY, OTG ramping, armed PSSourceOnTimer
    // PR_Swap as a source, ours or the partner's (PD R3.2 §9.2.20.3); after
    // SendSwap the two paths share the rest.
    UcsiPpmPePrSwapSrcSendSwap, // PR_Swap sent (we are source), armed SenderResponseTimer
    UcsiPpmPePrSwapSrcTransitionToOff, // swap agreed, our supply off, polling VBUS for vSafe0V
    UcsiPpmPePrSwapSrcAssertRd, // Rd asserted, chip settling before our PS_RDY
    UcsiPpmPePrSwapSrcWaitSourceOn, // our PS_RDY sent, waiting partner PS_RDY, armed PSSourceOnTimer
    UcsiPpmPeStateError, // terminal until detach (docs/policy-engine.md §7)
} UcsiPpmPeState;

UcsiPpmStatus ucsi_ppm_pe_init(UcsiPpm* ppm);
UcsiPpmStatus ucsi_ppm_pe_reset(UcsiPpm* ppm);

void ucsi_ppm_pe_on_attach_snk(UcsiPpm* ppm);
void ucsi_ppm_pe_on_attach_src(UcsiPpm* ppm);

// Puts the data role back at the default for the power role: a source is
// DFP, a sink UFP, as at attach and after a Hard Reset (PD R3.2 §7.1.3). TC
// calls this before it writes the roles into the chip's auto-GoodCRC header.
void ucsi_ppm_pe_data_role_to_default(UcsiPpm* ppm);
void ucsi_ppm_pe_on_detach(UcsiPpm* ppm);

// The product's supply has settled at the requested voltage and current
// (docs/integration.md §6). Counts only in SrcTransitionSupply.
void ucsi_ppm_pe_on_power_supply_ready(UcsiPpm* ppm);

// TC saw VBUS come back after a drop that was not a detach: the source's
// Hard Reset recovery. In SnkWaitForCapabilities SinkWaitCapTimer restarts
// from here, as PE_SNK_Discovery has it (PD R3.2 §9.2.4.2); while TC reports
// VBUS lost the timer does not run.
void ucsi_ppm_pe_on_vbus_recovered(UcsiPpm* ppm);

void ucsi_ppm_pe_handle_phy_event(UcsiPpm* ppm, const UcsiPpmPhyEvent* event);

// DR_Swap toward the partner (docs/policy-engine.md §5). Ok with nothing sent
// when `to_dfp` is already our data role; InvalidArg without a contract; Ok
// when parked (§6).
UcsiPpmStatus ucsi_ppm_pe_request_dr_swap(UcsiPpm* ppm, bool to_dfp);

// PR_Swap to source (docs/policy-engine.md §5). InvalidArg without a sink
// contract; Ok when parked (§6).
UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_source(UcsiPpm* ppm);

// PR_Swap to sink (docs/policy-engine.md §5). InvalidArg without a source
// contract; Ok when parked (§6).
UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_sink(UcsiPpm* ppm);

// True while a PR_Swap is mid-flight: TC must not take the partner's VBUS
// going off for a detach.
bool ucsi_ppm_pe_pr_swap_in_progress(const UcsiPpm* ppm);

// True while an explicit contract is in force (docs/ucsi-commands.md,
// Terms), an AMS in flight inside it included.
bool ucsi_ppm_pe_has_contract(const UcsiPpm* ppm);

// True while an AMS we initiated is still ours to finish, a parked one
// included. TC holds the source's Rp at SinkTxNG meanwhile
// (ucsi_ppm_tc_update_source_rp).
bool ucsi_ppm_pe_src_ams_in_progress(const UcsiPpm* ppm);

// Requests the sink contract's PDO again at a different operating current,
// clamped to the PDO's (SET_POWER_LEVEL as a sink). InvalidArg without a sink
// contract on a Fixed PDO; Ok when parked.
UcsiPpmStatus ucsi_ppm_pe_request_renegotiate(UcsiPpm* ppm, uint16_t operating_current_ma);

// Caps what we advertise as a source and re-advertises (SET_POWER_LEVEL as a
// source). max_current_ma trims a Fixed PDO's current, max_power_mw drops a
// PDO still above it; 0 for either means no cap. The caps hold until detach
// (docs/policy-engine.md §3). InvalidArg without a source contract,
// InvalidConfig when the 5 V PDO itself would not fit (nothing changes then),
// Ok when the advertisement is out or parked, or when the caps change nothing.
UcsiPpmStatus ucsi_ppm_pe_src_set_power_level(UcsiPpm* ppm, uint32_t max_power_mw, uint16_t max_current_ma);

// config.source_caps was replaced (SET_PDOS). Drops the SET_POWER_LEVEL caps
// and advertises the new list at once in PE_SRC_Wait_New_Capabilities, or
// re-advertises under a source contract; otherwise the list serves the next
// advertisement. Ok also when nothing had to be sent.
UcsiPpmStatus ucsi_ppm_pe_src_caps_changed(UcsiPpm* ppm);

// config.sink_caps was replaced (SET_PDOS). Under a sink contract picks again
// from the source's capabilities on record and Requests when the choice
// moved; otherwise the list serves the next negotiation.
UcsiPpmStatus ucsi_ppm_pe_snk_caps_changed(UcsiPpm* ppm);

// Every deduplicated message from PRL; non-SOP ones are dropped.
void ucsi_ppm_pe_handle_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);

// PRL just put a frame on the wire that had collided earlier. In the states
// whose timer measures the partner's answer to that frame (SenderResponse,
// PSTransition) the timer restarts: it was armed when the frame was first
// handed over, and the partner only now has something to answer.
void ucsi_ppm_pe_on_tx_retried(UcsiPpm* ppm);

// PRL read the partner's message where the GoodCRC to a frame of ours was
// due, and that frame was not the first of an AMS of ours: the AMS under way
// is cut short, a Protocol Error (PD R3.2 §7.1.1). PE starts the reset the
// state calls for and returns true, and the partner's message is dropped;
// false when the state has nothing to reset, or when the message is the
// answer the state waits for (then the verdict was lost, not the frame).
bool ucsi_ppm_pe_on_tx_preempted(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);
// Whether a received message is the one the state waits for in answer to the
// frame in flight: with it in hand that frame was delivered, whatever became
// of its verdict.
bool ucsi_ppm_pe_tx_answered_by(const UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);

// Called from ucsi_ppm_tick after the TC tick.
void ucsi_ppm_pe_tick(UcsiPpm* ppm);

// Milliseconds to the next PE deadline, or UCSI_PPM_NO_TIMEOUT.
uint32_t ucsi_ppm_pe_next_timeout_ms(const UcsiPpm* ppm);

#ifdef __cplusplus
}
#endif
