#!/usr/bin/env python3
"""Write the recovery variant of a firmware UF2: the same image, bootable on a plain reset.

A build is a try-before-you-buy image: the bootrom runs it once through a flash-update boot
and keeps it only after the firmware buys it, so a normal reset skips it. The recovery image
has to boot with nothing staged in front of it, and the only difference is the TBYB bit of
the picobin image type, which crt0 emits from PICO_CRT0_IMAGE_TYPE_TBYB. `buy` clears it,
which buys the recovery image without a second compilation of the same tree.

The recovery image writes slot A, but the bootrom still boots slot B if B holds a higher
version. `erase-slot-b` makes the combined recovery UF2 also erase the first sector of the
partition linked to A, which invalidates B.
"""

import argparse
import struct
import sys
from collections.abc import Iterator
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
    FAMILY_ABSOLUTE = 0xE48BFF57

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

    @classmethod
    def build(cls, flags: int, address: int, payload: bytes, number: int, count: int,
              family: int) -> bytes:
        block = bytearray(cls.SIZE)
        cls.HEADER.pack_into(block, 0, *cls.MAGIC, flags, address, len(payload), number, count,
                             family)
        block[cls.PAYLOAD_AT:cls.PAYLOAD_AT + len(payload)] = payload
        cls.TAIL.pack_into(block, cls.SIZE - cls.TAIL.size, cls.TAIL_MAGIC)
        return bytes(block)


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

    # boot/picobin.h: a block is delimited by these and holds 4-byte items.
    BLOCK_START = 0xFFFFDED3
    BLOCK_END = 0xAB123579
    # The header packs the item type, then its size in words (header included).
    HEADER = struct.Struct('<I')
    VALUE = struct.Struct('<H')
    TYPE_MASK = 0xFF
    TYPE_IMAGE_TYPE = 0x42
    TYPE_PARTITION_TABLE = 0x0A
    TYPE_LAST = 0xFF
    TYPE_TWO_BYTE_SIZE = 0x80
    WORDS_SHIFT = 8
    WORDS_MASK = 0xFF
    TWO_BYTE_WORDS_MASK = 0xFFFF

    def __init__(self, data, at: int):
        self.at = at
        self.header = self.HEADER.unpack_from(data, at)[0]

    @classmethod
    def walk(cls, data) -> Iterator['PicobinItem']:
        """Each item of each picobin block in data, up to the block's LAST item or end."""
        step = cls.HEADER.size
        for start in range(0, len(data) - step + 1, step):
            if cls.HEADER.unpack_from(data, start)[0] != cls.BLOCK_START:
                continue
            at = start + step
            while at + step <= len(data):
                if cls.HEADER.unpack_from(data, at)[0] == cls.BLOCK_END:
                    break
                item = cls(data, at)
                if item.type == cls.TYPE_LAST:
                    break
                if not item.words or at + item.byte_size > len(data):
                    raise ImageError('unexpected picobin item size')
                yield item
                at += item.byte_size

    @property
    def type(self) -> int:
        return self.header & self.TYPE_MASK

    @property
    def words(self) -> int:
        """Size in 4-byte words, the header included."""
        mask = self.TWO_BYTE_WORDS_MASK if self.type & self.TYPE_TWO_BYTE_SIZE else self.WORDS_MASK
        return (self.header >> self.WORDS_SHIFT) & mask

    @property
    def byte_size(self) -> int:
        return self.words * self.HEADER.size


