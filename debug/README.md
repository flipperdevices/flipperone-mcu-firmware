# Debugging

[`flipperone-mcu.cfg`](flipperone-mcu.cfg) is the OpenOCD board config of the Flipper One MCU. It sources the SDK's `target/rp2350.cfg` and adds the board settings and helpers. VS Code ([`vscode_template/launch.json`](../vscode_template/launch.json)), the [agent tools](../scripts/agent_tools/AGENT_TOOLS.md) and [`scripts/flash.py`](../scripts/flash.py) all use it; use it instead of `target/rp2350.cfg` when you run OpenOCD yourself.

## OpenOCD and gdb

With the toolchain set up (`source scripts/toolchain/fbtenv.sh`) and a CMSIS-DAP probe attached:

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

## Helpers

| Proc | Use |
|---|---|
| `f1_program ELF` | Write the ELF into slot A, boot it once as an update so the try-before-you-buy image accepts itself, and leave the cores halted at reset |
| `f1_stage_tbyb BASE` | Boot the try-before-you-buy image at `BASE` once, so the bootrom stages and commits it |
| `f1_resume` | Halt both cores and run them again; the way out of cores a debugger left halted |
| `f1_where F1>` | PC and LR of both cores after a momentary halt, `F1> <core> <pc> <lr>` per core |
| `f1_read ADDR COUNT F1>` | `COUNT` 32-bit words, `F1> <word> ...`, without halting the core |
| `f1_halted` | 1 when the selected core is halted, 0 when it runs |

## What the config sets

- **Flash size, 16 MB.** Without it, OpenOCD detects the flash size when gdb connects, by running ROM code on the MCU. The OpenOCD RP2350 driver first enables the RCP for that and overwrites `CPACR` with only CP7 enabled, and nothing puts the other coprocessors back. Once the debugger resumes the firmware, its next FreeRTOS context switch uses CP4 and HardFaults. With the size given, nothing runs on the MCU at connect. Set `FLASHSIZE` before the board config to override it.
- **Resume on detach.** A debugger that detaches leaves both cores running, not halted.
- **Adapter speed**, 5 MHz.
