#pragma once

// L3 PE (Policy Engine) — PD R3.0 §8 state machines for the connector.
// Sink and Source contract paths, DR_Swap and PR_Swap in both directions
// (initiator and responder), Soft/Hard Reset orchestration, SinkTx
// collision avoidance. VCONN_Swap is Rejected: we never source VCONN.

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
    // The partner's capabilities asked for inside a contract (PD R3.2
    // §9.2.3.12 PE_SRC_Get_Sink_Cap, §9.2.20.9.1 PE_DR_SNK_Get_Sink_Cap,
    // §9.2.20.7.1 PE_DR_SRC_Get_Source_Cap), armed SenderResponseTimer; the
    // answer, a refusal and the timeout return to *Ready.
    UcsiPpmPeWaitForPartnerSinkCaps, // Get_Sink_Cap sent
    UcsiPpmPeWaitForPartnerSourceCaps, // Get_Source_Cap sent, as a source
    // PR_Swap initiator path, sink→source direction (PD R3.0 §8.3.3.7).
    UcsiPpmPePrSwapSnkSendSwap, // PR_Swap sent, armed SenderResponseTimer
    UcsiPpmPePrSwapSnkWaitForSourceOff, // Accept received, armed PSSourceOffTimer
    UcsiPpmPePrSwapSnkSourceOn, // partner PS_RDY, OTG ramping, armed PSSourceOnTimer
    // PR_Swap source→sink, both as initiator and as responder (PD R3.0
    // §8.3.3.7.2). After SendSwap the two paths share the rest.
    UcsiPpmPePrSwapSrcSendSwap, // PR_Swap sent (we are source), armed SenderResponseTimer
    UcsiPpmPePrSwapSrcTransitionToOff, // swap agreed, our supply off, polling VBUS for vSafe0V
    UcsiPpmPePrSwapSrcAssertRd, // Rd asserted, chip settling before our PS_RDY
    UcsiPpmPePrSwapSrcWaitSourceOn, // our PS_RDY sent, waiting partner PS_RDY, armed PSSourceOnTimer
    UcsiPpmPeStateError, // unrecoverable: HardResetCounter exhausted
} UcsiPpmPeState;

UcsiPpmStatus ucsi_ppm_pe_init(UcsiPpm* ppm);
UcsiPpmStatus ucsi_ppm_pe_reset(UcsiPpm* ppm);

// TC notifies PE on attach / detach. attach_snk arms SinkWaitCapTimer;
// attach_src starts the Source_Capabilities retransmission loop; detach
// drops PE back to Idle and clears any half-formed contract.
void ucsi_ppm_pe_on_attach_snk(UcsiPpm* ppm);
void ucsi_ppm_pe_on_attach_src(UcsiPpm* ppm);

/** Puts the data role back at the default for the power role: a source is
 * DFP, a sink UFP. The Type-C convention at attach, and what a Hard Reset
 * restores (PD R3.0 §6.8.2); a DR_Swap moves it in between. TC calls this
 * before it writes the roles into the chip's auto-GoodCRC header. */
void ucsi_ppm_pe_data_role_to_default(UcsiPpm* ppm);
void ucsi_ppm_pe_on_detach(UcsiPpm* ppm);

// L2 notifies PE that the external PSU has settled at the requested
// voltage/current (docs/integration.md §6). In source-mode
// SrcTransitionSupply this drives the PS_RDY emission and contract commit.
void ucsi_ppm_pe_on_power_supply_ready(UcsiPpm* ppm);

// TC saw VBUS come back after a drop that was not a detach — the source's
// Hard Reset recovery. PE_SNK_Discovery waits for exactly this before
// PE_SNK_Wait_for_Capabilities starts SinkWaitCapTimer (PD R3.0 §8.3.3.3.2),
// so in WaitForCapabilities the timer restarts from here. While TC reports
// VBUS lost the timer does not run at all; tSrcRecover in TC decides whether
// the drop was a detach.
void ucsi_ppm_pe_on_vbus_recovered(UcsiPpm* ppm);

// PHY-pump event hook. PE cares about HardResetSent (our Hard Reset just
// went out — recover the state machine) and HardResetRx (partner Hard Reset
// arrived — reset and wait for new Caps/Request). Other event kinds are
// ignored — TC/PRL handle them.
void ucsi_ppm_pe_handle_phy_event(UcsiPpm* ppm, const UcsiPpmPhyEvent* event);

// Initiates a DR_Swap toward the partner (PD R3.0 §6.3.10 / §8.3.3.8). Valid
// only from SnkReady or SrcReady. If `to_dfp` already matches our current
// data role this is a no-op (returns Ok). On success the PE moves to
// WaitForDrSwapResponse and arms SenderResponseTimer; partner's Accept flips
// the data role, Reject/Wait/timeout leaves the role intact.
UcsiPpmStatus ucsi_ppm_pe_request_dr_swap(UcsiPpm* ppm, bool to_dfp);

