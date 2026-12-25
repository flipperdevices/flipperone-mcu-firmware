#pragma once

// PD policy engine: docs/policy-engine.md.

#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_phy.h"

#ifdef __cplusplus
extern "C" {
#endif

// What each state waits for and on which timer: docs/policy-engine.md §1.
typedef enum {
    UcsiPpmPeStateIdle,
    UcsiPpmPeSnkWaitForCapabilities,
    UcsiPpmPeSnkWaitForAccept,
    UcsiPpmPeSnkWaitForPsRdy,
    UcsiPpmPeSnkReady,
    UcsiPpmPeSrcSendCapabilities,
    UcsiPpmPeSrcTransitionSupply,
    UcsiPpmPeSrcReady,
    UcsiPpmPeSrcReadvertise,
    UcsiPpmPeSrcRecover,
    UcsiPpmPePendingHardResetSent,
    UcsiPpmPeWaitForSoftResetAccept,
    UcsiPpmPeWaitForDrSwapResponse,
    UcsiPpmPeWaitForPartnerSinkCaps,
    UcsiPpmPeWaitForPartnerSourceCaps,
    // PR_Swap as a sink, ours or the partner's (PD R3.2 §9.2.20.4).
    UcsiPpmPePrSwapSnkSendSwap,
    UcsiPpmPePrSwapSnkWaitForSourceOff,
    UcsiPpmPePrSwapSnkSourceOn,
    // PR_Swap as a source, ours or the partner's (PD R3.2 §9.2.20.3).
    UcsiPpmPePrSwapSrcSendSwap,
    UcsiPpmPePrSwapSrcTransitionToOff,
    UcsiPpmPePrSwapSrcAssertRd,
    UcsiPpmPePrSwapSrcWaitSourceOn,
    UcsiPpmPeStateError,
} UcsiPpmPeState;

UcsiPpmStatus ucsi_ppm_pe_init(UcsiPpm* ppm);
UcsiPpmStatus ucsi_ppm_pe_reset(UcsiPpm* ppm);

void ucsi_ppm_pe_on_attach_snk(UcsiPpm* ppm);
void ucsi_ppm_pe_on_attach_src(UcsiPpm* ppm);

// The default data role for the power role: a source is DFP, a sink UFP (PD
// R3.2 §7.1.3). TC calls this before it writes the roles into the chip's
// auto-GoodCRC header.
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

// PR_Swap to source (docs/policy-engine.md §5). Ok with nothing sent when we
// already source; InvalidArg without a sink contract; Ok when parked (§6).
UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_source(UcsiPpm* ppm);

// PR_Swap to sink (docs/policy-engine.md §5). Ok with nothing sent when we
// already sink; InvalidArg without a source contract; Ok when parked (§6).
UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_sink(UcsiPpm* ppm);

// What PD lets us draw as a sink (docs/type-c.md §3): from an Accept to
// PS_RDY the transition's current; in a contract its terms; after a contract
// or transition ended with VBUS still up, the terms it held, until a new
// contract or VBUS going away. Each capped by our own sink list at its
// voltage. `voltage_mv` is 0 while VBUS is not known. False when PD sets no
// limit and Rp does.
bool ucsi_ppm_pe_sink_limits(const UcsiPpm* ppm, uint16_t* current_ma, uint16_t* voltage_mv);

// The source's VBUS went away under a sink, outside a PR_Swap. Held terms go
// with it; so does a contract no Hard Reset of ours accounts for.
void ucsi_ppm_pe_on_vbus_lost(UcsiPpm* ppm);

// True while a PR_Swap is mid-flight: TC must not take the partner's VBUS
// going off for a detach.
bool ucsi_ppm_pe_pr_swap_in_progress(const UcsiPpm* ppm);

// True in the stages of a PR_Swap where VBUS is off by agreement: from the
// Accept to the new source's PS_RDY. Before the Accept a loss of VBUS is a
// loss.
bool ucsi_ppm_pe_pr_swap_vbus_off_expected(const UcsiPpm* ppm);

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
// re-advertises under a source contract or, before one, from Ready when the
// partner already holds a list; otherwise the list serves the next
// advertisement. Ok also when nothing had to be sent.
UcsiPpmStatus ucsi_ppm_pe_src_caps_changed(UcsiPpm* ppm);

// The source list we advertise now: config.source_caps under the
// SET_POWER_LEVEL caps. False when no 5 V PDO is left.
bool ucsi_ppm_pe_src_advertised(const UcsiPpm* ppm, UcsiPpmPdoList* out);

// Drops the SET_POWER_LEVEL caps; nothing is sent.
void ucsi_ppm_pe_src_power_level_clear(UcsiPpm* ppm);

// What an OPM command asks of the port; a later one replaces an earlier one
// of the same kind.
typedef enum {
    UcsiPpmPeOpmRequestDataRole,
    UcsiPpmPeOpmRequestPowerRole,
    UcsiPpmPeOpmRequestSinkCurrent,
} UcsiPpmPeOpmRequest;

// A new OPM command of this kind drops a parked AMS of the same kind,
// quietly: the OPM replaced its own request (docs/ucsi-commands.md §5).
void ucsi_ppm_pe_opm_supersede(UcsiPpm* ppm, UcsiPpmPeOpmRequest request);

// The OPM is gone (PPM_RESET): nothing it asked for and we have not sent yet
// goes out, a parked AMS or a Request after a Wait. What the engine asked
// for itself stays, as does the contract.
void ucsi_ppm_pe_opm_reset(UcsiPpm* ppm);

// config.sink_caps was replaced (SET_PDOS). Under a sink contract picks again
// from the source's capabilities on record and Requests when the choice
// moved; otherwise the list serves the next negotiation.
UcsiPpmStatus ucsi_ppm_pe_snk_caps_changed(UcsiPpm* ppm);

// As a sink under a contract: Accept received for a Request at another
// voltage, PS_RDY not yet.
bool ucsi_ppm_pe_snk_voltage_in_transition(const UcsiPpm* ppm);

// Every deduplicated message from PRL; non-SOP ones are dropped.
void ucsi_ppm_pe_handle_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);

