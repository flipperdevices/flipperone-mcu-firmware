# OTP

What the firmware keeps in the RP2350 OTP: three blocks that describe the board and the device and sign both, the USB white label the bootrom shows in BOOTSEL mode, and the LED it lights then. The firmware side is `targets/f1/furi_hal/furi_hal_otp.{c,h}`; blocks are built off the device by `scripts/otp.py` and written with the `otp` CLI command.

OTP is write-once. A written block cannot be changed, only read.

## Map

The RP2350 OTP is 4096 rows of 24 bits, in 64 pages of 64 rows.

| Rows | Pages | What |
| --- | --- | --- |
| `0x000..0x03F` | 0 | Factory: chip id, random id, calibration |
| `0x040..0x07F` | 1 | Boot configuration the bootrom reads. Ours in it: `BOOTSEL_LED_CFG` (`0x056`), `BOOT_FLAGS0.ENABLE_BOOTSEL_LED`, `USB_BOOT_FLAGS` (`0x059..0x05B`), `USB_WHITE_LABEL_ADDR` (`0x05C`) |
| `0x080..0x0BF` | 2 | Boot keys |
| `0x0C0..0x0D1` | 3 | Block 1, the board |
| `0x100..0x14E` | 4..5 | Block 2, the device |
| `0x180..0x1EA` | 6..7 | Block 3, the signatures |
| `0x400..0x467` | 16..17 | USB white label, written with block 1 |
| `0xF40..0xF7F` | 61 | Hardware keys |
| `0xF80..0xFFF` | 62..63 | Page lock rows |

Pages are locked whole: once a block is written, the rest of its pages is read only too. Everything else is free.

## Blocks

Every block is a run of ECC rows, 16 data bits each, little endian. It starts with a header and ends with a CRC:

| Field | Type | |
| --- | --- | --- |
| `magic` | u32 | `0x544F3146`, "F1OT" |
| `index` | u16 | 1, 2 or 3 |
| `version` | u16 | Layout version of this block, 1 for all three |
| `timestamp` | u64 | When it was made, seconds since the epoch |
| ... | | The block's fields |
| `crc` | u16 | CRC-16/CCITT-FALSE of everything but `magic` and `crc` |

A block the firmware reads is one whose magic, index, version and CRC are right. ECC corrects one bit in a row and does not report a row it cannot correct; the CRC does.

### Block 1, the board (36 bytes)

