#include "FreeRTOS.h"

/* Initial LR of every task: its undefined return address ends debugger backtraces here */
__attribute__((naked, __noreturn__)) void freertos_task_return(void) {
    asm volatile(
#ifdef __GCC_HAVE_DWARF2_CFI_ASM
        ".cfi_undefined lr\n"
#endif
        /* Debuggers look up the caller at LR - 1: keep that inside this function */
        "nop.n\n"
        "b furi_thread_catch\n");
}
