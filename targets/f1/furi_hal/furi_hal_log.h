#pragma once
#include <furi.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FuriHalLogOutputNone,
    FuriHalLogOutputRtt,
    FuriHalLogOutputSerial,
    FuriHalLogOutputAll,
} FuriHalLogOutput;

// call as soon as possible in the boot process to capture early logs
void furi_hal_log_init(FuriLogLevel level, FuriHalLogOutput output);

// call after hardware is ready to output logs
void furi_hal_log_hardware_init(void);

// wait until the log has left the wire, e.g. before halting the core on a crash
void furi_hal_log_flush(void);

#ifdef __cplusplus
}
#endif