/**
 * @file clock_test.c
 * @brief Tests for the MCU speed: the clocks at each speed, what keeps its timing across a change, how the
 *        flash is read at each speed, and which clocks stop while the core sleeps.
 */

#include "../unit_tests.h"
#include <furi_bsp_expander.h>
#include <furi_bsp_speed.h>
#include <furi_hal_cpu.h>
#include <furi_hal_debug.h>
#include <furi_hal_flash.h>
#include <furi_hal_i2c_config.h>
#include <furi_hal_nvm.h>
#include <hardware/clocks.h>
#include <hardware/i2c.h>
#include <hardware/pwm.h>
#include <hardware/structs/clocks.h>
#include <pico/time.h>

// The frequency counter and the integer dividers are this close to the nominal value
#define TEST_CLOCK_TOLERANCE_PERCENT (1)
// A PWM divider has few steps: two speeds land on frequencies this far apart at most
#define TEST_PWM_TOLERANCE_PERCENT   (25)
#define TEST_BUSY_WAIT_US            (20000)
#define TEST_TICK_WAIT_MS            (100)
// The flash clock, SCK, at each speed. With the clock the ROM leaves, a third of clk_sys, the code that is not
// in the cache is so slow at the low speed that the UART interrupts are late for their bytes.
#define TEST_FLASH_SCK_LOW_HZ        (USB_CLK_HZ)
#define TEST_FLASH_SCK_FULL_HZ       (SYS_CLK_HZ / 2)
// The start of the flash, read past the cache: the partition table and the first firmware slot
#define TEST_FLASH_READ_SIZE         (256 * 1024)
#define TEST_NVM_KEY                 "ut_clock"

// What a speed leaves in the peripherals that count clk_sys
typedef struct {
    uint32_t pwm_hz[NUM_PWM_SLICES]; // 0 for a slice that is off
    uint32_t i2c_slave_scl_period_ns; // 0 while the slave is off
} ClockTestTimings;

static bool clock_test_close(uint32_t expected, uint32_t value, uint32_t tolerance_percent) {
    const uint32_t tolerance = expected / 100 * tolerance_percent;
    return value >= expected - tolerance && value <= expected + tolerance;
}

static uint32_t clock_test_speed_hz(FuriBspSpeed speed) {
    return speed == FuriBspSpeedFull ? SYS_CLK_HZ : USB_CLK_HZ;
}

// The clocks as the hardware has them, not as the firmware believes them to be
static void clock_test_check_clocks(FuriBspSpeed speed) {
    const uint32_t sys_khz = clock_test_speed_hz(speed) / KHZ;

    mu_assert_int_eq(clock_test_speed_hz(speed), furi_hal_cpu_get_frequency());
    mu_assert(clock_test_close(sys_khz, frequency_count_khz(CLOCKS_FC0_SRC_VALUE_CLK_SYS), TEST_CLOCK_TOLERANCE_PERCENT), "clk_sys is off its speed");
    mu_assert(
        clock_test_close(USB_CLK_KHZ, frequency_count_khz(CLOCKS_FC0_SRC_VALUE_CLK_PERI), TEST_CLOCK_TOLERANCE_PERCENT),
        "clk_peri does not hold 48 MHz: the UART baud rates are off");
    mu_assert(clock_test_close(USB_CLK_KHZ, frequency_count_khz(CLOCKS_FC0_SRC_VALUE_CLK_USB), TEST_CLOCK_TOLERANCE_PERCENT), "clk_usb is off 48 MHz");

    const uint32_t pll_sys_khz = frequency_count_khz(CLOCKS_FC0_SRC_VALUE_PLL_SYS_CLKSRC_PRIMARY);
    if(speed == FuriBspSpeedFull) {
        mu_assert(clock_test_close(sys_khz, pll_sys_khz, TEST_CLOCK_TOLERANCE_PERCENT), "the system PLL is off its frequency");
    } else {
        mu_assert_int_eq(0, pll_sys_khz);
    }

    // furi_delay_us() counts core cycles against the frequency the HAL reports
    const uint32_t cycles_start = furi_hal_cpu_get_cycle_count();
    const uint64_t us_start = time_us_64();
    busy_wait_us(TEST_BUSY_WAIT_US);
    const uint32_t cycles = furi_hal_cpu_get_cycle_count() - cycles_start;
    const uint32_t us = (uint32_t)(time_us_64() - us_start);
    mu_assert(
        clock_test_close(furi_hal_cpu_get_cycles_per_us() * us, cycles, TEST_CLOCK_TOLERANCE_PERCENT),
        "the core does not run at the frequency the HAL reports");
}

// The flash interface counts clk_sys
static void clock_test_check_flash_clock(FuriBspSpeed speed) {
    uint8_t divider = 0;
    uint8_t rx_delay = 0;
    furi_hal_flash_get_clock(&divider, &rx_delay);
    mu_assert(divider > 0, "the flash clock divider is not set");
    mu_assert_int_eq(speed == FuriBspSpeedFull ? TEST_FLASH_SCK_FULL_HZ : TEST_FLASH_SCK_LOW_HZ, clock_test_speed_hz(speed) / divider);
}

