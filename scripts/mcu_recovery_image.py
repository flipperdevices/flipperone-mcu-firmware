#!/usr/bin/env python3
"""Write the recovery variant of a firmware UF2: the same image, bootable on a plain reset.

A build is a try-before-you-buy image: the bootrom runs it once through a flash-update boot
and keeps it only after the firmware buys it, so a normal reset skips it. The recovery image
has to boot with nothing staged in front of it, and the only difference is the TBYB bit of
the picobin image type, which crt0 emits from PICO_CRT0_IMAGE_TYPE_TBYB. Clearing it here
buys the recovery image without a second compilation of the same tree.
"""

import argparse
import struct
import sys
from pathlib import Path

# UF2 block: magic, flags, address, payload size, block number, block count, family.
UF2_HEADER = struct.Struct('<8I')
UF2_MAGIC_START = (0x0A324655, 0x9E5D5157)
UF2_MAGIC_END = struct.Struct('<I')
UF2_MAGIC_END_VALUE = 0x0AB16F30
UF2_BLOCK_SIZE = 512
UF2_PAYLOAD_AT = UF2_HEADER.size
UF2_MAX_PAYLOAD = UF2_BLOCK_SIZE - UF2_PAYLOAD_AT - UF2_MAGIC_END.size
# picotool's RP2350-E10 absolute block: extension tags, no image data.
UF2_FLAG_EXTENSION_TAGS = 0x8000

# Picobin (boot/picobin.h): a block is delimited by markers and holds 4-byte items.
WORD = struct.Struct('<I')
HALF = struct.Struct('<H')
PICOBIN_BLOCK_START = 0xFFFFDED3
PICOBIN_BLOCK_END = 0xAB123579
PICOBIN_ITEM_TYPE_IMAGE_TYPE = 0x42
# Item header: type, then the item size in words (header included), then the value words.
PICOBIN_ITEM_TYPE_MASK = 0xFF
PICOBIN_ITEM_WORDS_SHIFT = 8
PICOBIN_ITEM_WORDS_MASK = 0xFF
PICOBIN_MAX_ITEM_WORDS = 0x7F
# PICOBIN_IMAGE_TYPE_EXE_TBYB_BITS.
PICOBIN_IMAGE_TYPE_TBYB = 0x8000


class ImageError(ValueError):
    """The file is not a firmware UF2 this script can work with."""


class Uf2Block:
    """One 512-byte UF2 block: its header fields, and where its payload lives."""

    def __init__(self, data: bytes, offset: int):
        if offset < 0 or offset + UF2_BLOCK_SIZE > len(data):
            raise ImageError('the UF2 must be whole 512-byte blocks')
        (magic0, magic1, self.flags, self.address, self.size,
         self.number, self.count, self.family) = UF2_HEADER.unpack_from(data, offset)
        tail = UF2_MAGIC_END.unpack_from(data, offset + UF2_BLOCK_SIZE - UF2_MAGIC_END.size)[0]
        if (magic0, magic1) != UF2_MAGIC_START or tail != UF2_MAGIC_END_VALUE:
            raise ImageError('invalid UF2 magic')
        if not 0 < self.size <= UF2_MAX_PAYLOAD:
            raise ImageError('invalid UF2 payload size')
        self.payload_at = offset + UF2_PAYLOAD_AT
        self.payload = memoryview(data)[self.payload_at:self.payload_at + self.size]

    @property
    def is_image(self) -> bool:
        """Whether this block carries image data rather than extension tags only."""
        return not self.flags & UF2_FLAG_EXTENSION_TAGS

    @property
    def sequence(self) -> tuple[int, int]:
        return (self.flags, self.family)


class Uf2File:
    """A UF2 file: its blocks, and each sequence of them complete."""

    def __init__(self, data: bytes):
        if not data or len(data) % UF2_BLOCK_SIZE:
            raise ImageError('the UF2 must be whole 512-byte blocks')
        self.blocks = [
            Uf2Block(data, offset) for offset in range(0, len(data), UF2_BLOCK_SIZE)]
        self._check_sequences()

    def _check_sequences(self) -> None:
        sequences: dict[tuple[int, int], tuple[int, set[int]]] = {}
        for block in self.image_blocks:
            expected, seen = sequences.setdefault(block.sequence, (block.count, set()))
            if block.number >= expected or block.number in seen:
                raise ImageError('incomplete or duplicate UF2 sequence')
            seen.add(block.number)
        for expected, seen in sequences.values():
            if len(seen) != expected:
                raise ImageError('incomplete UF2 sequence')

    @property
    def image_blocks(self) -> list[Uf2Block]:
        return [block for block in self.blocks if block.is_image]


