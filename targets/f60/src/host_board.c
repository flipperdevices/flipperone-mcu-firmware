#include <host/host_board.h>
#include <furi.h>

// The board is on the host's header, or on its USB port: the host has its own
// power, and the board can neither switch nor see it.

struct HostBoard {
    uint8_t unused;
};

HostBoard* host_board_alloc(void) {
    return malloc(sizeof(HostBoard));
}

void host_board_wait_ready(HostBoard* instance) {
    UNUSED(instance);
}

bool host_board_is_powered(HostBoard* instance) {
    UNUSED(instance);
    return false;
}

bool host_board_is_self_powered(HostBoard* instance) {
    UNUSED(instance);
    return true;
}

void host_board_cut(HostBoard* instance) {
    UNUSED(instance);
}

void host_board_start(HostBoard* instance) {
    UNUSED(instance);
}

void host_board_maskrom(HostBoard* instance, bool enable) {
    UNUSED(instance);
    UNUSED(enable);
}

void host_board_release(HostBoard* instance) {
    UNUSED(instance);
}

void host_board_reset_config(HostBoard* instance) {
    UNUSED(instance);
}

bool host_board_reboot(HostBoard* instance) {
    UNUSED(instance);
    return false;
}

void host_board_hold_on(HostBoard* instance, bool hold) {
    UNUSED(instance);
    UNUSED(hold);
}
