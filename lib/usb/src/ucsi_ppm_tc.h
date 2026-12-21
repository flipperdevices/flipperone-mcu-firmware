#pragma once

// Type-C connector state machine, internal to ucsi_ppm. Behaviour:
// docs/type-c.md.

#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_phy.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UcsiPpmTcStateDisabled,
    UcsiPpmTcStateUnattached,
    UcsiPpmTcStateAttachWait,
    UcsiPpmTcStateAttachedSrc,
    UcsiPpmTcStateAttachedSnk,
    UcsiPpmTcStateErrorRecovery,
} UcsiPpmTcState;

// Starts detection in current_cc_operation_mode, or opens the terminations
// in Disabled. Returns the chip write's status.
UcsiPpmStatus ucsi_ppm_tc_init(UcsiPpm* ppm);

// Stops the toggle and our VBUS source. Best-effort, always Ok.
UcsiPpmStatus ucsi_ppm_tc_deinit(UcsiPpm* ppm);

// PPM_RESET: tears the session down as a detach would, then init.
UcsiPpmStatus ucsi_ppm_tc_reset(UcsiPpm* ppm);

// UCSI CONNECTOR_RESET (Hard): Type-C ErrorRecovery (R2.5 §4.5.2.2.2), see
// docs/type-c.md §5. The dead-battery check is the caller's: this does not
// look at who powers us.
void ucsi_ppm_tc_connector_reset(UcsiPpm* ppm);

// SET_CCOM stored a new CC operation mode. In Unattached or Disabled detection
// restarts in it at once; AttachWait and the attached states read it when
// detection next starts (docs/type-c.md §1).
void ucsi_ppm_tc_cc_mode_changed(UcsiPpm* ppm);

// Takes every PHY event; PRL and PE get the same event after it.
void ucsi_ppm_tc_handle_phy_event(UcsiPpm* ppm, const UcsiPpmPhyEvent* event);

// Timed transitions and the retry of a failed chip configuration. Call from
// ucsi_ppm_tick after the PHY pump.
void ucsi_ppm_tc_tick(UcsiPpm* ppm);

// Reports through config.sink_limits, when it changed, what we may draw as a
// sink (docs/type-c.md §3). No I2C: the Rp reading is cached. Called at the
// end of every ucsi_ppm_tick, after TC and PE.
void ucsi_ppm_tc_update_sink_limits(UcsiPpm* ppm);

// The Type-C Current the port runs at outside a contract: the partner's Rp
// as a sink (the debounced level), our own as a source. GET_CONNECTOR_STATUS
// reports it as the Power Operation Mode (docs/ucsi-commands.md §7).
UcsiPpmRpCurrent ucsi_ppm_tc_type_c_current(const UcsiPpm* ppm);

// A chip that stays silent is not worth 100 attempts a second.
#define UCSI_PPM_TC_PHY_CONFIG_FAST_RETRIES  10u
#define UCSI_PPM_TC_PHY_CONFIG_SLOW_RETRY_MS 1000u

// STATUS0.BC_LVL as a sink reads the source's Rp: 1.5 A is SinkTxNG, 3 A is
// SinkTxOk (PD R3.2 Table 5.1).
#define UCSI_PPM_TC_BC_LVL_SINK_TX_NG 0b10u
#define UCSI_PPM_TC_BC_LVL_SINK_TX_OK 0b11u

// True when we may start an AMS of our own (PD R3.2 §7.2, docs/type-c.md §8).
// False only as Attached.SNK, with an R3.x partner and a contract, while Rp
// reads SinkTxNG. Answers inside the partner's AMS, Soft_Reset and Hard Reset
// are not gated.
bool ucsi_ppm_tc_sink_tx_allowed(const UcsiPpm* ppm);

// The Source's half of collision avoidance (PD R3.2 Figure 9.8,
// docs/type-c.md §8): as Attached.SRC sets Rp to what the contract and our
// pending AMS call for. Change-gated, so no I2C when nothing moved; safe to
// call from every ucsi_ppm_tick.
void ucsi_ppm_tc_update_source_rp(UcsiPpm* ppm);

// Writes our power and data roles into SWITCHES1, which signs the chip's
// GoodCRCs, and reads them back. False when they are not there yet; the tick
// retries until they are.
bool ucsi_ppm_tc_apply_header_roles(UcsiPpm* ppm);

// PR_Swap, source to sink (PE_PRS_SRC_SNK_Assert_Rd): Attached.SNK, Rd on the
// pin and the roles in the chip. False when a write failed.
bool ucsi_ppm_tc_pr_swap_to_sink(UcsiPpm* ppm);

// PR_Swap, sink to source (PE_PRS_SNK_SRC_Assert_Rp): Attached.SRC and Rp on
// the pin; the roles follow with our PS_RDY. False when a write failed.
bool ucsi_ppm_tc_pr_swap_to_source(UcsiPpm* ppm);

// True while our Rp reads SinkTxNG on the pin, `at_ms` when the write that
// put it there succeeded.
bool ucsi_ppm_tc_source_sink_tx_ng_since(const UcsiPpm* ppm, uint32_t* at_ms);

// Same policy, written unconditionally: for the paths that have just
// re-initialised the chip, where the cache ucsi_ppm_tc_update_source_rp keeps
// would skip the write.
void ucsi_ppm_tc_apply_source_rp(UcsiPpm* ppm);

typedef enum {
    // Under way, or waiting for the comparator: asked again from a later
    // tick, which the comparator's own deadline brings.
    UcsiPpmTcLookPending,
    UcsiPpmTcLookDone,
    // A chip access failed.
    UcsiPpmTcLookFailed,
} UcsiPpmTcLook;

// A look at VBUS through the comparator, borrowed from the CC detach watch:
// `count` thresholds (1 or 2), each read a settle after it was set
// (docs/protocol.md §8), `above[i]` whether VBUS is above `mv[i]`. The first
// call starts it; the same request gets the outcome on a later tick, and
// again until that worker pass ends (ucsi_ppm_tc_pass_end) or VBUSOK moves.
// A request for other thresholds waits until the comparator is free.
UcsiPpmTcLook ucsi_ppm_tc_vbus_look(UcsiPpm* ppm, const uint16_t* mv, uint8_t count, bool* above);

// The end of a worker pass: a look's outcome is not given past it.
void ucsi_ppm_tc_pass_end(UcsiPpm* ppm);

// How long a request for a look at VBUS waits for its answer past the
// requester's deadline: the gap after the last look, a settle, both
// thresholds. Past it the deadline holds whatever the comparator is doing.
#define UCSI_PPM_TC_LOOK_GRACE_MS 20u

// What is left of UCSI_PPM_TC_LOOK_GRACE_MS for the request waiting now,
// counted from its first Pending; all of it with none waiting.
uint32_t ucsi_ppm_tc_look_grace_left_ms(const UcsiPpm* ppm);

// A request was told Pending and has no answer yet: TC's deadline wakes the
// worker for it.
bool ucsi_ppm_tc_look_waiting(const UcsiPpm* ppm);

// A look at VBUS holds the comparator, or it has not settled since one.
bool ucsi_ppm_tc_comparator_busy(const UcsiPpm* ppm);

// Milliseconds until the next TC deadline, or UCSI_PPM_NO_TIMEOUT.
uint32_t ucsi_ppm_tc_next_timeout_ms(const UcsiPpm* ppm);

#ifdef __cplusplus
}
#endif
