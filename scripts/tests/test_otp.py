"""Tests for scripts/otp.py: the OTP block layout, block and key inputs, signing."""

import pytest

import otp

CHIP_ID = bytes(range(1, 9))
MACS = [bytes([0x02, 0, 0, 0, 0, i]) for i in range(1, 9)]


def make_otp1():
    return otp.Otp1(1, 1, 2, 1, 1, 1, CHIP_ID)


def make_otp2(timestamp=2):
    return otp.Otp2(timestamp, MACS, "Test", "Flipper One", 1, "EU", bytes(16), 8, 256)


def run(*argv):
    """otp.py's exit code: 0 when it returns"""
    try:
        otp.main([str(a) for a in argv])
    except SystemExit as exit:
        return exit.code if isinstance(exit.code, int) else 1
    return 0


def test_crc_is_ccitt_false():
    assert otp.crc16(b"123456789") == 0x29B1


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
        assert otp.read_block(argument, otp.Otp1) == (make_otp1(), data)
    path = tmp_path / "otp1.bin"
    path.write_bytes(data)
    assert otp.read_block(str(path), otp.Otp1) == (make_otp1(), data)


def test_a_file_named_in_hex_digits_is_read_as_a_file(tmp_path, monkeypatch):
    monkeypatch.chdir(tmp_path)
    (tmp_path / "1234").write_bytes(make_otp1().to_bytes())
    assert run("load", "1234") == 0


def otp2_with_bytes_after_name():
    """An OTP2 with a valid CRC whose name holds a byte after its NUL, which the fields drop"""
    data = bytearray(make_otp2().to_bytes())
    data[otp.struct.calcsize(otp.HEADER) + 48 + 8] = 0x41
    data[-2:] = otp.struct.pack("<H", otp.crc16(bytes(data[4:-2])))
    assert otp.Otp2.from_bytes(bytes(data)).to_bytes() != data
    return bytes(data)


def test_display_and_color_by_name_or_number():
    assert otp.parse_code(otp.DISPLAYS)("Default") == otp.parse_code(otp.DISPLAYS)("1") == 1
    assert otp.parse_code(otp.COLORS)("black") == 1
    for bad in ("0", "2", "white", ""):
        with pytest.raises(Exception):
            otp.parse_code(otp.COLORS)(bad)
    assert dict(make_otp1().describe())["display"] == "1 (default)"
    assert dict(make_otp2().describe())["color"] == "1 (black)"


def test_region_is_two_letters_or_world():
    assert otp.parse_region("eu") == "EU"
    assert otp.parse_region("00") == "00"
    for bad in ("E", "EUR", "1A", "e!"):
        with pytest.raises(Exception):
            otp.parse_region(bad)


def keys_header(*entries):
    """A furi_hal_otp_keys.h of (name, key) entries, as the firmware writes it"""
    body = "".join(f'    {{\n        .name = "{name}",\n        .key = {{ {", ".join(f"0x{b:02x}" for b in key)} }},\n    }},\n' for name, key in entries)
    return f"static const FuriHalOtpKey furi_hal_otp_keys[] = {{\n{body}}};\n".encode()


@pytest.fixture
def signed(tmp_path):
    """A key pair, OTP1 and OTP2 as hex, OTP3 signed over them"""
    pytest.importorskip("cryptography")
    private, public = tmp_path / "key.pem", tmp_path / "key.pub"
    assert run("generate-key", "--private-key", private, "--public-key", public) == 0
    otp1, otp2 = make_otp1().to_bytes().hex(), make_otp2().to_bytes().hex().upper()
    otp3 = tmp_path / "otp3.bin"
    assert run("create-otp3", "--private-key", private, "--otp1", otp1, "--otp2", otp2, "-o", otp3) == 0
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
        "keys.h": keys_header(("dev", bytes(otp.KEY_SIZE)), ("prod-1", raw)),
    }
    for name, data in formats.items():
        (tmp_path / name).write_bytes(data)
    for path in [public] + [tmp_path / name for name in formats]:
        assert run("verify", "--otp1", otp1, "--otp2", otp2, "--otp3", otp3, "--public-key", path) == 0, path


