/** @file
 * Power service internals: the battery info a pack carries in the gauge's ManufacturerInfo.
 */
#pragma once
#include "power.h"

#define POWER_BATTERY_INFO_MAGIC          (0xA5)
#define POWER_BATTERY_INFO_VERSION        (0x01)
#define POWER_BATTERY_INFO_RESERVED_COUNT (27)

/** ManufacturerInfo, first bytes of the gauge's 32-byte payload. The reserved tail is
 * written as zero and ignored on read; a type code is never reused, new ones go last. */
typedef struct {
    uint8_t magic;
    uint8_t version;
    uint8_t battery_type;
    uint8_t calibration_major;
    uint8_t calibration_minor;
    uint8_t reserved[POWER_BATTERY_INFO_RESERVED_COUNT];
} PowerBatteryInfoPayload;

_Static_assert(sizeof(PowerBatteryInfoPayload) == 32, "PowerBatteryInfoPayload must fill the gauge payload");

/** Decode a ManufacturerInfo payload; false, and info untouched, when the magic, the
 * structure version or the battery type is not one this firmware knows. */
bool power_battery_info_parse(const uint8_t* payload, PowerBatteryInfo* info);
