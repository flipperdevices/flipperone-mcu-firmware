/** @file
 * NVM keys of the settings.
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define SETTINGS_LED_GROUP_LINK      "LedGroupLinkBrightness"
#define SETTINGS_LED_GROUP_POWER     "LedGroupPowerBrightness"
#define SETTINGS_LED_GROUP_WATTMETER "LedGroupWattmeterBrightness"
#define SETTINGS_LED_BACKLIGHT       "LedBacklightBrightness"
#define SETTINGS_LED_BACKLIGHT_TIME  "LedBacklightTime"

#define SETTINGS_HAPTIC_CALIB_DATA "HapticCalibrationData"
#define SETTINGS_HAPTIC_ENABLED    "HapticEnabled"

#define SETTINGS_FLIPCTL_AUTOSTART "FlipCtlAutostart"

#define SETTINGS_POWER_AUTO_OFF_TIME "PowerAutoOffTime"
#define SETTINGS_POWER_GPIO_5V0      "PowerGpio5v0Enabled"
#define SETTINGS_POWER_GPIO_3V3      "PowerGpio3v3Enabled"
#define SETTINGS_POWER_UP_PORTS      "PowerUpPortsEnabled"

#ifdef __cplusplus
}
#endif
