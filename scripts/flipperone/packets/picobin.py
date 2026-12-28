"""Picobin image definition, as found in the first sector of a firmware slot."""

import struct

PICOBIN_BLOCK_MARKER = 0xFFFFDED3
PICOBIN_BLOCK_END = 0xAB123579
# The largest block the picobin format allows, read when following a block link.
PICOBIN_MAX_BLOCK = 0x280
# The bootrom keeps a block loop bounded; images here have the start block and the hash block.
PICOBIN_BLOCK_LOOP_MAX = 8


def _parse_block(data, start):
    """The block at start: its image definition info, and the linked next block offset."""
    info = {}
    next_at = None
    pos = start + 4
    while pos + 4 <= len(data):
        header = struct.unpack_from("<I", data, pos)[0]
        item_type = data[pos] & 0x7F
        words = (header >> 8) & (0xFFFF if data[pos] & 0x80 else 0xFF)
        if item_type == 0x7F or words == 0:
            if item_type == 0x7F and words and pos + 12 <= len(data):
                if struct.unpack_from("<I", data, pos + 8)[0] == PICOBIN_BLOCK_END:
                    next_at = start + struct.unpack_from("<i", data, pos + 4)[0]
            break
        if pos + words * 4 > len(data):
            break
        if item_type == 0x42:
            flags = data[pos + 2] | (data[pos + 3] << 8)
            info["tbyb_pending"] = bool(flags & 0x8000)
        elif item_type == 0x48:
            minor, major = struct.unpack_from("<HH", data, pos + 4)
            info["version_major_word"], info["version_minor_word"] = major, minor
        pos += words * 4
    return info, next_at


def parse_image_def(data, read=None):
    """Describe the image definition block the bootrom picks: the last in the block loop.

    A build with a hash has a second IMAGE_DEF block at its end, and that is the
    block whose image type reports whether the image is bought. When the block loop
    leaves data, read(offset, size) fetches slot bytes from that offset, or the
    info of the block in data is returned when no reader is given.
    """
    start = None
    for pos in range(0, len(data) - 3, 4):
        if struct.unpack_from("<I", data, pos)[0] == PICOBIN_BLOCK_MARKER:
            start = pos
            break
    if start is None:
        return {"state": "no image header"}

    first = start
    source = data
    base = 0
    block_at = start
    info = {"state": "valid"}
    for _ in range(PICOBIN_BLOCK_LOOP_MAX):
        block_info, next_at = _parse_block(source, block_at)
        info.update(block_info)
        if next_at is None:
            break
        next_abs = base + next_at
        if next_abs == first or next_abs < first:
            break
        if next_abs < len(data):
            source = data
            base = 0
            block_at = next_abs
        elif read is not None:
            source = read(next_abs, PICOBIN_MAX_BLOCK)
            base = next_abs
            block_at = 0
        else:
            break
    return info


def parse_slot_header(words, read=None):
    """Describe the first sector of a slot: erased, or the picobin image definition found there."""
    data = struct.pack(f"<{len(words)}I", *words)
    if all(byte == 0xFF for byte in data):
        return {"state": "erased"}
    return parse_image_def(data, read)
