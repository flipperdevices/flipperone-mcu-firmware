#include "haptic.h"

#include <drivers/drv2605l/drv2605l.h>
#include <furi_hal_i2c_config.h>
#include <furi_hal_resources.h>
#include <api_lock.h>
#include <furi_hal_nvm.h>
#include <settings/settings.h>

#define TAG "Haptic"

#define HAPTIC_MAX_MESSAGES   (8)
#define HAPTIC_TIMEOUT_OFF_MS (3000)

struct Haptic {
    FuriEventLoop* event_loop;
    Drv2605l* haptic_header;
    FuriMessageQueue* message_queue;
    FuriEventLoopTimer* timer;
    HapticDevice device;
    bool enabled; // Written by the service thread, read by any
};

typedef enum {
    HapticMessageTypePlayEffect,
    HapticMessageTypeStart,
    HapticMessageTypeStop,
    HapticMessageTypeCalibrate,
    HapticMessageTypeSetEnabled,
} HapticMessageType;

typedef struct {
    HapticMessageType type;
    FuriApiLock lock;
    bool* result;
    union {
        struct {
            Drv2605lEffect effect_index;
            uint32_t time_ms;
        } play_effect;
        bool enabled;
    } as;
} HapticMessage;

static FURI_ALWAYS_INLINE void haptic_start_off_timer(Haptic* instance, uint32_t play_time_ms) {
    furi_assert(instance);
    drv2605l_enable(instance->haptic_header);
    furi_event_loop_timer_start(instance->timer, play_time_ms);
}

static void haptic_timer_callback(void* context) {
    furi_assert(context);
    Haptic* instance = (Haptic*)context;

    drv2605l_disable(instance->haptic_header);
}

// Stops whatever is currently being played: cancels the pending auto-off timer
// and issues the stop command, so calibration does not run while the driver is
// still driving the actuator.
static void haptic_stop_playback(Haptic* instance) {
    furi_assert(instance);

    if(furi_event_loop_timer_is_running(instance->timer)) {
        furi_event_loop_timer_stop(instance->timer);
    }
    drv2605l_trigger_go(instance->haptic_header, false);
    drv2605l_disable(instance->haptic_header);
}

// Runs auto-calibration, reads back the resulting coefficients and persists
// them to NVM. Returns true only if every step succeeded.
static bool haptic_auto_calibrate_and_save(Haptic* instance, Drv2605lCalibrationData* calib_data, uint32_t calib_data_size) {
    if(!drv2605l_auto_calibration(instance->haptic_header)) {
        FURI_LOG_E(TAG, "Haptic auto-calibration failed");
        return false;
    }

    FURI_LOG_I(TAG, "Haptic auto-calibration successful");

    if(!drv2605l_get_calibration_data(instance->haptic_header, calib_data)) {
        FURI_LOG_E(TAG, "Failed to get haptic calibration data after auto-calibration");
        return false;
    }

    if(furi_hal_nvm_set_struct(SETTINGS_HAPTIC_CALIB_DATA, calib_data, calib_data_size) != FuriHalNvmStorageOK) {
        FURI_LOG_E(TAG, "Failed to save haptic calibration data to NVM");
        return false;
    }

    FURI_LOG_I(TAG, "Saved haptic calibration data to NVM");
    return true;
}

static bool haptic_calibration(Haptic* instance, bool force_auto_calibration) {
    uint32_t calib_data_size = drv2605l_size_calibration_data(instance->haptic_header);
    Drv2605lCalibrationData* calib_data = malloc(calib_data_size);
    bool result = false;

    drv2605l_enable(instance->haptic_header);

    if(force_auto_calibration) {
        result = haptic_auto_calibrate_and_save(instance, calib_data, calib_data_size);
    } else if(furi_hal_nvm_get_struct(SETTINGS_HAPTIC_CALIB_DATA, calib_data, calib_data_size) == FuriHalNvmStorageOK) {
        if(drv2605l_set_calibration_data(instance->haptic_header, calib_data)) {
            FURI_LOG_I(TAG, "Loaded haptic calibration data from NVM");
            result = true;
        } else {
            FURI_LOG_E(TAG, "Failed to set haptic calibration data from NVM, running auto-calibration");
            result = haptic_auto_calibrate_and_save(instance, calib_data, calib_data_size);
        }
    } else {
        FURI_LOG_W(TAG, "No haptic calibration data in NVM");
        result = haptic_auto_calibrate_and_save(instance, calib_data, calib_data_size);
    }

    drv2605l_disable(instance->haptic_header);

    free(calib_data);
    return result;
}

static void haptic_message_queue_callback(FuriEventLoopObject* object, void* context) {
    furi_assert(context);
    Haptic* instance = context;
    furi_assert(object == instance->message_queue);

    HapticMessage msg;
    furi_check(furi_message_queue_get(instance->message_queue, &msg, 0) == FuriStatusOk);

    bool result = false;

    switch(msg.type) {
    case HapticMessageTypePlayEffect:
        // Queued before the haptics were turned off
        if(!instance->enabled) {
            break;
        }
        haptic_start_off_timer(instance, msg.as.play_effect.time_ms);
        drv2605l_trigger_set_effect_and_play(instance->haptic_header, msg.as.play_effect.effect_index);
        result = true;
        break;
    case HapticMessageTypeStart:
        if(!instance->enabled) {
            break;
        }
        haptic_start_off_timer(instance, HAPTIC_TIMEOUT_OFF_MS);
        drv2605l_trigger_go(instance->haptic_header, true);
        result = true;
        break;
    case HapticMessageTypeStop:
        haptic_start_off_timer(instance, HAPTIC_TIMEOUT_OFF_MS);
        drv2605l_trigger_go(instance->haptic_header, false);
        result = true;
        break;
    case HapticMessageTypeCalibrate:
        haptic_stop_playback(instance);
        result = haptic_calibration(instance, true);
        break;
    case HapticMessageTypeSetEnabled:
        __atomic_store_n(&instance->enabled, msg.as.enabled, __ATOMIC_RELAXED);
        if(furi_hal_nvm_set_bool(SETTINGS_HAPTIC_ENABLED, msg.as.enabled) != FuriHalNvmStorageOK) {
            FURI_LOG_E(TAG, "Failed to save %s", SETTINGS_HAPTIC_ENABLED);
        }
        if(!msg.as.enabled && instance->haptic_header) {
            haptic_stop_playback(instance);
        }
        result = true;
        break;
    default:
        furi_crash("Invalid message type");
        break;
    }

    if(msg.result) {
        *msg.result = result;
    }

    if(msg.lock) {
        api_lock_unlock(msg.lock);
    }
}