class ImageDefinition:
    """Locates the image type value of the image definition block the bootrom selects.

    A build with a hash has two IMAGE_DEF blocks in its block loop: the start block
    and the hash block at the end. The bootrom picks the last one, and buys it by
    clearing TBYB there, so the recovery variant has to clear that block's flag.
    """

    BLOCK_MAX = 8

    def __init__(self, uf2: Uf2File):
        self.file_offset = self._locate(uf2)

    def _locate(self, uf2: Uf2File) -> int:
        blocks = sorted(uf2.image_blocks, key=lambda item: item.address)
        image = bytearray()
        for block in blocks:
            if blocks and block.address != blocks[0].address + len(image):
                raise ImageError('the image blocks are not contiguous')
            image += block.payload
        if not image:
            raise ImageError('no image definition in the start block')

        first = None
        for start in range(0, len(image) - PicobinItem.HEADER.size + 1,
                           PicobinItem.HEADER.size):
            if PicobinItem.HEADER.unpack_from(image, start)[0] == PicobinItem.BLOCK_START:
                first = start
                break
        if first is None:
            raise ImageError('no image definition in the start block')

        offset = first
        value_at = None
        for _ in range(self.BLOCK_MAX):
            block_value, next_offset = self._walk_block(image, offset)
            if block_value is not None:
                value_at = block_value
            if next_offset is None or next_offset == first:
                break
            if next_offset < first or next_offset >= len(image):
                raise ImageError('invalid picobin block loop')
            offset = next_offset
        else:
            raise ImageError('invalid picobin block loop')

        if value_at is None:
            raise ImageError('no image definition in the start block')
        image_offset = 0
        for block in blocks:
            if image_offset <= value_at < image_offset + block.size:
                return block.payload_at + (value_at - image_offset)
            image_offset += block.size
        raise ImageError('no image definition in the start block')

    @classmethod
    def _walk_block(cls, image: bytearray, offset: int) -> tuple[int | None, int | None]:
        """The IMAGE_TYPE value offset in this block, and its next block offset."""
        value_at = None
        pos = offset + PicobinItem.HEADER.size
        while pos + PicobinItem.HEADER.size <= len(image):
            header = PicobinItem.HEADER.unpack_from(image, pos)[0]
            item_type = header & 0x7F
            words = (header >> 8) & (0xFFFF if header & 0x80 else 0xFF)
            if item_type == 0x7F or words == 0:
                if pos + 12 <= len(image) and item_type == 0x7F and words:
                    next_rel = struct.unpack_from('<i', image, pos + 4)[0]
                    if struct.unpack_from('<I', image, pos + 8)[0] == PicobinItem.BLOCK_END:
                        return value_at, offset + next_rel
                break
            if pos + words * 4 > len(image):
                break
            if item_type == PicobinItem.TYPE_IMAGE_TYPE:
                if words != 1:
                    raise ImageError('unexpected image type item size')
                value_at = pos + PicobinItem.VALUE.size
            pos += words * 4
        return value_at, None


class FirmwareImage:
    """A firmware UF2 and the picobin image type it carries."""

    # PICOBIN_IMAGE_TYPE_EXE_TBYB_BITS.
    TBYB = 0x8000

    def __init__(self, data: bytes):
        self.data = data
        self.image_type_at = ImageDefinition(Uf2File(data)).file_offset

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


class PartitionTable:
    """The partitions of the table a UF2 writes into the first flash sector."""

    XIP_BASE = 0x10000000
    SECTOR = 0x1000
    WORD = struct.Struct('<I')
    COUNT_SHIFT = 24
    FIRST_SECTOR_MASK = 0x1FFF
    FLAG_HAS_ID = 0x1
    LINK_TYPE_SHIFT = 1
    LINK_TYPE_MASK = 0x3
    LINK_TYPE_A_PARTITION = 1
    LINK_VALUE_SHIFT = 3
    LINK_VALUE_MASK = 0xF
    EXTRA_FAMILIES_SHIFT = 7
    EXTRA_FAMILIES_MASK = 0x3
    FLAG_HAS_NAME = 0x1000
    NAME_LENGTH_MASK = 0x7F

    def __init__(self, uf2: Uf2File):
        self.partitions = self._parse(self._first_sector(uf2))

    def _first_sector(self, uf2: Uf2File) -> bytes:
        sector = bytearray(b'\xff' * self.SECTOR)
        for block in uf2.image_blocks:
            at = block.address - self.XIP_BASE
            if 0 <= at < self.SECTOR:
                payload = bytes(block.payload)[:self.SECTOR - at]
                sector[at:at + len(payload)] = payload
        return bytes(sector)

    def _parse(self, sector: bytes) -> list[dict]:
        for item in PicobinItem.walk(sector):
            if item.type == PicobinItem.TYPE_PARTITION_TABLE:
                return self._partitions(sector, item)
        raise ImageError('no partition table in the first flash sector')

    def _partitions(self, sector: bytes, item: PicobinItem) -> list[dict]:
        words = [self.WORD.unpack_from(sector, offset)[0]
                 for offset in range(item.at, item.at + item.byte_size, self.WORD.size)]
        # Header, then the permissions of unpartitioned space, then the partitions.
        position, partitions = 2, []
        for _ in range(item.header >> self.COUNT_SHIFT):
            if position + 2 > len(words):
                raise ImageError('truncated partition table')
            location, flags = words[position:position + 2]
            position += 2
            if flags & self.FLAG_HAS_ID:
                position += 2
            position += (flags >> self.EXTRA_FAMILIES_SHIFT) & self.EXTRA_FAMILIES_MASK
            if flags & self.FLAG_HAS_NAME:
                if position >= len(words):
                    raise ImageError('truncated partition table')
                length = words[position] & self.NAME_LENGTH_MASK
                position += (1 + length + self.WORD.size - 1) // self.WORD.size
            partitions.append({
                'first_sector': location & self.FIRST_SECTOR_MASK,
                'link_type': (flags >> self.LINK_TYPE_SHIFT) & self.LINK_TYPE_MASK,
                'link_value': (flags >> self.LINK_VALUE_SHIFT) & self.LINK_VALUE_MASK,
            })
        if position != len(words):
            raise ImageError('partition table size does not match its partitions')
        return partitions

    def b_partition_address(self) -> int:
        """Flash address of the partition linked to partition 0 (slot A)."""
        for partition in self.partitions:
            if (partition['link_type'] == self.LINK_TYPE_A_PARTITION
                    and partition['link_value'] == 0):
                return self.XIP_BASE + partition['first_sector'] * self.SECTOR
        raise ImageError('no partition is linked to partition 0')


