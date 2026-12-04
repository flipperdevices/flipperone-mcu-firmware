#include "cli_command_device_info.h"
#include <furi_hal_info.h>

#include <cli/args.h>
#include <power/power.h>

#define DEVICE_INFO_NAME "Flipper One"

static void cli_command_device_info_callback(const char* key, const char* value, bool last, void* context) {
    UNUSED(last);
    UNUSED(context);
    printf("%-30s: %s\r\n", key, value);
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
    const char* type_name = NULL;
    FuriString* calibration = furi_string_alloc_set_str("unknown");
    if(power_get_battery_info(power, &info)) {
        type_name = power_battery_type_name(info.battery_type);
        furi_string_printf(calibration, "%u.%u", info.golden_image_version_major, info.golden_image_version_minor);
    }
    furi_record_close(RECORD_POWER);

    cli_command_device_info_callback("battery_version", type_name ? type_name : "unknown", false, NULL);
    cli_command_device_info_callback("battery_calibration_version", furi_string_get_cstr(calibration), false, NULL);
    furi_string_free(calibration);
}

void cli_command_device_info(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);

    cli_command_device_info_print_name();
    cli_command_device_info_print_battery();
    furi_hal_info_get(cli_command_device_info_callback, '_', NULL);
}