class PicobinItem:
    """An item of a picobin block, read from its one-word header."""

    def __init__(self, block: Uf2Block, at: int):
        self.header = WORD.unpack_from(block.payload, at)[0]

    @property
    def type(self) -> int:
        return self.header & PICOBIN_ITEM_TYPE_MASK

    @property
    def words(self) -> int:
        """Size in 4-byte words, the header included."""
        return (self.header >> PICOBIN_ITEM_WORDS_SHIFT) & PICOBIN_ITEM_WORDS_MASK

    @property
    def byte_size(self) -> int:
        return self.words * WORD.size


class ImageDefinition:
    """Locates the image type value of the start block's IMAGE_DEF item."""

    def __init__(self, uf2: Uf2File):
        self.file_offset = self._locate(uf2)

    def _locate(self, uf2: Uf2File) -> int:
        for block in uf2.image_blocks:
            for at in self._block_starts(block):
                value = self._image_type_value(block, at + WORD.size)
                if value is not None:
                    return block.payload_at + value
        raise ImageError('no image definition in the start block')

    @staticmethod
    def _block_starts(block: Uf2Block):
        for at in range(0, len(block.payload) - WORD.size + 1, WORD.size):
            if WORD.unpack_from(block.payload, at)[0] == PICOBIN_BLOCK_START:
                yield at

    @staticmethod
    def _image_type_value(block: Uf2Block, at: int) -> int | None:
        """Offset of the image type value within the block payload, or None."""
        while at + WORD.size <= len(block.payload):
            if WORD.unpack_from(block.payload, at)[0] == PICOBIN_BLOCK_END:
                return None
            item = PicobinItem(block, at)
            if item.type == PICOBIN_ITEM_TYPE_IMAGE_TYPE:
                if item.words != 1:
                    raise ImageError('unexpected image type item size')
                return at + HALF.size
            if not 1 <= item.words <= PICOBIN_MAX_ITEM_WORDS:
                raise ImageError('unexpected picobin item size')
            at += item.byte_size
        return None


class FirmwareImage:
    """A firmware UF2 and the picobin image type it carries."""

    def __init__(self, data: bytes):
        self.data = data
        self.image_type_at = ImageDefinition(Uf2File(data)).file_offset

    @classmethod
    def from_path(cls, path: Path) -> "FirmwareImage":
        return cls(path.read_bytes())

    @property
    def image_type(self) -> int:
        return HALF.unpack_from(self.data, self.image_type_at)[0]

    @property
    def try_before_buy(self) -> bool:
        return bool(self.image_type & PICOBIN_IMAGE_TYPE_TBYB)

    def without_tbyb(self) -> bytes:
        """The same image with the try-before-you-buy bit cleared, nothing else changed."""
        if not self.try_before_buy:
            raise ImageError(
                f'the image is not try-before-you-buy: image type {self.image_type:#06x}')
        patched = bytearray(self.data)
        HALF.pack_into(patched, self.image_type_at, self.image_type & ~PICOBIN_IMAGE_TYPE_TBYB)
        if sum(new != old for new, old in zip(patched, self.data)) != 1:
            raise ImageError('clearing the flag changed more than one byte')
        return bytes(patched)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('firmware', type=Path, metavar='FIRMWARE.uf2', help='the build to read')
    parser.add_argument('recovery', type=Path, metavar='RECOVERY.uf2',
                        help='where to write the same image without TBYB')
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        image = FirmwareImage.from_path(args.firmware).without_tbyb()
        args.recovery.write_bytes(image)
    except ImageError as error:
        print(f'error: {args.firmware}: {error}', file=sys.stderr)
        return 1
    except OSError as error:
        print(f'error: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
