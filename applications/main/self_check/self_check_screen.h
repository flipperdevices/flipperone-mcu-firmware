/** @file The self check screen: which devices the MCU found at boot, the
 * serial, hardware and firmware versions, on a black background. Shared by the
 * self check app and the CPU app, which shows it while the host starts. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SelfCheckScreen SelfCheckScreen;

/** Check the devices found at MCU boot and prepare the texts */
SelfCheckScreen* self_check_screen_alloc(void);

void self_check_screen_free(SelfCheckScreen* instance);

/** True when every device was found */
bool self_check_screen_is_ok(const SelfCheckScreen* instance);

/** How often the animation wants a new frame */
#define SELF_CHECK_SCREEN_FRAME_MS 33

/** elapsed_ms for a screen without the animation */
#define SELF_CHECK_SCREEN_STATIC UINT32_MAX

/** Lay the screen out as a Clay element that fills its parent, under this
 * title, elapsed_ms into its animation or SELF_CHECK_SCREEN_STATIC. The texts
 * stay owned by the instance and the caller, keep them alive while rendering. */
void self_check_screen_layout(const SelfCheckScreen* instance, const char* title, uint32_t elapsed_ms);

#ifdef __cplusplus
}
#endif