class RecoveryImage:
    """A combined recovery UF2: the partition table and slot A, in one absolute sequence."""

    # nsboot programs flash in 256-byte pages.
    PAGE = 256

    def __init__(self, data: bytes):
        self.data = data
        self.uf2 = Uf2File(data)
        sequences = {block.sequence for block in self.uf2.image_blocks}
        if len(sequences) != 1:
            raise ImageError('expected one image sequence')
        self.flags, self.family = sequences.pop()
        if self.family != Uf2Block.FAMILY_ABSOLUTE:
            raise ImageError(f'expected the absolute family, not {self.family:#010x}')
        self.slot_b = PartitionTable(self.uf2).b_partition_address()

    def with_slot_b_erased(self) -> bytes:
        """The same UF2, plus 0xFF blocks over the first sector of slot B."""
        sector = range(self.slot_b, self.slot_b + PartitionTable.SECTOR)
        if any(block.address in sector for block in self.uf2.image_blocks):
            raise ImageError(f'the UF2 already writes slot B at {self.slot_b:#010x}')
        main = len(self.uf2.image_blocks)
        count = main + PartitionTable.SECTOR // self.PAGE
        out = bytearray(self.data)
        for block in self.uf2.image_blocks:
            offset = block.payload_at - Uf2Block.PAYLOAD_AT
            Uf2Block.HEADER.pack_into(out, offset, *Uf2Block.MAGIC, block.flags, block.address,
                                      block.size, block.number, count, block.family)
        for number, address in enumerate(sector[::self.PAGE], start=main):
            out += Uf2Block.build(self.flags, address, b'\xff' * self.PAGE, number, count,
                                  self.family)
        return bytes(out)


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    commands = parser.add_subparsers(dest='command', required=True)
    buy = commands.add_parser('buy', help='clear the TBYB bit of a firmware build')
    buy.add_argument('source', type=Path, metavar='FIRMWARE.uf2', help='the build to read')
    buy.add_argument('target', type=Path, metavar='RECOVERY.uf2',
                     help='where to write the same image without TBYB')
    erase = commands.add_parser('erase-slot-b',
                                help='make a combined recovery UF2 erase the header of slot B')
    erase.add_argument('source', type=Path, metavar='COMBINED.uf2',
                       help='the partition table and slot A, from picotool uf2 combine')
    erase.add_argument('target', type=Path, metavar='RECOVERY.uf2',
                       help='where to write it; may be the same file')
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        data = args.source.read_bytes()
        if args.command == 'buy':
            image = FirmwareImage(data).without_tbyb()
        else:
            image = RecoveryImage(data).with_slot_b_erased()
        args.target.write_bytes(image)
    except ImageError as error:
        print(f'error: {args.source}: {error}', file=sys.stderr)
        return 1
    except OSError as error:
        print(f'error: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
