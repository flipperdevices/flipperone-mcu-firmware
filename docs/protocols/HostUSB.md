# Host USB interface

An application on a computer or a Raspberry Pi draws on the FlipCTL board's display and reads its buttons over USB.

## Counterpart

- The FlipCTL service, which runs on the system the board is plugged into.
- Any other program: a script needs a USB library and this document.

## Transport

A full-speed USB device, VID `0x37C1`, PID `0xF160`, with two functions:

| Function | Use |
| --- | --- |
| CDC | The CLI: [Console.md](Console.md) |
| Vendor-specific, class `0xFF` | This protocol |

The operating system creates no keyboard, disk or display for the vendor interface. Find the interface by its class and the endpoints by their direction; their numbers may change. Several boards are told apart by the USB serial number.

| Endpoint | Carries |
| --- | --- |
| Control (EP0) | Requests |
| Bulk OUT | Frames |
| Bulk IN | Events |

All values are little-endian. The board ends every IN transfer with a short or zero-length packet, so a read may return 0 bytes. It accepts CLEAR_FEATURE(ENDPOINT_HALT) at any time: the endpoint's data toggle restarts and no data is lost.

| System | Access |
| --- | --- |
| Windows | No driver to install: Microsoft OS 2.0 descriptors on the vendor function (`bcdUSB` 0x0210) make Windows bind WinUSB. Device interface GUID: `{3B84BF2F-36A6-4105-BD8D-2D615886D328}` |
| macOS | No driver to install |
| Linux | A udev rule gives access without root and keeps ModemManager off the CLI port |

Claim the interface before any request. While the FlipCTL service holds it, another program's claim fails with a "busy" or "access" error. On Linux this is a convention: the kernel does not stop requests sent without a claim.

## Source of truth

[`host_usb.c`](../../targets/f60/src/host_usb.c); the descriptors are in [`usb_descriptors.c`](../../targets/f60/src/usb_descriptors.c).

## Versioning

The protocol version is `1`. A program passes the version it speaks to `OPEN`, and the board refuses one it does not support. The version changes when a program written for the previous one would stop working. New event types, frame formats and requests do not change it: programs ignore events they do not know, and `INFO` lists the frame formats.

## Session

The board shows a program's frames and sends it button events only within a session.

- **Opening:** the program sends `OPEN` with a random number. The board takes the screen and the buttons from the host on the GPIO header, drops any unfinished frame, turns black until the first one and sends an `OPENED` event with that number. Ignore every event before it: it belongs to an earlier session. `OPEN` within a session starts a new one.
- **Closing** happens on `CLOSE`, on USB reset, suspend or unplug, on a broken frame header, and when the program is gone. The screen and the buttons go back to the GPIO host, which is asked for a new frame. Without a GPIO host the board shows its own screen.
- **A program is gone** when for 2 seconds it has neither read an event nor finished sending a frame. The board sends a `STATE` event every 500 ms, so a program that keeps reading events needs no other keep-alive.
- **Outside a session** the board accepts frame data and discards it. A program that gets no events for 2 seconds, for example after the computer slept, sends `OPEN` again.

A button held while the session opens or closes counts as released for the side that loses the buttons. The other side sees it only after it is released and pressed again.

## Requests

Vendor requests to the interface: `bmRequestType` is `0x41` for OUT and `0xC1` for IN, and `wIndex` is the interface number. The board answers a request it refuses with a STALL.

| `bRequest` | Name | Direction | `wValue` | Data |
| --- | --- | --- | --- | --- |
| `0x01` | `INFO` | IN | 0 | 16 bytes, below |
| `0x02` | `OPEN` | OUT | Protocol version | 4 bytes: a random number |
| `0x03` | `CLOSE` | OUT | 0 | None |
| `0x04` | `STATUS` | IN | 0 | Byte 0: 1 in a session, else 0. Byte 1: why the last one closed |
| `0x10` | `REG_READ` | IN | Register address | Register values |
| `0x11` | `REG_WRITE` | OUT | Register address | Register values |
| `0x12` | `BOOT_STAGED` | OUT | 0 | None |

