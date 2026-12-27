#include "drv2605l_reg.h"
#include "drv2605l.h"
#include <furi_hal_gpio.h>
#include <furi.h>

#include <furi_hal_i2c.h>

#define TAG "Drv2605l"

// Datasheet: LRA_RES_PERIOD step; LRA drive time = DRIVE_TIME * step + offset
#define DRV2605L_LRA_PERIOD_STEP_NS   (98460)
#define DRV2605L_DRIVE_TIME_STEP_NS   (100000)
#define DRV2605L_DRIVE_TIME_OFFSET_NS (500000)
#define DRV2605L_DRIVE_TIME_MAX       (31)

#ifdef DRV2605L_DEBUG_ENABLE
#define DRV2605L_DEBUG(...) FURI_LOG_D(__VA_ARGS__)
#else
#define DRV2605L_DEBUG(...)
#endif

struct Drv2605l {
    const FuriHalI2cBusHandle* i2c_handle;
    const GpioPin* pin_en;
    const GpioPin* pin_trigger;
    uint8_t address;
};

struct Drv2605lCalibrationData {
    uint8_t rated_voltage_reg;
    uint8_t overdrive_clamp_reg;
    uint8_t auto_cal_comp_reg;
    uint8_t auto_cal_bemf_reg;
    uint8_t feedback_reg;
    uint8_t control1_reg;
};

static int drv2605l_write_reg(Drv2605l* instance, Drv2605lReg reg, uint8_t* data) {
    furi_check(instance);

    uint8_t buffer[2] = {reg, *data};

    furi_hal_i2c_acquire(instance->i2c_handle);
    int ret = furi_hal_i2c_master_tx_blocking(instance->i2c_handle, instance->address, buffer, sizeof(buffer), FURI_HAL_I2C_TIMEOUT_US);
    furi_hal_i2c_release(instance->i2c_handle);

    if(ret == PICO_ERROR_GENERIC || ret == PICO_ERROR_TIMEOUT) {
        FURI_LOG_E(TAG, "Failed to write reg 0x%02X", reg);
    } else {
        DRV2605L_DEBUG(TAG, "Wrote reg 0x%02X: 0x%02X %08b", reg, data[0], data[0]);
    }

    return ret;
}

static int drv2605l_read_reg(Drv2605l* instance, Drv2605lReg reg, uint8_t* data) {
    furi_check(instance);
    furi_check(data);

    furi_hal_i2c_acquire(instance->i2c_handle);
    int ret = furi_hal_i2c_master_tx_blocking(instance->i2c_handle, instance->address, (uint8_t*)&reg, 1, FURI_HAL_I2C_TIMEOUT_US);
    if(!(ret == PICO_ERROR_GENERIC || ret == PICO_ERROR_TIMEOUT)) {
        uint8_t buffer[1] = {0};
        ret = furi_hal_i2c_master_rx_blocking(instance->i2c_handle, instance->address, buffer, sizeof(buffer), FURI_HAL_I2C_TIMEOUT_US);
        if(ret == PICO_ERROR_GENERIC || ret == PICO_ERROR_TIMEOUT) {
            FURI_LOG_E(TAG, "Failed to read reg 0x%02X", reg);
        } else {
            *data = buffer[0];
            DRV2605L_DEBUG(TAG, "Read reg 0x%02X: %08b", reg, buffer[0]);
        }
    } else {
        FURI_LOG_E(TAG, "Failed to write reg address 0x%02X for reading", reg);
    }
    furi_hal_i2c_release(instance->i2c_handle);

    return ret;
}

FURI_ALWAYS_INLINE void drv2605l_enable(Drv2605l* instance) {
    furi_hal_gpio_write(instance->pin_en, true);
}

FURI_ALWAYS_INLINE void drv2605l_disable(Drv2605l* instance) {
    furi_hal_gpio_write(instance->pin_en, false);
}

