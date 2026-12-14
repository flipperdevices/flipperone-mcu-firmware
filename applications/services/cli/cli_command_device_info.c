#include "cli_command_device_info.h"
#include <furi_hal_info.h>

#include <cli/args.h>
#include <power/power.h>

#define DEVICE_INFO_NAME "Flipper One"

static void cli_command_device_info_callback(const char* key, const char* value, bool last, void* context) {
    UNUSED(last);
    UNUSED(context);
    // Wider than the longest key
    printf("%-34s: %s\r\n", key, value);
}

static void cli_command_device_info_print_name() {
    FuriString* name = furi_string_alloc();
    furi_string_set_str(name, DEVICE_INFO_NAME);
    cli_command_device_info_callback("name", furi_string_get_cstr(name), false, NULL);
    furi_string_free(name);
}

static void cli_command_device_info_print_battery() {
    Power* power = furi_record_open(RECORD_POWER);
    PowerBatteryInfo info;
    char type[24] = "n/a";
    char code[8] = "n/a";
    char calibration_major[8] = "n/a";
    char calibration_minor[8] = "n/a";
    if(power_get_battery_info(power, &info)) {
        const char* name = power_battery_type_name(info.battery_type);
        snprintf(type, sizeof(type), "%s", name ? name : "n/a");
        snprintf(code, sizeof(code), "%u", (unsigned)info.battery_type);
        snprintf(calibration_major, sizeof(calibration_major), "%u", (unsigned)info.calibration_major);
        snprintf(calibration_minor, sizeof(calibration_minor), "%u", (unsigned)info.calibration_minor);
    }
    furi_record_close(RECORD_POWER);

    cli_command_device_info_callback("battery_type", type, false, NULL);
    cli_command_device_info_callback("battery_type_code", code, false, NULL);
    cli_command_device_info_callback("battery_calibration_major", calibration_major, false, NULL);
    cli_command_device_info_callback("battery_calibration_minor", calibration_minor, false, NULL);
}

void cli_command_device_info(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);

    cli_command_device_info_print_name();
    cli_command_device_info_print_battery();
    furi_hal_info_get(cli_command_device_info_callback, '_', NULL);
}
