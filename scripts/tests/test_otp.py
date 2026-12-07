"""Tests for scripts/otp.py: the OTP block layout, block and key inputs, signing."""

import re
from pathlib import Path

import pytest

import otp

ROOT = Path(__file__).resolve().parents[2]
CHIP_ID = bytes(range(1, 9))
MACS = [bytes([0x02, 0, 0, 0, 0, i]) for i in range(1, 9)]


def make_otp1(timestamp=1):
    return otp.Otp1(timestamp, 1, 2, 1, 1, CHIP_ID)


def make_otp2(timestamp=2):
    return otp.Otp2(timestamp, MACS, "Test", "Flipper One", 1, "EU", bytes(16), 8, 256, 1)


def run(*argv):
    """otp.py's exit code: 0 when it returns"""
    try:
        otp.main([str(a) for a in argv])
    except SystemExit as exit:
        return exit.code if isinstance(exit.code, int) else 1
    return 0


def test_crc_is_ccitt_false():
    assert otp.crc16(b"123456789") == 0x29B1


def test_block_sizes_match_the_firmware():
    source = (ROOT / "targets/f1/furi_hal/furi_hal_otp.c").read_text()
    sizes = {int(n): int(size) for n, size in re.findall(r"sizeof\(FuriHalOtpBlock(\d)Data\) == (\d+)", source)}
    assert sizes == {cls.INDEX: cls.SIZE for cls in otp.BLOCKS.values()}


@pytest.mark.parametrize("block", [make_otp1(), make_otp2()])
def test_block_round_trip(block):
    assert otp.Block.from_bytes(block.to_bytes()) == block


def test_block_damage_is_refused():
    data = bytearray(make_otp1().to_bytes())
    data[20] ^= 1
    with pytest.raises(ValueError, match="CRC"):
        otp.Otp1.from_bytes(bytes(data))
    with pytest.raises(ValueError, match="magic"):
        otp.Otp1.from_bytes(bytes(len(data)))


def test_block_from_hex_in_any_form_or_file(tmp_path):
    data = make_otp1().to_bytes()
    spaced = " ".join(f"{b:02X}" for b in data)
    for argument in (data.hex(), data.hex().upper(), spaced):
        assert otp.read_block(argument, otp.Otp1) == make_otp1()
    path = tmp_path / "otp1.bin"
    path.write_bytes(data)
    assert otp.read_block(str(path), otp.Otp1) == make_otp1()


def test_region_is_two_letters_or_world():
    assert otp.parse_region("eu") == "EU"
    assert otp.parse_region("00") == "00"
    for bad in ("E", "EUR", "1A", "e!"):
        with pytest.raises(Exception):
            otp.parse_region(bad)


def test_firmware_keys_header_is_read():
    keys = otp.keys_header_table((ROOT / "targets/f1/furi_hal/furi_hal_otp_keys.h").read_text())
    assert keys and all(len(key) == otp.KEY_SIZE for key in keys)


@pytest.fixture
def signed(tmp_path):
    """A key pair, OTP1 and OTP2 as hex, OTP3 signed over them"""
    pytest.importorskip("cryptography")
    private, public = tmp_path / "key.pem", tmp_path / "key.pub"
    assert run("generate-key", "--private-key", private, "--public-key", public) == 0
    otp1, otp2 = make_otp1().to_bytes().hex(), make_otp2().to_bytes().hex().upper()
    otp3 = tmp_path / "otp3.bin"
    assert run("create-otp3", "--private-key", private, "--key-id", 0, "--otp1", otp1, "--otp2", otp2, "-o", otp3) == 0
    return tmp_path, public, otp1, otp2, otp3


