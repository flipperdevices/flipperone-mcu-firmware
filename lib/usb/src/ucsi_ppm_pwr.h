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
    // The caller's prepare step said no: nothing went on.
    UcsiPpmPwrAborted,
    // The bus could not be read or the product refused: nothing is on.
    UcsiPpmPwrFailed,
} UcsiPpmPwrResult;

// The caller's last step before the supply goes on, VBUS seen at vSafe0V in
// the same pass: false stops the switch-on.
typedef bool (*UcsiPpmPwrPrepareFn)(UcsiPpm* ppm);

// Our supply on at vSafe5V, one transaction polled from the tick
// (docs/type-c.md §9): with `check_cc`, CC on the settled detach watch
// (its verdict from ucsi_ppm_tc_src_attach_cc_verdict, the reason in
// `*cc_reason`), then VBUS against vSafe0V right after, then `prepare`, then
// the discharge path off and the supply on, all in the pass the look
// answers. A VBUS-OK edge or a CC event meanwhile (ucsi_ppm_pwr_on_cc_event)
// starts it over. VBUS is then expected up within tSrcTurnOn.
UcsiPpmPwrResult ucsi_ppm_pwr_source_on(UcsiPpm* ppm, bool check_cc, UcsiPpmPwrPrepareFn prepare, const char** cc_reason);

// CC moved under a switch-on that checks it: it starts over.
void ucsi_ppm_pwr_on_cc_event(UcsiPpm* ppm);

// A COMP edge under a switch-on that checks CC, with the comparator off CC:
// the edge may be VBUS's. A VBUS found present stands; one found at
// vSafe0V gets CC read again before the supply goes on.
void ucsi_ppm_pwr_on_cc_doubt(UcsiPpm* ppm);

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
// refused: an off is then asked again from the tick, and the supply does not
// go on until it takes.
bool ucsi_ppm_pwr_discharge(UcsiPpm* ppm, bool on);

// The supply off and the discharge path off: a session ends.
void ucsi_ppm_pwr_teardown(UcsiPpm* ppm);

// An off the product refused is still owed.
bool ucsi_ppm_pwr_off_pending(const UcsiPpm* ppm);

// Whether VBUS, read through the chip's comparator, is inside the window for
// `voltage_mv`: its ±5 % and a DAC step more, the edges rounded inward
// (docs/type-c.md §9). False unless Attached.SRC, on a read failure, and
// while the look is under way: the caller polls.
bool ucsi_ppm_pwr_vbus_at(UcsiPpm* ppm, uint16_t voltage_mv);

// The product reported the supply last set (ucsi_ppm_pwr_source_set) ready.
void ucsi_ppm_pwr_on_supply_ready(UcsiPpm* ppm);

// Whether our supply is confirmed at `voltage_mv`: reported ready since it
// was last set, settled (ucsi_ppm_pwr_settle_remaining_ms), and VBUS inside
// the window on the comparator (ucsi_ppm_pwr_vbus_at). False until then: the
// caller polls, waking at ucsi_ppm_pwr_supply_confirm_timeout_ms.
bool ucsi_ppm_pwr_supply_confirmed(UcsiPpm* ppm, uint16_t voltage_mv);

// Milliseconds until ucsi_ppm_pwr_supply_confirmed may answer otherwise:
// the settle's end, then the poll period; UCSI_PPM_NO_TIMEOUT until the
// product has reported the supply ready.
uint32_t ucsi_ppm_pwr_supply_confirm_timeout_ms(const UcsiPpm* ppm);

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

// A VBUS-OK edge. False for a fall of a VBUS our supply had up: the supply
// failed or something shorts the bus, and the caller goes to Error Recovery.
bool ucsi_ppm_pwr_on_vbus(UcsiPpm* ppm, bool vbus_ok);

// Asks an owed off again, of the supply or the discharge path, and checks that VBUS came up within tSrcTurnOn of
// the supply going on; Error Recovery if it did not.
void ucsi_ppm_pwr_tick(UcsiPpm* ppm);

uint32_t ucsi_ppm_pwr_next_timeout_ms(const UcsiPpm* ppm);

#ifdef __cplusplus
}
#endif
