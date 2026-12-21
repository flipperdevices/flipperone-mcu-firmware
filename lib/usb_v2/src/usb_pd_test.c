#include "usb_pd_test.h"

#include "usb_pd_doorbell.h"

#include <furi.h>

#define TAG "UsbPdTest"

#define TEST_ASSERT(cond)                                            \
    do {                                                             \
        if(!(cond)) {                                                \
            FURI_LOG_E(TAG, "%s:%d: %s", __func__, __LINE__, #cond); \
            return false;                                            \
        }                                                            \
    } while(0)

// The worker took the old doorbell's event and has not taken the lock yet;
// meanwhile the product resets the stack and the new host writes its first
// command. The worker's late look finds a reset not yet served: the command
// waits for it, and runs after it.
static bool test_doorbell_command_after_a_reset_runs_after_it(void) {
    UsbPdDoorbell bell = {0};
    usb_pd_doorbell_ring(&bell);
    usb_pd_doorbell_reset(&bell);
    usb_pd_doorbell_ring(&bell);
    TEST_ASSERT(!usb_pd_doorbell_take(&bell));
    usb_pd_doorbell_reset_taken(&bell);
    TEST_ASSERT(usb_pd_doorbell_take(&bell));
    TEST_ASSERT(!usb_pd_doorbell_take(&bell));
    return true;
}

// A command written before the reset goes with it.
static bool test_doorbell_command_before_a_reset_goes_with_it(void) {
    UsbPdDoorbell bell = {0};
    usb_pd_doorbell_ring(&bell);
    usb_pd_doorbell_reset(&bell);
    TEST_ASSERT(!usb_pd_doorbell_take(&bell));
    usb_pd_doorbell_reset_taken(&bell);
    TEST_ASSERT(!usb_pd_doorbell_take(&bell));
    return true;
}

bool usb_pd_test_run(void) {
    bool ok = true;
    ok = test_doorbell_command_after_a_reset_runs_after_it() && ok;
    ok = test_doorbell_command_before_a_reset_goes_with_it() && ok;
    return ok;
}