// Rated voltage, overdrive clamp and feedback must be written first
static bool drv2605l_auto_calibration_pass(Drv2605l* instance) {
    Drv2605lMode mode_reg = {
        .device_reset = 0, //Normal operation
        .standby = 0, //Active mode
        .mode_select = 0b111, //Auto-calibration mode
    };

    Drv2605lGo go_reg = {
        .go_bit = 1, //Start auto-calibration
    };

    if(drv2605l_write_reg(instance, Drv2605lRegMode, (uint8_t*)&mode_reg) < PICO_OK) {
        FURI_LOG_E(TAG, "Failed to write Mode reg for auto-calibration");
        return false;
    }
    if(drv2605l_write_reg(instance, Drv2605lRegGo, (uint8_t*)&go_reg) < PICO_OK) {
        FURI_LOG_E(TAG, "Failed to start auto-calibration");
        return false;
    }

    // Wait for completion
    bool completed = false;
    uint32_t timeout = furi_get_tick() + 2000;
    while(furi_get_tick() < timeout) {
        uint8_t go_status = 0;
        if(drv2605l_read_reg(instance, Drv2605lRegGo, &go_status) < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to read Go register during auto-calibration");
            return false;
        }
        Drv2605lGo* go_reg_status = (Drv2605lGo*)&go_status;
        if(go_reg_status->go_bit == 0) {
            completed = true;
            break;
        }
        furi_delay_ms(10);
    }

    if(!completed) {
        FURI_LOG_E(TAG, "Auto-calibration timed out");
        return false;
    }

    uint8_t status = 0;
    if(drv2605l_read_reg(instance, Drv2605lRegStatus, &status) < PICO_OK) {
        FURI_LOG_E(TAG, "Failed to read Status register after auto-calibration");
        return false;
    }
    Drv2605lStatus* status_reg = (Drv2605lStatus*)&status;

    if(status_reg->diagnostic_result) {
        FURI_LOG_E(TAG, "Auto-calibration failed: diagnostic result set");
        return false;
    }

    if(status_reg->over_current_flag) {
        FURI_LOG_E(TAG, "Auto-calibration failed: over-current flag set");
        return false;
    }

    if(status_reg->over_temperature_flag) {
        FURI_LOG_E(TAG, "Auto-calibration failed: over-temperature flag set");
        return false;
    }

    return true;
}

// Sets DRIVE_TIME to half the measured LRA period, so effects start at the resonance
static bool drv2605l_tune_drive_time(Drv2605l* instance) {
    uint8_t period = 0;
    if(drv2605l_read_reg(instance, Drv2605lRegLraResPeriod, &period) < PICO_OK) {
        FURI_LOG_E(TAG, "Failed to read LRA resonance period");
        return false;
    }
    if(period == 0) {
        FURI_LOG_E(TAG, "LRA resonance period not measured");
        return false;
    }

    int32_t half_period_ns = (int32_t)period * DRV2605L_LRA_PERIOD_STEP_NS / 2;
    int32_t drive_time = (half_period_ns - DRV2605L_DRIVE_TIME_OFFSET_NS + DRV2605L_DRIVE_TIME_STEP_NS / 2) / DRV2605L_DRIVE_TIME_STEP_NS;
    if(drive_time < 0) {
        drive_time = 0;
    } else if(drive_time > DRV2605L_DRIVE_TIME_MAX) {
        drive_time = DRV2605L_DRIVE_TIME_MAX;
    }

    uint8_t control1 = 0;
    if(drv2605l_read_reg(instance, Drv2605lRegControl1, &control1) < PICO_OK) {
        FURI_LOG_E(TAG, "Failed to read Control1 reg");
        return false;
    }
    Drv2605lControl1* control1_reg = (Drv2605lControl1*)&control1;
    control1_reg->drive_time = (uint8_t)drive_time;
    if(drv2605l_write_reg(instance, Drv2605lRegControl1, &control1) < PICO_OK) {
        FURI_LOG_E(TAG, "Failed to write Control1 reg");
        return false;
    }

    FURI_LOG_I(TAG, "LRA resonance %lu Hz (period %u), drive time %ld", 1000000000UL / ((uint32_t)period * DRV2605L_LRA_PERIOD_STEP_NS), period, drive_time);
    return true;
}

