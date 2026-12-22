"""Tests for scripts/mcu_recovery_image.py: the recovery variant of a build."""

import struct

import pytest

import mcu_recovery_image

IMAGE_TYPE_EXE_RP2350 = 0x1021  # EXE | security S | chip RP2350
TBYB = 0x8000


def uf2(payload, *, flags=0x2000, family=0xE48BFF59, number=0, count=1, address=0x10000000):
    block = struct.pack('<8I', 0x0A324655, 0x9E5D5157, flags, address, len(payload), number, count, family)
    return block + payload.ljust(476, b'\x00') + struct.pack('<I', 0x0AB16F30)


def start_block(image_type):
    """crt0's embedded_block: block marker, the image type item, a version item, the end."""
    return (struct.pack('<I', 0xFFFFDED3)
            + bytes([0x42, 0x01]) + struct.pack('<H', image_type)
            + bytes([0x48, 0x02]) + struct.pack('<HHH', 0, 0, 0)
            + struct.pack('<I', 0xAB123579))


def image_type_of(data):
    start = data.index(struct.pack('<I', 0xFFFFDED3)) + 6
    return struct.unpack_from('<H', data, start)[0]


def test_clears_the_flag_and_nothing_else():
    source = uf2(start_block(IMAGE_TYPE_EXE_RP2350 | TBYB))

    patched = mcu_recovery_image.FirmwareImage(source).without_tbyb()

    assert image_type_of(patched) == IMAGE_TYPE_EXE_RP2350
    assert len(patched) == len(source)
    assert sum(a != b for a, b in zip(patched, source)) == 1


def linked_block(image_type, next_rel):
    """crt0's block layout with a LAST item linking to the next block."""
    return (struct.pack('<II', 0xFFFFDED3, 0x00010142 | image_type << 16)
            + struct.pack('<II', 0x00000248, 0)
            + struct.pack('<IiI', 0x000003FF, next_rel, 0xAB123579))


def two_block_image(first_type, hash_type, hash_at=64):
    image = bytearray(256)
    image[0:28] = linked_block(first_type, hash_at)
    image[hash_at:hash_at + 28] = linked_block(hash_type, -hash_at)
    return bytes(image)


def test_clears_the_flag_in_the_hash_block_the_bootrom_picks():
    # Bootrom buys the last IMAGE_DEF in the loop, the hash block at the end
    source = uf2(two_block_image(IMAGE_TYPE_EXE_RP2350 | TBYB, IMAGE_TYPE_EXE_RP2350 | TBYB))

    patched = mcu_recovery_image.FirmwareImage(source).without_tbyb()

    assert image_type_of(patched) == IMAGE_TYPE_EXE_RP2350 | TBYB
    patched_block = patched.index(struct.pack('<I', 0xFFFFDED3), patched.index(struct.pack('<I', 0xFFFFDED3)) + 1)
    assert struct.unpack_from('<H', patched, patched_block + 6)[0] == IMAGE_TYPE_EXE_RP2350
    assert sum(a != b for a, b in zip(patched, source)) == 1


def test_reports_the_image_type_it_read():
    image = mcu_recovery_image.FirmwareImage(uf2(start_block(IMAGE_TYPE_EXE_RP2350 | TBYB)))

    assert image.image_type == IMAGE_TYPE_EXE_RP2350 | TBYB
    assert image.try_before_buy is True


def test_rejects_an_image_that_is_not_try_before_you_buy():
    source = uf2(start_block(IMAGE_TYPE_EXE_RP2350))

    with pytest.raises(mcu_recovery_image.ImageError, match='not try-before-you-buy'):
        mcu_recovery_image.FirmwareImage(source).without_tbyb()


def test_rejects_a_uf2_without_an_image_definition():
    with pytest.raises(mcu_recovery_image.ImageError, match='no image definition'):
        mcu_recovery_image.FirmwareImage(uf2(bytes(256)))