// PRL just put a frame on the wire that had collided earlier: the timer that
// measures the partner's answer to it restarts (docs/policy-engine.md §1).
void ucsi_ppm_pe_on_tx_retried(UcsiPpm* ppm);

// PRL is about to write a frame of ours, first try or retry: false holds it
// in the queue, to be asked again at the next send point. A source's PS_RDY
// is held until VBUS has been read in the window in this worker pass. A
// first message of ours is held at SinkTxNG.
bool ucsi_ppm_pe_tx_may_write(const UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);

// The end of a worker pass, after its last send point.
void ucsi_ppm_pe_pass_end(UcsiPpm* ppm);

// PRL had the chip take a frame of ours, first try or retry.
void ucsi_ppm_pe_on_tx_written(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);

// A frame the chip took did not go out: it collided. PRL either writes it
// again or gives up on it with a TxRetryFail.
void ucsi_ppm_pe_on_tx_unsent(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);

// PRL read the partner's message where the GoodCRC to a frame of ours was
// due, and that frame was not the first of an AMS of ours: the AMS under way
// is cut short, a Protocol Error (PD R3.2 §7.1.1). PE starts the reset the
// state calls for and returns true, and the partner's message is dropped;
// false when the state has nothing to reset, or when the message is the
// answer the state waits for (then the verdict was lost, not the frame).
bool ucsi_ppm_pe_on_tx_preempted(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);

// Type-C ErrorRecovery, the OPM told of an AMS of its own that ends with it.
void ucsi_ppm_pe_error_recovery(UcsiPpm* ppm, const char* why);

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
