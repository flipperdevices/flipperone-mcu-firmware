# Battery info

The battery pack's BQ28Z620 gauge keeps 32 bytes of ManufacturerInfo, read with MAC
subcommand `0x0070`. Its first bytes hold the battery info below. The power service reads it
once at start, while the host is off, and `device_info` prints it as `battery_version` and
`battery_calibration_version` (`unknown` when the info is missing or not valid).

## Layout, version 1

| Offset | Size | Field | Value |
| --- | --- | --- | --- |
| 0 | 1 | Magic | `0xA5` |
| 1 | 1 | Structure version | `0x01` |
| 2 | 1 | Battery type | A code of the table below |
| 3 | 1 | Calibration data major | |
| 4 | 1 | Calibration data minor | |
| 5 | 27 | Reserved | |

The firmware takes the info only when both the magic and the version match.

## Battery types

A code names a vendor and a cell spec. Never reuse a code: add new ones at the end.

| Code | Battery | Known calibration data |
| --- | --- | --- |
| `0x00` | Thanksun-A2 | 0.3 |

Batteries without the info print `unknown`.
