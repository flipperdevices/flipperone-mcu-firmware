# Flashing

The firmware ships as [UF2](https://github.com/microsoft/uf2) files: CI publishes `flipper-one-mcu-<target>-firmware-<suffix>.uf2`, a local build makes `build/<preset>/flipperone-mcu-firmware.uf2`.

## On a Flipper One

Entering firmware update mode on the device differs from a bare board. Follow the official guide: [docs.flipper.net/one/mcu-firmware/firmware-update](https://docs.flipper.net/one/mcu-firmware/firmware-update).

## On a bare RP2350 board

1. Hold **BOOTSEL** while connecting USB. A drive named `RP2350` appears.
2. Copy the `.uf2` onto it. The board reboots into the new firmware.

Or with picotool, which comes with the toolchain:

```shell
picotool load -x build/f2-release/flipperone-mcu-firmware.uf2
```

## Over SWD

With a CMSIS-DAP debug probe, on a Flipper One or a bare board:

```shell
python3 scripts/flash.py                  # build/current: partition table, then slot A
python3 scripts/flash.py --slot b --build-dir build/f1-release --no-partition-table
```

- It writes the partition table and the slot, verifies both and starts the firmware. The VSCode **Flash** task runs it ([VSCode.md](VSCode.md#build-flash-and-debug)).
- It boots the new try-before-you-buy image once as an update and waits until the image is accepted, then checks that the slot is the active one. The other slot stays bootable until then, so a build that never accepts itself falls back to it.
- picotool's `-x` does the same over USB. The agent tools flash too, with more checks: [AGENT_TOOLS.md](../scripts/agent_tools/AGENT_TOOLS.md#firmware-slots-and-swd).

## Slots

- Flash holds a partition table and two firmware slots, A and B ([`targets/partition_table.json`](../targets/partition_table.json)). The bootrom boots the valid image with the higher version; with equal versions, A.
- Builds are try-before-you-buy (TBYB) images: the bootrom runs a newly written image once, through a flash-update boot, and keeps it only after the firmware accepts it. A normal reset skips an image that was never accepted.
- A flash-update boot runs the new image whatever the other slot holds. When the image is accepted, the bootrom erases the other slot's header if that slot would otherwise boot instead: an image written to A erases B if B's version is higher; an image written to B erases A if B's version is the same or lower. Otherwise the other slot stays as a fallback.
- Builds carry a SHA-256 hash of the image in the second picobin image definition block at their end. The bootrom verifies it at boot, and MCU Rollback (Settings > System) checks it in the other slot before invalidating the running image, so a corrupted other slot cannot leave the device without a working firmware. An image without a hash, such as one from an older build, is not rolled back to.

## Recovery

If the MCU no longer boots, flash the recovery image. It holds the partition table and the firmware for slot A in one UF2, without TBYB, and erases the header of slot B, so A boots whatever B held:

- from CI: `flipper-one-mcu-<target>-recovery-<suffix>.uf2`
- locally: `build/<preset>/recovery.uf2` — every build with the pinned toolchain makes one, see [Building.md](Building.md#presets-and-targets)

1. Put the MCU into BOOTSEL mode as the [firmware update guide](https://docs.flipper.net/one/mcu-firmware/firmware-update) describes.
2. Copy the recovery file onto the drive that appears.