// Initiates a sink-to-source PR_Swap toward the partner (PD R3.0 §8.3.3.7).
// Only valid from PE_SNK_Ready. Drives the full protocol: send PR_Swap,
// wait for partner's Accept and PS_RDY (partner turned off VBUS), flip CC
// termination to Rp, enable external VBUS source via config.gpio_write_vbus_source,
// wait for VBUSOK, emit our PS_RDY, and start Source_Capabilities. Any
// failure (Reject/Wait/Not_Supported/timeout) leaves the contract intact
// in SnkReady.
UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_source(UcsiPpm* ppm);

// Initiates a source-to-sink PR_Swap toward the partner (PD R3.0 §8.3.3.7.2).
// Only valid from PE_SRC_Ready. Send PR_Swap, on Accept turn our VBUS source
// off and wait for vSafe0V, flip CC termination to Rd, emit our PS_RDY, wait
// for the partner's PS_RDY (its VBUS is up) and continue as a sink from
// PE_SNK_Startup. Reject/Wait/Not_Supported leave the contract intact in
// SrcReady; a supply that will not drain or a partner that never powers us
// escalate to Hard Reset.
UcsiPpmStatus ucsi_ppm_pe_request_pr_swap_to_sink(UcsiPpm* ppm);

// True while a PR_Swap is mid-flight. TC uses this to skip the AttachedSnk
// "VBUS dropped → detach" handler, since the partner deliberately drops
// VBUS as part of the protocol.
bool ucsi_ppm_pe_pr_swap_in_progress(const UcsiPpm* ppm);

// True while an explicit contract is in force (docs/ucsi-commands.md,
// Terms), an AMS in flight inside it included.
bool ucsi_ppm_pe_has_contract(const UcsiPpm* ppm);

// True while an AMS we initiated is still ours to finish, including one still
// parked waiting for its licence. TC reads this to hold the Source's Rp at
// SinkTxNG for the duration — see ucsi_ppm_tc_update_source_rp.
bool ucsi_ppm_pe_src_ams_in_progress(const UcsiPpm* ppm);

// Renegotiates the existing sink-side contract at a different operating
// current. Builds a fresh Request RDO selecting the same PDO position as
// the prior contract, ships it via PRL, and re-enters the Accept→PS_RDY
// flow. Returns InvalidArg if we're not Attached.SNK in PE_SNK_Ready or
// if we have no cached Source_Capabilities to renegotiate against.
// Driven by L2 SET_POWER_LEVEL on the sink direction.
UcsiPpmStatus ucsi_ppm_pe_request_renegotiate(UcsiPpm* ppm, uint16_t operating_current_ma);

// Caps what we advertise as a Source and re-sends Source_Capabilities so the
// partner picks again (PD R3.2 §8.3.3.2.3 with an Explicit Contract in
// place). max_power_mw drops the Fixed PDOs above it, max_current_ma trims
// the current of the rest; 0 for either means no cap. The caps stay until
// detach or reset, so every later advertisement honours them too. Returns
// InvalidArg outside PE_SRC_Ready, InvalidConfig when the 5 V PDO itself
// would not fit (nothing changes then), Ok when the advertisement is out or
// parked behind tSinkTx — or when the caps change nothing at all.
// Driven by L2 SET_POWER_LEVEL on the source direction.
UcsiPpmStatus ucsi_ppm_pe_src_set_power_level(UcsiPpm* ppm, uint32_t max_power_mw, uint16_t max_current_ma);

// config.source_caps was replaced (L2 SET_PDOS). Drops the SET_POWER_LEVEL
// caps and, with a source contract in place, re-sends Source_Capabilities so
// the partner picks from the new list; outside PE_SRC_Ready the list simply
// serves the next advertisement. Ok also when nothing had to be sent.
UcsiPpmStatus ucsi_ppm_pe_src_caps_changed(UcsiPpm* ppm);

// config.sink_caps was replaced (L2 SET_PDOS). With a sink contract in
// place, picks again from the Source_Capabilities on record and Requests
// when the choice moved, parked behind SinkTxNG like any sink AMS; outside
// PE_SNK_Ready the list answers the next Get_Sink_Cap and negotiation.
UcsiPpmStatus ucsi_ppm_pe_snk_caps_changed(UcsiPpm* ppm);

// PRL hands every deduplicated SOP message here. PE inspects msg_type and
// advances the state machine. Non-SOP messages are dropped.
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

// Periodic timer-tick — called from ucsi_ppm_tick after TC tick. Drives
// SenderResponseTimer / PSTransitionTimer / SinkWaitCapTimer expiry.
void ucsi_ppm_pe_tick(UcsiPpm* ppm);

// Milliseconds until the next PE protocol-timer deadline for the current
// state, or UCSI_PPM_NO_TIMEOUT when the state has no timed transition.
// Backend for ucsi_ppm_next_timeout_ms.
uint32_t ucsi_ppm_pe_next_timeout_ms(const UcsiPpm* ppm);

#ifdef __cplusplus
}
#endif
