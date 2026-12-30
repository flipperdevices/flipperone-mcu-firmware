# Debugging

## Logs

- **MCU console:** the `log` command streams the log; `dmesg` prints what was logged since boot.
- **RTT:** the VSCode debug configurations show the log as the *Flipper One Logs* channel.

## Battery current

To see how a load changes battery current with the Linux host off, open Battery Scope in the MCU power settings. The gauge reports net battery current in mA, positive into the pack and negative out. Each grid interval spans ten seconds. The vertical scale follows the largest magnitude in the last minute, with zero in the middle. Missing readings leave gaps and do not enter the average.

OK holds the displayed minute while sampling continues. Left and Right step through the trace, Up and Down jump to the highest and lowest readings. The cursor time is relative to the end of the held trace. OK returns to live data. Leaving the screen ends the session.

## Debugger

The VSCode **Debug** configurations ([VSCode.md](VSCode.md#build-flash-and-debug)) use the toolchain's OpenOCD and gdb with a CMSIS-DAP probe. The OpenOCD targets for the two cores are `rp2350.cm0` and `rp2350.cm1`.

[`debug/flipperone-mcu.cfg`](../debug/flipperone-mcu.cfg) is the OpenOCD board config of the Flipper One MCU. It sources the SDK's `target/rp2350.cfg` and adds the board settings and helpers below. VSCode, [`scripts/flash.py`](../scripts/flash.py) and the [agent tools](../scripts/agent_tools/AGENT_TOOLS.md) use it; use it instead of `target/rp2350.cfg` when you run OpenOCD yourself.

## OpenOCD and gdb

With the toolchain set up (`source scripts/toolchain/fbtenv.sh`) and a probe attached:

```shell
openocd -f interface/cmsis-dap.cfg -f debug/flipperone-mcu.cfg
```

Add `-c "adapter serial <serial>"` before the board config when more than one probe is attached, and `-c "rp2350.cm0 configure -rtos FreeRTOS"` after it to see the FreeRTOS tasks as threads. Then, in another shell:

```shell
arm-none-eabi-gdb build/current/flipperone-mcu-firmware.elf -ex "target extended-remote :3333"
```

gdb halts the cores when it connects. `continue` runs them, and `detach` or quitting gdb leaves them running. The ELF must be the build running on the MCU.

To load a new build and debug it from the start:

```
(gdb) monitor f1_program build/current/flipperone-mcu-firmware.elf
(gdb) maintenance flush register-cache
(gdb) tbreak main
(gdb) continue
```

## Source paths

A built image carries mapped paths: `/src` for the sources, `/build` for generated files, `/sdk` for the Pico SDK ([Building.md](Building.md#reproducible-builds)). gdb reads the sources once it is told where they are, otherwise it reports `No such file or directory` for every one of them:

```shell
arm-none-eabi-gdb build/current/flipperone-mcu-firmware.elf -ex "target extended-remote :3333" \
  -ex "set substitute-path /src $(pwd)" -ex "set substitute-path /build $(pwd)/build/current" \
  -ex "set substitute-path /sdk $(pwd)/.toolchain/pico-sdk"
```

The VSCode configurations ([`vscode_template/launch.json`](../vscode_template/launch.json)) set all three before connecting.

## Helpers

| Proc | Use |
| --- | --- |
| `f1_program ELF` | Write the ELF into slot A, boot it once as an update so the try-before-you-buy image accepts itself, and leave the cores halted at reset |
| `f1_stage_tbyb BASE` | Boot the try-before-you-buy image at `BASE` once, so the bootrom stages and commits it |
| `f1_resume` | Halt both cores and run them again; the way out of cores a debugger left halted |
| `f1_where F1>` | PC and LR of both cores after a momentary halt, `F1> <core> <pc> <lr>` per core |
| `f1_read ADDR COUNT F1>` | `COUNT` 32-bit words, `F1> <word> ...`, without halting the core |
| `f1_halted` | 1 when the selected core is halted, 0 when it runs |

## What the board config sets

- **Flash size, 16 MB.** Without it, OpenOCD detects the flash size when gdb connects, by running ROM code on the MCU. OpenOCD builds before toolchain v6 then left `CPACR` with only CP7 enabled, and the resumed firmware HardFaulted at its next FreeRTOS context switch. With the size given, nothing runs on the MCU at connect. Set `FLASHSIZE` before the board config to override it.
- **Resume on detach.** A debugger that detaches leaves both cores running, not halted. Cores left halted after a debug session are a common reason for a device that seems frozen.
- **Adapter speed**, 5 MHz.

## Crashes

The firmware does not reboot after a crash: it prints a report to the log and halts. Nothing of it survives a reset, so keep a log running while testing something that may crash. [AGENT_TOOLS.md](../scripts/agent_tools/AGENT_TOOLS.md#when-the-firmware-crashes-or-hangs) describes the reports and how to turn their addresses into source lines.

`furi_check`, `furi_assert` and `furi_crash` report as `[CRASH][<thread>] <message>`, `furi_halt` as `[HALT][<thread>] <message>`, and a memory, bus, usage or hard fault prints a fault section and then `[CRASH][ISR <exception>]`.

The fault section names the exception and the frame that faulted: `pc` is the instruction that faulted, `lr` its return address, and `r4`-`r11` the registers the hardware does not save. It prints `CFSR`, `HFSR`, `MMFAR`/`BFAR`, the CFSR bits that fired and the free stack of every task. The three configurable faults are enabled at boot, so a bad pointer and a stack overflow no longer collapse into one anonymous hard fault.

A crash report ends with `System halted. Connect debugger for more info`, a `furi_halt` with `System halted. Bye-bye!`; both leave the core halted. `crash check|message|assert|halt|fault|usage` in the MCU console provokes them on purpose: `fault` writes an unmapped address and `usage` executes an undefined instruction.
