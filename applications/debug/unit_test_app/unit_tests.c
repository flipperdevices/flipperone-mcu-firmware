#include "unit_tests.h"
#include <furi.h>
#include <cli/cli_command.h>
#include <cli/cli_ansi.h>
#include "minunit_vars.h"
#include "test_list.h"
#include <FreeRTOSConfig.h>

static void unit_tests_reset(void) {
    minunit_run = 0;
    minunit_assert = 0;
    minunit_fail = 0;
    minunit_status = 0;
}

void unit_tests_cli_command(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);
    unit_tests_reset();

    FuriThreadId thread_id = furi_thread_get_current_id();
    memmgr_heap_enable_thread_trace(thread_id);

    // The first NVM run grows the logkvs RAM index and keeps it, so warm it up unmeasured.
    run_nvm_test();
    unit_tests_reset();

    size_t heap_before = memmgr_heap_get_thread_memory(thread_id);
    uint32_t time_before = furi_get_tick();

    for(size_t i = 0; i < UNIT_TEST_COUNT; i++) {
        TestCallback run_test = unit_test_callbacks[i];
        run_test();
        if(minunit_fail) {
            break;
        }
    }

    uint32_t time_after = furi_get_tick();
    uint32_t time_delta = time_after - time_before;

    furi_delay_ms(200);
    size_t heap_after = memmgr_heap_get_thread_memory(thread_id);
    memmgr_heap_disable_thread_trace(thread_id);
    size_t heap_leaked = heap_after > heap_before ? heap_after - heap_before : 0;

    static_assert(configTICK_RATE_HZ_RAW == 1000);
    printf("Consumed: %lu ms\r\n", time_delta);

    if(heap_leaked) {
        printf("Leaked: %zu\r\n", heap_leaked);
    }

    printf("Status: ");
    if(minunit_fail || heap_leaked) {
        printf(ANSI_FG_BR_RED "FAILED");
    } else {
        printf(ANSI_FG_BR_GREEN "PASSED");
    }
    printf(ANSI_RESET "\r\n");
}
