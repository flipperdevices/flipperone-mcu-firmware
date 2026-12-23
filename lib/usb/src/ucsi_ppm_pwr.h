#pragma once

// Power Path, internal to ucsi_ppm: the one place our VBUS supply and its
// discharge path are switched (docs/type-c.md §9). Type-C and the policy
// engine ask; it checks the bus before the supply goes on and watches VBUS
// while it is on.

#include "ucsi_ppm_cmp.h"
#include "ucsi_ppm_i.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UcsiPpmPwrOk,
    // The switch-on is under way: nothing went on, asked again from a later
    // tick.
    UcsiPpmPwrPending,
    // VBUS is above vSafe0V: nothing went on.
    UcsiPpmPwrVbusPresent,
    // CC, checked first, does not show the Rd the commit needs: nothing
    // went on.
    UcsiPpmPwrCcInvalid,
    // The caller's deadline is here: nothing went on.
    UcsiPpmPwrExpired,
    // The caller's prepare step said no: nothing went on.
    UcsiPpmPwrAborted,
    // The bus could not be read or the product refused: nothing is on.
    UcsiPpmPwrFailed,
} UcsiPpmPwrResult;

// Who switches our supply on, and so what is checked before.
typedef enum {
    // AttachWait.SRC (Type-C R2.5 §4.5.2.2.8.2): our Rp on, CC checked at the
    // look at VBUS and read again on the watch before the supply.
    UcsiPpmPwrOnAttach,
    // Back after a Hard Reset (PE_SRC_Transition_to_default): Rp still on,
    // the same checks.
    UcsiPpmPwrOnRecover,
    // PR_Swap from Sink: Rd until `prepare` puts Rp on, so CC is checked
    // only after it.
    UcsiPpmPwrOnPrSwap,
} UcsiPpmPwrOnMode;

// Where a switch-on stands (pwr_on_phase).
typedef enum {
    UcsiPpmPwrOnIdle,
    // VBUS (and CC with it) being looked at.
    UcsiPpmPwrOnMeasuring,
    // VBUS read at vSafe0V: CC read again on the watch is awaited.
    UcsiPpmPwrOnConfirming,
    // A reading that does not count (a busy line, a stale vSafe0V): looked at
    // again from the next pass.
    UcsiPpmPwrOnAgain,
} UcsiPpmPwrOnPhase;

// The caller's last step before the supply goes on, VBUS seen at vSafe0V in
// the same pass: false stops the switch-on.
typedef bool (*UcsiPpmPwrPrepareFn)(UcsiPpm* ppm);

// Our supply on at vSafe5V, one transaction polled from the tick
// (docs/type-c.md §9): VBUS against vSafe0V (with CC, our Rp on), then in
// a PR_Swap `prepare`, once, which puts our Rp on; then CC read again on the
// watch, and the discharge path off and the supply on in the pass that read
// answers. Each CC
// sample is judged whole: a busy line reads again, VBUS-OK high is
// VbusPresent, no Rd for the Rp on is CcInvalid (the reason in
// `*cc_reason`). A VBUS-OK edge or a CC event meanwhile
// (ucsi_ppm_pwr_on_cc_event) starts it over. VBUS is then expected up within
// tSrcTurnOn.
// `deadline_ms`, NULL for none, is the time from which the supply may no
// longer go on: checked in every pass and again after all that blocks, right
// before the switch.
UcsiPpmPwrResult ucsi_ppm_pwr_source_on(UcsiPpm* ppm, UcsiPpmPwrOnMode mode, UcsiPpmPwrPrepareFn prepare, const uint32_t* deadline_ms, const char** cc_reason);

// A switch-on under way: the milliseconds until it is to be asked again, 0
// when it starts over at once. None with no switch-on under way. The caller
// wakes for its deadline itself.
uint32_t ucsi_ppm_pwr_source_on_timeout_ms(const UcsiPpm* ppm);

// CC moved under a switch-on that checks it: it starts over.
void ucsi_ppm_pwr_on_cc_event(UcsiPpm* ppm);

// Our supply off. False when the product refused: the off stays owed
// (ucsi_ppm_pwr_off_pending) and the caller goes to Error Recovery.
bool ucsi_ppm_pwr_source_off(UcsiPpm* ppm);

// The product's power_supply_set; the voltage and the time are recorded on
// success.
UcsiPpmStatus ucsi_ppm_pwr_source_set(UcsiPpm* ppm, uint16_t voltage_mv, uint16_t current_ma);

