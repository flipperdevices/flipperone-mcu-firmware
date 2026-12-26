#include <host/host_board.h>
#include <furi.h>
#include <furi_bsp_expander.h>
#include <furi_bsp_linux.h>
#include <pd/pd.h>
#include <power/power.h>
#include <usb_mux/usb_mux.h>

#define TAG "HostBoard"

#define HOST_BOARD_REBOOT_ATTEMPTS 3

struct HostBoard {
    Power* power;
};

HostBoard* host_board_alloc(void) {
    HostBoard* instance = malloc(sizeof(HostBoard));
    instance->power = furi_record_open(RECORD_POWER);
    return instance;
}

void host_board_wait_ready(HostBoard* instance) {
    furi_check(instance);
    // Wait for the mux probe: powering the host resets the expander, cutting its power
    furi_record_open(RECORD_USBMUX);
    furi_record_close(RECORD_USBMUX);
}

// The expander is the CPU's exactly while the host is powered
bool host_board_is_powered(HostBoard* instance) {
    furi_check(instance);
    return furi_bsp_expander_main_get_control_state() == FuriBspControlExpanderMainCpu;
}

bool host_board_is_self_powered(HostBoard* instance) {
    UNUSED(instance);
    return false;
}

void host_board_cut(HostBoard* instance) {
    furi_check(instance);
    power_output_hand_over(instance->power);
    furi_bsp_linux_reset();
}

void host_board_start(HostBoard* instance) {
    furi_check(instance);
    furi_bsp_linux_start();
}

void host_board_maskrom(HostBoard* instance, bool enable) {
    furi_check(instance);
    furi_bsp_linux_maskrom(enable);
}

void host_board_release(HostBoard* instance) {
    furi_check(instance);
    power_output_restore(instance->power);
}

void host_board_reset_config(HostBoard* instance) {
    furi_check(instance);
    Pd* pd = furi_record_open(RECORD_PD);
    pd_reset_config(pd);
    furi_record_close(RECORD_PD);

    power_bq2579x_reset_config(instance->power);
}

// A charger that does not answer would hold the host thread
bool host_board_reboot(HostBoard* instance) {
    furi_check(instance);
    for(size_t i = 0; i < HOST_BOARD_REBOOT_ATTEMPTS; i++) {
        if(power_bq2579x_set_power_switch(instance->power, Bq2579xPowerReset)) {
            return true;
        }
        furi_delay_ms(1000);
    }
    FURI_LOG_E(TAG, "System reboot: the charger did not take the power reset");
    return false;
}

void host_board_hold_on(HostBoard* instance, bool hold) {
    furi_check(instance);
    power_auto_off_hold(instance->power, hold);
}
