#include <furi_hal_handoff.h>

// TODO: This entire module is currently a stub

void furi_hal_handoff_init(void) { }

void furi_hal_handoff_set_boot_mode(FuriHalHandoffBootMode boot_mode) {
    furi_check(boot_mode == FuriHalHandoffBootModeNormal);
}

FuriHalHandoffBootMode furi_hal_handoff_get_boot_mode(void) {
    return FuriHalHandoffBootModeNormal;
}

void furi_hal_handoff_set_fault_data(uint32_t value) {
    UNUSED(value);
}

uint32_t furi_hal_handoff_get_fault_data(void) {
    return 0;
}
