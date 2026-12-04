#!/usr/bin/env python3
"""Write the recovery variant of a firmware UF2: the same image, bootable on a plain reset.

A build is a try-before-you-buy image: the bootrom runs it once through a flash-update boot
and keeps it only after the firmware buys it, so a normal reset skips it. The recovery image
has to boot with nothing staged in front of it, and the only difference is the TBYB bit of
the picobin image type, which crt0 emits from PICO_CRT0_IMAGE_TYPE_TBYB. Clearing it here
buys the recovery image without a second compilation of the same tree.

    python3 scripts/mcu_recovery_image.py flipperone-mcu-firmware.uf2 recovery-firmware.uf2
"""

import struct
import sys
from pathlib import Path

UF2_MAGIC_START = (0x0A324655, 0x9E5D5157)
UF2_MAGIC_END = 0x0AB16F30
# boot/picobin.h: a block starts and ends with these, its items are 4-byte aligned.
BLOCK_MARKER_START = 0xFFFFDED3
BLOCK_MARKER_END = 0xAB123579
# PICOBIN_BLOCK_ITEM_1BS_IMAGE_TYPE, then a byte of size in words, then the value.
ITEM_TYPE_IMAGE_TYPE = 0x42
ITEM_SIZE_MASK = 0xFF
# PICOBIN_IMAGE_TYPE_EXE_TBYB_BITS.
TBYB_BIT = 0x8000


class ImageError(ValueError):
    pass


def payload_ranges(data):
    """(file offset, payload size) for every image block of a UF2, every sequence complete.

    picotool writes the RP2350-E10 absolute block as its own one-block sequence that
    declares two (`flags` 0xA000, extension tags): it carries no image data, so only
    blocks without extension tags belong to the image.
    """
    if not data or len(data) % 512:
        raise ImageError('the UF2 must be whole 512-byte blocks')
    ranges, sequences = [], {}
    for offset in range(0, len(data), 512):
        magic0, magic1, flags, _, size, number, count, family = struct.unpack('<8I', data[offset:offset + 32])
        if (magic0, magic1) != UF2_MAGIC_START or struct.unpack('<I', data[offset + 508:offset + 512])[0] != UF2_MAGIC_END:
            raise ImageError('invalid UF2 magic')
        if not 0 < size <= 476:
            raise ImageError('invalid UF2 payload size')
        if flags & 0x8000:
            continue
        expected, seen = sequences.setdefault((flags, family), (count, set()))
        if number >= expected or number in seen:
            raise ImageError('incomplete or duplicate UF2 sequence')
        seen.add(number)
        ranges.append((offset + 32, size))
    for count, seen in sequences.values():
        if len(seen) != count:
            raise ImageError('incomplete UF2 sequence')
    if not ranges:
        raise ImageError('no image blocks')
    return ranges


def find_image_type(data):
    """File offset of the image type value of the start block's IMAGE_DEF item."""
    for start, size in payload_ranges(data):
        for at in range(start, start + size - 15, 4):
            if struct.unpack_from('<I', data, at)[0] != BLOCK_MARKER_START:
                continue
            item = at + 4
            while item + 8 <= start + size:
                header = struct.unpack_from('<I', data, item)[0]
                if header == BLOCK_MARKER_END:
                    break
                kind = header & 0xFF
                words = (header >> 8) & ITEM_SIZE_MASK
                if kind == ITEM_TYPE_IMAGE_TYPE:
                    if words != 1:
                        raise ImageError('unexpected image type item size')
                    return item + 2
                if not 1 <= words <= 0x7F:
                    raise ImageError('unexpected picobin item size')
                item += words * 4
    raise ImageError('no image definition in the start block')


def recovery_image(data):
    """The same UF2 with the try-before-you-buy bit cleared, and nothing else changed."""
    at = find_image_type(data)
    image_type = struct.unpack_from('<H', data, at)[0]
    if not image_type & TBYB_BIT:
        raise ImageError(f'the image is not try-before-you-buy: image type {image_type:#06x}')
    patched = bytearray(data)
    struct.pack_into('<H', patched, at, image_type & ~TBYB_BIT)
    if sum(a != b for a, b in zip(patched, data)) != 1:
        raise ImageError('clearing the flag changed more than one byte')
    return bytes(patched)


def main():
    if len(sys.argv) != 3:
        print(f'usage: {Path(sys.argv[0]).name} <firmware.uf2> <recovery-firmware.uf2>', file=sys.stderr)
        return 2
    source, target = Path(sys.argv[1]), Path(sys.argv[2])
    try:
        image = recovery_image(source.read_bytes())
    except ImageError as error:
        print(f'error: {source}: {error}', file=sys.stderr)
        return 1
    target.write_bytes(image)
    return 0


if __name__ == '__main__':
    sys.exit(main())
