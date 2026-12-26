#include "cli_command_device_info.h"
#include <furi_hal_info.h>

#include <cli/args.h>

static void cli_command_device_info_callback(const char* key, const char* value, bool last, void* context) {
    UNUSED(last);
    UNUSED(context);
    // Wider than the longest key
    printf("%-34s: %s\r\n", key, value);
}

void cli_command_device_info(PipeSide* pipe, FuriString* args, void* context) {
    UNUSED(pipe);
    UNUSED(args);
    UNUSED(context);

    cli_command_device_info_board(cli_command_device_info_callback);
    furi_hal_info_get(cli_command_device_info_callback, '_', NULL);
}
