#include "../unit_tests.h"
#include <desktop/scenes/pocket_timers_i.h>

MU_TEST(pocket_timers_independent) {
    PocketTimers timers;
    pocket_timers_init(&timers);
    pocket_timers_update(&timers, 100, PocketTimersActionToggle);
    pocket_timers_update(&timers, 275, PocketTimersActionNext);
    pocket_timers_update(&timers, 600, PocketTimersActionToggle);
    pocket_timers_update(&timers, 1375, PocketTimersActionToggle);
    mu_check(pocket_timers_running(&timers));
    mu_check(!pocket_timers_can_sync(&timers));
    mu_assert_int_eq(PocketTimerPaused, timers.slots[1].state);
    const uint32_t paused = timers.slots[1].remaining_ms;
    mu_assert_int_eq(timers.slots[1].duration_ms - 775, paused);
    pocket_timers_update(&timers, 2000, PocketTimersActionSync);
    mu_check(!timers.linked);
    mu_assert_int_eq(PocketTimersCueFinish, pocket_timers_update(&timers, 180100, PocketTimersActionTick));
    mu_check(!pocket_timers_running(&timers));
    mu_check(!pocket_timers_can_sync(&timers));
    mu_assert_int_eq(paused, timers.slots[1].remaining_ms);
    pocket_timers_update(&timers, 200000, PocketTimersActionToggle);
    pocket_timers_update(&timers, 201000, PocketTimersActionTick);
    mu_assert_int_eq(paused - 1000, timers.slots[1].remaining_ms);
    mu_assert_int_eq(PocketTimerDone, timers.slots[0].state);
}

MU_TEST(pocket_timers_finish_together) {
    PocketTimers timers;
    pocket_timers_init(&timers);
    pocket_timers_update(&timers, 0, PocketTimersActionSync);
    mu_check(timers.linked);
    mu_check(pocket_timer_starting(&timers.slots[2]));
    mu_assert_int_eq(22 * 60, pocket_timer_seconds(&timers.slots[0]));
    mu_assert_int_eq(15 * 60, pocket_timer_seconds(&timers.slots[1]));
    mu_assert_int_eq(PocketTimersCueNone, pocket_timers_update(&timers, 899999, PocketTimersActionTick));
    mu_assert_int_eq(1, pocket_timer_seconds(&timers.slots[1]));
    mu_assert_int_eq(PocketTimersCueStart, pocket_timers_update(&timers, 900000, PocketTimersActionTick));
    mu_check(pocket_timer_starting(&timers.slots[1]));
    mu_assert_int_eq(600, pocket_timer_seconds(&timers.slots[1]));
    mu_assert_int_eq(PocketTimersCueNone, pocket_timers_update(&timers, 900001, PocketTimersActionTick));
    mu_assert_int_eq(PocketTimersCueStart, pocket_timers_update(&timers, 1320400, PocketTimersActionTick));
    mu_assert_int_eq(PocketTimersCueFinish, pocket_timers_update(&timers, 1500500, PocketTimersActionTick));
    mu_check(!timers.linked);
    mu_check(pocket_timers_can_sync(&timers));
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        mu_assert_int_eq(PocketTimerDone, timers.slots[i].state);
        mu_assert_int_eq(0, timers.slots[i].remaining_ms);
    }
    mu_assert_int_eq(PocketTimersCueNone, pocket_timers_update(&timers, 1600000, PocketTimersActionTick));
}

MU_TEST(pocket_timers_linked_pause_and_reset) {
    PocketTimers timers;
    pocket_timers_init(&timers);
    pocket_timers_update(&timers, 0, PocketTimersActionSync);
    pocket_timers_update(&timers, 899950, PocketTimersActionToggle);
    mu_check(!pocket_timers_running(&timers));
    pocket_timers_update(&timers, 900000, PocketTimersActionMore);
    pocket_timers_update(&timers, 1300000, PocketTimersActionToggle);
    mu_assert_int_eq(PocketTimersCueNone, pocket_timers_update(&timers, 1300049, PocketTimersActionTick));
    mu_assert_int_eq(PocketTimersCueStart, pocket_timers_update(&timers, 1300050, PocketTimersActionTick));
    pocket_timers_update(&timers, 1301000, PocketTimersActionReset);
    mu_check(!timers.linked);
    mu_assert_int_eq(180000, timers.slots[0].duration_ms);
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        mu_assert_int_eq(PocketTimerReady, timers.slots[i].state);
        mu_assert_int_eq(timers.slots[i].duration_ms, timers.slots[i].remaining_ms);
    }
}

