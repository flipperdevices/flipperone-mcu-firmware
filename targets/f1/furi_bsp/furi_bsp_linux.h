/**
 * @file furi_bsp_linux.h
 * Host (Linux) power through the main expander: start, reset and maskrom.
 */

#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Reset the system via the expander. This is a hard reset and will not return.
 */
void furi_bsp_linux_reset(void);

/** Start Linux booting via the expander. */
void furi_bsp_linux_start(void);

/** Signal recovery mode using SARADC and start Linux */
void furi_bsp_linux_recovery(bool enable);

/** Set the expander to mask ROM mode.
 * @param enable true to enable mask ROM mode, false to disable it.
 */
void furi_bsp_linux_maskrom(bool enable);

#ifdef __cplusplus
}
#endif
