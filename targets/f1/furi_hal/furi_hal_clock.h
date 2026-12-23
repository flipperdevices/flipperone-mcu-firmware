#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FuriHalClockSourceNone,
    FuriHalClockSourcePllSys,
    FuriHalClockSourcePllUsb,
    FuriHalClockSourcePllUsbPrimaryRefOpcg,
    FuriHalClockSourceRosc,
    FuriHalClockSourceXosc,
    FuriHalClockSourceLposc,
    FuriHalClockSourceSys,
    FuriHalClockSourceUsb,
    FuriHalClockSourceAdc,
    FuriHalClockSourceRef,
    FuriHalClockSourcePeri,
    FuriHalClockSourceHstx,
    FuriHalClockSourceOtp2fc,
    FuriHalClockSourceMax,
} FuriHalClockSource;

/** Disable the ring oscillator */
void furi_hal_clock_rosc_disable(void);

/** Enable the ring oscillator */
void furi_hal_clock_rosc_enable(void);

/** Early initialization */
void furi_hal_clock_init_early(void);

/** Early deinitialization */
void furi_hal_clock_deinit_early(void);

/** Initialize clocks */
void furi_hal_clock_init(void);

/** Stop SysTick counter without resetting */
void furi_hal_clock_suspend_tick(void);

/** Continue SysTick counter operation */
void furi_hal_clock_resume_tick(void);

/** Start the system PLL and wait until it has locked */
void furi_hal_clock_pll_sys_enable(void);

/** Power the system PLL down. Nothing may be clocked from it. */
void furi_hal_clock_pll_sys_disable(void);

/** Clock clk_sys from a PLL
 *
 * On the way clk_sys runs from the USB PLL for a few microseconds, so it never gets below USB_CLK_HZ. The
 * dividers that count clk_sys keep their values: what uses them has to be idle meanwhile, and has to be given
 * the new clock afterwards.
 *
 * @param[in] source FuriHalClockSourcePllSys or FuriHalClockSourcePllUsb; the PLL has to be running
 */
void furi_hal_clock_sys_set_source(FuriHalClockSource source);

/** Stop the clocks that a sleeping core does not need, while it sleeps
 *
 * Takes effect only while both cores sleep and no DMA channel is busy; a waking core gets every clock back.
 * Memory and flash cannot be read from outside meanwhile, so keep it off with a debugger attached.
 *
 * @param[in] enable true to stop them in sleep, false to keep every clock running
 */
void furi_hal_clock_sleep_gating(bool enable);

/** Output clock to GPIO13 */
void furi_hal_clock_out_to_gpio13(FuriHalClockSource clk_src, float div);

#ifdef __cplusplus
}
#endif
