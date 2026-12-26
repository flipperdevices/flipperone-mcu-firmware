#include <cli/cli_command_device_info.h>

void cli_command_device_info_board(CliCommandDeviceInfoCallback out) {
    out("name", "FlipCTL Control Board", false, NULL);
}
