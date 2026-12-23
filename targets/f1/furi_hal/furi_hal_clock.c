#include <furi_hal_clock.h>
#include <furi.h>

#include <hardware/structs/systick.h>
#include <pico/runtime_init.h>
#include <hardware/structs/rosc.h>
#include <hardware/clocks.h>
#include <hardware/pll.h>
#include <hardware/sync.h>
#include <furi_hal_gpio.h>

#define TAG "FuriHalClock"

static FURI_ALWAYS_INLINE void furi_hal_clock_rosc_write(io_rw_32* addr, uint32_t value) {
    //Clear bad write flag
    hw_clear_bits(&rosc_hw->status, ROSC_STATUS_BADWRITE_BITS);

    furi_check(!(rosc_hw->status & ROSC_STATUS_BADWRITE_BITS));
    *addr = value;
    furi_check(!(rosc_hw->status & ROSC_STATUS_BADWRITE_BITS));
}

void furi_hal_clock_rosc_disable(void) {
    uint32_t tmp = rosc_hw->ctrl;
    tmp &= (~ROSC_CTRL_ENABLE_BITS);
    tmp |= (ROSC_CTRL_ENABLE_VALUE_DISABLE << ROSC_CTRL_ENABLE_LSB);
    furi_hal_clock_rosc_write(&rosc_hw->ctrl, tmp);
    // Wait for stable to go away
    while(rosc_hw->status & ROSC_STATUS_STABLE_BITS)
        ;
}

void furi_hal_clock_rosc_enable(void) {
    //Re-enable the rosc
    furi_hal_clock_rosc_write(&rosc_hw->ctrl, ROSC_CTRL_ENABLE_BITS);

    //Wait for it to become stable once restarted
    while(!(rosc_hw->status & ROSC_STATUS_STABLE_BITS))
        ;
}

// What works by itself while the core sleeps stays clocked: USB, UART, I2C, PIO, PWM, the display, the timer.
// What is listed here is used only by a running core, by a DMA channel, or by a debugger.
#define FURI_HAL_CLOCK_SLEEP_GATED0                                                                                                                        \
    (CLOCKS_SLEEP_EN0_CLK_ADC_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_ADC_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_BUSCTRL_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_BUSFABRIC_BITS | \
     CLOCKS_SLEEP_EN0_CLK_SYS_DMA_BITS | CLOCKS_SLEEP_EN0_CLK_SYS_SHA256_BITS)
#define FURI_HAL_CLOCK_SLEEP_GATED1                                                                                                                            \
    (CLOCKS_SLEEP_EN1_CLK_SYS_SRAM0_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SRAM1_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SRAM2_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SRAM3_BITS |   \
     CLOCKS_SLEEP_EN1_CLK_SYS_SRAM4_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SRAM5_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SRAM6_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SRAM7_BITS |   \
     CLOCKS_SLEEP_EN1_CLK_SYS_SRAM8_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SRAM9_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_SYSCFG_BITS |                                        \
     CLOCKS_SLEEP_EN1_CLK_SYS_SYSINFO_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_TBMAN_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_TIMER1_BITS | CLOCKS_SLEEP_EN1_CLK_SYS_TRNG_BITS | \
     CLOCKS_SLEEP_EN1_CLK_SYS_XIP_BITS)

// UART and SPI take their baud rate from clk_peri: on the USB PLL it keeps its frequency when clk_sys changes
static void furi_hal_clock_peri_init(void) {
    clock_configure(clk_peri, 0, CLOCKS_CLK_PERI_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB, USB_CLK_HZ, USB_CLK_HZ);
}

void furi_hal_clock_init_early(void) {
    furi_hal_clock_peri_init();
}

void furi_hal_clock_deinit_early(void) {
}

FURI_ALWAYS_INLINE void furi_hal_clock_init(void) {
    clocks_init();
    furi_hal_clock_peri_init();
}

void furi_hal_clock_sleep_gating(bool enable) {
    clocks_hw->sleep_en0 = enable ? ~FURI_HAL_CLOCK_SLEEP_GATED0 : CLOCKS_SLEEP_EN0_BITS;
    clocks_hw->sleep_en1 = enable ? (CLOCKS_SLEEP_EN1_BITS & ~FURI_HAL_CLOCK_SLEEP_GATED1) : CLOCKS_SLEEP_EN1_BITS;
}

void furi_hal_clock_pll_sys_enable(void) {
    pll_init(pll_sys, PLL_SYS_REFDIV, PLL_SYS_VCO_FREQ_HZ, PLL_SYS_POSTDIV1, PLL_SYS_POSTDIV2);
}

void furi_hal_clock_pll_sys_disable(void) {
    pll_deinit(pll_sys);
}

// Move the glitch-free mux of a clock to another source and wait until it has got there. SRC is at bit 0 in
// every clock that has it.
static FURI_ALWAYS_INLINE void furi_hal_clock_select(clock_hw_t* clock, uint32_t src, uint32_t src_bits) {
    hw_write_masked(&clock->ctrl, src, src_bits);
    while(!(clock->selected & (1u << src))) {
    }
}