MU_TEST(pocket_timers_equal_and_late) {
    PocketTimers timers;
    pocket_timers_init(&timers);
    timers.slots[1] = timers.slots[0];
    pocket_timers_update(&timers, 0, PocketTimersActionSync);
    mu_assert_int_eq(PocketTimersCueStart, pocket_timers_update(&timers, 1320000, PocketTimersActionTick));
    mu_check(pocket_timer_starting(&timers.slots[0]));
    mu_check(pocket_timer_starting(&timers.slots[1]));
    pocket_timers_update(&timers, 1321000, PocketTimersActionReset);
    pocket_timers_update(&timers, 1500000, PocketTimersActionSync);
    mu_assert_int_eq(PocketTimersCueFinish, pocket_timers_update(&timers, 4000000, PocketTimersActionTick));
    mu_assert_int_eq(PocketTimersCueNone, pocket_timers_update(&timers, 4001000, PocketTimersActionTick));
}

MU_TEST(pocket_timers_bounds_and_wrap) {
    PocketTimers timers;
    pocket_timers_init(&timers);
    pocket_timers_update(&timers, 0, PocketTimersActionPrevious);
    mu_assert_int_eq(2, timers.selected);
    for(size_t i = 0; i < 100; i++) {
        pocket_timers_update(&timers, 0, PocketTimersActionMinuteMore);
    }
    mu_assert_int_eq(99 * 60 + 45, pocket_timer_seconds(&timers.slots[2]));
    pocket_timers_update(&timers, 0, PocketTimersActionNext);
    for(size_t i = 0; i < 5; i++) {
        pocket_timers_update(&timers, 0, PocketTimersActionMinuteLess);
    }
    mu_assert_int_eq(15, pocket_timer_seconds(&timers.slots[0]));
    pocket_timers_update(&timers, UINT32_MAX - 999, PocketTimersActionToggle);
    pocket_timers_update(&timers, 0, PocketTimersActionTick);
    mu_assert_int_eq(14000, timers.slots[0].remaining_ms);
    mu_assert_int_eq(PocketTimersCueFinish, pocket_timers_update(&timers, 14000, PocketTimersActionToggle));
    mu_assert_int_eq(PocketTimerDone, timers.slots[0].state);
    pocket_timers_update(&timers, 16000, PocketTimersActionToggle);
    mu_assert_int_eq(15000, timers.slots[0].remaining_ms);
}

MU_TEST(pocket_timers_keys_at_expiry) {
    PocketTimers timers;
    pocket_timers_init(&timers);
    const uint32_t finish = timers.slots[2].duration_ms;
    pocket_timers_update(&timers, 0, PocketTimersActionSync);
    pocket_timers_update(&timers, finish, PocketTimersActionReset);
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        mu_assert_int_eq(PocketTimerReady, timers.slots[i].state);
        mu_assert_int_eq(timers.slots[i].duration_ms, timers.slots[i].remaining_ms);
    }

    pocket_timers_update(&timers, finish, PocketTimersActionSync);
    mu_assert_int_eq(PocketTimersCueFinish, pocket_timers_update(&timers, 2 * finish, PocketTimersActionSync));
    mu_check(!timers.linked);
    mu_check(!pocket_timers_running(&timers));

    const uint32_t duration = timers.slots[0].duration_ms;
    pocket_timers_update(&timers, 2 * finish, PocketTimersActionToggle);
    pocket_timers_update(&timers, 2 * finish + duration, PocketTimersActionLess);
    mu_assert_int_eq(PocketTimerDone, timers.slots[0].state);
    mu_assert_int_eq(duration, timers.slots[0].duration_ms);
}

MU_TEST_SUITE(pocket_timers_suite) {
    MU_RUN_TEST(pocket_timers_independent);
    MU_RUN_TEST(pocket_timers_finish_together);
    MU_RUN_TEST(pocket_timers_linked_pause_and_reset);
    MU_RUN_TEST(pocket_timers_equal_and_late);
    MU_RUN_TEST(pocket_timers_bounds_and_wrap);
    MU_RUN_TEST(pocket_timers_keys_at_expiry);
}

int run_pocket_timers_test(void) {
    MU_RUN_SUITE(pocket_timers_suite);
    return MU_EXIT_CODE;
}
