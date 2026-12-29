/**
 * @file furi_hal_debug.h
 * Debug HAL API
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Enable MCU debug */
void furi_hal_debug_enable(void);

/** Disable MCU debug */
void furi_hal_debug_disable(void);

/** Check if GDB debug session is active */
bool furi_hal_debug_is_gdb_session_active(void);

/** Check if a debugger has attached to the core
 *
 * Any access over SWD sets it, and it stays set after the debugger has left, until a reset by the reset pin or
 * a power cycle.
 */
bool furi_hal_debug_is_attached(void);

#ifdef __cplusplus
}
#endif
