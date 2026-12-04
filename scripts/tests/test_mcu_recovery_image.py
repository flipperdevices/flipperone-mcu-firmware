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

    assert mcu_recovery_image.main([str(source), str(target)]) == 0
    assert image_type_of(target.read_bytes()) == IMAGE_TYPE_EXE_RP2350


def test_main_reports_a_bad_input(tmp_path, capsys):
    source = tmp_path / 'firmware.uf2'
    source.write_bytes(uf2(start_block(IMAGE_TYPE_EXE_RP2350)))

    assert mcu_recovery_image.main([str(source), str(tmp_path / 'recovery.uf2')]) == 1
    assert 'not try-before-you-buy' in capsys.readouterr().err


def test_main_needs_two_paths():
    with pytest.raises(SystemExit) as error:
        mcu_recovery_image.main(['only-one.uf2'])

    assert error.value.code == 2
