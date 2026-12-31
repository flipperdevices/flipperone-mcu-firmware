# Architecture

> [!NOTE]
> This document is incomplete. Planned: boot and power sequence, threads and their priorities, memory and flash layout.

## Two processors

<img width="1474" height="450" alt="Flipper One MCU and CPU interconnection" src="https://github.com/user-attachments/assets/67d4810f-38b0-49af-8321-11bbc84ed04d" />

- **Low-power MCU** (Raspberry Pi RP2350, this firmware). The buttons, LCD, touchpad and LEDs are wired to it, and it manages the battery and power. It shows on the LCD what Linux sends it over SPI, runs power-bank mode while the device is off, and takes part in booting the CPU.
- **Linux CPU** (Rockchip RK3576). Runs Linux and has the high-level peripherals: USB, HDMI, M.2, Wi-Fi, Ethernet and audio.

They are connected by SPI, I²C and UART, plus GPIO lines for BOOT_0, BOOT_1 and an IRQ.

## Source layout

| Path | Contents |
| --- | --- |
| `CMakeLists.txt`, `CMakePresets.json` | Board selection, compile flags, flash layout, linking; the presets ([Building.md](Building.md#presets-and-targets)) |
| `applications/applications.c` | The registry of services, apps and CLI commands |
| `applications/services/` | Long-running services: one thread and one event loop each, never torn down |
| `applications/main/` | Apps and CLI commands (`cpu`, `dmesg`, `pocket_lists`, `saradc`, `self_check`) |
| `applications/debug/` | Hardware test apps and the unit tests (`unit_test_app`) |
| `applications/template/app.c` | The minimal app: `app_alloc`, `app_body`, `app_free` |
| `lib/` | First-party `toolbox`, `cli`, `containers`, `drivers`, `uart_pio`, `tusb`; submodules `corelibs`, `freertos`, `micro-ecc`, `nanopb`, `pico-kvstore`, `qrcodegen`, `rtt` |
| `targets/` | Board support, one directory per board (`f1` base, `f2` derived), and the generated flash layout: [Targets.md](Targets.md) |
| `assets/` | Images, fonts and protobuf definitions (the `assets/proto` submodule), and their generators |
| `docs/` | This documentation, one file per topic: [README.md](README.md) |
| `debug/` | The OpenOCD board config: [Debugging.md](Debugging.md) |
| `scripts/` | `toolchain/` (`fbtenv` and the pin), `flipperone/` (the device library under the agent tools and the scripts), `flash.py` (SWD flashing), `screen_stream.py` (screen and input in a window), `pocket_lists.py` ([Markdown transfer](protocols/PocketLists.md)), `updater.py` (update over I²C), `otp.py` (OTP blocks), `testops.py` (on-device test runner), `get_env.py`, `ci_presets.py` and `release_tag_check.py` (CI), `mcu_artifacts.py` (the published file names, the build identity and the release file set in their manifest), `mcu_recovery_image.py` (the recovery variant of a build), `system_smoke.py` (dispatch to the system tests), `partition_table_update.py` |
| `toolchain.json` | The pinned toolchain release: [Building.md](Building.md#toolchain) |

Writing services and apps: [Applications.md](Applications.md).