// Milliseconds until the supply last set has settled
// (config.source_supply_settle_ms from the return of power_supply_set).
uint32_t ucsi_ppm_pwr_settle_remaining_ms(const UcsiPpm* ppm);

// The product's discharge path, where it has one. False when the product
// refused, or the next try is not due yet: it is asked again from the tick,
// every 10 ms and after ten refusals once a second, and the supply does not
// go on until an off takes.
bool ucsi_ppm_pwr_discharge(UcsiPpm* ppm, bool on);

// The supply off and the discharge path off: a session ends.
void ucsi_ppm_pwr_teardown(UcsiPpm* ppm);

// An off the product refused is still owed.
bool ucsi_ppm_pwr_off_pending(const UcsiPpm* ppm);

// Whether VBUS, read through the chip's comparator, is inside the window for
// `voltage_mv`: its ±5 % and a DAC step more, the edges rounded inward
// (docs/type-c.md §9). False unless Attached.SRC, on a read failure, and
// while the look is under way: the caller polls.
bool ucsi_ppm_pwr_vbus_at(UcsiPpm* ppm, uint16_t voltage_mv, uint32_t* read_at_ms);

// The product reported the supply last set (ucsi_ppm_pwr_source_set) ready.
void ucsi_ppm_pwr_on_supply_ready(UcsiPpm* ppm);

// Whether our supply is confirmed at `voltage_mv`: reported ready since it
// was last set, settled (ucsi_ppm_pwr_settle_remaining_ms), and VBUS inside
// the window on the comparator (ucsi_ppm_pwr_vbus_at). False until then: the
// caller polls, waking at ucsi_ppm_pwr_supply_confirm_timeout_ms.
// `*read_at_ms`, with true: when the window's last threshold was read.
bool ucsi_ppm_pwr_supply_confirmed(UcsiPpm* ppm, uint16_t voltage_mv, uint32_t* read_at_ms);

// Milliseconds until ucsi_ppm_pwr_supply_confirmed may answer otherwise:
// the settle's end, then the poll period; UCSI_PPM_NO_TIMEOUT until the
// product has reported the supply ready.
uint32_t ucsi_ppm_pwr_supply_confirm_timeout_ms(const UcsiPpm* ppm);

// The least from ucsi_ppm_pwr_source_set to ucsi_ppm_pwr_supply_confirmed
// answering true: the supply's settle, then the window measured, which is
// asked for only once the settle is over.
uint32_t ucsi_ppm_pwr_supply_confirm_min_ms(const UcsiPpm* ppm);

// Whether VBUS is below vSafe0V, its threshold rounded down: `*safe` holds
// only when the measurement is Done. A caller polling against a give-up
// timer gives up on an answer, or past the grace (ucsi_ppm_cmp_grace_left_ms
// for UcsiPpmCmpOwnerPeSafe0v).
UcsiPpmCmpResult ucsi_ppm_pwr_vbus_safe0v(UcsiPpm* ppm, bool* safe);

// Whether a supply anywhere in `from_mv`'s ±5 % lies outside the window
// ucsi_ppm_pwr_vbus_at accepts for `to_mv`: PS_RDY for `to_mv` cannot be
// sent while VBUS is still at `from_mv`.
bool ucsi_ppm_pwr_voltages_distinguishable(uint16_t from_mv, uint16_t to_mv);

// Whether a move of our supply to `voltage_mv` could be confirmed on the
// comparator: the same voltage, or one distinguishable from where the supply
// is now.
bool ucsi_ppm_pwr_can_confirm(const UcsiPpm* ppm, uint16_t voltage_mv);

// The voltage our supply was last set to, 0 while off.
uint16_t ucsi_ppm_pwr_source_mv(const UcsiPpm* ppm);

// Whether VBUS was seen up since our supply went on, and when first.
bool ucsi_ppm_pwr_vbus_up_at(const UcsiPpm* ppm, uint32_t* at_ms);

// A VBUS-OK edge or read. False for a fall of a VBUS our supply had up: the supply
// failed or something shorts the bus, and the caller goes to Error Recovery.
bool ucsi_ppm_pwr_on_vbus(UcsiPpm* ppm, bool vbus_ok);

// Asks an owed off again, of the supply or the discharge path, and checks that VBUS came up within tSrcTurnOn of
// the supply going on; Error Recovery if it did not.
void ucsi_ppm_pwr_tick(UcsiPpm* ppm);

uint32_t ucsi_ppm_pwr_next_timeout_ms(const UcsiPpm* ppm);

#ifdef __cplusplus
}
#endif
