#include <cli/cli_command_device_info.h>
#include <power/power.h>

static void device_info_board_battery(CliCommandDeviceInfoCallback out) {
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

    out("battery_type", type, false, NULL);
    out("battery_type_code", code, false, NULL);
    out("battery_calibration_major", calibration_major, false, NULL);
    out("battery_calibration_minor", calibration_minor, false, NULL);
}

void cli_command_device_info_board(CliCommandDeviceInfoCallback out) {
    out("name", "Flipper One", false, NULL);
    device_info_board_battery(out);
}
