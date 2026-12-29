#include <furi_hal_os.h>
#include <furi.h>
#include <furi_hal_power.h>
#include <furi_hal_clock.h>
#include <FreeRTOS.h>
#include <stdbool.h>
#include <task.h>
#include <furi_hal_debug.h>
#include <furi_hal_gpio.h>
#include <furi_hal_resources.h>
#include <pico/time.h>
#include <hardware/clocks.h>
#include <hardware/structs/systick.h>
#include <hardware/structs/ticks.h>
#include <applications.h>

#define TAG "FuriHalOs"

extern void SysTick_Handler(void);
void vPortSetupTimerInterrupt(void);

void furi_hal_os_init(void) {
    // Disable NBOOT control with the RTT button
    furi_hal_gpio_init_simple(&gpio_nboot_disable, GpioModeOutputPushPull);
    furi_hal_gpio_write(&gpio_nboot_disable, true);

    furi_hal_gpio_init_simple(&gpio_m40, GpioModeOutputPushPull);
    furi_hal_gpio_write(&gpio_m40, false);
    furi_hal_gpio_init_simple(&gpio_m41, GpioModeOutputPushPull);
    furi_hal_gpio_write(&gpio_m41, false);
    FURI_LOG_I(TAG, "Init OK");
}

void furi_hal_os_tick(void) {
    if(xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
        SysTick_Handler();
    }
}

static inline bool furi_hal_os_deep_sleep_available(void) {
    //todo: Add a check for enabling/disabling deep sleep mode
    // The wake-up brings the clocks back with clk_sys on the system PLL. What counts clk_sys, the flash clock
    // first of all, has to be set for that clock already: no deep sleep at another speed.
    return !furi_hal_debug_is_gdb_session_active() && clock_get_hz(clk_sys) == SYS_CLK_HZ;
}

// The port's version counts clk_sys. The 1 us reference tick keeps the tick period when clk_sys changes.
void vPortSetupTimerInterrupt(void) {
    furi_check(ticks_hw->ticks[TICK_PROC0].ctrl & TICKS_PROC0_CTRL_RUNNING_BITS);
    // The reload value below takes the reference tick for 1 us
    furi_check(clock_get_hz(clk_ref) == ticks_hw->ticks[TICK_PROC0].cycles * MHZ);
    systick_hw->csr = 0;
    systick_hw->cvr = 0;
    systick_hw->rvr = (MHZ / configTICK_RATE_HZ) - 1;
    systick_hw->csr = SysTick_CTRL_TICKINT_Msk | SysTick_CTRL_ENABLE_Msk;
}

// On every pass of the idle task, so the core never spins until the next tick. Nothing to check before
// sleeping: a task that an interrupt makes ready preempts the idle task before it gets back here.
// The deep sleep of vPortSuppressTicksAndSleep(), once it is in use, comes after this one: up to a tick later.
void vApplicationIdleHook(void) {
    // A debugger reads memory and flash while the core sleeps, which the stopped clocks would not let it
    furi_hal_clock_sleep_gating(!furi_hal_debug_is_attached());
    __WFI();
}

void vPortSuppressTicksAndSleep(TickType_t expected_idle_ticks) {
    // No plain WFI here: the scheduler is suspended, so a task made ready just before it would wait for the next
    // interrupt. vApplicationIdleHook() does the light sleep.
    if(furi_hal_power_sleep_available() && furi_hal_os_deep_sleep_available()) {
        TickType_t unexpected_idle_ticks = expected_idle_ticks - 1;
        uint32_t completed_ticks = 0;
        furi_hal_clock_suspend_tick();
        __disable_irq();

        do {
            // Confirm OS that sleep is still possible
            if(eTaskConfirmSleepModeStatus() == eAbortSleep) { // nvic_hw->ispr[num/32] = 1 << (num % 32); || furi_hal_os_is_pending_irq()) {
                break;
            }

            completed_ticks = furi_hal_power_deep_sleep(unexpected_idle_ticks);

            vTaskStepTick(completed_ticks);
        } while(0);

        __enable_irq();
        furi_hal_clock_resume_tick();
    }
}

void vApplicationStackOverflowHook(TaskHandle_t xTask, char* pcTaskName) {
    /* Log the task name and stack boundaries for easier debugging */
    TaskStatus_t status;
    vTaskGetInfo(xTask, &status, pdTRUE, eRunning);
    char buf[256];
    snprintf(
        buf,
        sizeof(buf),
        "\r\n[E][" TAG "] stack overflow in task '%s' (handle=0x%08x) "
        "stack_base=0x%08x stack_min_free=%u\r\n",
        pcTaskName,
        (unsigned)xTask,
        (unsigned)status.pxStackBase,
        (unsigned)(status.usStackHighWaterMark * sizeof(StackType_t)));
    furi_log_puts(buf);
    furi_crash("Stack overflow");
}

__attribute__((__noreturn__)) void vFreeRTOSAssertFailed(const char* expr, const char* file, int line) {
    /* Called from within vTaskSwitchContext (PendSV context).
     * uxTaskGetSystemState() is unsafe here – just log the expression and crash.
     * The standard HardFault handler will print registers/stack. */
    char buf[256];
    snprintf(buf, sizeof(buf), "\r\n[E][" TAG "] FreeRTOS assert FAILED: (%s) at %s:%d\r\n", expr, file, line);
    furi_log_puts(buf);
    furi_crash("FreeRTOS Assert");
}

void flipper_init_services(void) {
    
    for(size_t i = 0; i < FLIPPER_SERVICES_COUNT; i++) {
        const FlipperInternalApplication* app = &FLIPPER_SERVICES[i];
        FURI_LOG_D(TAG, "Starting service %s", app->name);

        FuriThread* thread = furi_thread_alloc_service(app->name, app->stack_size, app->app, NULL);
        furi_thread_set_appid(thread, app->appid);

        furi_thread_start(thread);
    }

    for(size_t i = 0; i < FLIPPER_AUTORUN_APPS_COUNT; i++) {
        const FlipperInternalApplication* app = &FLIPPER_AUTORUN_APPS[i];
        FURI_LOG_D(TAG, "Starting autorun app %s", app->name);

        FuriThread* thread = furi_thread_alloc_ex(app->name, app->stack_size, app->app, "autorun");
        furi_thread_set_appid(thread, app->appid);

        furi_thread_start(thread);
    }
}