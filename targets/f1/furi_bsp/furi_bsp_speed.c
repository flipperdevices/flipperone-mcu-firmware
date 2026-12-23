#include <furi_bsp_speed.h>

#include <furi.h>
#include <furi_bsp_expander.h>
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
// cycles after the rising edge of SCK. With the divider of 3 that the ROM leaves, the code that is not in the
// cache comes so slowly at the low speed that the UART interrupts are late for their bytes.
//
// The sample points are from a measurement on an F2 board at room temperature: 0 to 3 read right at the full
// speed, 0 and 1 at the low one. The later of the middle ones gives the flash more time to put its data out.
#define FURI_BSP_SPEED_FULL_FLASH_DIVIDER  (2)
#define FURI_BSP_SPEED_FULL_FLASH_RX_DELAY (2)
#define FURI_BSP_SPEED_LOW_FLASH_DIVIDER   (1)
#define FURI_BSP_SPEED_LOW_FLASH_RX_DELAY  (1)

static FuriBspSpeed furi_bsp_speed_current = FuriBspSpeedFull;
static FuriMutex* furi_bsp_speed_mutex = NULL;

void furi_bsp_speed_init(void) {
    furi_check(furi_bsp_speed_mutex == NULL);
    furi_bsp_speed_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    // The MCU boots at the full speed
    furi_hal_flash_set_clock(FURI_BSP_SPEED_FULL_FLASH_DIVIDER, FURI_BSP_SPEED_FULL_FLASH_RX_DELAY);
}

// The display and USB need nothing here: their clocks do not change, and clk_sys stays at USB_CLK_HZ or above
// on the way, which is enough for the DMA channel that feeds the display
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
    // Together with the clock: furi_bsp_speed_get() never names a speed the MCU does not run at
    furi_bsp_speed_current = speed;
    FURI_CRITICAL_EXIT();
}

void furi_bsp_speed_set(FuriBspSpeed speed) {
    furi_check(furi_bsp_speed_mutex);
    furi_check(furi_mutex_acquire(furi_bsp_speed_mutex, FuriWaitForever) == FuriStatusOk);

    if(speed != furi_bsp_speed_current) {
        // The I2C slave of the host link is taken off the bus for a moment when it gets its new timings below
        furi_check(furi_bsp_expander_main_get_control_state() != FuriBspControlExpanderMainCpu);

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

        FURI_LOG_I(TAG, "clk_sys: %lu MHz", furi_hal_cpu_get_frequency() / 1000000);
    }

    furi_check(furi_mutex_release(furi_bsp_speed_mutex) == FuriStatusOk);
}

FuriBspSpeed furi_bsp_speed_get(void) {
    return furi_bsp_speed_current;
}
