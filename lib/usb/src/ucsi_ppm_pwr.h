#pragma once

// Power Path, internal to ucsi_ppm: the one place our VBUS supply and its
// discharge path are switched (docs/type-c.md §9). Type-C and the policy
// engine ask; it checks the bus before the supply goes on and watches VBUS
// while it is on.

#include "ucsi_ppm_i.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    UcsiPpmPwrOk,
    // VBUS is above vSafe0V: nothing went on.
    UcsiPpmPwrVbusPresent,
    // The bus could not be read or the product refused: nothing is on.
    UcsiPpmPwrFailed,
} UcsiPpmPwrResult;

// Our supply on at vSafe5V, after a look at VBUS made now: the discharge
// path off first, nothing on if it will not go off, VBUS then expected up
// within tSrcTurnOn.
UcsiPpmPwrResult ucsi_ppm_pwr_source_on(UcsiPpm* ppm);

// Our supply off. False when the product refused: the off stays owed
// (ucsi_ppm_pwr_off_pending) and the caller goes to Error Recovery.
bool ucsi_ppm_pwr_source_off(UcsiPpm* ppm);

// The product's power_supply_set; the voltage is recorded on success.
UcsiPpmStatus ucsi_ppm_pwr_source_set(UcsiPpm* ppm, uint16_t voltage_mv, uint16_t current_ma);

// The product's discharge path, where it has one. False when the product
// refused: an off is then asked again from the tick, and the supply does not
// go on until it takes.
bool ucsi_ppm_pwr_discharge(UcsiPpm* ppm, bool on);

// The supply off and the discharge path off: a session ends.
void ucsi_ppm_pwr_teardown(UcsiPpm* ppm);

// An off the product refused is still owed.
bool ucsi_ppm_pwr_off_pending(const UcsiPpm* ppm);

// Whether VBUS, read through the chip's comparator, is within a volt of
// `voltage_mv` (docs/protocol.md §2). False unless Attached.SRC, and on a read
// failure.
bool ucsi_ppm_pwr_vbus_at(UcsiPpm* ppm, uint16_t voltage_mv);

// Whether a move of our supply to `voltage_mv` could be confirmed on the
// comparator: the same voltage, or one far enough from where the supply is
// now that ucsi_ppm_pwr_vbus_at tells them apart.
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
