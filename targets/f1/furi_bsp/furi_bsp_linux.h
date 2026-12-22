/**
 * @file furi_bsp_linux.h
 * Host (Linux) power through the main expander: start, reset and maskrom.
 *
 * The MCU runs at full speed exactly while the host is powered: the I2C slave and the frame capture that
 * serve the host need it, nothing else does.
 */

#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Pick the MCU speed for the host as the MCU finds it at boot: an MCU reset leaves a powered host running
 *
 * Until then the MCU runs at the full speed it boots at. Call it after the updater has bought a new image: at
 * the low speed the boot is slower, and the buy would fall on the first flash read of flash.py, which can hang
 * the firmware.
 */
void furi_bsp_linux_init(void);

/** Cut the host's power by resetting the main expander, then drop the MCU to low speed. */
void furi_bsp_linux_reset(void);

/** Bring the MCU to full speed, then start Linux booting via the expander. */
void furi_bsp_linux_start(void);

/** Set the expander to mask ROM mode.
 * @param enable true to enable mask ROM mode, false to disable it.
 */
void furi_bsp_linux_maskrom(bool enable);

#ifdef __cplusplus
}
#endif
