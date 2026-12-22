#include "furi_bsp_speed.h"

#include <furi.h>
#include <furi_hal_clock.h>
#include <furi_hal_cpu.h>
#include <furi_hal_flash.h>
#include <furi_hal_i2c.h>
#include <furi_hal_i2c_config.h>
#include <furi_hal_pwm.h>
#include <furi_hal_serial.h>
#include <furi_hal_serial_control.h>
#include <drivers/ws2812/ws2812.h>

#define TAG "FuriBspSpeed"

// The flash clock counts clk_sys: SCK is clk_sys divided, and the data is sampled a number of clk_sys half
// cycles after the rising edge of SCK. The ROM leaves a divider of 3: 50 MHz at the full speed, and 16 MHz at
// the low one, where the code that is not in the cache then comes so slowly that the UART interrupts are late
// for their bytes. On the board the sample points 0 to 3 read right at the full speed, 0 and 1 at the low one;
// the later one of the two in the middle gives the flash more time to put its data out.
#define FURI_BSP_SPEED_FULL_FLASH_DIVIDER  (2) // 75 MHz
#define FURI_BSP_SPEED_FULL_FLASH_RX_DELAY (2)
#define FURI_BSP_SPEED_LOW_FLASH_DIVIDER   (1) // 48 MHz
#define FURI_BSP_SPEED_LOW_FLASH_RX_DELAY  (1)

static FuriBspSpeed furi_bsp_speed = FuriBspSpeedFull;
static FuriMutex* furi_bsp_speed_mutex = NULL;

void furi_bsp_speed_init(void) {
    furi_check(furi_bsp_speed_mutex == NULL);
    furi_bsp_speed_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    // The MCU boots at the full speed
    furi_hal_flash_set_clock(FURI_BSP_SPEED_FULL_FLASH_DIVIDER, FURI_BSP_SPEED_FULL_FLASH_RX_DELAY);
}

// The display and USB need nothing here: their clocks do not change, and clk_sys stays at 48 MHz or above on
// the way, which is enough for the DMA channel that feeds the display
static void furi_bsp_speed_switch(FuriBspSpeed speed) {
    FURI_CRITICAL_ENTER();
    furi_hal_serial_control_log_flush();
    // The flash clock counts clk_sys and may not get above what the flash takes: it is slowed down before
    // clk_sys goes up, and sped up after clk_sys has come down
    if(speed == FuriBspSpeedFull) {
        furi_hal_flash_set_clock(FURI_BSP_SPEED_FULL_FLASH_DIVIDER, FURI_BSP_SPEED_FULL_FLASH_RX_DELAY);
        furi_hal_clock_sys_set_source(FuriHalClockSourcePllSys);
    } else {
        furi_hal_clock_sys_set_source(FuriHalClockSourcePllUsb);
        furi_hal_flash_set_clock(FURI_BSP_SPEED_LOW_FLASH_DIVIDER, FURI_BSP_SPEED_LOW_FLASH_RX_DELAY);
    }
    furi_hal_serial_clock_update();
    FURI_CRITICAL_EXIT();
}

void furi_bsp_speed_set(FuriBspSpeed speed) {
    furi_check(furi_bsp_speed_mutex);
    furi_check(furi_mutex_acquire(furi_bsp_speed_mutex, FuriWaitForever) == FuriStatusOk);

    if(speed != furi_bsp_speed) {
        // Nothing that counts clk_sys may be at work while it changes. The I2C masters set their timings on
        // every acquire, so holding the buses is all they need.
        furi_hal_i2c_acquire(&furi_hal_i2c_handle_control);
        furi_hal_i2c_acquire(&furi_hal_i2c_handle_main);
        ws2812_clock_update_begin();

        if(speed == FuriBspSpeedFull) {
            furi_hal_clock_pll_sys_enable();
            furi_bsp_speed_switch(speed);
        } else {
            furi_bsp_speed_switch(speed);
            furi_hal_clock_pll_sys_disable();
        }

        furi_hal_pwm_clock_update();
        furi_hal_i2c_clock_update(&furi_hal_i2c_handle_cpu);
        ws2812_clock_update_end();
        furi_hal_i2c_release(&furi_hal_i2c_handle_main);
        furi_hal_i2c_release(&furi_hal_i2c_handle_control);

        furi_bsp_speed = speed;
        FURI_LOG_I(TAG, "clk_sys: %lu MHz", furi_hal_cpu_get_frequency() / 1000000);
    }

    furi_check(furi_mutex_release(furi_bsp_speed_mutex) == FuriStatusOk);
}

FuriBspSpeed furi_bsp_speed_get(void) {
    return furi_bsp_speed;
}