// Each word comes from the flash itself, with the flash clock of the moment
static uint32_t clock_test_flash_checksum(void) {
    uint32_t words[64];
    uint32_t checksum = 0;
    for(size_t address = 0; address < TEST_FLASH_READ_SIZE; address += sizeof(words)) {
        furi_hal_flash_read(address, words, sizeof(words));
        for(size_t i = 0; i < COUNT_OF(words); i++) {
            checksum = ((checksum << 1) | (checksum >> 31)) ^ words[i];
        }
    }
    return checksum;
}

// The OS tick takes its period from the 1 us reference tick, at any speed
static void clock_test_check_tick(void) {
    const uint32_t tick_start = furi_get_tick();
    const uint64_t us_start = time_us_64();
    furi_delay_ms(TEST_TICK_WAIT_MS);
    const uint32_t ticks = furi_get_tick() - tick_start;
    const uint32_t ms = (uint32_t)((time_us_64() - us_start) / 1000);
    mu_assert_int_between(ms - 2, ms + 2, ticks);
}

static void clock_test_read_timings(ClockTestTimings* timings) {
    const uint32_t sys_hz = clock_get_hz(clk_sys);

    for(uint32_t slice_num = 0; slice_num < NUM_PWM_SLICES; slice_num++) {
        const pwm_slice_hw_t* slice = &pwm_hw->slice[slice_num];
        timings->pwm_hz[slice_num] = 0;
        if(slice->csr & PWM_CH0_CSR_EN_BITS) {
            // DIV is 8.4 fixed point, the counter runs from 0 to TOP inclusive
            timings->pwm_hz[slice_num] = (uint32_t)((uint64_t)sys_hz * 16 / slice->div / (slice->top + 1));
        }
    }

    const i2c_hw_t* slave = i2c_get_hw(furi_hal_i2c_handle_cpu.bus->data);
    timings->i2c_slave_scl_period_ns = 0;
    if(furi_hal_i2c_handle_cpu.bus->current_handle && (slave->enable & I2C_IC_ENABLE_ENABLE_BITS)) {
        timings->i2c_slave_scl_period_ns = (uint32_t)((uint64_t)(slave->fs_scl_hcnt + slave->fs_scl_lcnt) * 1000000000 / sys_hz);
    }
}

static void clock_test_compare_timings(const ClockTestTimings* low, const ClockTestTimings* full) {
    for(uint32_t slice_num = 0; slice_num < NUM_PWM_SLICES; slice_num++) {
        mu_assert((low->pwm_hz[slice_num] == 0) == (full->pwm_hz[slice_num] == 0), "a PWM went on or off with the speed");
        if(low->pwm_hz[slice_num]) {
            mu_assert(
                clock_test_close(low->pwm_hz[slice_num], full->pwm_hz[slice_num], TEST_PWM_TOLERANCE_PERCENT),
                "a PWM did not keep its frequency across the speeds");
        }
    }
    mu_assert(
        clock_test_close(low->i2c_slave_scl_period_ns, full->i2c_slave_scl_period_ns, TEST_CLOCK_TOLERANCE_PERCENT),
        "the I2C slave did not keep its timings across the speeds");
}

MU_TEST(clock_speed_follows_host) {
    const bool host_powered = furi_bsp_expander_main_get_control_state() == FuriBspControlExpanderMainCpu;
    mu_assert_int_eq(host_powered ? FuriBspSpeedFull : FuriBspSpeedLow, furi_bsp_speed_get());
}

MU_TEST(clock_current_speed) {
    clock_test_check_clocks(furi_bsp_speed_get());
    if(!minunit_status) {
        clock_test_check_tick();
    }
    if(!minunit_status) {
        clock_test_check_flash_clock(furi_bsp_speed_get());
    }
}

// The ROM puts its own flash clock back on every erase and write
MU_TEST(clock_flash_clock_after_write) {
    const uint32_t checksum = clock_test_flash_checksum();

    const FuriHalNvmStorage stored = furi_hal_nvm_set_uint32(TEST_NVM_KEY, furi_get_tick());
    furi_hal_nvm_delete(TEST_NVM_KEY);
    mu_assert_int_eq(FuriHalNvmStorageOK, stored);
    clock_test_check_flash_clock(furi_bsp_speed_get());
    if(minunit_status) {
        return;
    }
    mu_assert_int_eq(checksum, clock_test_flash_checksum());
}

