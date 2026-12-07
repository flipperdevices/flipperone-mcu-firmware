#include <furi_hal_debug.h>
#include <furi_hal_interrupt.h>
#include <furi_hal_log.h>
#include <furi_hal_resources.h>
#include <furi.h>
#include <FreeRTOS.h>
#include <task.h>

#define TAG "FuriHalDebug"

//todo: implement detection of gdb session
// deep sleep mode OFF
//volatile bool furi_hal_debug_gdb_session_active = false;
volatile bool furi_hal_debug_gdb_session_active = true;

void furi_hal_debug_enable(void) {
    // Low power mode debug
    //TODO: add implementation
}

void furi_hal_debug_disable(void) {
    // Low power mode debug
    //TODO: add implementation
}

bool furi_hal_debug_is_gdb_session_active(void) {
    return furi_hal_debug_gdb_session_active;
}

bool furi_crash_handler(bool debug) {
    UNUSED(debug);
    // No reboot at this stage of development: keep the core where the dump can be read
    furi_hal_log_flush();
    return false;
}

// Every fault vector enters here: read the hardware frame from the stack the fault
// used, save the callee-saved registers the hardware does not save, and hand over to
// one C handler, so the report describes the context that faulted and not the handler
// itself. All four stay in flash on purpose: a fault raised while the flash is being
// written cannot be reported by code that lives in it, and neither can the dump path.
#define FURI_HAL_FAULT_ENTRY(handler)                                                           \
    __attribute__((naked)) void handler(void) {                                                 \
        __asm volatile(/* IMPORTANT: Read the fault stack pointer BEFORE push, otherwise
             * mrseq r0, msp would return the post-push (offset) value. */        \
                       "tst lr, #4                \n" /* EXC_RETURN bit[2]: 0=MSP, 1=PSP */     \
                       "ite eq                    \n"                                           \
                       "mrseq r0, msp             \n" /* r0 = hardware exception frame (MSP) */ \
                       "mrsne r0, psp             \n" /* r0 = hardware exception frame (PSP) */ \
                       "mov r1, lr                \n" /* r1 = EXC_RETURN */                     \
                       "stmdb sp!, {r4-r11}       \n" /* NOW save r4-r11 (uses MSP as sp) */    \
                       "mov r2, sp                \n" /* r2 = pointer to saved r4-r11 */        \
                       "b furi_hal_fault_handler_c\n");                                         \
    }

FURI_HAL_FAULT_ENTRY(isr_hardfault)
FURI_HAL_FAULT_ENTRY(isr_memmanage)
FURI_HAL_FAULT_ENTRY(isr_busfault)
FURI_HAL_FAULT_ENTRY(isr_usagefault)

static void furi_hal_fault_print_cfsr(uint32_t cfsr) {
#define FURI_HAL_FAULT_BIT(mask, text) \
    if(cfsr & (mask))                  \
    FURI_LOG_E(TAG, " - " text)
    FURI_HAL_FAULT_BIT(SCB_CFSR_IACCVIOL_Msk, "instruction access violation");
    FURI_HAL_FAULT_BIT(SCB_CFSR_DACCVIOL_Msk, "data access violation");
    FURI_HAL_FAULT_BIT(SCB_CFSR_MUNSTKERR_Msk, "mem: unstacking for exception return");
    FURI_HAL_FAULT_BIT(SCB_CFSR_MSTKERR_Msk, "mem: stacking for exception entry");
    FURI_HAL_FAULT_BIT(SCB_CFSR_MLSPERR_Msk, "mem: lazy stacking for exception entry");
    FURI_HAL_FAULT_BIT(SCB_CFSR_MMARVALID_Msk, "mem: MMFAR holds the faulting address");
    FURI_HAL_FAULT_BIT(SCB_CFSR_IBUSERR_Msk, "bus: instruction");
    FURI_HAL_FAULT_BIT(SCB_CFSR_PRECISERR_Msk, "bus: precise data access");
    FURI_HAL_FAULT_BIT(SCB_CFSR_IMPRECISERR_Msk, "bus: imprecise data access");
    FURI_HAL_FAULT_BIT(SCB_CFSR_UNSTKERR_Msk, "bus: unstacking for exception return");
    FURI_HAL_FAULT_BIT(SCB_CFSR_STKERR_Msk, "bus: stacking for exception entry");
    FURI_HAL_FAULT_BIT(SCB_CFSR_LSPERR_Msk, "bus: lazy stacking for exception entry");
    FURI_HAL_FAULT_BIT(SCB_CFSR_BFARVALID_Msk, "bus: BFAR holds the faulting address");
    FURI_HAL_FAULT_BIT(SCB_CFSR_UNDEFINSTR_Msk, "usage: undefined instruction");
    FURI_HAL_FAULT_BIT(SCB_CFSR_INVSTATE_Msk, "usage: invalid state");
    FURI_HAL_FAULT_BIT(SCB_CFSR_INVPC_Msk, "usage: invalid pc");
    FURI_HAL_FAULT_BIT(SCB_CFSR_NOCP_Msk, "usage: no coprocessor");
    FURI_HAL_FAULT_BIT(SCB_CFSR_STKOF_Msk, "usage: stack overflow");
    FURI_HAL_FAULT_BIT(SCB_CFSR_UNALIGNED_Msk, "usage: unaligned access");
    FURI_HAL_FAULT_BIT(SCB_CFSR_DIVBYZERO_Msk, "usage: division by zero");
#undef FURI_HAL_FAULT_BIT
}

