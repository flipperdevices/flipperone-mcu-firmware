#include <furi_hal.h>
#include <cli/args.h>
#include <cli/cli_registry.h>
#include <cli/cli_commands.h>
#include <applications.h>

#include "cli_command_gpio.h"
#include "cli_command_screen.h"
#include "cli_command_i2c.h"
#include "cli_commands_common.h"
#include "cli_command_device_info.h"
#include "cli_vcp.h"
#include "cli_uart.h"

static void cli_commands_init(CliRegistry* registry) {
    cli_registry_add_command(registry, "uptime", CliCommandFlagDefault, cli_command_uptime, NULL);
    cli_registry_add_command(registry, "log", CliCommandFlagDefault, cli_command_log, NULL);
    cli_registry_add_command(registry, "top", CliCommandFlagDefault, cli_command_top, NULL);
    cli_registry_add_command(registry, "free", CliCommandFlagDefault, cli_command_free, NULL);
    cli_registry_add_command(registry, "free_blocks", CliCommandFlagDefault, cli_command_free_blocks, NULL);
    cli_registry_add_command(registry, "i2c", CliCommandFlagDefault, cli_command_i2c, NULL);
    cli_registry_add_command(registry, "expander_ext", CliCommandFlagDefault, cli_command_expander_ext, NULL);
    cli_registry_add_command(registry, "clock_out", CliCommandFlagDefault, cli_command_clock_out, NULL);
    cli_registry_add_command(registry, "gpio", CliCommandFlagDefault, cli_command_gpio, NULL);
    cli_registry_add_command(registry, "screen", CliCommandFlagDefault, cli_command_screen, NULL);
    cli_registry_add_command(registry, "nvm", CliCommandFlagDefault, cli_command_nvm, NULL);
    cli_registry_add_command(registry, "device_info", CliCommandFlagDefault, cli_command_device_info, NULL);
    cli_registry_add_command(registry, "otp", CliCommandFlagDefault, cli_command_otp, NULL);
    cli_registry_add_command(registry, "crash", CliCommandFlagDefault, cli_command_crash, NULL);
    cli_registry_add_command(registry, "key_combo_test", CliCommandFlagDefault, cli_command_key_combo_test, NULL);

    for(size_t i = 0; i < FLIPPER_CLI_COMMANDS_COUNT; i++) {
        const FlipperInternalCommandApplication* command = &FLIPPER_CLI_COMMANDS[i];
        cli_registry_add_command_ex(registry, command->name, command->flags, command->callback, NULL, command->stack_size);
    }
}

int32_t cli_on_system_start(void* p) {
    UNUSED(p);
    CliRegistry* registry = cli_registry_alloc();
    cli_commands_init(registry);
    furi_record_create(RECORD_CLI, registry);
    CliVcp* cli_vcp = furi_record_open(RECORD_CLI_VCP);
    cli_vcp_enable(cli_vcp);
    CliUart* cli_uart = furi_record_open(RECORD_CLI_UART);
    cli_uart_enable(cli_uart);
    furi_record_close(RECORD_CLI_VCP);
    return 0;
}
