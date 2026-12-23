#include "furi_bsp_linux.h"
#include "furi_bsp_expander.h"
#include "furi_bsp_saradc.h"
#include <furi.h>

#define TAG "FuriHalBspLinux"

#define POWER_PINS   (OutputExpMainUsb20Sel | OutputExpMainVcc5v0SysS5En)
#define MASKROM_PINS (OutputExpMainMaskromEn)

void furi_bsp_linux_reset(void) {
    furi_bsp_expander_main_reset();
}

static void furi_bsp_linux_modify_pin_state(uint32_t set_mask, uint32_t clear_mask) {
    uint32_t status = furi_bsp_expander_main_read_output();
    FURI_LOG_I(TAG, "Current expander output status: 0x%02lX", status);

    status |= set_mask;
    status &= ~clear_mask;

    FURI_LOG_I(TAG, "Setting expander output status: 0x%02lX", status);
    furi_bsp_expander_main_write_output(status);
    furi_bsp_expander_main_set_control(FuriBspControlExpanderMainCpu);
}

void furi_bsp_linux_start(void) {
    furi_bsp_saradc_set_id(FuriBspSaradcId1);
    furi_bsp_linux_modify_pin_state(POWER_PINS, 0);
}

void furi_bsp_linux_recovery(bool enable) {
    if(enable) {
        furi_bsp_saradc_set_id(FuriBspSaradcId11);
        furi_bsp_linux_modify_pin_state(POWER_PINS, 0);
    } else {
        furi_bsp_saradc_set_id(FuriBspSaradcId1);
    }
}

void furi_bsp_linux_maskrom(bool enable) {
    if(enable) {
        furi_bsp_linux_modify_pin_state(POWER_PINS | MASKROM_PINS, 0);
    } else {
        furi_bsp_linux_modify_pin_state(0, MASKROM_PINS);
    }
}