def test_ignores_picotools_extension_block():
    # The RP2350-E10 absolute block: tags only, its own one-block sequence declaring two.
    marker = uf2(bytes([0xEF]) * 256, flags=0xA000, number=0, count=2, address=0x10FFFF00)
    source = marker + uf2(start_block(IMAGE_TYPE_EXE_RP2350 | TBYB))

    patched = mcu_recovery_image.FirmwareImage(source).without_tbyb()

    assert image_type_of(patched) == IMAGE_TYPE_EXE_RP2350
    assert patched[:len(marker)] == marker


def test_rejects_an_incomplete_sequence():
    source = uf2(start_block(IMAGE_TYPE_EXE_RP2350 | TBYB), count=2)

    with pytest.raises(mcu_recovery_image.ImageError, match='incomplete'):
        mcu_recovery_image.FirmwareImage(source)


def test_rejects_a_file_that_is_not_whole_blocks():
    with pytest.raises(mcu_recovery_image.ImageError, match='whole 512-byte blocks'):
        mcu_recovery_image.FirmwareImage(b'too short')


def test_main_writes_the_recovery_variant(tmp_path):
    source = tmp_path / 'firmware.uf2'
    source.write_bytes(uf2(start_block(IMAGE_TYPE_EXE_RP2350 | TBYB)))
    target = tmp_path / 'recovery.uf2'

    assert mcu_recovery_image.main(['buy', str(source), str(target)]) == 0
    assert image_type_of(target.read_bytes()) == IMAGE_TYPE_EXE_RP2350


def test_main_reports_a_bad_input(tmp_path, capsys):
    source = tmp_path / 'firmware.uf2'
    source.write_bytes(uf2(start_block(IMAGE_TYPE_EXE_RP2350)))

    assert mcu_recovery_image.main(['buy', str(source), str(tmp_path / 'recovery.uf2')]) == 1
    assert 'not try-before-you-buy' in capsys.readouterr().err


def test_main_needs_two_paths():
    with pytest.raises(SystemExit) as error:
        mcu_recovery_image.main(['buy', 'only-one.uf2'])

    assert error.value.code == 2


ABSOLUTE = 0xE48BFF57
XIP_BASE = 0x10000000
SLOT_B = XIP_BASE + 0x782000


def partition(first_sector, last_sector, flags, words=()):
    return struct.pack('<II', 0xFC000000 | last_sector << 13 | first_sector, 0xFC000000 | flags) + b''.join(
        struct.pack('<I', word) for word in words)


def partition_table(*partitions):
    """picotool's layout: the block marker, the table item, a version item, the last item, the end."""
    body = struct.pack('<I', 0xFC008000) + b''.join(partitions)
    words = 1 + len(body) // 4
    return (struct.pack('<I', 0xFFFFDED3)
            + struct.pack('<I', len(partitions) << 24 | words << 8 | 0x0A) + body
            + struct.pack('<II', 0x00000248, 0x00010000)
            + struct.pack('<II', (words + 2) << 8 | 0xFF, 0)
            + struct.pack('<I', 0xAB123579))


# Slot A, slot B linked to A, a data partition: ids, names, as the repo's table.
NAMED_TABLE = partition_table(
    partition(0x002, 0x781, 0x21001, (0, 0, 0x20574604, 0x41)),
    partition(0x782, 0xF01, 0x21003, (1, 0, 0x20574604, 0x42)),
    partition(0xF02, 0xFFF, 0x11601, (2, 0, 0x74614404, 0x61)))


def combined(table=NAMED_TABLE, *, family=ABSOLUTE, extension=True, image_blocks=3):
    """picotool uf2 combine output: the E10 block, then the table and slot A in one sequence."""
    count = 1 + image_blocks
    data = uf2(bytes([0xEF]) * 256, flags=0xA000, count=2, address=0x10FFFF00, family=ABSOLUTE) if extension else b''
    data += uf2(table, family=family, count=count, address=XIP_BASE)
    for number in range(1, count):
        data += uf2(bytes([number]) * 256, family=family, number=number, count=count,
                    address=XIP_BASE + 0x2000 + (number - 1) * 256)
    return data


