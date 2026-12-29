/**
 * @file power_test.c
 * @brief Tests for the power service: the battery info from the gauge and the auto power off time.
 */

#include "../unit_tests.h"
#include <power/power_i.h>
#include <furi_hal_nvm.h>
#include <settings/settings.h>
#include <string.h>

// The values docs/protocols/BatteryInfo.md fixes for the payload version 1
#define TEST_PAYLOAD_SIZE     32
#define TEST_MAGIC            0xA5
#define TEST_VERSION          0x01
#define TEST_TYPE_THANKSUN_A2 0x00

static void power_test_payload(uint8_t payload[TEST_PAYLOAD_SIZE], uint8_t magic, uint8_t version, uint8_t type, uint8_t major, uint8_t minor) {
    memset(payload, 0, TEST_PAYLOAD_SIZE);
    payload[0] = magic;
    payload[1] = version;
    payload[2] = type;
    payload[3] = major;
    payload[4] = minor;
}

static PowerBatteryInfo power_test_info(void) {
    const PowerBatteryInfo untouched = {
        .battery_type = PowerBatteryTypeThanksunA2,
        .calibration_major = 0x11,
        .calibration_minor = 0x22,
    };
    return untouched;
}

MU_TEST(power_battery_info_valid) {
    uint8_t payload[TEST_PAYLOAD_SIZE];
    power_test_payload(payload, TEST_MAGIC, TEST_VERSION, TEST_TYPE_THANKSUN_A2, 3, 0);
    PowerBatteryInfo info = power_test_info();

    mu_assert(power_battery_info_parse(payload, &info), "a valid payload is refused");
    mu_assert_int_eq(PowerBatteryTypeThanksunA2, info.battery_type);
    mu_assert_int_eq(3, info.calibration_major);
    mu_assert_int_eq(0, info.calibration_minor);
}

MU_TEST(power_battery_info_wrong_magic) {
    uint8_t payload[TEST_PAYLOAD_SIZE];
    power_test_payload(payload, TEST_MAGIC + 1, TEST_VERSION, TEST_TYPE_THANKSUN_A2, 3, 0);
    PowerBatteryInfo info = power_test_info();
    const PowerBatteryInfo before = info;

    mu_assert(!power_battery_info_parse(payload, &info), "a wrong magic is accepted");
    mu_assert_mem_eq(&before, &info, sizeof(info));
}

MU_TEST(power_battery_info_wrong_version) {
    uint8_t payload[TEST_PAYLOAD_SIZE];
    power_test_payload(payload, TEST_MAGIC, TEST_VERSION + 1, TEST_TYPE_THANKSUN_A2, 3, 0);
    PowerBatteryInfo info = power_test_info();
    const PowerBatteryInfo before = info;

    mu_assert(!power_battery_info_parse(payload, &info), "an unknown structure version is accepted");
    mu_assert_mem_eq(&before, &info, sizeof(info));
}

MU_TEST(power_battery_info_unknown_type) {
    uint8_t payload[TEST_PAYLOAD_SIZE];
    PowerBatteryInfo info = power_test_info();
    const PowerBatteryInfo before = info;

    power_test_payload(payload, TEST_MAGIC, TEST_VERSION, PowerBatteryTypeCount, 3, 0);
    mu_assert(!power_battery_info_parse(payload, &info), "the first unknown type is accepted");

    power_test_payload(payload, TEST_MAGIC, TEST_VERSION, 0xFF, 3, 0);
    mu_assert(!power_battery_info_parse(payload, &info), "the last unknown type is accepted");
    mu_assert_mem_eq(&before, &info, sizeof(info));
}

MU_TEST(power_battery_info_reserved_ignored) {
    uint8_t payload[TEST_PAYLOAD_SIZE];
    power_test_payload(payload, TEST_MAGIC, TEST_VERSION, TEST_TYPE_THANKSUN_A2, 3, 0);
    memset(&payload[5], 0xFF, TEST_PAYLOAD_SIZE - 5);
    PowerBatteryInfo info = power_test_info();

    mu_assert(power_battery_info_parse(payload, &info), "a payload with a used reserved tail is refused");
    mu_assert_int_eq(PowerBatteryTypeThanksunA2, info.battery_type);
    mu_assert_int_eq(3, info.calibration_major);
}

MU_TEST(power_battery_info_calibration_extremes) {
    uint8_t payload[TEST_PAYLOAD_SIZE];
    power_test_payload(payload, TEST_MAGIC, TEST_VERSION, TEST_TYPE_THANKSUN_A2, 0xFF, 0xFF);
    PowerBatteryInfo info = power_test_info();

    mu_assert(power_battery_info_parse(payload, &info), "the largest calibration is refused");
    mu_assert_int_eq(0xFF, info.calibration_major);
    mu_assert_int_eq(0xFF, info.calibration_minor);
}

MU_TEST(power_auto_off_time_saved) {
    Power* power = furi_record_open(RECORD_POWER);
    const uint32_t previous = power_auto_off_get_time(power);
    uint32_t previous_stored = 0;
    const bool had_stored = furi_hal_nvm_get_uint32(SETTINGS_POWER_AUTO_OFF_TIME, &previous_stored) == FuriHalNvmStorageOK;

    const bool saved = power_auto_off_set_time_kept(power, 5 * 60);
    const uint32_t active = power_auto_off_get_time(power);
    uint32_t stored = 0;
    const FuriHalNvmStorage stored_res = furi_hal_nvm_get_uint32(SETTINGS_POWER_AUTO_OFF_TIME, &stored);

    const bool saved_never = power_auto_off_set_time_kept(power, 0);
    const uint32_t active_never = power_auto_off_get_time(power);
    uint32_t stored_never = 1;
    const FuriHalNvmStorage stored_never_res = furi_hal_nvm_get_uint32(SETTINGS_POWER_AUTO_OFF_TIME, &stored_never);

    const bool restored = power_auto_off_set_time_kept(power, previous);
    if(!had_stored) {
        furi_hal_nvm_delete(SETTINGS_POWER_AUTO_OFF_TIME);
    }
    furi_record_close(RECORD_POWER);

    mu_assert(saved, "saving 5 minutes failed");
    mu_assert_int_eq(5 * 60, active);
    mu_assert_int_eq(FuriHalNvmStorageOK, stored_res);
    mu_assert_int_eq(5 * 60, stored);
    mu_assert(saved_never, "saving Never failed");
    mu_assert_int_eq(0, active_never);
    mu_assert_int_eq(FuriHalNvmStorageOK, stored_never_res);
    mu_assert_int_eq(0, stored_never);
    mu_assert(restored, "restoring the timeout failed");
}

MU_TEST_SUITE(power_suite) {
    MU_RUN_TEST(power_battery_info_valid);
    MU_RUN_TEST(power_battery_info_wrong_magic);
    MU_RUN_TEST(power_battery_info_wrong_version);
    MU_RUN_TEST(power_battery_info_unknown_type);
    MU_RUN_TEST(power_battery_info_reserved_ignored);
    MU_RUN_TEST(power_battery_info_calibration_extremes);
    MU_RUN_TEST(power_auto_off_time_saved);
}

int run_power_test(void) {
    MU_RUN_SUITE(power_suite);
    return MU_EXIT_CODE;
}