| Field | Type | |
| --- | --- | --- |
| `hw_version` | u16 | |
| `target` | u16 | `FW_TARGET` number: `f2` is 2 |
| `body` | u16 | |
| `connect` | u16 | |
| `display` | u16 | See [Codes](#codes) |
| `chip_id` | u8[8] | RP2350 CHIPID (`rp2350_hardware_uid` in `device_info`). The device refuses a block 1 made for another chip |

### Block 2, the device (158 bytes)

| Field | Type | |
| --- | --- | --- |
| `mac` | u8[8][6] | eth0, eth1, usb, wifi 2.4 GHz station, wifi 5 GHz station, wifi 2.4 GHz AP, wifi 5 GHz AP, bt |
| `name` | char[32] | NUL terminated |
| `model` | char[32] | NUL terminated |
| `color` | u16 | See [Codes](#codes) |
| `region` | char[2] | ISO 3166-1 alpha-2 in upper case, `00` for the whole world; no NUL. `otp.py` checks the form, not the list; the firmware checks nothing |
| `cpu_id` | u8[16] | |
| `ram_gb` | u32 | |
| `ufs_gb` | u32 | |

### Codes

`display` (block 1) and `color` (block 2) hold codes from these tables; `FuriHalVersionDisplay` and `FuriHalVersionColor` in `furi_hal_version.h` and `DISPLAYS` and `COLORS` in `otp.py` follow them. 0 means not known. `device_info` prints the code and its name (`rp2350_otp1_display`, `rp2350_otp1_display_name`, `rp2350_otp2_color`, `rp2350_otp2_color_name`); a code this firmware does not know is named `Unknown`.

| `display` | Name |
| --- | --- |
| 0 | Unknown |
| 1 | Default |

| `color` | Name |
| --- | --- |
| 0 | Unknown |
| 1 | Black |

A new code goes into all three places together. `otp.py` takes only codes of its tables, by name (any case) or number.

### Block 3, the signatures (214 bytes)

| Field | Type | |
| --- | --- | --- |
| `key_id` | u16 | Key in `targets/f1/furi_hal/furi_hal_otp_keys.h` |
| `curve` | u16 | 1: ECDSA P-256 with SHA-256 |
| `public_key` | u8[64] | X ‖ Y. Equals the firmware's key `key_id` for the blocks to count as valid |
| `block1_signature` | u8[64] | r ‖ s over `chip_id ‖ "-otp1-" ‖ block 1` |
| `block2_signature` | u8[64] | r ‖ s over `chip_id ‖ "-otp2-" ‖ block 2` |

The block names the key that made its signatures, but no key is trusted for being there: anyone can write a key and signatures of their own. The firmware and `otp.py verify` each check the block's key against the one they expect: the firmware's key `key_id`, or for `verify` the key given with `--public-key`. With the chip id in the signed data, the signatures belong to one chip, so a copy of another device's OTP does not verify.

`rp2350_otp_valid` in `device_info` is true when all three blocks are written and the signatures verify with a key the running firmware carries. Nothing else depends on it.

## Writing

The device refuses a block that is not valid itself (size, magic, index, version, CRC) and a block 1 made for another chip. The rest is the writer's to check: the order of the blocks, and block 3's key and signatures (`otp.py verify`). A block 3 whose key the firmware does not carry, or whose signatures are wrong, is written all the same, and leaves `rp2350_otp_valid` false: until the firmware carries its key, or for good if a signature is wrong.

Block 3 signs blocks 1 and 2 as the device holds them, so it is made after they are written: what `otp dump OTP1` and `otp dump OTP2` print goes to `otp.py create-otp3` as it is. Blocks 1 and 2 may be written in either order, on different stations.

A block is written in this order:

1. Every row but the magic.
2. Those rows are read back. The bootrom does not check what it wrote, so the magic only goes on a block that reads back right. A row with a bit that did not program still reads right through ECC: it is written again first, so ECC keeps its correction.
3. The magic.
4. The block's pages are locked, read only for Secure, Non-secure and bootloader access. The lock is permanent from the next reset; until then the firmware's software lock holds it.

Block 1 also writes the USB white label (below), with the board id `F<target>B<body>C<connect>`, and locks its pages, then the BOOTSEL LED on a board that has one.

A write cut short (power lost, a reset) is finished by sending the same block again, byte for byte. Each row is read raw to tell what it holds:

- the wanted value, as is or inverted (the bootrom's bit repair by polarity): done;
- blank, or a part of the wanted value's bits, as is or inverted: a write cut short, written again;
- anything else, including a whole ECC row of another value: other data. The block is refused before anything is written.

A block made anew differs from the one cut short, if only by its timestamp, so the writer keeps the hex of every block it sends until the device answers `Done`; `otp.py -o` never overwrites a file. If it is lost anyway: rows are written from the header on, so `otp dump` of the block cut short most likely still holds its timestamp (bytes 8..15). The same values with `otp.py --timestamp <that>` make the same block (block 3's signatures are deterministic), and the device checks every row against it before writing anything.

A page lock row has three copies of the Secure, Non-secure and bootloader locks, each bit taken by two of three. The row is read only to the access its own page's lock denies, so the Non-secure and bootloader bits are written first and the Secure ones last: a lock cut short can always be finished by this Secure firmware.

## USB white label

What the bootrom shows over USB in BOOTSEL mode: VID `0x37C1`, PID `0xF102`, manufacturer, product, the mass storage volume label and SCSI strings, the update page link, model and board id. The table and its strings live at `0x400`, `USB_WHITE_LABEL_ADDR` points to it and `USB_BOOT_FLAGS` marks each entry valid.

Block 1 writes it after the block itself. Before writing block 1, every row of the white label is checked as above, so a white label that holds other data refuses block 1 with nothing written.

`rp2350_otp_white_label` in `device_info` is true when the bootrom takes the white label: each flag of `USB_BOOT_FLAGS` by two of its three copies. It is not part of `rp2350_otp_valid`.

## BOOTSEL LED

The bootrom lights an LED in BOOTSEL mode when `BOOTSEL_LED_CFG` holds its pin and `BOOT_FLAGS0.ENABLE_BOOTSEL_LED` is set. Only a board whose `furi_hal_resources.h` defines `FURI_HAL_RESOURCES_BOOTSEL_LED` has one: f2, the blue DFU LED on GPIO 35. On f1 that pin is the CPU interrupt line, and a firmware built for f1 has no code to write it.

Block 1 writes it after the white label, active high (active low is broken in the bootrom). A write cut short is finished the same way as the blocks; a config row that holds another pin fails block 1 with the block and the white label written. Page 1 is not locked: it holds the rest of the boot configuration.

`rp2350_otp_bootsel_led` in `device_info` is true when both are written, false on a board without the LED. It is not part of `rp2350_otp_valid`.

## Tools

`scripts/otp.py` needs the `cryptography` package, which the toolchain's Python (`fbtenv`) has.

```sh
otp.py generate-key --private-key key.pem --public-key key.pub
otp.py create-otp1 --hw-version 1 --target 2 --body 1 --connect 1 --display default --chip-id <rp2350_hardware_uid> --hex
otp.py create-otp2 --eth0 ... --name ... --color black ... --hex
otp.py create-otp3 --private-key key.pem --key-id 0 --otp1 <otp dump OTP1> --otp2 <otp dump OTP2> --hex
otp.py verify --otp1 <hex or file> --otp2 <hex or file> --otp3 <hex or file> [--public-key key.pub]
otp.py load <hex or file>
```

- A block argument is the path of a file or, if there is no such file, hex as `otp dump` prints it (any case, spaces allowed). A block read is signed and verified as it is, byte for byte, even where its fields do not hold every byte (those after a string's NUL).
- `create-otp*` print the block's fields and hex; `--hex` prints only the hex, `-o` saves it to a new file. `--timestamp` sets the header's, now by default.
- `generate-key` makes a P-256 key pair. The private key file is created readable by its owner only. `--public-key` saves the public half, X ‖ Y, as one line of hex.
- A new public key goes into `furi_hal_otp_keys.h` as a new braced entry at the end of the table: its index is the key id. `xxd` prints its bytes in the table's layout:

  ```sh
  xxd -r -p key.pub | xxd -i -c 22 | sed 's/^ */        /'
  ```
- `create-otp3` signs with any P-256 key; the device writes the block whatever the key.
- `verify` checks both signatures with the expected public key, and that block 3 carries it. `--public-key` is PEM, 64 raw bytes, hex text of them, or a `furi_hal_otp_keys.h` (the key by block 3's `key_id`); without it, the `furi_hal_otp_keys.h` of this tree.
- `load` prints a block and its hex.
- Exit code: 0 only when everything went right; 1 on an error or a block that does not verify; 2 on a bad command line, numbers out of their field's range included.

On the device:

- `otp program OTP<n> <hex>` writes a block. It asks for confirmation; `--answer y` of `scripts/agent_tools/f1.py cli` gives it.
- `otp dump OTP<n>` prints a block as read through ECC, valid or not.
- `device_info` prints the blocks, decoded.
