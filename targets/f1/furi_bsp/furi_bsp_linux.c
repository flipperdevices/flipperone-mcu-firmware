#include "furi_bsp_linux.h"
#include "furi_bsp_expander.h"
#include "furi_bsp_speed.h"
#include <furi.h>

#define TAG "FuriHalBspLinux"

void furi_bsp_linux_init(void) {
    if(furi_bsp_expander_main_get_control_state() != FuriBspControlExpanderMainCpu) {
        furi_bsp_speed_set(FuriBspSpeedLow);
    }
}

void furi_bsp_linux_reset(void) {
    furi_bsp_main_reset();
    furi_bsp_speed_set(FuriBspSpeedLow);
}

void furi_bsp_linux_start(void) {
    furi_bsp_speed_set(FuriBspSpeedFull);
    uint32_t status = furi_bsp_expander_main_read_output();
    FURI_LOG_I(TAG, "Current expander output status: 0x%02lX", status);
    status |= OutputExpMainUsb20Sel | OutputExpMainVcc5v0SysS5En;
    FURI_LOG_I(TAG, "Setting expander output status: 0x%02lX", status);
    furi_bsp_expander_main_write_output(status);
    furi_bsp_expander_main_set_control(FuriBspControlExpanderMainCpu);
}

void furi_bsp_linux_maskrom(bool enable) {
    if(enable) {
        // The host is powered in maskrom too, and may boot a kernel from there
        furi_bsp_speed_set(FuriBspSpeedFull);
    }
    uint32_t status = furi_bsp_expander_main_read_output();
    FURI_LOG_I(TAG, "Current expander output status: 0x%02lX", status);
    if(enable) {
        status |= OutputExpMainUsb20Sel | OutputExpMainVcc5v0SysS5En | OutputExpMainMaskromEn;
    } else {
        status &= ~(OutputExpMainMaskromEn);
    }
    FURI_LOG_I(TAG, "Setting expander output status: 0x%02lX", status);
    furi_bsp_expander_main_write_output(status);
    furi_bsp_expander_main_set_control(FuriBspControlExpanderMainCpu);
}