static void haptic_send_message(Haptic* instance, const HapticMessage* message) {
    furi_check(furi_message_queue_put(instance->message_queue, message, FuriWaitForever) == FuriStatusOk);

    if(message->lock) {
        api_lock_wait_unlock_and_free(message->lock);
    }
}

static Haptic* haptic_alloc(void) {
    Haptic* instance = (Haptic*)malloc(sizeof(Haptic));
    instance->event_loop = furi_event_loop_alloc();
    instance->message_queue = furi_message_queue_alloc(HAPTIC_MAX_MESSAGES, sizeof(HapticMessage));

    instance->haptic_header = drv2605l_init(&furi_hal_i2c_handle_control, &gpio_haptic_en, &gpio_haptic_pwm, DRV2605L_ADDRESS);
    if(instance->haptic_header) {
        instance->device |= HapticDeviceDrv2605l;
    } else {
        FURI_LOG_E(TAG, "Failed to initialize DRV2605L");
    }

    // Load or perform auto-calibration
    if(instance->haptic_header) {
        if(!haptic_calibration(instance, false)) {
            FURI_LOG_W(TAG, "Haptic calibration at startup failed");
        }
    }

    furi_event_loop_subscribe_message_queue(instance->event_loop, instance->message_queue, FuriEventLoopEventIn, haptic_message_queue_callback, instance);

    instance->timer = furi_event_loop_timer_alloc(instance->event_loop, haptic_timer_callback, FuriEventLoopTimerTypeOnce, instance);

    if(furi_hal_nvm_get_bool(SETTINGS_HAPTIC_ENABLED, &instance->enabled) != FuriHalNvmStorageOK) {
        instance->enabled = true;
    }

    furi_record_create(RECORD_HAPTIC, instance);

    return instance;
}

bool haptic_is_device_initialized(Haptic* instance, HapticDevice* device) {
    furi_check(instance);
    bool initialized = (instance->device & HapticDeviceDrv2605l) == HapticDeviceDrv2605l;

    if(device) {
        *device = instance->device;
    }
    if(!initialized) {
        FURI_LOG_E(TAG, "Haptic device not initialized");
    }
    return initialized;
}

int32_t haptic_srv(void* p) {
    UNUSED(p);

    Haptic* instance = haptic_alloc();
    furi_event_loop_run(instance->event_loop);

    return 0;
}

bool haptic_play_effect(Haptic* instance, Drv2605lEffect effect_index, uint32_t time_ms) {
    furi_check(instance);
    furi_check(effect_index < Drv2605lEffectCountMax);

    if(haptic_is_enabled(instance) && haptic_is_device_initialized(instance, NULL)) {
        const HapticMessage msg = {
            .type = HapticMessageTypePlayEffect,
            .as.play_effect =
                {
                    .effect_index = effect_index,
                    .time_ms = time_ms < HAPTIC_MIN_PLAYBACK_DURATION_MS ? HAPTIC_TIMEOUT_OFF_MS : time_ms,
                },
        };

        haptic_send_message(instance, &msg);
        return true;
    }
    return false;
}

bool haptic_start(Haptic* instance) {
    furi_check(instance);
    if(haptic_is_enabled(instance) && haptic_is_device_initialized(instance, NULL)) {
        const HapticMessage msg = {
            .type = HapticMessageTypeStart,
        };

        haptic_send_message(instance, &msg);
        return true;
    }
    return false;
}

bool haptic_stop(Haptic* instance) {
    furi_check(instance);
    if(haptic_is_device_initialized(instance, NULL)) {
        const HapticMessage msg = {
            .type = HapticMessageTypeStop,
        };

        haptic_send_message(instance, &msg);
        return true;
    }
    return false;
}

bool haptic_force_auto_calibrate(Haptic* instance) {
    furi_check(instance);
    if(!haptic_is_device_initialized(instance, NULL)) {
        return false;
    }

    // Calibration runs on the service thread. Block here until
    // haptic_message_queue_callback() has processed the request and released
    // the lock, so the caller gets the real outcome instead of just "queued".
    bool result = false;
    HapticMessage msg = {
        .type = HapticMessageTypeCalibrate,
        .lock = api_lock_alloc_locked(),
        .result = &result,
    };

    haptic_send_message(instance, &msg);
    return result;
}

void haptic_set_enabled(Haptic* instance, bool enabled) {
    furi_check(instance);
    HapticMessage msg = {
        .type = HapticMessageTypeSetEnabled,
        .lock = api_lock_alloc_locked(),
        .as.enabled = enabled,
    };
    haptic_send_message(instance, &msg);
}

bool haptic_is_enabled(Haptic* instance) {
    furi_check(instance);
    return __atomic_load_n(&instance->enabled, __ATOMIC_RELAXED);
}
