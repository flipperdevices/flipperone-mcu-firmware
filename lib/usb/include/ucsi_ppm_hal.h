/** @file
 * Callbacks the UCSI PPM core needs from its host: time, I2C, GPIO, power path and log.
 */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdarg.h>

#include "ucsi_ppm_errors.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint32_t (*UcsiPpmTimeMsFn)(void* ctx);

/** Microseconds since INT_N fell with what the chip still holds: the first
 * fall since the pin was last read high, inside a pass or between two; 0 with
 * none. A message in the chip came no earlier; PR_Swap deadlines start there.
 * Optional: without it a message is as old as the pass that reads it. */
typedef uint32_t (*UcsiPpmIrqAgeUsFn)(void* ctx);

typedef void (*UcsiPpmAlertFn)(void* ctx);

typedef UcsiPpmStatus (*UcsiPpmI2cReadFn)(
    void* ctx,
    uint8_t i2c_addr,
    uint8_t* data,
    size_t len);

typedef UcsiPpmStatus (*UcsiPpmI2cWriteFn)(
    void* ctx,
    uint8_t i2c_addr,
    const uint8_t* data,
    size_t len);

/** A write that must not start late: once the bus is taken, a time_ms at or
 * past `deadline_ms` writes nothing and answers UcsiPpmStatusBusy. */
typedef UcsiPpmStatus (*UcsiPpmI2cWriteByFn)(
    void* ctx,
    uint8_t i2c_addr,
    const uint8_t* data,
    size_t len,
    uint32_t deadline_ms);

/** Optional write-then-read with a repeated start, no STOP between. Needed
 * when another driver shares the bus: one that takes it between the register
 * write and the read leaves the FUSB302 reading the wrong register. NULL:
 * separate i2c_write and i2c_read calls. UcsiPpmStatusBusy says that the
 * failure came before the read began, so nothing was taken from the chip; any
 * other failure may have taken a part (docs/protocol.md §4). */
typedef UcsiPpmStatus (*UcsiPpmI2cWriteReadFn)(
    void* ctx,
    uint8_t i2c_addr,
    const uint8_t* tx,
    size_t tx_len,
    uint8_t* rx,
    size_t rx_len);

typedef bool (*UcsiPpmGpioReadFn)(void* ctx);

/** Switches the VBUS discharge path. Return false when the switch did not
 * take: it is then asked again, and our supply stays off until an off
 * takes. */
typedef bool (*UcsiPpmVbusDischargeFn)(void* ctx, bool enable);

/** Starts or stops sourcing VBUS. Return false when the supply could not be
 * started, leaving it off: the port then goes through Error Recovery. A
 * refused stop is asked again until it takes. */
typedef bool (*UcsiPpmVbusSourceFn)(void* ctx, bool enable);

/** What starting the supply needs done first, called before the last look at
 * VBUS and CC so that only the switch itself comes after it; the start may
 * not follow. False fails the switch-on as a refused start does. */
typedef bool (*UcsiPpmVbusSourcePrepareFn)(void* ctx);

typedef UcsiPpmStatus (*UcsiPpmPowerSupplySetFn)(
    void* ctx,
    uint16_t voltage_mv,
    uint16_t current_limit_ma);

typedef bool (*UcsiPpmHasAltPowerFn)(void* ctx);

/** Where the sink current limit came from (docs/type-c.md §3). Only
 * TypeCOnly means no better number is coming from this partner. */
typedef enum {
    /** Nothing to draw: detached, sourcing, or no Rp on CC. */
    UcsiPpmSinkLimitNone,
    /** The source's Rp advertisement, with PD still possible or in flight. A
     * hard ceiling: a PD source overdrawn mid-negotiation Hard Resets. */
    UcsiPpmSinkLimitTypeC,
    /** The same advertisement from a partner that does not speak PD. Probing
     * for the real capability is safe here: nobody is negotiating. */
    UcsiPpmSinkLimitTypeCOnly,
    /** An explicit PD contract: do not exceed it, do not probe for more. */
    UcsiPpmSinkLimitPdContract,
} UcsiPpmSinkLimitSource;

/** What we may draw from the partner as a sink (docs/type-c.md §3), as one
 * set: the current and the voltage it is for come from the same moment. */
typedef struct {
    /** Input current, mA. */
    uint16_t current_ma;
    /** The VBUS voltage the current is for, mV, to set the input voltage
     * limit by; 0 while VBUS is moving or not ours to rely on, which asks
     * for the vSafe5V floor. */
    uint16_t voltage_mv;
    UcsiPpmSinkLimitSource source;
    /** Counts the sets handed over; ucsi_ppm_notify_sink_limits_applied()
     * takes it back once this set is in force. */
    uint32_t seq;
} UcsiPpmSinkLimits;

/** What we may draw from the partner while attached as a sink. Called when
 * the set changes, and only then. Apply a lower current at once: a sink must
 * not exceed the Rp advertisement before a contract (Type-C R2.5 §4.6.2.1),
 * and must be down at iSnkStdby within tSnkStdby of an Accept that raises
 * the voltage (PD R3.2 §7.2.3). */
typedef void (*UcsiPpmSinkLimitsFn)(void* ctx, const UcsiPpmSinkLimits* limits);

typedef enum {
    UcsiPpmLogLevelTrace,
    UcsiPpmLogLevelDebug,
    UcsiPpmLogLevelInfo,
    UcsiPpmLogLevelWarn,
    UcsiPpmLogLevelError,
} UcsiPpmLogLevel;

/** Whether a line at `level` would be printed. */
typedef bool (*UcsiPpmLogEnabledFn)(void* ctx, UcsiPpmLogLevel level);

typedef void (*UcsiPpmLogFn)(
    void* ctx,
    UcsiPpmLogLevel level,
    const char* module,
    const char* fmt,
    va_list args);

#ifdef __cplusplus
}
#endif
