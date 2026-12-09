#include "power_cli.h"

#include <cli/args.h>
#include <toolbox/property.h>

#include <power/power.h>
#include <host/host.h>
#include "power_show_cli.h"
#include "power_consumption_cli.h"

typedef struct {
    const char* name;
    const char* arg_spec;
    const char* description;
    bool (*execute)(PipeSide*, FuriString*);
} PowerCmd;

static bool power_cli_off(PipeSide* pipe, FuriString* args) {
    UNUSED(pipe);
    UNUSED(args);
    Power* power = furi_record_open(RECORD_POWER);
    printf("Disconnect USB for shutdown\r\n");

    furi_delay_ms(100);
    bool success = false;
    do {
        power_bq2579x_usb_is_connected(power, &success);
        furi_delay_ms(1000);
    } while(success);

    success = power_bq2579x_set_power_switch(power, Bq2579xPowerShutdown);

    furi_record_close(RECORD_POWER);
    return success;
}

static bool power_cli_ship_mode(PipeSide* pipe, FuriString* args) {
    UNUSED(pipe);
    UNUSED(args);
    Power* power = furi_record_open(RECORD_POWER);
    printf("Disconnect USB for Ship Mode\r\n");

    furi_delay_ms(100);
    bool success = false;
    do {
        power_bq2579x_usb_is_connected(power, &success);
        furi_delay_ms(1000);
    } while(success);

    success = power_bq2579x_set_power_switch(power, Bq2579xPowerShipMode);

    furi_record_close(RECORD_POWER);
    return success;
}

static bool power_cli_reboot(PipeSide* pipe, FuriString* args) {
    UNUSED(pipe);
    UNUSED(args);
    Host* host = furi_record_open(RECORD_HOST);
    const bool success = host_system_reboot(host);
    furi_record_close(RECORD_HOST);
    return success;
}

static bool power_cli_boot(PipeSide* pipe, FuriString* args) {
    UNUSED(pipe);
    UNUSED(args);
    Host* host = furi_record_open(RECORD_HOST);
    host_enter_bootloader(host);
    furi_record_close(RECORD_HOST);
    return true;
}

static void power_cli_print_property(const char* key, const char* value, bool last, void* context) {
    UNUSED(last);
    UNUSED(context);
    printf("%-30s: %s\r\n", key, value);
}

// A value the device did not give is printed as n/a
#define POWER_CLI_OUT(ctx, ok, fmt, group, name, ...)                  \
    do {                                                               \
        if(ok) {                                                       \
            property_value_out(ctx, fmt, 2, group, name, __VA_ARGS__); \
        } else {                                                       \
            property_value_out(ctx, NULL, 2, group, name, "n/a");      \
        }                                                              \
    } while(0)

static bool power_cli_info(PipeSide* pipe, FuriString* args) {
    UNUSED(args);

    Power* power = furi_record_open(RECORD_POWER);
    FuriString* value = furi_string_alloc();
    FuriString* key = furi_string_alloc();

    PropertyValueContext prop_ctx = {
        .key = key,
        .value = value,
        .out = power_cli_print_property,
        .sep = '.',
        .last = false,
        .context = pipe,
    };
    const char* const charge_states[] = {
        [PowerChargeStateDischarging] = "discharging",
        [PowerChargeStateCharging] = "charging",
        [PowerChargeStateCharged] = "charged",
    };
    PowerChargeState charge_state;
    bool ok = power_get_charge_state(power, &charge_state);
    property_value_out(&prop_ctx, NULL, 1, "state", ok ? charge_states[charge_state] : "n/a");

    uint8_t charge;
    ok = power_bq28z620_get_relative_state_of_charge(power, &charge);
    POWER_CLI_OUT(&prop_ctx, ok, "%u%%", "BAT", "level", charge);
    float voltage_battery;
    ok = power_bq28z620_get_voltage(power, &voltage_battery);
    POWER_CLI_OUT(&prop_ctx, ok, "%.0f mV", "BAT", "voltage", voltage_battery * 1000.0f);
    int16_t current_battery;
    ok = power_bq28z620_get_current(power, &current_battery);
    POWER_CLI_OUT(&prop_ctx, ok, "%d mA", "BAT", "current", current_battery);
    float temperature_battery;
    ok = power_bq28z620_get_temperature(power, &temperature_battery);
    POWER_CLI_OUT(&prop_ctx, ok, "%.1fC", "BAT", "NTC", temperature_battery);

    uint16_t voltage_usb;
    ok = power_bq2579x_get_vbus_mv(power, &voltage_usb);
    POWER_CLI_OUT(&prop_ctx, ok, "%u mV", "USB", "voltage", voltage_usb);
    int16_t current_usb;
    ok = power_bq2579x_get_ibus_ma(power, &current_usb);
    POWER_CLI_OUT(&prop_ctx, ok, "%d mA", "USB", "current", current_usb);
    uint16_t ilim_usb;
    ok = power_bq2579x_get_ico_current_limit_ma(power, &ilim_usb);
    POWER_CLI_OUT(&prop_ctx, ok, "%u mA", "USB", "current_limit", ilim_usb);

    bool charge_enabled;
    ok = power_bq2579x_charge_is_enabled(power, &charge_enabled);
    POWER_CLI_OUT(&prop_ctx, ok, "%u", "charger", "enabled", charge_enabled);
    property_value_out(&prop_ctx, NULL, 2, "charger", "level_limit", "n/a");
    uint16_t ilim_battery;
    ok = power_bq2579x_get_charge_current_limit_ma(power, &ilim_battery);
    POWER_CLI_OUT(&prop_ctx, ok, "%u mA", "charger", "current_limit", ilim_battery);
    float temperature_charger;
    ok = power_bq2579x_get_charger_temperature(power, &temperature_charger);
    POWER_CLI_OUT(&prop_ctx, ok, "%.1fC", "charger", "temperature", temperature_charger);

    furi_string_free(value);
    furi_string_free(key);
    furi_record_close(RECORD_POWER);
    return true;
}

static const PowerCmd power_cmds[] = {
    {"info", "", "Show power info", power_cli_info},
    {"show", "", "Show power status", power_show_cli},
    {"consumption", "", "Show power consumption", power_consumption_cli},
    {"off", "", "Power off the device, WARNING: Powers on only when connected via USB.", power_cli_off},
    {"ship", "", "Enter ship mode", power_cli_ship_mode},
    {"reboot", "", "Reboot the device", power_cli_reboot},
    {"boot", "", "Boot MCU to bootloader", power_cli_boot}};

static void power_cli_print_usage(void) {
    printf("Usage:\r\npower <cmd>\r\nCmd list:\r\n");
    for(size_t i = 0; i < COUNT_OF(power_cmds); i++) {
        const PowerCmd* c = &power_cmds[i];
        printf("\t%s %s - %s\r\n", c->name, c->arg_spec, c->description);
    }
}

void power_cli(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(context);
    FuriString* cmd = furi_string_alloc();
    bool handled = false;

    if(args_read_string_and_trim(args, cmd)) {
        const char* cmd_str = furi_string_get_cstr(cmd);
        for(size_t i = 0; i < COUNT_OF(power_cmds); i++) {
            const PowerCmd* c = &power_cmds[i];
            if(strcmp(cmd_str, c->name) == 0) {
                if(!c->execute(pipe, args)) {
                    printf("usage: power %s %s\r\n", c->name, c->arg_spec);
                }
                handled = true;
                break;
            }
        }
    }

    if(!handled) {
        power_cli_print_usage();
    }

    furi_string_free(cmd);
}
