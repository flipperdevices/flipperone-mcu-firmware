#include "power.h"
#include <furi_hal_nvm.h>
#include <settings/settings.h>

// True when a reset brings back the same time that is active now
bool power_auto_off_set_time_kept(Power* instance, uint32_t time_s) {
    furi_check(instance);
    power_auto_off_set_time(instance, time_s);
    uint32_t stored = 0;
    if(furi_hal_nvm_get_uint32(SETTINGS_POWER_AUTO_OFF_TIME, &stored) != FuriHalNvmStorageOK) {
        return false;
    }
    return stored == power_auto_off_get_time(instance);
}
