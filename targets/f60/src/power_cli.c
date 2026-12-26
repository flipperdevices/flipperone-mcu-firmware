#include <furi.h>
#include <furi_hal_power.h>
#include <cli/args.h>
#include <cli/cli_command.h>
#include <host/host.h>

// The names of the Flipper One command: scripts use them
void power_cli(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(context);
    FuriString* cmd = furi_string_alloc();
    args_read_string_and_trim(args, cmd);

    if(furi_string_equal_str(cmd, "reboot")) {
        furi_hal_power_reset();
    } else if(furi_string_equal_str(cmd, "boot")) {
        Host* host = furi_record_open(RECORD_HOST);
        host_enter_bootloader(host);
        furi_record_close(RECORD_HOST);
    } else {
        printf("Usage:\r\npower <cmd>\r\nCmd list:\r\n");
        printf("\treboot - Reboot the device\r\n");
        printf("\tboot - Boot MCU to bootloader\r\n");
    }

    furi_string_free(cmd);
}
