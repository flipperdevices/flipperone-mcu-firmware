# OTP

This page describes what the firmware stores in the RP2350 OTP (one-time programmable memory) and how it is written. It is the reference for the firmware, for `scripts/otp.py` and for the factory station.

The OTP holds:

- three blocks: block 1 describes the board, block 2 the device, and block 3 signs blocks 1 and 2;
- the USB white label: what the bootrom shows over USB in BOOTSEL mode;
- the BOOTSEL LED: the LED the bootrom lights in BOOTSEL mode, on boards that have one.

Blocks are built off the device with `scripts/otp.py` and written with the `otp program` console command. The firmware code is in `targets/f1/furi_hal/`: `furi_hal_otp.c` (blocks, signatures, write policy), `furi_hal_otp_boot.c` (white label and BOOTSEL LED) and `furi_hal_otp_rows.c` (rows and page locks).

OTP bits can only be set, never cleared. Once a block is written it cannot be changed.

## Map

The OTP has 4096 rows of 24 bits, in 64 pages of 64 rows.

| Rows | Pages | Contents |
| --- | --- | --- |
| `0x000..0x03F` | 0 | Factory data: chip id, random id, calibration |
| `0x040..0x07F` | 1 | Boot configuration the bootrom reads. We write `BOOTSEL_LED_CFG` (`0x056`), the `ENABLE_BOOTSEL_LED` flag of `BOOT_FLAGS0`, `USB_BOOT_FLAGS` (`0x059..0x05B`) and `USB_WHITE_LABEL_ADDR` (`0x05C`) |
| `0x080..0x0BF` | 2 | Boot keys |
| `0x0C0..0x0D1` | 3 | Block 1, the board |
| `0x100..0x14E` | 4..5 | Block 2, the device |
| `0x180..0x1E9` | 6..7 | Block 3, the signatures |
| `0x400..0x45F` | 16..17 | USB white label, written together with block 1 |
| `0xF40..0xF7F` | 61 | Hardware keys |
| `0xF80..0xFFF` | 62..63 | Page lock rows |

Pages are locked as a whole. Once a block is written, the unused rows of its pages become read only as well. All other pages are free.

## Blocks

Each block is a run of ECC rows. An ECC row stores 16 data bits; multi-byte values are little endian. Every block starts with the same header and ends with a CRC:

| Field | Type | Notes |
| --- | --- | --- |
| `magic` | u32 | `0x544F3146`, "F1OT" |
| `index` | u16 | 1, 2 or 3 |
| `version` | u16 | Layout version of the block: 1 for all three |
| `timestamp` | u64 | When the block was made, in seconds since the epoch |
| ... | | The block's fields |
| `crc` | u16 | CRC-16/CCITT-FALSE of everything except `magic` and `crc` |

The firmware treats a block as valid when its magic, index, version and CRC are all correct. ECC corrects one wrong bit per row but does not report a row it cannot correct; the CRC catches that.

### Block 1, the board (36 bytes)