def test_load_names_the_key_of_otp3(signed, capsys):
    tmp_path, public, _, _, otp3 = signed
    (tmp_path / "keys.h").write_bytes(keys_header(("prod-1", bytes.fromhex(public.read_text()))))
    assert run("load", otp3, "--public-key", tmp_path / "keys.h") == 0
    assert "prod-1" in capsys.readouterr().out
    (tmp_path / "other.h").write_bytes(keys_header(("dev", bytes(otp.KEY_SIZE))))
    assert run("load", otp3, "--public-key", tmp_path / "other.h") == 0
    assert "unknown" in capsys.readouterr().out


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
    timestamp = otp.read_block(str(otp3))[0].timestamp
    args = ("create-otp3", "--private-key", tmp_path / "key.pem", "--otp1", otp1, "--otp2", otp2)
    assert run(*args, "--timestamp", timestamp, "-o", again) == 0
    assert again.read_bytes() == otp3.read_bytes()


def test_blocks_are_signed_byte_for_byte(signed):
    """As the firmware checks them: the bytes read, not the block rebuilt from its fields"""
    tmp_path, public, otp1, _, _ = signed
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature

    otp2 = otp2_with_bytes_after_name()
    otp3 = tmp_path / "odd.otp3"
    args = ("--otp1", otp1, "--otp2", otp2.hex())
    assert run("create-otp3", "--private-key", tmp_path / "key.pem", *args, "-o", otp3) == 0
    assert run("verify", *args, "--otp3", otp3, "--public-key", public) == 0
    signature = otp.Otp3.from_bytes(otp3.read_bytes()).otp2_signature
    key = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b"\x04" + bytes.fromhex(public.read_text()))
    der = encode_dss_signature(int.from_bytes(signature[:32], "big"), int.from_bytes(signature[32:], "big"))
    key.verify(der, CHIP_ID + b"-otp2-" + otp2, ec.ECDSA(hashes.SHA256()))


OTP1_ARGS = ("create-otp1", "--hw-version", 1, "--target", 2, "--body", 1, "--connect", 1, "--display", 1, "--chip-id", CHIP_ID.hex())


@pytest.mark.parametrize("option", ["--hw-version", "--timestamp"])
@pytest.mark.parametrize("value", [-1, 1 << 64])
def test_out_of_range_numbers_are_a_bad_command_line(option, value):
    assert run(*OTP1_ARGS, option, value) == 2


def test_bad_block_input_fails(tmp_path):
    assert run("load", "abc") == 1
    assert run("load", "00" * 36) == 1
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
        assert run("create-otp3", "--private-key", tmp_path / key, "--otp1", otp1, "--otp2", otp2, "-o", out) == 1, key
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
    assert run(*OTP1_ARGS, "-o", path) == 0
    assert run(*OTP1_ARGS, "-o", path) == 1


OTP2_ARGS = (
    "create-otp2",
    *[arg for i, name in enumerate(otp.MAC_NAMES) for arg in (f"--{name.replace('_', '-')}", MACS[i].hex(":"))],
    "--name", "Test", "--model", "Flipper One", "--color", "black", "--region", "eu",
    "--cpu-id", "00" * 16, "--ram-gb", 8, "--ufs-gb", 256,
)  # fmt: skip


def test_create_otp2_from_the_command_line(tmp_path):
    path = tmp_path / "otp2.bin"
    assert run(*OTP2_ARGS, "--timestamp", 2, "-o", path) == 0
    assert otp.Otp2.from_bytes(path.read_bytes()) == make_otp2()


@pytest.mark.parametrize("args", [OTP1_ARGS, OTP2_ARGS])
def test_hex_prints_only_the_block(args, capsys):
    assert run(*args, "--timestamp", 2, "--hex") == 0
    out = capsys.readouterr().out
    assert out.strip() == otp.Block.from_bytes(bytes.fromhex(out)).to_bytes().hex()


@pytest.mark.parametrize(
    "option, value",
    [
        ("--eth0", "01:00:00:00:00:01"),  # multicast
        ("--eth0", "00:00:00:00:00:00"),
        ("--eth0", "02:00:00:00:01"),
        ("--eth0", "02:00:00:00:00:zz"),
        ("--name", "x" * 32),
        ("--name", "Тест"),
        ("--cpu-id", "00" * 15),
        ("--cpu-id", "zz" * 16),
        ("--color", "white"),
        ("--region", "EUR"),
    ],
)
def test_bad_otp2_fields_are_a_bad_command_line(option, value):
    args = list(OTP2_ARGS)
    args[args.index(option) + 1] = value
    assert run(*args) == 2