- `OPEN` is refused when the board does not support the version; `INFO` tells which one it speaks.
- `CLOSE` outside a session does nothing and succeeds.
- `REG_WRITE` succeeds when the board has accepted the values; they apply a moment later.
- `BOOT_STAGED` is refused without an image staged over USB. It disconnects the device, so the request itself may end in an error.

Close reasons: 0 none yet, 1 `CLOSE`, 2 the program is gone, 3 broken frame header, 4 USB reset, suspend or unplug.

`INFO`:

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 2 | Protocol version |
| 2 | 2 | Display width, 258 |
| 4 | 2 | Display height, 144 |
| 6 | 2 | Frame formats, bit N for format N |
| 8 | 2 | Buttons the board has, as in `buttons` below |
| 10 | 6 | Reserved, 0 |

## Frames

A frame is a 16-byte header and its payload, sent to bulk OUT as one stream. Transfers may be split anywhere, and no zero-length packet is needed.

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | Magic, the ASCII bytes `FCTL` |
| 4 | 1 | Format: 0 raw, 1 LZ4 |
| 5 | 3 | Reserved, 0 |
| 8 | 4 | Frame ID, any value; it comes back in the `FRAME` event |
| 12 | 4 | Payload length in bytes, 1 to 37152 |

- **Raw:** 258 × 144 bytes, one per pixel, `0x00` black to `0xFF` white, rows from the top, each from the left.
- **LZ4:** the same bytes as one LZ4 block, without the LZ4 frame format around it. Send a frame that does not get smaller as raw.

The board shows a frame only when it is complete. While it has no free buffer it stops accepting data, and the write takes longer. A program that draws faster than that should skip to its newest frame before starting a write.

Measured with a Mac, not guaranteed: a raw frame is on the display about 75 ms after the start of the write, an LZ4 one of a simple screen after about 10 ms.

- **A frame that cannot be shown,** of an unknown format or with a payload that does not decode to a whole frame, is skipped and reported in the `FRAME` event, which may come before that of an earlier frame still to be shown. Reserved bytes are ignored.
- **A broken header,** with a wrong magic or length, closes the session: the board cannot find the next frame.
- **A write that failed or timed out** leaves part of a frame in the board. Send `OPEN` before the next frame.

## Events

An event is 8 bytes. One read can return several, so read with a buffer of a multiple of 64 bytes.

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 1 | Type |
| 1 | 1 | Code |
| 2 | 2 | `buttons`: the buttons pressed in this session and still held after this event |
| 4 | 4 | Value |

| Type | Name | Code | Value |
| --- | --- | --- | --- |
| 1 | `OPENED` | 0 | The number from `OPEN` |
| 2 | `STATE` | 1 if events were lost since the last `STATE`, else 0 | Uptime, ms |
| 3 | `PRESS` | Button number | Uptime, ms |
| 4 | `RELEASE` | Button number | Uptime, ms |
| 5 | `FRAME` | 0 shown, or covered by an app the user runs on the board; 1 skipped | Frame ID |
| 6 | `CLOSED` | Close reason | 0 |

When a program does not read, the queue fills and new events are lost. The queue holds at most one `STATE`, always with current values, and keeps a place for `CLOSED`. `OPEN` empties it, so `OPENED` is never lost and comes first. After a `STATE` with code 1 take the held buttons from its `buttons`, and do not wait for a `FRAME` event that may be among the lost ones. `CLOSED` does not come after `CLOSE` or a USB reset, suspend or unplug.

A button number is the bit of that button in `buttons`, the same as in the buttons register `0x0200`:

| Number | Button | Number | Button |
| --- | --- | --- | --- |
| 0 | 2 | 6 | Back |
| 1 | 1 | 7 | Down |
| 2 | 3 | 8 | Right |
| 3 | 4 | 9 | OK |
| 4 | 5 | 10 | Left |
| 5 | Sw | 11 | Up |

