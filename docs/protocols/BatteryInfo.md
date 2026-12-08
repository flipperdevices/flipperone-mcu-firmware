# Battery info

The battery pack carries a few bytes that tell the firmware which pack it is and which calibration data it shipped with. They live in the 32-byte ManufacturerInfo of the pack's BQ28Z620 gauge, and nothing else in the pack identifies it.

## Counterpart

The battery pack vendor and the calibration tool that writes the pack. That tool and the golden image it programs are not in this repository; the layout below is what the two sides share.

## Transport

The gauge keeps ManufacturerInfo in MAC subcommand `0x0070`, read as a data block over I²C. The power service reads it once at start, while the host is off, because the host drives the same bus when it runs. Nothing rewrites it from the MCU side.

## Source of truth

[power_i.h](../../applications/services/power/power_i.h) defines the payload as the firmware parses it: `PowerBatteryInfoPayload`, `POWER_BATTERY_INFO_MAGIC`, `POWER_BATTERY_INFO_VERSION` and the type check in `power_battery_info_parse()`. [power.h](../../applications/services/power/power.h) defines the decoded value the rest of the firmware sees: `PowerBatteryType` and `PowerBatteryInfo`. The 32-byte register itself is `Bq28z620MacSubcmdManufacturerInfoRegBits` in [bq28z620_reg.h](../../lib/drivers/bq28z620/bq28z620_reg.h), read through `bq28z620_get_manufacturer_info()`. Where this document and those files differ, the files win.

## Versioning

Byte 1 is the payload version, currently `0x01`, and it changes whenever the layout below does. The firmware accepts a payload only when both the magic and the version match, and only for a battery type it knows; anything else is treated as no info at all, and the gauge's own firmware version has nothing to do with it.

Battery type codes are never reused: a retired code stays reserved, and new ones are added at the end of `PowerBatteryType`.

## Contract

Offset 0 is the first byte of ManufacturerInfo; the payload is `FURI_PACKED` and its fields are single bytes.

| Offset | Size | Field | Value |
| --- | --- | --- | --- |
| 0 | 1 | Magic | `0xA5` |
| 1 | 1 | Payload version | `0x01` |
| 2 | 1 | Battery type | A code of the table below |
| 3 | 1 | Calibration data major | |
| 4 | 1 | Calibration data minor | |
| 5 | 27 | Reserved | Written as zero, ignored on read |

The calibration bytes are the pack's own calibration data revision, printed as two numbers. The firmware does not interpret them; support reads them to tell which calibration a pack was built with.

| Code | Battery |
| --- | --- |
| `0x00` | Thanksun-A2 |

A pack without this info, or with one the firmware refuses, is not an error: the power service logs nothing at `E` level and the console prints `n/a`.

`device_info` prints the four keys `battery_type` (the name), `battery_type_code` (the code above, as a decimal number), `battery_calibration_major` and `battery_calibration_minor`. The boot log carries one line from the power service when the info is accepted, `[I][Power] Battery info: <type>, calibration <major>.<minor>`. [Console](Console.md) owns the output format of the console itself.

## Changing it

Adding a battery type is one code at the end of `PowerBatteryType` plus its name in `power.c`, and a row in the table above; the layout does not change. Changing the layout or the field meaning bumps the payload version, updates `PowerBatteryInfoPayload` and this document together, and needs the pack's writer changed in step — say in the pull request how the two sides are coordinated.