def test_bad_chip_id_is_a_bad_command_line():
    args = list(OTP1_ARGS)
    args[args.index("--chip-id") + 1] = "00" * 7
    assert run(*args) == 2


def resealed(data: bytes, **header) -> bytes:
    """data with header fields replaced and its CRC made right again"""
    magic, index, version, timestamp = otp.struct.unpack_from(otp.HEADER, data)
    fields = {"magic": magic, "index": index, "version": version, "timestamp": timestamp, **header}
    body = otp.struct.pack(otp.HEADER, *fields.values()) + data[otp.struct.calcsize(otp.HEADER) : -2]
    return body + otp.struct.pack("<H", otp.crc16(body[4:]))


@pytest.mark.parametrize(
    "cls, data, error",
    [
        (otp.Block, b"\0" * 8, "too short"),
        (otp.Block, resealed(make_otp1().to_bytes(), index=4), "index 4"),
        (otp.Otp2, make_otp1().to_bytes(), "expected 2"),
        (otp.Otp1, make_otp1().to_bytes() + b"\0\0", "36 bytes"),
        (otp.Otp1, resealed(make_otp1().to_bytes(), version=2), "version 2"),
    ],
)
def test_block_decoding_says_what_is_wrong(cls, data, error):
    with pytest.raises(ValueError, match=error):
        cls.from_bytes(data)


def test_hex_text_forms():
    assert otp.parse_hex_text("0x01, 0x02:0A ff") == bytes([1, 2, 10, 255])
    for bad, error in (("", "not hex"), ("0g", "not hex"), ("10x5", "not hex"), ("123", "odd number")):
        with pytest.raises(ValueError, match=error):
            otp.parse_hex_text(bad)


def test_odd_block_hex_says_so(capsys):
    with pytest.raises(SystemExit, match="odd number of hex digits"):
        otp.main(["load", make_otp1().to_bytes().hex()[:-1]])


def test_public_key_is_for_otp3_only(tmp_path):
    assert run("load", make_otp1().to_bytes().hex(), "--public-key", tmp_path / "missing.pub") == 1


def test_public_key_files_that_are_not_keys(signed):
    tmp_path, _, otp1, otp2, otp3 = signed
    files = {
        "short.hex": b"00" * (otp.KEY_SIZE - 1),
        "binary.bin": bytes(range(128, 128 + otp.KEY_SIZE + 1)),
        "empty.h": b"static const FuriHalOtpKey furi_hal_otp_keys[] = {};\n",
        "short.h": keys_header(("dev", bytes(otp.KEY_SIZE - 1))),
    }
    for name, data in files.items():
        (tmp_path / name).write_bytes(data)
        assert run("verify", "--otp1", otp1, "--otp2", otp2, "--otp3", otp3, "--public-key", tmp_path / name) == 1, name


def test_verify_defaults_to_the_firmware_keys(signed, monkeypatch, capsys):
    tmp_path, public, otp1, otp2, otp3 = signed
    header = tmp_path / "furi_hal_otp_keys.h"
    header.write_bytes(keys_header(("prod-1", bytes.fromhex(public.read_text()))))
    monkeypatch.setattr(otp, "KEYS_HEADER", str(header))
    assert run("verify", "--otp1", otp1, "--otp2", otp2, "--otp3", otp3) == 0
    assert "prod-1 of the firmware's keys" in capsys.readouterr().out
    monkeypatch.setattr(otp, "KEYS_HEADER", str(tmp_path / "missing.h"))
    assert run("verify", "--otp1", otp1, "--otp2", otp2, "--otp3", otp3) == 1


def test_verify_refuses_an_unknown_curve(signed):
    tmp_path, public, otp1, otp2, otp3 = signed
    block = otp.Otp3.from_bytes(otp3.read_bytes())
    block.curve = 2
    assert run("verify", "--otp1", otp1, "--otp2", otp2, "--otp3", block.to_bytes().hex(), "--public-key", public) == 1


def test_missing_cryptography_is_an_error(tmp_path, monkeypatch):
    monkeypatch.setitem(otp.sys.modules, "cryptography.hazmat.primitives", None)
    with pytest.raises(SystemExit, match="needs the cryptography package"):
        otp.main(["generate-key", "--private-key", str(tmp_path / "key.pem")])
    assert not (tmp_path / "key.pem").exists()