// Low -> full -> low. The speed is put back before the test can return.
MU_TEST(clock_speed_change) {
    if(furi_bsp_expander_main_get_control_state() == FuriBspControlExpanderMainCpu) {
        // The speed may not change under a powered host, see furi_bsp_speed_set()
        mu_warn("skipped: the host is powered, the speed change is not tested");
        return;
    }
    mu_assert_int_eq(FuriBspSpeedLow, furi_bsp_speed_get());

    ClockTestTimings low = {0}, full = {0}, low_again = {0};
    const uint32_t tick_start = furi_get_tick();
    const uint64_t us_start = time_us_64();

    clock_test_read_timings(&low);
    const uint32_t flash_low = clock_test_flash_checksum();

    furi_bsp_speed_set(FuriBspSpeedFull);
    clock_test_check_clocks(FuriBspSpeedFull);
    if(!minunit_status) {
        clock_test_check_tick();
    }
    if(!minunit_status) {
        clock_test_check_flash_clock(FuriBspSpeedFull);
    }
    clock_test_read_timings(&full);
    const uint32_t flash_full = clock_test_flash_checksum();
    furi_bsp_speed_set(FuriBspSpeedLow);

    if(minunit_status) {
        return;
    }
    clock_test_check_clocks(FuriBspSpeedLow);
    if(minunit_status) {
        return;
    }
    clock_test_check_tick();
    if(minunit_status) {
        return;
    }
    clock_test_check_flash_clock(FuriBspSpeedLow);
    if(minunit_status) {
        return;
    }
    clock_test_read_timings(&low_again);

    // The two speeds read the flash with clocks that have nothing in common: a misread would not repeat itself
    mu_assert_int_eq(flash_full, flash_low);
    mu_assert_int_eq(flash_full, clock_test_flash_checksum());

    clock_test_compare_timings(&low, &full);
    if(minunit_status) {
        return;
    }
    clock_test_compare_timings(&low, &low_again);
    if(minunit_status) {
        return;
    }

    // No tick is lost or gained while clk_sys changes
    const uint32_t ticks = furi_get_tick() - tick_start;
    const uint32_t ms = (uint32_t)((time_us_64() - us_start) / 1000);
    mu_assert_int_between(ms - 3, ms + 3, ticks);
}

// What works by itself while the core sleeps: USB, the UARTs, I2C, SPI, PIO, PWM, the display, the pins and the
// timers. A clock of theirs that stops in sleep stops them.
#define TEST_SLEEP_KEPT0                                                                                                                               \
    (CLOCKS_SLEEP_EN0_CLK_HSTX_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_HSTX_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_I2C0_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_I2C1_BITS |   \
     CLOCKS_SLEEP_EN0_CLK_SYS_IO_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_PADS_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_PIO0_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_PIO1_BITS | \
     CLOCKS_SLEEP_EN0_CLK_SYS_PIO2_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_PWM_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_SIO_BITS)
#define TEST_SLEEP_KEPT1                                                                                                                                       \
    (CLOCKS_SLEEP_EN1_CLK_PERI_SPI0_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SPI0_BITS | CLOCKS_SLEEP_EN1_CLK_PERI_SPI1_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SPI1_BITS |     \
     CLOCKS_SLEEP_EN1_CLK_REF_TICKS_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_TICKS_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_TIMER0_BITS | CLOCKS_SLEEP_EN1_CLK_PERI_UART0_BITS | \
     CLOCKS_SLEEP_EN1_CLK_SYS_UART0_BITS | CLOCKS_SLEEP_EN1_CLK_PERI_UART1_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_UART1_BITS |                                        \
     CLOCKS_SLEEP_EN1_CLK_SYS_USBCTRL_BITS | CLOCKS_SLEEP_EN1_CLK_USB_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_WATCHDOG_BITS)
// What a debugger reads while the core sleeps
#define TEST_SLEEP_DEBUGGER0 (CLOCKS_SLEEP_EN0_CLK_SYS_BUSFABRIC_BITS)
#define TEST_SLEEP_DEBUGGER1 (CLOCKS_SLEEP_EN1_CLK_SYS_SRAM0_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_XIP_BITS)

MU_TEST(clock_sleep_gating) {
    // The idle task sets the masks for the debugger it finds: let it run
    furi_delay_ms(10);
    const bool debugger = furi_hal_debug_is_attached();
    const uint32_t sleep_en0 = clocks_hw->sleep_en0;
    const uint32_t sleep_en1 = clocks_hw->sleep_en1;

    mu_assert_int_eq(TEST_SLEEP_KEPT0, sleep_en0 & TEST_SLEEP_KEPT0);
    mu_assert_int_eq(TEST_SLEEP_KEPT1, sleep_en1 & TEST_SLEEP_KEPT1);
    if(debugger) {
        mu_assert_int_eq(TEST_SLEEP_DEBUGGER0, sleep_en0 & TEST_SLEEP_DEBUGGER0);
        mu_assert_int_eq(TEST_SLEEP_DEBUGGER1, sleep_en1 & TEST_SLEEP_DEBUGGER1);
    } else {
        mu_assert_int_eq(0, sleep_en0 & TEST_SLEEP_DEBUGGER0);
        mu_assert_int_eq(0, sleep_en1 & TEST_SLEEP_DEBUGGER1);
    }
}

MU_TEST_SUITE(clock_suite) {
    MU_RUN_TEST(clock_speed_follows_host);
    MU_RUN_TEST(clock_current_speed);
    MU_RUN_TEST(clock_flash_clock_after_write);
    MU_RUN_TEST(clock_speed_change);
    MU_RUN_TEST(clock_sleep_gating);
}

int run_clock_test(void) {
    MU_RUN_SUITE(clock_suite);
    return MU_EXIT_CODE;
}