//https://www.ti.com/lit/an/sloa189/sloa189.pdf?ts=1763909348509&ref_url=https%253A%252F%252Fwww.google.com%252F
bool drv2605l_auto_calibration(Drv2605l* instance) {
    furi_check(instance);

    uint8_t rated_voltage_reg = 0x53; //Vrms = 2 <--Setting
    uint8_t overdrive_clamp_reg = 0xA0; //Vmax = 3 <--Setting
    Drv2605lFeedback feedback_reg = {
        .n_erm_lra = 1, //LRA
        .brake_factor = 3, //4x
        .loop_gain = 1, //Medium
        .bemf_gain = 2, //LRA: 15x (default)
    };

    int ret = 0;
    do {
        ret = drv2605l_write_reg(instance, Drv2605lRegRatedVoltage, &rated_voltage_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Rated Voltage reg for auto-calibration");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegOverdriveClamp, &overdrive_clamp_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Overdrive Clamp reg for auto-calibration");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegFeedback, (uint8_t*)&feedback_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Feedback reg for auto-calibration");
            break;
        }
    } while(0);

    if(ret < PICO_OK) {
        return false;
    }

    // Calibration depends on DRIVE_TIME: measure the resonance, retune, calibrate again
    if(!drv2605l_auto_calibration_pass(instance) || !drv2605l_tune_drive_time(instance) || !drv2605l_auto_calibration_pass(instance)) {
        return false;
    }

    FURI_LOG_I(TAG, "Auto-calibration successful");

    //Calib reg 0x18, 0x19, 0x1A (BEMFGain)
    uint8_t calib_data = 0;

    drv2605l_read_reg(instance, Drv2605lRegAutoCalComp, (uint8_t*)&calib_data);
    FURI_LOG_I(TAG, "Auto Cal Compensation: reg 0x%02X -> 0x%02X", Drv2605lRegAutoCalComp, calib_data);
    drv2605l_read_reg(instance, Drv2605lRegAutoCalBemf, (uint8_t*)&calib_data);
    FURI_LOG_I(TAG, "Auto Cal BEMF: reg 0x%02X -> 0x%02X", Drv2605lRegAutoCalBemf, calib_data);
    drv2605l_read_reg(instance, Drv2605lRegFeedback, (uint8_t*)&calib_data);
    FURI_LOG_I(TAG, "Feedback: reg 0x%02X -> 0x%02X", Drv2605lRegFeedback, calib_data);

    return true;
}

bool drv2605l_get_calibration_data(Drv2605l* instance, Drv2605lCalibrationData* calib_data) {
    furi_check(instance);
    furi_check(calib_data);
    int ret = 0;
    do {
        ret = drv2605l_read_reg(instance, Drv2605lRegRatedVoltage, (uint8_t*)&calib_data->rated_voltage_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to read Rated Voltage reg");
            break;
        }
        ret = drv2605l_read_reg(instance, Drv2605lRegOverdriveClamp, (uint8_t*)&calib_data->overdrive_clamp_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to read Overdrive Clamp reg");
            break;
        }
        ret = drv2605l_read_reg(instance, Drv2605lRegAutoCalComp, (uint8_t*)&calib_data->auto_cal_comp_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to read Auto Cal Comp reg");
            break;
        }
        ret = drv2605l_read_reg(instance, Drv2605lRegAutoCalBemf, (uint8_t*)&calib_data->auto_cal_bemf_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to read Auto Cal BEMF reg");
            break;
        }
        ret = drv2605l_read_reg(instance, Drv2605lRegFeedback, (uint8_t*)&calib_data->feedback_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to read Feedback reg");
            break;
        }
        ret = drv2605l_read_reg(instance, Drv2605lRegControl1, (uint8_t*)&calib_data->control1_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to read Control1 reg");
            break;
        }
    } while(0);
    return ret >= PICO_OK;
}

