/** @file
 * Haptic service: plays DRV2605L effects from its thread; the user can turn the
 * haptics off.
 */
#pragma once
#include <furi.h>

#include <drivers/drv2605l/drv2605l_effect.h>

#define RECORD_HAPTIC "haptic"

typedef struct Haptic Haptic;

typedef enum {
    HapticDeviceDrv2605l = (1 << 0),
} HapticDevice;

#define HAPTIC_MIN_PLAYBACK_DURATION_MS 2

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Checks if the Haptic device is initialized.
 * 
 * @param instance The Haptic instance.
 * @param device Pointer to store the initialized device(s).
 * @return true  if initialization was successful, false otherwise.
 */
bool haptic_is_device_initialized(Haptic* instance, HapticDevice* device);

/**
 * @brief Plays a haptic effect on the device. The effect will be automatically stopped after time_ms has elapsed, or can be stopped early by calling haptic_stop.
 * 
 * @param instance The Haptic instance.
 * @param effect_index The index of the effect to play.
 * @param time_ms The duration to play the effect in milliseconds.
 * @return true if the effect was successfully played, false otherwise.
 */
bool haptic_play_effect(Haptic* instance, Drv2605lEffect effect_index, uint32_t time_ms);

/** Kept in NVM, on by default. While off, haptic_play_effect() and
 * haptic_start() play nothing and return false. */
void haptic_set_enabled(Haptic* instance, bool enabled);

bool haptic_is_enabled(Haptic* instance);

/**
 * @brief Starts previously played effect.
 * 
 * @param instance The Haptic instance.
 * @return true if the effect was successfully started, false otherwise.
 */
bool haptic_start(Haptic* instance);

/**
 * @brief Stops currently playing effect.
 * 
 * @param instance The Haptic instance.
 * @return true if the effect was successfully stopped, false otherwise.
 */
bool haptic_stop(Haptic* instance);

/**
 * @brief Forces the haptic device to perform auto-calibration.
 *
 * Blocks until the calibration completes. Stops any effect that is currently
 * playing. The resulting coefficients are stored in non-volatile memory.
 *
 * @param instance The Haptic instance.
 * @return true if the calibration succeeded, false otherwise (device not
 *         initialized, or the calibration itself failed).
 */
bool haptic_force_auto_calibrate(Haptic* instance);

#ifdef __cplusplus
}
#endif