| Field | Type | Notes |
| --- | --- | --- |
| `hw_version` | u16 | |
| `target` | u16 | `FW_TARGET` number: `f2` is 2 |
| `body` | u16 | |
| `connect` | u16 | |
| `display` | u16 | A code from [Codes](#codes) |
| `chip_id` | u8[8] | The RP2350 CHIPID (`rp2350_hardware_uid` in `device_info`). The device refuses a block 1 made for another chip |

### Block 2, the device (158 bytes)

| Field | Type | Notes |
| --- | --- | --- |
| `mac` | u8[8][6] | In order: eth0, eth1, usb, Wi-Fi 2.4 GHz station, Wi-Fi 5 GHz station, Wi-Fi 2.4 GHz AP, Wi-Fi 5 GHz AP, Bluetooth |
| `name` | char[32] | NUL terminated |
| `model` | char[32] | NUL terminated |
| `color` | u16 | A code from [Codes](#codes) |
| `region` | char[2] | ISO 3166-1 alpha-2 code in upper case, or `00` for worldwide; no NUL. `otp.py` checks the format but not the list of countries |
| `cpu_id` | u8[16] | |
| `ram_gb` | u32 | |
| `ufs_gb` | u32 | |

### Codes

`display` (block 1) and `color` (block 2) hold codes from these tables. Code 0 means unknown.

| `display` | Name |
| --- | --- |
| 0 | unknown |
| 1 | default |

| `color` | Name |
| --- | --- |
| 0 | unknown |
| 1 | black |

The tables exist in three places, which a test keeps in step: `FURI_HAL_VERSION_DISPLAYS` and `FURI_HAL_VERSION_COLORS` in `furi_hal_version.h`, `DISPLAYS` and `COLORS` in `otp.py`, and this page. Add a new code to all three. `otp.py` accepts a code by name (any case) or by number, but only codes in its tables.

### Block 3, the signatures (212 bytes)

| Field | Type | Notes |
| --- | --- | --- |
| `curve` | u16 | 1: ECDSA P-256 with SHA-256 |
| `public_key` | u8[64] | X ‖ Y of the key that made the signatures |
| `block1_signature` | u8[64] | r ‖ s over `chip_id ‖ "-otp1-" ‖ block 1` |
| `block2_signature` | u8[64] | r ‖ s over `chip_id ‖ "-otp2-" ‖ block 2` |

Block 3 carries the public key that made its signatures. Carrying a key proves nothing, because anyone can write their own key and signatures. The firmware therefore checks two separate things, and trusts a device only when both hold:

- `rp2350_otp_sign_valid`: all three blocks are valid, block 1 carries this chip's id, and both signatures verify with the key in block 3. The chip id is part of the signed data, so OTP contents copied from another device do not verify.
- `rp2350_otp_key`: the name of the firmware key (in `furi_hal_otp_keys.h`) that equals the key in block 3, or `unknown` if the firmware has no such key or block 3 is not valid.

| `sign_valid` | `key` | Meaning |
| --- | --- | --- |
| true | a name | Trusted |
| true | `unknown` | Consistent, but signed with a key this firmware does not have: a newer key, or someone else's |
| false | a name | Signed with a firmware key, but a signature or the chip id does not match |
| false | `unknown` | Not all blocks written, or broken |

### Keys

A key name matches `[a-z0-9-]+`, is never `unknown`, and is never reused; a test checks this. Keys are matched by their value, not by position or number. Adding a key changes nothing for devices already made. Removing a key turns the devices signed with it into `key: unknown`; that is how a key is retired, for example the development key in a release.

## Writing

### What the device checks

Before writing anything, the device refuses:

- a block that is not valid by itself: wrong size, magic, index, version or CRC;
- a block whose rows hold other data;
- a block 1 made for another chip;
- a block 1 when the white label or the BOOTSEL LED rows hold other data.

All checks run before the first write, so a refused block leaves the OTP unchanged.

Everything else is the writer's job: the order of the blocks, and block 3's key and signatures (check them with `otp.py verify`). The device writes block 3 whatever its key, including a key the firmware does not have yet; such a device shows `rp2350_otp_key: unknown` until a firmware with that key runs on it. A block 3 with wrong signatures leaves `rp2350_otp_sign_valid` false for good.

### Order of the blocks

Block 3 signs blocks 1 and 2 exactly as the device stores them, so it is made after they are written: pass the output of `otp dump OTP1` and `otp dump OTP2` to `otp.py create-otp3` unchanged. Blocks 1 and 2 can be written in either order, and on different stations.

### How a block is written

1. All rows except the magic are written.
2. Those rows are read back. The bootrom does not verify its writes, so the magic is only written once the rest reads back correctly. A row with one bit that did not program still reads correctly through ECC, but has no correction left; it is written again first.
3. The magic is written.
4. The block's pages are locked read only for Secure, Non-secure and bootloader access. The lock rows take effect from the next reset; until then the firmware's software lock (`SW_LOCK`) protects the pages.

Block 1 is written last in its group:

1. The USB white label for the board id `F<target>B<body>C<connect>` is written, read back, and its pages locked.
2. The BOOTSEL LED is written, on boards that have one.
3. Block 1 itself is written as above.

So a valid block 1 means its white label is written and locked, and its BOOTSEL LED is written on boards that have one. Chips written before this order existed (a valid block 1 without a white label) are completed by sending the same block 1 again.

### Finishing a write that was cut short

A write cut short by a power loss or a reset is finished by sending the same block again, byte for byte. While block 1's own rows are still blank (the white label or the LED was being written), any block 1 with the same board id finishes the group, whatever its timestamp; a block 1 with another board id is refused.

To tell a write cut short from other data, the device reads each row's raw bits and compares them with the ECC form of the value it is about to write:

- the exact value, in normal or inverted form (the bootrom inverts a row to work around stray bits): done;
- blank, or a subset of the value's bits in either form: a write cut short, to be written again;
- anything else: other data, and the block is refused before anything is written.

A row that holds a complete ECC row of another value counts as other data, even when its bits are a subset of the wanted value. This has one rare consequence: if the power fails while a row is being programmed, and the bits that made it happen to form a complete ECC row of another value, even the same block is refused (`Holds other data from a write cut short`), and that block can no longer be written on this chip.

A block made again differs from the one that was cut short, at least in its timestamp. The writer must therefore keep the hex of every block it sends until the device answers `Done`; `otp.py -o` never overwrites a file. If the hex is lost: rows are written from the header on, so `otp dump` of the block cut short most likely still holds its timestamp (bytes 8..15). Running `otp.py` with the same values and `--timestamp <that>` makes the same block again (block 3's signatures are deterministic), and the device checks every row against it before writing anything.

### Errors

`otp program` answers `Done` or `Programming error: <reason>`:

| Reason | What was written | How to retry |
| --- | --- | --- |
| `Not a valid block: size, magic, index, version or CRC` | Nothing | Send a valid block |
| `Block 1 is made for another chip` | Nothing | Send a block 1 with this chip's id |
| `Already written with other data` | Nothing | None: the rows hold another block for good |
| `Holds other data from a write cut short` | Nothing | Send the block that was cut short, byte for byte; no other block can be written there |
| `Reading OTP failed; nothing written` | Nothing | Send the same block |
| `The USB white label holds other data` | Nothing | Send a block 1 for the board id the white label holds, if it holds a complete one |
| `The BOOTSEL LED config holds another pin` | Nothing | None: block 1 can never be written on this chip |
| `Write failed` | Nothing, or some of the block's rows | Send the same block |
| `Written, but locking its pages failed` | The block (for block 1, its group too), pages not locked | Send the same block |
| `USB white label not written whole and locked; block 1 not written` | Part or all of the white label, not locked | Send the same block 1, or one with the same board id |
| `USB white label written, BOOTSEL LED failed; block 1 not written` | The white label, maybe part of the LED config | Send the same block 1, or one with the same board id |

### Page locks

A page lock row stores the Secure, Non-secure and bootloader lock bits three times; each bit counts when two of its three copies are set. A lock row is read only to the access its own page's lock denies, so the Non-secure and bootloader bits are written first and the Secure bits last. That way a lock cut short can always be finished by this firmware, which runs Secure.

## USB white label

The white label sets what the bootrom shows over USB in BOOTSEL mode: VID `0x37C1`, PID `0xF102`, manufacturer, product, the mass storage volume label and SCSI strings, the link of the update page, the model and the board id. The table and its strings start at row `0x400`; `USB_WHITE_LABEL_ADDR` points to it, and `USB_BOOT_FLAGS` marks each entry as valid.

It is written together with block 1, as described above. Every row is checked first, so a white label that holds other data makes the device refuse block 1 without writing anything.

The signatures do not cover the white label. In `device_info`:

- `rp2350_otp_white_label`: the bootrom uses the white label, that is the flags of `USB_BOOT_FLAGS` are set (each by two of its three copies).
- `rp2350_otp_white_label_content`: block 1 is valid and the white label holds exactly what block 1 writes for its board id: every row, the address and the flags. False without a valid block 1.
- `rp2350_otp_white_label_locked`: the white label's pages are locked (see [Locks](#locks)).

## BOOTSEL LED

The bootrom lights an LED in BOOTSEL mode when `BOOTSEL_LED_CFG` holds its pin and the `ENABLE_BOOTSEL_LED` flag of `BOOT_FLAGS0` is set. Only boards whose `furi_hal_resources.h` defines `FURI_HAL_RESOURCES_BOOTSEL_LED` have one: f2, with the blue DFU LED on GPIO 35. On f1 that pin is the CPU interrupt line, and firmware built for f1 never writes it.

It is written with block 1, after the white label and before the block itself, as active high (active low is broken in the bootrom). The enable flag is set only once the config row reads back correctly. A write cut short is finished the same way as a block; a config row that holds another pin makes the device refuse block 1 without writing anything. Page 1 is not locked, because it holds the rest of the boot configuration.

The signatures do not cover the LED. In `device_info`:

- `rp2350_otp_bootsel_led_supported`: this firmware's board has a BOOTSEL LED (f2).
- `rp2350_otp_bootsel_led`: the pin and the enable flag are both written; false on a board without the LED.

## device_info

Every OTP key is always printed. A value that is not available prints `unknown`, whatever its type: a block that is not valid, a code 0, a name or model without a NUL, or a region that is neither two capital letters nor `00`. Flags print `true` or `false`.

The `mfg_` prefix marks what the device was made with, which may differ from what it has now: `rp2350_otp1_mfg_display`, `rp2350_otp2_mfg_color`, `rp2350_otp2_mfg_cpu_id`, `rp2350_otp2_mfg_ram_gb`, `rp2350_otp2_mfg_ufs_gb`.

`rp2350_otp1_mfg_display` and `rp2350_otp2_mfg_color` print the code's name as `otp.py` takes it (for example `default`), `unknown` for 0 or a block that is not valid, and the number for a code this firmware does not know.

## Locks

`rp2350_otp1_locked`, `rp2350_otp2_locked`, `rp2350_otp3_locked` and `rp2350_otp_white_label_locked` are true when every page of the block or white label has its lock row set read only for Secure, Non-secure and bootloader access, each bit by two of its three copies. This is the lock that holds from the next reset on. A block that was written but not locked (`Written, but locking its pages failed`) shows `rp2350_otpN_valid` true and `rp2350_otpN_locked` false until the same block is sent again.

## Room to grow

More blocks can be added later, also to devices already made, without a new layout version: pages 8..15 and 18..60 are free and unlocked. A new block uses the same header with its own index (4 and up) and version. It needs its own signature bound to the chip id, because block 3 signs only blocks 1 and 2 and is locked. This firmware reads only blocks 1..3 at their own rows and ignores everything else, so it keeps working; a newer firmware could, for example, read a new block as a correction of block 2's fields. The white label and everything in locked pages stay as written.

## Tools

`scripts/otp.py` needs the `cryptography` package, which the toolchain's Python (`fbtenv`) has.

```sh
otp.py generate-key --private-key key.pem --public-key key.pub
otp.py create-otp1 --hw-version 1 --target 2 --body 1 --connect 1 --display default --chip-id <rp2350_hardware_uid> --hex
otp.py create-otp2 --eth0 ... --name ... --color black ... --hex
otp.py create-otp3 --private-key key.pem --otp1 <otp dump OTP1> --otp2 <otp dump OTP2> --hex
otp.py verify --otp1 <hex or file> --otp2 <hex or file> --otp3 <hex or file> [--public-key key.pub]
otp.py load <hex or file>
```

- A block argument is the path of a file or, if no such file exists, hex as `otp dump` prints it (any case, spaces allowed). Blocks read this way are signed and verified byte for byte, including bytes the fields do not use (those after a string's NUL).
- `create-otp*` print the block's fields and hex. `--hex` prints only the hex; `-o` saves it to a new file. `--timestamp` sets the header's timestamp, which defaults to now.
- `generate-key` makes a P-256 key pair. The private key file is readable by its owner only. `--public-key` saves the public key, X ‖ Y, as one line of hex.
- A new public key goes into `furi_hal_otp_keys.h` as a new entry, `.name` then `.key`, under a new name (see [Keys](#keys)). The order of the entries means nothing. `xxd` prints the bytes in the table's layout:

  ```sh
  xxd -r -p key.pub | xxd -i -c 22 | sed 's/^ */                /'
  ```
- `create-otp3` signs with any P-256 key; the device writes the block whatever the key.
- `verify` checks both signatures with the key in block 3, as the firmware does, and that the key is one of `--public-key`'s, naming it. `--public-key` takes PEM, 64 raw bytes, their hex, or a `furi_hal_otp_keys.h`; without it, `verify` uses the `furi_hal_otp_keys.h` of this tree.
- `load` prints a block and its hex; with `--public-key`, it also names the key of a block 3, or prints `unknown`.
- Exit code: 0 on success; 1 on an error or a block that does not verify; 2 on a bad command line, including numbers out of their field's range.

On the device:

- `otp program OTP<n> <hex>` writes a block. It asks for confirmation; `--answer y` of `scripts/agent_tools/f1.py cli` gives it.
- `otp dump OTP<n>` prints a block as read through ECC, valid or not.
- `device_info` prints the blocks, decoded.
