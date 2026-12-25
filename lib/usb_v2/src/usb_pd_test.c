#include "usb_pd_test.h"

#include "usb_pd_doorbell.h"
#include "usb_pd_irq_stamp.h"

#include <furi.h>
#include <string.h>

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
    TEST_ASSERT(usb_pd_doorbell_take_reset(&bell));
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
    TEST_ASSERT(usb_pd_doorbell_take_reset(&bell));
    TEST_ASSERT(!usb_pd_doorbell_take(&bell));
    return true;
}

// Two resets, then the host's first command, all before the worker looks:
// the first event serves both resets and runs the command, the second finds
// nothing to do, so the command's result is not wiped.
static bool test_doorbell_two_resets_are_served_once(void) {
    UsbPdDoorbell bell = {0};
    usb_pd_doorbell_reset(&bell);
    usb_pd_doorbell_reset(&bell);
    usb_pd_doorbell_ring(&bell);
    TEST_ASSERT(usb_pd_doorbell_take_reset(&bell));
    TEST_ASSERT(usb_pd_doorbell_take(&bell));
    TEST_ASSERT(!usb_pd_doorbell_take_reset(&bell));
    TEST_ASSERT(!usb_pd_doorbell_take(&bell));
    return true;
}

// A reset made after the worker took the previous one is served by its own
// event.
static bool test_doorbell_reset_after_the_taken_one_is_served(void) {
    UsbPdDoorbell bell = {0};
    usb_pd_doorbell_reset(&bell);
    TEST_ASSERT(usb_pd_doorbell_take_reset(&bell));
    usb_pd_doorbell_reset(&bell);
    TEST_ASSERT(usb_pd_doorbell_take_reset(&bell));
    TEST_ASSERT(!usb_pd_doorbell_take_reset(&bell));
    return true;
}

// A command waiting for the worker: CCI answers the one before no more, the
// connector change in it stays.
static bool test_doorbell_masks_the_old_cci_until_taken(void) {
    static const uint8_t cci[4] = {0x03u, 0x10u, 0x00u, 0x80u}; // end of message, connector 1, 16 bytes, completed
    static const uint8_t masked[4] = {0x02u, 0u, 0u, 0u};
    UsbPdDoorbell bell = {0};
    uint8_t image[4];
    memcpy(image, cci, sizeof(image));
    usb_pd_doorbell_mask_cci(&bell, image);
    TEST_ASSERT(memcmp(image, cci, sizeof(image)) == 0);
    usb_pd_doorbell_ring(&bell);
    usb_pd_doorbell_mask_cci(&bell, image);
    TEST_ASSERT(memcmp(image, masked, sizeof(image)) == 0);
    TEST_ASSERT(usb_pd_doorbell_take(&bell));
    memcpy(image, cci, sizeof(image));
    usb_pd_doorbell_mask_cci(&bell, image);
    TEST_ASSERT(memcmp(image, cci, sizeof(image)) == 0);
    return true;
}

// INT_N falls after the tick's last look at it, in the epilogue, the tick
// having served an earlier fall: the next tick sees the age of this one.
static bool test_irq_stamp_of_a_fall_late_in_a_tick_is_kept(void) {
    UsbPdIrqStamp stamp = {0};
    TEST_ASSERT(usb_pd_irq_stamp_age_us(&stamp, 50u) == 0u);
    usb_pd_irq_stamp_fell(&stamp, 100u);
    usb_pd_irq_stamp_level(&stamp, true);
    TEST_ASSERT(usb_pd_irq_stamp_age_us(&stamp, 200u) == 0u);
    usb_pd_irq_stamp_fell(&stamp, 300u);
    TEST_ASSERT(usb_pd_irq_stamp_age_us(&stamp, 95300u) == 95000u);
    return true;
}

// INT_N still low after a read, and a fall nobody saw the rise before: the
// oldest counts.
static bool test_irq_stamp_keeps_the_oldest_until_the_line_is_high(void) {
    UsbPdIrqStamp stamp = {0};
    usb_pd_irq_stamp_fell(&stamp, 0xFFFFFFF0u);
    usb_pd_irq_stamp_level(&stamp, false);
    usb_pd_irq_stamp_fell(&stamp, 0x20u);
    TEST_ASSERT(usb_pd_irq_stamp_age_us(&stamp, 0x30u) == 0x40u);
    usb_pd_irq_stamp_level(&stamp, true);
    TEST_ASSERT(usb_pd_irq_stamp_age_us(&stamp, 0x30u) == 0u);
    return true;
}

bool usb_pd_test_run(void) {
    bool ok = true;
    ok = test_doorbell_command_after_a_reset_runs_after_it() && ok;
    ok = test_doorbell_command_before_a_reset_goes_with_it() && ok;
    ok = test_doorbell_two_resets_are_served_once() && ok;
    ok = test_doorbell_reset_after_the_taken_one_is_served() && ok;
    ok = test_doorbell_masks_the_old_cci_until_taken() && ok;
    ok = test_irq_stamp_of_a_fall_late_in_a_tick_is_kept() && ok;
    ok = test_irq_stamp_keeps_the_oldest_until_the_line_is_high() && ok;
    return ok;
}
