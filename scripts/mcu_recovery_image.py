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


class ImageError(ValueError):
    """The file is not a firmware UF2 this script can work with."""


class Uf2Block:
    """One 512-byte UF2 block: its header fields, and where its payload lives."""

    # Magic, flags, address, payload size, block number, block count, family.
    HEADER = struct.Struct('<8I')
    MAGIC = (0x0A324655, 0x9E5D5157)
    TAIL = struct.Struct('<I')
    TAIL_MAGIC = 0x0AB16F30
    SIZE = 512
    PAYLOAD_AT = HEADER.size
    MAX_PAYLOAD = SIZE - PAYLOAD_AT - TAIL.size
    # picotool's RP2350-E10 absolute block: extension tags, no image data.
    FLAG_EXTENSION_TAGS = 0x8000

    def __init__(self, data: bytes, offset: int):
        if offset < 0 or offset + self.SIZE > len(data):
            raise ImageError('the UF2 must be whole 512-byte blocks')
        (magic0, magic1, self.flags, self.address, self.size,
         self.number, self.count, self.family) = self.HEADER.unpack_from(data, offset)
        tail = self.TAIL.unpack_from(data, offset + self.SIZE - self.TAIL.size)[0]
        if (magic0, magic1) != self.MAGIC or tail != self.TAIL_MAGIC:
            raise ImageError('invalid UF2 magic')
        if not 0 < self.size <= self.MAX_PAYLOAD:
            raise ImageError('invalid UF2 payload size')
        self.payload_at = offset + self.PAYLOAD_AT
        self.payload = memoryview(data)[self.payload_at:self.payload_at + self.size]

    @property
    def is_image(self) -> bool:
        """Whether this block carries image data rather than extension tags only."""
        return not self.flags & self.FLAG_EXTENSION_TAGS

    @property
    def sequence(self) -> tuple[int, int]:
        return (self.flags, self.family)


class Uf2File:
    """A UF2 file: its blocks, and each sequence of them complete."""

    def __init__(self, data: bytes):
        if not data or len(data) % Uf2Block.SIZE:
            raise ImageError('the UF2 must be whole 512-byte blocks')
        self.blocks = [
            Uf2Block(data, offset) for offset in range(0, len(data), Uf2Block.SIZE)]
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

    # The header packs the item type, then its size in words (header included).
    HEADER = struct.Struct('<I')
    VALUE = struct.Struct('<H')
    TYPE_MASK = 0xFF
    TYPE_IMAGE_TYPE = 0x42
    WORDS_SHIFT = 8
    WORDS_MASK = 0xFF
    MAX_WORDS = 0x7F

    def __init__(self, block: Uf2Block, at: int):
        self.header = self.HEADER.unpack_from(block.payload, at)[0]

    @property
    def type(self) -> int:
        return self.header & self.TYPE_MASK

    @property
    def words(self) -> int:
        """Size in 4-byte words, the header included."""
        return (self.header >> self.WORDS_SHIFT) & self.WORDS_MASK

    @property
    def byte_size(self) -> int:
        return self.words * self.HEADER.size


class ImageDefinition:
    """Locates the image type value of the start block's IMAGE_DEF item."""

    # boot/picobin.h: a block is delimited by these and holds 4-byte items.
    BLOCK_START = 0xFFFFDED3
    BLOCK_END = 0xAB123579

    def __init__(self, uf2: Uf2File):
        self.file_offset = self._locate(uf2)

    def _locate(self, uf2: Uf2File) -> int:
        for block in uf2.image_blocks:
            for at in self._block_starts(block):
                value = self._image_type_value(block, at + PicobinItem.HEADER.size)
                if value is not None:
                    return block.payload_at + value
        raise ImageError('no image definition in the start block')

    def _block_starts(self, block: Uf2Block):
        step = PicobinItem.HEADER.size
        for at in range(0, len(block.payload) - step + 1, step):
            if PicobinItem.HEADER.unpack_from(block.payload, at)[0] == self.BLOCK_START:
                yield at

    def _image_type_value(self, block: Uf2Block, at: int) -> int | None:
        """Offset of the image type value within the block payload, or None."""
        while at + PicobinItem.HEADER.size <= len(block.payload):
            if PicobinItem.HEADER.unpack_from(block.payload, at)[0] == self.BLOCK_END:
                return None
            item = PicobinItem(block, at)
            if item.type == PicobinItem.TYPE_IMAGE_TYPE:
                if item.words != 1:
                    raise ImageError('unexpected image type item size')
                return at + PicobinItem.VALUE.size
            if not 1 <= item.words <= PicobinItem.MAX_WORDS:
                raise ImageError('unexpected picobin item size')
            at += item.byte_size
        return None


class FirmwareImage:
    """A firmware UF2 and the picobin image type it carries."""

    # PICOBIN_IMAGE_TYPE_EXE_TBYB_BITS.
    TBYB = 0x8000

    def __init__(self, data: bytes):
        self.data = data
        self.image_type_at = ImageDefinition(Uf2File(data)).file_offset

    @classmethod
    def from_path(cls, path: Path) -> "FirmwareImage":
        return cls(path.read_bytes())

    @property
    def image_type(self) -> int:
        return PicobinItem.VALUE.unpack_from(self.data, self.image_type_at)[0]

    @property
    def try_before_buy(self) -> bool:
        return bool(self.image_type & self.TBYB)

    def without_tbyb(self) -> bytes:
        """The same image with the try-before-you-buy bit cleared, nothing else changed."""
        if not self.try_before_buy:
            raise ImageError(
                f'the image is not try-before-you-buy: image type {self.image_type:#06x}')
        patched = bytearray(self.data)
        PicobinItem.VALUE.pack_into(patched, self.image_type_at, self.image_type & ~self.TBYB)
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