def test_signed_blocks_verify_with_any_public_key_format(signed):
    tmp_path, public, otp1, otp2, otp3 = signed
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    raw = bytes.fromhex(public.read_text())
    point = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b"\x04" + raw)
    formats = {
        "key.bin": raw,
        "key.pem": point.public_bytes(serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo),
        "keys.h": ("static const uint8_t furi_hal_otp_keys[][64] = {\n    {" + ", ".join(f"0x{b:02x}" for b in raw) + "},\n};\n").encode(),
    }
    for name, data in formats.items():
        (tmp_path / name).write_bytes(data)
    for path in [public] + [tmp_path / name for name in formats]:
        assert run("verify", "--otp1", otp1, "--otp2", otp2, "--otp3", otp3, "--public-key", path) == 0, path


def test_another_key_or_block_does_not_verify(signed):
    tmp_path, public, otp1, otp2, otp3 = signed
    other = tmp_path / "other.pub"
    assert run("generate-key", "--private-key", tmp_path / "other.pem", "--public-key", other) == 0
    assert run("verify", "--otp1", otp1, "--otp2", otp2, "--otp3", otp3, "--public-key", other) == 1
    changed = make_otp2(timestamp=3).to_bytes().hex()
    assert run("verify", "--otp1", otp1, "--otp2", changed, "--otp3", otp3, "--public-key", public) == 1


def test_signing_is_deterministic(signed):
    tmp_path, _, otp1, otp2, otp3 = signed
    again = tmp_path / "again.bin"
    timestamp = otp.read_block(str(otp3)).timestamp
    args = ("create-otp3", "--private-key", tmp_path / "key.pem", "--key-id", 0, "--otp1", otp1, "--otp2", otp2)
    assert run(*args, "--timestamp", timestamp, "-o", again) == 0
    assert again.read_bytes() == otp3.read_bytes()


OTP1_ARGS = ("create-otp1", "--hw-version", 1, "--target", 2, "--body", 1, "--connect", 1, "--chip-id", CHIP_ID.hex())


@pytest.mark.parametrize("option", ["--hw-version", "--timestamp"])
@pytest.mark.parametrize("value", [-1, 1 << 64])
def test_out_of_range_numbers_are_a_bad_command_line(option, value):
    assert run(*OTP1_ARGS, option, value) == 2


def test_bad_block_input_fails(tmp_path):
    assert run("load", "abc") == 1
    assert run("load", "00" * 34) == 1
    assert run("load", tmp_path / "missing.bin") == 1
    assert run("load", make_otp1().to_bytes().hex()) == 0


def test_bad_keys_fail_without_writing(signed):
    tmp_path, _, otp1, otp2, otp3 = signed
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    p384 = ec.generate_private_key(ec.SECP384R1())
    (tmp_path / "p384.pem").write_bytes(p384.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
    p256 = ec.generate_private_key(ec.SECP256R1())
    encryption = serialization.BestAvailableEncryption(b"x")
    (tmp_path / "enc.pem").write_bytes(p256.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, encryption))
    for key in ("p384.pem", "enc.pem", "missing.pem"):
        out = tmp_path / f"{key}.otp3"
        assert run("create-otp3", "--private-key", tmp_path / key, "--key-id", 0, "--otp1", otp1, "--otp2", otp2, "-o", out) == 1, key
        assert not out.exists()
    assert run("verify", "--otp1", otp1, "--otp2", otp2, "--otp3", otp3, "--public-key", tmp_path / "missing.pub") == 1


def test_generate_key_writes_nothing_if_a_file_exists(tmp_path):
    pytest.importorskip("cryptography")
    taken = tmp_path / "taken.pub"
    taken.write_bytes(b"")
    assert run("generate-key", "--private-key", tmp_path / "new.pem", "--public-key", taken) == 1
    assert not (tmp_path / "new.pem").exists()


def test_output_file_is_never_overwritten(tmp_path):
    path = tmp_path / "otp1.bin"
    args = ("create-otp1", "--hw-version", 1, "--target", 2, "--body", 1, "--connect", 1, "--chip-id", CHIP_ID.hex(), "-o", path)
    assert run(*args) == 0
    assert run(*args) != 0