Two combinations act in hardware whatever the program does: Left and Back held together reset the board, 1 and 5 select the USB bootloader at reset.

## Registers

`REG_READ` and `REG_WRITE` reach part of the [host I²C registers](HostI2C.md), with the same addresses and meaning. They need no session. The data starts at the address in `wValue` and has an even length.

| Address | Block |
| --- | --- |
| `0x0080` | Intercom version, read only |
| `0x0350` | [Backlight](HostI2C/Backlight.md) |
| `0xF000` | [Updater](FirmwareUpdate.md) |

Any other address is refused.

The backlight goes off after its timeout, 10 seconds by default; buttons wake it, frames do not. A program that shows something without input, such as a clock, sets the Override bit. Over USB a write that sets the bit is refused outside a session, and when the session that set it closes, the board clears the bit, also if the host on the header had set it too. Every change of the level is written to flash, so do not animate it.

An update goes as described in [FirmwareUpdate.md](FirmwareUpdate.md) up to *Done*. Then `BOOT_STAGED` restarts the board into the new image.

While the board erases, after *start*, it answers late and sends no events: about 3.5 seconds in a measurement. The session stays open. Give requests and frame writes a timeout of at least 10 seconds then, and do not take the silence for a lost session.

An update belongs to the side that started it, USB or GPIO, from *start* until *Idle*. The board refuses the other side's updater writes over USB and ignores them over I²C, and each side boots only the image it staged itself. The other side may take over with *abort*, which also discards an image that is staged and waits for its boot, when the state is not *Busy* and for 30 seconds the owner has written nothing to the updater and the state has not changed.

## Example

Python with [pyusb](https://github.com/pyusb/pyusb): draws a gradient and prints the buttons. `pip install pyusb`; on macOS and Windows it also needs the libusb library, for example from `brew install libusb` or `pip install libusb-package`.

```python
import os
import struct
import usb.util

try:
    from libusb_package import find
except ImportError:
    from usb.core import find

dev = find(idVendor=0x37C1, idProduct=0xF160)
if dev is None:
    raise SystemExit("no FlipCTL board")
itf = usb.util.find_descriptor(dev.get_active_configuration(), bInterfaceClass=0xFF)
num = itf.bInterfaceNumber
usb.util.claim_interface(dev, num)
ep_out = usb.util.find_descriptor(itf, custom_match=lambda e: e.bEndpointAddress < 0x80)
ep_in = usb.util.find_descriptor(itf, custom_match=lambda e: e.bEndpointAddress >= 0x80)


def events():
    while True:
        yield from struct.iter_unpack("<BBHI", ep_in.read(64, timeout=2000))


nonce = os.urandom(4)
dev.ctrl_transfer(0x41, 0x02, 1, num, nonce)  # OPEN, version 1
try:
    stream = events()
    while next(stream)[::3] != (1, int.from_bytes(nonce, "little")):  # OPENED
        pass
    dev.ctrl_transfer(0x41, 0x11, 0x0354, num, b"\x01\x00")  # backlight Override: on until the session closes
    pixels = bytes(x * 255 // 257 for y in range(144) for x in range(258))
    ep_out.write(struct.pack("<4sB3xII", b"FCTL", 0, 1, len(pixels)) + pixels)
    for kind, code, buttons, value in stream:
        if kind in (3, 4):
            print("press" if kind == 3 else "release", code)
        elif kind == 6:  # CLOSED
            break
finally:
    dev.ctrl_transfer(0x41, 0x03, 0, num)  # CLOSE
```

The Linux udev rule, for example in `/etc/udev/rules.d/70-flipctl.rules`:

```
SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTR{idVendor}=="37c1", ATTR{idProduct}=="f160", MODE="0660", GROUP="plugdev", TAG+="uaccess", ENV{ID_MM_DEVICE_IGNORE}="1"
```

## Changing it

- The firmware, the Python library and the FlipCTL service change with this document.
- The device interface GUID never changes.
- The buttons and registers are shared with [HostI2C.md](HostI2C.md): a change there may change this contract too.