void furi_hal_fault_handler_c(uint32_t* stack_frame, uint32_t exc_return, uint32_t* saved_regs) {
    // The exception that fired is the one being handled: same name as the crash header
    const char* name = furi_hal_interrupt_get_name(__get_IPSR());
    if(name == NULL) {
        name = "Fault";
    }

    /* Hardware-saved frame: r0, r1, r2, r3, r12, lr, pc, xpsr */
    uint32_t r0    = stack_frame[0];
    uint32_t r1    = stack_frame[1];
    uint32_t r2    = stack_frame[2];
    uint32_t r3    = stack_frame[3];
    uint32_t r12   = stack_frame[4];
    uint32_t lr_st = stack_frame[5];
    uint32_t pc    = stack_frame[6];
    uint32_t psr   = stack_frame[7];

    /* Manually saved r4-r11 from the faulting context */
    uint32_t r4  = saved_regs[0];
    uint32_t r5  = saved_regs[1];
    uint32_t r6  = saved_regs[2];
    uint32_t r7  = saved_regs[3];
    uint32_t r8  = saved_regs[4];
    uint32_t r9  = saved_regs[5];
    uint32_t r10 = saved_regs[6];
    uint32_t r11 = saved_regs[7];

    /* Stack limit registers */
    uint32_t msplim, psplim;
    __asm volatile("mrs %0, msplim" : "=r"(msplim));
    __asm volatile("mrs %0, psplim" : "=r"(psplim));

    /* PSP — task stack at the moment of fault (valid even if fault is in handler) */
    uint32_t psp_val;
    __asm volatile("mrs %0, psp" : "=r"(psp_val));

    FURI_LOG_E(TAG, "%s: pc=0x%08lX lr=0x%08lX psr=0x%08lX exc_return=0x%08lX", name, pc, lr_st, psr, exc_return);
    FURI_LOG_E(TAG, "R0=0x%08lX R1=0x%08lX R2=0x%08lX R3=0x%08lX",
               r0, r1, r2, r3);
    FURI_LOG_E(TAG, "R4=0x%08lX R5=0x%08lX R6=0x%08lX R7=0x%08lX",
               r4, r5, r6, r7);
    FURI_LOG_E(TAG, "R8=0x%08lX R9=0x%08lX R10=0x%08lX R11=0x%08lX R12=0x%08lX",
               r8, r9, r10, r11, r12);

    volatile uint32_t cfsr = SCB->CFSR;
    volatile uint32_t hfsr = SCB->HFSR;
    volatile uint32_t dfsr = SCB->DFSR;
    volatile uint32_t mmfar = SCB->MMFAR;
    volatile uint32_t bfar = SCB->BFAR;

    FURI_LOG_E(TAG, "CFSR=0x%08lX HFSR=0x%08lX DFSR=0x%08lX MMFAR=0x%08lX BFAR=0x%08lX",
               cfsr, hfsr, dfsr, mmfar, bfar);
    furi_hal_fault_print_cfsr(cfsr);
    if(cfsr & SCB_CFSR_MMARVALID_Msk) {
        FURI_LOG_E(TAG, " - mem: at 0x%08lX%s", mmfar, mmfar < (1024 * 1024) ? " (NULL pointer)" : "");
    }
    if(cfsr & SCB_CFSR_BFARVALID_Msk) {
        FURI_LOG_E(TAG, " - bus: at 0x%08lX%s", bfar, bfar == (uint32_t)NULL ? " (NULL pointer)" : "");
    }
    FURI_LOG_E(TAG, "MSPLIM=0x%08lX PSPLIM=0x%08lX PSP=0x%08lX",
               msplim, psplim, psp_val);

    /* If fault is from handler mode (bit2=0), PSP still has the task frame */
    if((exc_return & 0x4) == 0 && psp_val > 0x20000000u && psp_val < 0x20080000u) {
        uint32_t *task_frame = (uint32_t*)psp_val;
        FURI_LOG_E(TAG, "Task frame (PSP): PC=0x%08lX LR=0x%08lX PSR=0x%08lX",
                   task_frame[6], task_frame[5], task_frame[7]);
    }

    /* Current FreeRTOS task name via Furi API (this is the OUTGOING task) */
    FuriThreadId current = furi_thread_get_current_id();
    if(current) {
        FURI_LOG_E(TAG, "FreeRTOS task (outgoing): %s", furi_thread_get_name(current));
    }

    /* Dump stack watermark for ALL tasks to find the one with near-zero free stack.
     * IMPORTANT: we are in ISR — malloc is forbidden.
     * Use uxTaskGetSystemState with a static TaskStatus_t array — no allocation needed. */
    FURI_LOG_E(TAG, "--- Task stack watermarks ---");
    {
        /* Static array: enough for up to 32 tasks. Placed in .bss — no stack cost per crash. */
        static TaskStatus_t task_status_buf[32];
        UBaseType_t task_count = uxTaskGetSystemState(
            task_status_buf, sizeof(task_status_buf) / sizeof(task_status_buf[0]), NULL);
        for(UBaseType_t i = 0; i < task_count; i++) {
            /* usStackHighWaterMark is in words (4 bytes each) */
            uint32_t free_bytes = (uint32_t)task_status_buf[i].usStackHighWaterMark * 4u;
            const char* low_mark = (free_bytes < 512u) ? "  *** LOW ***" : "";
            FURI_LOG_E(TAG, "  %s %-20s %4lu bytes free%s",
                (free_bytes < 512u) ? "[!]" : "[ ]",
                task_status_buf[i].pcTaskName, free_bytes, low_mark);
        }
    }
    FURI_LOG_E(TAG, "--- end ---");

    furi_crash(name);
    while(1) __asm volatile("bkpt #0");
}
