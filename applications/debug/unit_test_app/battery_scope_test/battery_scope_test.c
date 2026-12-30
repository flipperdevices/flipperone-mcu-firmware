#include "../unit_tests.h"
#include <desktop/scenes/battery_scope_i.h>

MU_TEST(battery_scope_signed_readings) {
    BatteryScopeTrace trace = {0};
    battery_scope_record(&trace, 0, true, INT16_MIN);
    battery_scope_record(&trace, 1000, true, INT16_MAX);
    battery_scope_record(&trace, 2000, true, -299);

    mu_assert_int_eq(3, trace.valid);
    mu_assert_int_eq(-100, trace.average_ma);
    mu_assert_int_eq(2, trace.low);
    mu_assert_int_eq(1, trace.high);
    mu_assert_int_eq(INT16_MIN, trace.ma[trace.low]);
}

MU_TEST(battery_scope_gaps) {
    BatteryScopeTrace trace = {0};
    battery_scope_record(&trace, 0, false, 100);
    mu_assert_int_eq(0, trace.valid);
    mu_assert_int_eq(BATTERY_SCOPE_GAP, trace.ma[0]);

    battery_scope_record(&trace, 1000, true, 0);
    battery_scope_record(&trace, 4000, true, -50);
    mu_assert_int_eq(5, trace.count);
    mu_assert_int_eq(2, trace.valid);
    mu_assert_int_eq(-25, trace.average_ma);
    mu_assert_int_eq(BATTERY_SCOPE_GAP, trace.ma[1]);
    mu_assert_int_eq(BATTERY_SCOPE_GAP, trace.ma[2]);
    mu_assert_int_eq(3, trace.high);

    battery_scope_record(&trace, 4000 + BATTERY_SCOPE_SAMPLES * 1000, true, 80);
    mu_assert_int_eq(1, trace.count);
    mu_assert_int_eq(80, trace.average_ma);
}

MU_TEST(battery_scope_peak_expiry) {
    BatteryScopeTrace trace = {0};
    battery_scope_record(&trace, 0, true, 500);
    for(size_t i = 1; i < BATTERY_SCOPE_SAMPLES; i++) {
        battery_scope_record(&trace, i * 1000, true, -200);
    }
    mu_assert_int_eq(BATTERY_SCOPE_SAMPLES - 1, trace.high);
    battery_scope_record(&trace, BATTERY_SCOPE_SAMPLES * 1000, true, -200);
    mu_assert_int_eq(BATTERY_SCOPE_SAMPLES, trace.count);
    mu_assert_int_eq(-200, trace.average_ma);
    mu_assert_int_eq(0, trace.high);
    mu_assert_int_eq(0, trace.low);
}

MU_TEST(battery_scope_tick_wrap) {
    BatteryScopeTrace trace = {0};
    battery_scope_record(&trace, UINT32_MAX - 700, true, -60);
    battery_scope_record(&trace, 290, true, 20);
    battery_scope_record(&trace, 310, true, 40);
    mu_assert_int_eq(2, trace.count);
    mu_assert_int_eq(40, trace.ma[0]);
    mu_assert_int_eq(-10, trace.average_ma);
}

MU_TEST_SUITE(battery_scope_suite) {
    MU_RUN_TEST(battery_scope_signed_readings);
    MU_RUN_TEST(battery_scope_gaps);
    MU_RUN_TEST(battery_scope_peak_expiry);
    MU_RUN_TEST(battery_scope_tick_wrap);
}

int run_battery_scope_test(void) {
    MU_RUN_SUITE(battery_scope_suite);
    return MU_EXIT_CODE;
}