bool drv2605l_set_calibration_data(Drv2605l* instance, const Drv2605lCalibrationData* calib_data) {
    furi_check(instance);
    furi_check(calib_data);
    int ret = 0;
    do {
        ret = drv2605l_write_reg(instance, Drv2605lRegRatedVoltage, (uint8_t*)&calib_data->rated_voltage_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Rated Voltage reg");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegOverdriveClamp, (uint8_t*)&calib_data->overdrive_clamp_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Overdrive Clamp reg");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegAutoCalComp, (uint8_t*)&calib_data->auto_cal_comp_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Auto Cal Comp reg");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegAutoCalBemf, (uint8_t*)&calib_data->auto_cal_bemf_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Auto Cal BEMF reg");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegFeedback, (uint8_t*)&calib_data->feedback_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Feedback reg");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegControl1, (uint8_t*)&calib_data->control1_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Control1 reg");
            break;
        }
    } while(0);

    return ret >= PICO_OK;
}

uint32_t drv2605l_size_calibration_data(Drv2605l* instance) {
    furi_check(instance);
    UNUSED(instance);
    return sizeof(Drv2605lCalibrationData);
}

static bool drv2605l_load_settings(Drv2605l* instance) {
    furi_assert(instance);

    //Set LNA library
    Drv2605lLibSelect lib_select_reg = {
        .hi_z_mode = 0, //Normal mode
        .library_sel = 6, //LRA
    };
    Drv2605lControl1 control1_reg = {
        .startup_boost = 1, //enabled
        .ac_couple = 0, //DC coupled
        .drive_time = 16, // Half period measured on the fitted LRA; auto-calibration retunes it
    };
    Drv2605lControl2 control2_reg = {
        .bidir_input = 1, //Bidir input
        .brake_stabilizer = 0, //disabled
        .sample_time = 3, //300us
        .blanking_time = 1,
        .idiss_time = 1,
    };
    Drv2605lControl3 control3_reg = {
        .ng_thresh = 2, //4%
        .erm_open_loop = 0, //Closed loop
        .supply_comp_dis = 0, //Enabled
        .data_fomat_rtp = 0, //Signed
        .lra_drive_mode = 0, //Once per cycle
        .n_pwm_analog = 0, //PWM Input
        .lra_open_loop = 0, //Auto-resonance mode
    };
    Drv2605lControl4 control4_reg = {
        .auto_cal_time = 2, //500:700 ms (default)
        .otp_status = 0,
        .otp_program = 0, //OTP Memory has not been programmed
        .zc_det_time = 0, //100us
    };

    int ret = 0;
    do {
        ret = drv2605l_write_reg(instance, Drv2605lRegLibSelect, (uint8_t*)&lib_select_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Lib Select reg");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegControl1, (uint8_t*)&control1_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Control1 reg");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegControl2, (uint8_t*)&control2_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Control2 reg");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegControl3, (uint8_t*)&control3_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Control3 reg");
            break;
        }
        ret = drv2605l_write_reg(instance, Drv2605lRegControl4, (uint8_t*)&control4_reg);
        if(ret < PICO_OK) {
            FURI_LOG_E(TAG, "Failed to write Control4 reg");
            break;
        }
    } while(0);
    return ret >= PICO_OK;
}

bool drv2605l_reset(Drv2605l* instance) {
    furi_check(instance);

    Drv2605lMode mode_reg = {
        .device_reset = 1, //Software reset
    };

    int ret = drv2605l_write_reg(instance, Drv2605lRegMode, (uint8_t*)&mode_reg);
    furi_delay_ms(1); // Datasheet: >= 1 ms after reset before further commands

    return ret >= PICO_OK;
}

