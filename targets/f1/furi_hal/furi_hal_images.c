#include <furi.h>
#include <furi_hal.h>
#include <hardware/regs/addressmap.h>
#include <hardware/structs/psm.h>
#include <hardware/structs/watchdog.h>
#include <pico/bootrom.h>
#include <boot/picoboot_constants.h>
#include <furi_hal_resources.h>
#include <hardware/structs/ticks.h>
#include <pico/runtime.h>
#include <pico/runtime_init.h>

#define TAG "FuriHalImages"

// A try-before-you-buy image boots with the bootrom's ~16.7s watchdog running
// and the PAUSE bits cleared, so a debugger stopping before the buy (at main,
// say) gets the image reset and reverted. Pause it in debug halts, as
// watchdog_enable(.., pause_on_debug=true) does. Before main, so a break there
// is covered; without a debugger the bits change nothing.
static void furi_hal_images_watchdog_pause_on_debug(void) {
    hw_set_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_PAUSE_DBG0_BITS | WATCHDOG_CTRL_PAUSE_DBG1_BITS | WATCHDOG_CTRL_PAUSE_JTAG_BITS);
}
PICO_RUNTIME_INIT_FUNC_RUNTIME(furi_hal_images_watchdog_pause_on_debug, PICO_RUNTIME_INIT_EARLIEST);

// Run the watchdog on the SDK's 1 us tick (clk_ref/12), so LOAD counts in
// microseconds whatever clk_ref is.
static void furi_hal_images_watchdog_tick_us(void) {
    watchdog_hw->ctrl = 0;
    ticks_hw->ticks[TICK_WATCHDOG].ctrl = 0;
    ticks_hw->ticks[TICK_WATCHDOG].cycles = 12;
    ticks_hw->ticks[TICK_WATCHDOG].ctrl = TICKS_WATCHDOG_CTRL_ENABLE_BITS;
}

// Reboot2-style flash-update vector in watchdog scratch, written directly:
// rom_reboot() faults on this silicon (RCP canary). p0 must be XIP_BASE +
// storage offset, the bootrom computes it as p0 - XIP_BASE.
static void furi_hal_images_watchdog_flash_update_vector(uint32_t partition_storage_offset) {
    psm_hw->wdsel = PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS);
    watchdog_hw->scratch[2] = XIP_BASE + partition_storage_offset;
    watchdog_hw->scratch[3] = 0;
    watchdog_hw->scratch[4] = 0xb007c0d3;
    watchdog_hw->scratch[5] = 0xfffffffe;
    watchdog_hw->scratch[6] = REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE;
    watchdog_hw->scratch[7] = 0xb007c0d3;
}

#define FURI_HAL_IMAGES_REBOOT_DELAY_US (1000)

void furi_hal_images_reboot_to_partition(uint32_t partition_storage_offset) {
    furi_hal_images_watchdog_tick_us();
    furi_hal_images_watchdog_flash_update_vector(partition_storage_offset);
    // A short LOAD and ENABLE: TRIGGER resets immediately and then re-fires
    // in a loop. The bootrom arms its own watchdog for the image it runs.
    watchdog_hw->load = FURI_HAL_IMAGES_REBOOT_DELAY_US;
    watchdog_hw->ctrl = WATCHDOG_CTRL_ENABLE_BITS;
    // Wait for the watchdog; a SYSRESETREQ here would clear scratch and
    // degrade the flash-update boot into a plain normal boot.
    while(1) {
        __wfi();
    }
}

void furi_hal_images_enter_bootsel(void) {
    // The display keeps the last frame through the bootloader: a reset blanks it
    furi_hal_gpio_init_simple(&gpio_display_reset, GpioModeOutputOpenDrain);
    furi_hal_gpio_write_open_drain(&gpio_display_reset, false);
    furi_delay_us(100);
    reset_usb_boot(0, 0);
}
