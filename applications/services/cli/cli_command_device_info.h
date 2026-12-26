/** @file
 * The device_info command: `key: value` lines about the device.
 */
#pragma once

#include <containers/pipe.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Prints one line, as furi_hal_info_get() calls it. */
typedef void (*CliCommandDeviceInfoCallback)(const char* key, const char* value, bool last, void* context);

void cli_command_device_info(PipeSide* pipe, FuriString* args, void* context);

/** The first lines: the device's name and what only this board has. Implemented
 * by the target in src/cli_command_device_info_board.c. */
void cli_command_device_info_board(CliCommandDeviceInfoCallback out);

#ifdef __cplusplus
}
#endif