def blocks(data):
    return [struct.unpack_from('<8I', data, offset) + (data[offset + 32:offset + 288],)
            for offset in range(0, len(data), 512)]


def test_erases_the_first_sector_of_the_partition_linked_to_a():
    source = combined()

    patched = mcu_recovery_image.RecoveryImage(source).with_slot_b_erased()

    result = blocks(patched)
    assert patched[:512] == source[:512]  # the E10 block and its own sequence stay as they were
    main = result[1:]
    assert [block[5] for block in main] == list(range(4 + 16))
    assert {block[6] for block in main} == {4 + 16}
    added = main[4:]
    assert [block[3] for block in added] == [SLOT_B + page * 256 for page in range(16)]
    assert {(block[2], block[4], block[7], block[8]) for block in added} == {(0x2000, 256, ABSOLUTE, b'\xff' * 256)}
    assert [block[8] for block in main[:4]] == [block[8] for block in blocks(source)[1:]]


def test_reads_a_table_without_ids_or_names():
    table = partition_table(
        partition(0x002, 0x0FF, 0x0),
        partition(0x100, 0x1FD, 0x1 << 1 | 0 << 3 | 0x80, (0x12345678,)))  # one extra family

    image = mcu_recovery_image.RecoveryImage(combined(table))

    assert image.slot_b == XIP_BASE + 0x100000


def test_rejects_a_table_without_a_partition_linked_to_a():
    table = partition_table(partition(0x002, 0x781, 0x21001, (0, 0, 0x20574604, 0x41)))

    with pytest.raises(mcu_recovery_image.ImageError, match='no partition is linked'):
        mcu_recovery_image.RecoveryImage(combined(table))


def test_rejects_a_uf2_without_a_partition_table():
    with pytest.raises(mcu_recovery_image.ImageError, match='no partition table'):
        mcu_recovery_image.RecoveryImage(combined(bytes(256)))


def test_rejects_a_table_whose_size_does_not_match_its_partitions():
    table = bytearray(NAMED_TABLE)
    table[7] = 2  # claims two partitions, holds three

    with pytest.raises(mcu_recovery_image.ImageError, match='does not match'):
        mcu_recovery_image.RecoveryImage(combined(bytes(table)))


def test_rejects_a_uf2_that_is_not_one_absolute_sequence():
    with pytest.raises(mcu_recovery_image.ImageError, match='absolute family'):
        mcu_recovery_image.RecoveryImage(combined(family=0xE48BFF59, extension=False))


def test_rejects_a_uf2_that_already_erases_slot_b():
    once = mcu_recovery_image.RecoveryImage(combined()).with_slot_b_erased()

    with pytest.raises(mcu_recovery_image.ImageError, match='already writes slot B'):
        mcu_recovery_image.RecoveryImage(once).with_slot_b_erased()


def test_main_erases_slot_b_in_place(tmp_path):
    recovery = tmp_path / 'recovery.uf2'
    recovery.write_bytes(combined())

    assert mcu_recovery_image.main(['erase-slot-b', str(recovery), str(recovery)]) == 0
    written = recovery.read_bytes()
    assert written == mcu_recovery_image.RecoveryImage(combined()).with_slot_b_erased()
    assert [block[3] for block in blocks(written)[-16:]] == [SLOT_B + page * 256 for page in range(16)]


def test_main_needs_a_command():
    with pytest.raises(SystemExit) as error:
        mcu_recovery_image.main([])

    assert error.value.code == 2


def test_skips_items_with_a_two_byte_size():
    ignored = struct.pack('<I', 2 << 8 | 0xFE) + bytes(4)  # IGNORED, two words
    table = bytearray(NAMED_TABLE)
    table[4:4] = ignored

    assert mcu_recovery_image.RecoveryImage(combined(bytes(table))).slot_b == SLOT_B