// In RAM and with interrupts off: an interrupt or a flash cache miss between the steps would stretch them. Not
// to be inlined: its caller is in the flash.
//
// The aux mux of clk_sys is not glitch-free: it changes while clk_sys runs from clk_ref. For that time clk_ref
// takes the USB PLL instead of the crystal, so clk_sys never gets below USB_CLK_HZ: at XOSC_HZ the DMA channel
// that feeds the display let its FIFO run empty. The 1 us ticks count clk_ref and gain a few microseconds.
static void __no_inline_not_in_flash_func(furi_hal_clock_sys_set_aux)(uint32_t auxsrc) {
    clock_hw_t* sys = &clocks_hw->clk[clk_sys];
    clock_hw_t* ref = &clocks_hw->clk[clk_ref];
    const uint32_t interrupts = save_and_disable_interrupts();
    const uint32_t ref_ctrl = ref->ctrl;

    hw_write_masked(&ref->ctrl, CLOCKS_CLK_REF_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB << CLOCKS_CLK_REF_CTRL_AUXSRC_LSB, CLOCKS_CLK_REF_CTRL_AUXSRC_BITS);
    furi_hal_clock_select(ref, CLOCKS_CLK_REF_CTRL_SRC_VALUE_CLKSRC_CLK_REF_AUX, CLOCKS_CLK_REF_CTRL_SRC_BITS);

    furi_hal_clock_select(sys, CLOCKS_CLK_SYS_CTRL_SRC_VALUE_CLK_REF, CLOCKS_CLK_SYS_CTRL_SRC_BITS);
    hw_write_masked(&sys->ctrl, auxsrc << CLOCKS_CLK_SYS_CTRL_AUXSRC_LSB, CLOCKS_CLK_SYS_CTRL_AUXSRC_BITS);
    furi_hal_clock_select(sys, CLOCKS_CLK_SYS_CTRL_SRC_VALUE_CLKSRC_CLK_SYS_AUX, CLOCKS_CLK_SYS_CTRL_SRC_BITS);

    furi_hal_clock_select(ref, ref_ctrl & CLOCKS_CLK_REF_CTRL_SRC_BITS, CLOCKS_CLK_REF_CTRL_SRC_BITS);
    hw_write_masked(&ref->ctrl, ref_ctrl, CLOCKS_CLK_REF_CTRL_AUXSRC_BITS);
    restore_interrupts(interrupts);
}

void furi_hal_clock_sys_set_source(FuriHalClockSource source) {
    furi_check(source == FuriHalClockSourcePllSys || source == FuriHalClockSourcePllUsb);
    // No interrupt, of any priority, between the new clock and the frequency that is reported for it
    const uint32_t interrupts = save_and_disable_interrupts();
    if(source == FuriHalClockSourcePllSys) {
        furi_hal_clock_sys_set_aux(CLOCKS_CLK_SYS_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS);
        clock_set_reported_hz(clk_sys, SYS_CLK_HZ);
    } else {
        furi_hal_clock_sys_set_aux(CLOCKS_CLK_SYS_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB);
        clock_set_reported_hz(clk_sys, USB_CLK_HZ);
    }
    SystemCoreClockUpdate();
    restore_interrupts(interrupts);
}

void furi_hal_clock_suspend_tick(void) {
    systick_hw->csr &= ~SysTick_CTRL_ENABLE_Msk;
}

void furi_hal_clock_resume_tick(void) {
    systick_hw->csr |= SysTick_CTRL_ENABLE_Msk;
}

const uint furi_hal_clock_source[FuriHalClockSourceMax] = {
    [FuriHalClockSourceNone] = 0xFF,
    [FuriHalClockSourcePllSys] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_CLKSRC_PLL_SYS,
    [FuriHalClockSourcePllUsb] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB,
    [FuriHalClockSourcePllUsbPrimaryRefOpcg] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_CLKSRC_PLL_USB_PRIMARY_REF_OPCG,
    [FuriHalClockSourceRosc] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_ROSC_CLKSRC,
    [FuriHalClockSourceXosc] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_XOSC_CLKSRC,
    [FuriHalClockSourceLposc] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_LPOSC_CLKSRC,
    [FuriHalClockSourceSys] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_CLK_SYS,
    [FuriHalClockSourceUsb] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_CLK_USB,
    [FuriHalClockSourceAdc] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_CLK_ADC,
    [FuriHalClockSourceRef] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_CLK_REF,
    [FuriHalClockSourcePeri] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_CLK_PERI,
    [FuriHalClockSourceHstx] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_CLK_HSTX,
    [FuriHalClockSourceOtp2fc] = CLOCKS_CLK_GPOUT0_CTRL_AUXSRC_VALUE_OTP_CLK2FC,
};

void furi_hal_clock_out_to_gpio13(FuriHalClockSource clk_src, float div) {
    if(clk_src != FuriHalClockSourceNone) {
        clock_gpio_init(13, furi_hal_clock_source[clk_src], div);
    } else {
        GpioPin gpio = {.pin = 13};
        furi_hal_gpio_init_ex(&gpio, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
    }
}