Drv2605l* drv2605l_init(const FuriHalI2cBusHandle* i2c_handle, const GpioPin* pin_en, const GpioPin* pin_trigger, uint8_t address) {
    Drv2605l* instance = (Drv2605l*)malloc(sizeof(Drv2605l));
    instance->i2c_handle = i2c_handle;
    instance->pin_en = pin_en;
    instance->pin_trigger = pin_trigger;
    instance->address = address;

    furi_hal_gpio_init_simple(instance->pin_en, GpioModeOutputPushPull);
    furi_hal_gpio_write(instance->pin_en, false);
    furi_delay_ms(10);
    furi_hal_gpio_write(instance->pin_en, true);
    furi_delay_ms(10);
    //Todo: GpioModeOutputPushPull
    //furi_hal_gpio_init_simple(instance->pin_trigger, GpioModeOutputPushPull);

    furi_hal_i2c_acquire(instance->i2c_handle);
    int ret = furi_hal_i2c_device_ready(instance->i2c_handle, instance->address, FURI_HAL_I2C_TIMEOUT_US);
    furi_hal_i2c_release(instance->i2c_handle);

    if(ret) {
        drv2605l_enable(instance);

        if(!drv2605l_reset(instance)) {
            FURI_LOG_E(TAG, "Failed to reset device");
        }

        if(!drv2605l_load_settings(instance)) {
            FURI_LOG_E(TAG, "Failed to load settings");
        }

        drv2605l_disable(instance);
    } else {
        FURI_LOG_E(TAG, "DRV2605L device not ready at address 0x%02X", instance->address);
        drv2605l_disable(instance);
        furi_hal_gpio_init_ex(instance->pin_en, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
        furi_hal_gpio_init_ex(instance->pin_trigger, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
        free(instance);
        return NULL;
    }

    return instance;
}

void drv2605l_deinit(Drv2605l* instance) {
    furi_check(instance);
    drv2605l_disable(instance);
    furi_hal_gpio_init_ex(instance->pin_en, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
    furi_hal_gpio_init_ex(instance->pin_trigger, GpioModeInput, GpioPullNo, GpioSpeedLow, GpioAltFnUnused);
    free(instance);
}

void drv2605l_trigger_set_effect(Drv2605l* instance, Drv2605lModeTrigger trigger_mode, Drv2605lEffect effect_index) {
    furi_check(instance);

    Drv2605lMode mode_reg = {
        .device_reset = 0, //Normal operation
        .standby = 0, //Active mode
        .mode_select = trigger_mode, //Internal trigger mode
    };
    uint8_t wawe_seq_reg = Drv2605lEffectNone; //Stop

    drv2605l_write_reg(instance, Drv2605lRegMode, (uint8_t*)&mode_reg);
    drv2605l_write_reg(instance, Drv2605lRegWaveSeq0, (uint8_t*)&effect_index);
    drv2605l_write_reg(instance, Drv2605lRegWaveSeq1, (uint8_t*)&wawe_seq_reg);
}

void drv2605l_trigger_go(Drv2605l* instance, bool play) {
    furi_check(instance);

    Drv2605lGo go_reg = {
        .go_bit = play ? 1 : 0, //Start/Stop effect
    };
    drv2605l_write_reg(instance, Drv2605lRegGo, (uint8_t*)&go_reg);
}

void drv2605l_trigger_set_effect_and_play(Drv2605l* instance, Drv2605lEffect effect_index) {
    furi_check(instance);

    Drv2605lMode mode_reg = {
        .device_reset = 0, //Normal operation
        .standby = 0, //Active mode
        .mode_select = Drv2605lModeTriggerGo, //Internal trigger mode
    };
    Drv2605lGo go_reg = {
        .go_bit = 1, //Start effect
    };
    uint8_t wawe_seq_reg = Drv2605lEffectNone; //Stop

    drv2605l_write_reg(instance, Drv2605lRegMode, (uint8_t*)&mode_reg);
    drv2605l_write_reg(instance, Drv2605lRegWaveSeq0, (uint8_t*)&effect_index);
    drv2605l_write_reg(instance, Drv2605lRegWaveSeq1, (uint8_t*)&wawe_seq_reg);
    drv2605l_write_reg(instance, Drv2605lRegGo, (uint8_t*)&go_reg);
}

void drv2605l_test_all_effects(Drv2605l* instance) {
    furi_check(instance);
    drv2605l_enable(instance);
    for(uint8_t i = Drv2605lEffectStrongClick_100; i <= Drv2605lEffectCountMax; i++) {
        FURI_LOG_I(TAG, "Playing effect %d", i);
        drv2605l_trigger_set_effect_and_play(instance, (Drv2605lEffect)(i));
        furi_delay_ms(1000);
    }
    drv2605l_disable(instance);
}
