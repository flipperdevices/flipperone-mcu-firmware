/** @file
 * What the board does for the host service: the host's rails and the hardware
 * reset along with them. Implemented by the target in src/host_board.c.
 */
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HostBoard HostBoard;

HostBoard* host_board_alloc(void);

/** Wait until the board's services are done with the hardware a power cut
 * resets. Call before any function below. */
void host_board_wait_ready(HostBoard* instance);

bool host_board_is_powered(HostBoard* instance);

/** The host is powered by itself: it comes and goes without the board, and is
 * there once it reports. host_board_is_powered() is false then. */
bool host_board_is_self_powered(HostBoard* instance);

/** Cut the host's rails. The outputs stay with the host: follow with a start,
 * a maskrom or host_board_release(). */
void host_board_cut(HostBoard* instance);
/** Power the host after host_board_cut(). */
void host_board_start(HostBoard* instance);
/** Power the host into the SoC maskrom after host_board_cut(), or release the
 * strap of a host powered so. */
void host_board_maskrom(HostBoard* instance, bool enable);
/** Take the outputs back from a host that stays off. */
void host_board_release(HostBoard* instance);

/** Put back to defaults what must not outlive the host's power or the firmware. */
void host_board_reset_config(HostBoard* instance);
/** Power-cycle the whole device. Returns only on failure, with false, or just
 * before the power goes. */
bool host_board_reboot(HostBoard* instance);
/** Keep the device from turning itself off while the host is on. */
void host_board_hold_on(HostBoard* instance, bool hold);

#ifdef __cplusplus
}
#endif
