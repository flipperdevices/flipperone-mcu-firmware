#!/usr/bin/env python3
"""Build, sign and check the Flipper One MCU OTP blocks (see docs/OTP.md).

A block is printed with its raw hex (only the hex with --hex), or saved to a
file with -o, and written on the device with `otp program OTP<n> <hex>`:

    otp.py create-otp1 --hw-version 1 --target 2 --body 1 --connect 1 --display default --chip-id <rp2350_hardware_uid> -o otp1.bin
    otp.py create-otp2 --eth0 ... --name ... -o otp2.bin
    otp.py create-otp3 --private-key key.pem --otp1 <hex or file> --otp2 <hex or file> -o otp3.bin
    otp.py verify --otp1 <hex or file> --otp2 <hex or file> --otp3 <hex or file> [--public-key FILE]
    otp.py load <hex or file> [--public-key FILE]

A block argument is the path of a file holding the block or, if there is no
such file, hex as `otp dump OTP<n>` prints it (any case, spaces allowed). Sign
OTP1 and OTP2 as the device holds them: what `otp dump` reads back, byte for
byte.

Keep the blocks sent: a write cut short is finished by sending the same block
again, byte for byte. A block made anew differs (its timestamp at least) and
the device refuses it, so -o never overwrites a file.

Keys: the private key is PEM. A public key file is PEM, 64 raw bytes (X || Y),
hex text of those 64 bytes, or furi_hal_otp_keys.h: its keys, by name, found by
the key itself as the firmware does.

Keys and signatures need the `cryptography` package, which the toolchain's Python has.

Exit code: 0 when everything went right, 1 on an error or a block that does not
verify, 2 on a bad command line.
"""

import argparse
import os
import re
import struct
import sys
import time
from dataclasses import dataclass, fields
from typing import ClassVar

MAGIC = 0x544F3146  # "F1OT"
HEADER = "<IHHQ"  # magic, index, version, timestamp
MAC_NAMES = ["eth0", "eth1", "usb", "wifi_2g4_sta", "wifi_5g_sta", "wifi_2g4_ap", "wifi_5g_ap", "bt"]
CURVE_SECP256R1 = 1
KEY_SIZE = 64  # X || Y
# Codes of the display and color fields, as furi_hal_version.h has them; 0 is unknown
DISPLAYS = {"default": 1}
COLORS = {"black": 1}
CODE_TABLES = {"display": DISPLAYS, "color": COLORS}
KEYS_HEADER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "targets", "f1", "furi_hal", "furi_hal_otp_keys.h")
HEX_ARGUMENT = re.compile(r"[0-9a-fA-F\s]+")


def crc16(data: bytes) -> int:
    """CRC-16/CCITT-FALSE"""
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 else (crc << 1) & 0xFFFF
    return crc


def c_string(raw: bytes) -> str:
    return raw.split(b"\0", 1)[0].decode("ascii")


@dataclass
class Block:
    """A block as furi_hal_otp.h lays it out: header, fields, CRC"""

    INDEX: ClassVar[int]
    VERSION: ClassVar[int] = 1
    FORMAT: ClassVar[str]  # fields after the header, before the CRC
    SIZE: ClassVar[int]

    timestamp: int

    def values(self) -> tuple:
        raise NotImplementedError

    @classmethod
    def from_values(cls, timestamp: int, values: tuple) -> "Block":
        raise NotImplementedError

    def to_bytes(self) -> bytes:
        body = struct.pack(HEADER, MAGIC, self.INDEX, self.VERSION, self.timestamp) + struct.pack(self.FORMAT, *self.values())
        # The CRC covers everything but the magic and itself
        data = body + struct.pack("<H", crc16(body[4:]))
        assert len(data) == self.SIZE, (self.INDEX, len(data))
        return data

    @classmethod
    def from_bytes(cls, data: bytes) -> "Block":
        if len(data) < struct.calcsize(HEADER):
            raise ValueError("too short for an OTP block")
        magic, index, version, timestamp = struct.unpack_from(HEADER, data)
        if magic != MAGIC:
            raise ValueError(f"magic {magic:#010x}, expected {MAGIC:#010x}")
        if cls is Block:
            if index not in BLOCKS:
                raise ValueError(f"index {index}")
            return BLOCKS[index].from_bytes(data)
        if index != cls.INDEX:
            raise ValueError(f"index {index}, expected {cls.INDEX}")
        if len(data) != cls.SIZE:
            raise ValueError(f"OTP{index} is {cls.SIZE} bytes, got {len(data)}")
        if version != cls.VERSION:
            raise ValueError(f"OTP{index} version {version}, the firmware knows {cls.VERSION}")
        (crc,) = struct.unpack_from("<H", data, len(data) - 2)
        if crc != crc16(data[4:-2]):
            raise ValueError(f"OTP{index}: CRC mismatch")
        return cls.from_values(timestamp, struct.unpack_from(cls.FORMAT, data, struct.calcsize(HEADER)))

    def describe(self):
        """(name, text) of each field, for printing"""
        for field in fields(self):
            value = getattr(self, field.name)
            if field.name in CODE_TABLES:
                names = {code: name for name, code in CODE_TABLES[field.name].items()}
                yield field.name, f"{value} ({names.get(value, 'unknown')})"
            else:
                yield field.name, value.hex() if isinstance(value, bytes) else str(value)


@dataclass
class Otp1(Block):
    """The board"""

    INDEX = 1
    FORMAT = "<HHHHH8s"
    SIZE = 36

    hw_version: int
    target: int
    body: int
    connect: int
    display: int
    chip_id: bytes

    def values(self):
        return self.hw_version, self.target, self.body, self.connect, self.display, self.chip_id

    @classmethod
    def from_values(cls, timestamp, values):
        return cls(timestamp, *values)


@dataclass
class Otp2(Block):
    """The device"""

    INDEX = 2
    FORMAT = "<48s32s32sH2s16sII"
    SIZE = 158

    macs: list  # 6 bytes each, in MAC_NAMES order
    name: str
    model: str
    color: int
    region: str
    cpu_id: bytes
    ram_gb: int
    ufs_gb: int

    def values(self):
        return (
            b"".join(self.macs),
            self.name.encode("ascii"),
            self.model.encode("ascii"),
            self.color,
            self.region.encode("ascii"),
            self.cpu_id,
            self.ram_gb,
            self.ufs_gb,
        )

    @classmethod
    def from_values(cls, timestamp, values):
        macs, name, model, color, region, cpu_id, ram_gb, ufs_gb = values
        macs = [macs[i * 6 : i * 6 + 6] for i in range(len(MAC_NAMES))]
        return cls(timestamp, macs, c_string(name), c_string(model), color, region.decode("ascii"), cpu_id, ram_gb, ufs_gb)

    def describe(self):
        for name, text in super().describe():
            if name == "macs":
                for mac_name, mac in zip(MAC_NAMES, self.macs):
                    yield mac_name, mac.hex(":")
            else:
                yield name, text


@dataclass
class Otp3(Block):
    """The signatures of OTP1 and OTP2, with the key that made them"""

    INDEX = 3
    FORMAT = "<H64s64s64s"
    SIZE = 212

    curve: int
    public_key: bytes  # X || Y
    otp1_signature: bytes  # r || s
    otp2_signature: bytes

    def values(self):
        return self.curve, self.public_key, self.otp1_signature, self.otp2_signature

    @classmethod
    def from_values(cls, timestamp, values):
        return cls(timestamp, *values)


BLOCKS = {cls.INDEX: cls for cls in (Otp1, Otp2, Otp3)}


def show(block: Block, output: str = None, hex_only: bool = False, data: bytes = None):
    """Print a block's fields, or only its hex; save it to output, or print its raw hex.
    data: the bytes a block read was read from, shown as they are"""
    data = data or block.to_bytes()
    if output:
        try:
            with open(output, "xb") as f:
                f.write(data)
        except FileExistsError:
            raise SystemExit(f"{output} exists: send that one, or remove it to make a new block")
    if hex_only:
        print(data.hex())
        return
    print(f"OTP{block.INDEX} data:")
    for name, text in block.describe():
        print(f"  {name:14} {text}")
    if output:
        print(f"OTP{block.INDEX} saved to: {output}")
    else:
        print(f"  Raw: {data.hex()}")


def read_block(argument: str, cls=Block) -> tuple:
    """(block, its bytes) from the file of that name, or else from hex text as
    `otp dump` prints it. The bytes are what is signed: the fields do not keep
    every one (those after a string's NUL), so the block rebuilt may differ."""
    if not os.path.isfile(argument) and HEX_ARGUMENT.fullmatch(argument):
        data = bytes.fromhex("".join(argument.split()))
    else:
        with open(argument, "rb") as f:
            data = f.read()
    return cls.from_bytes(data), data


def parse_hex_text(text: str):
    """Bytes of hex text, any case, with whitespace, 0x, commas or colons between; None if not hex"""
    digits = re.sub(r"0[xX]|[\s,:]", "", text)
    if not digits or len(digits) % 2 or not re.fullmatch(r"[0-9a-fA-F]+", digits):
        return None
    return bytes.fromhex(digits)


def keys_header_table(text: str) -> list:
    """(name, X || Y) of each key of furi_hal_otp_keys.h"""
    text = re.sub(r"//[^\n]*", "", text)
    table = text[text.index("furi_hal_otp_keys[]") :]
    entries = re.findall(r'\.name\s*=\s*"([^"]*)"\s*,\s*\.key\s*=\s*\{([^{}]*)\}', table)
    return [(name, bytes(int(b, 16) for b in re.findall(r"0x([0-9a-fA-F]{2})", key))) for name, key in entries]


def public_bytes(public_key) -> bytes:
    """X || Y of a public key"""
    numbers = public_key.public_numbers()
    return numbers.x.to_bytes(32, "big") + numbers.y.to_bytes(32, "big")


def check_curve(key, path: str):
    from cryptography.hazmat.primitives.asymmetric import ec

    curve = getattr(key, "curve", None)
    if not isinstance(curve, ec.SECP256R1):
        raise ValueError(f"{path}: not a P-256 (secp256r1) key, OTP3 takes one")


def load_private_key(path: str):
    from cryptography.hazmat.primitives import serialization

    with open(path, "rb") as f:
        data = f.read()
    try:
        key = serialization.load_pem_private_key(data, password=None)
    except TypeError:
        raise ValueError(f"{path}: the private key is encrypted, give it unencrypted")
    check_curve(key, path)
    return key


def load_public_keys(path: str) -> list:
    """(name, X || Y) of the keys of a file: PEM, 64 raw bytes or hex text hold
    one, without a name; furi_hal_otp_keys.h holds the firmware's"""
    with open(path, "rb") as f:
        data = f.read()
    if data.lstrip().startswith(b"-----BEGIN PUBLIC KEY-----"):
        from cryptography.hazmat.primitives import serialization

        key = serialization.load_pem_public_key(data)
        check_curve(key, path)
        return [(None, public_bytes(key))]
    if b"furi_hal_otp_keys" in data:
        keys = keys_header_table(data.decode("ascii"))
        if not keys or any(len(key) != KEY_SIZE for _, key in keys):
            raise ValueError(f"{path}: no table of {KEY_SIZE}-byte keys")
        return keys
    if len(data) == KEY_SIZE:
        return [(None, data)]
    try:
        key = parse_hex_text(data.decode("ascii"))
    except UnicodeDecodeError:
        key = None
    if key is None or len(key) != KEY_SIZE:
        raise ValueError(f"{path}: not a public key: PEM, {KEY_SIZE} raw bytes, hex of them, or furi_hal_otp_keys.h")
    return [(None, key)]


def expected_keys(args) -> tuple:
    """(keys, where from): --public-key, or the furi_hal_otp_keys.h of this tree"""
    if args.public_key:
        return load_public_keys(args.public_key), args.public_key
    if os.path.exists(KEYS_HEADER):
        return load_public_keys(KEYS_HEADER), "the firmware's keys"
    raise SystemExit("no --public-key, and no furi_hal_otp_keys.h next to this script")


def key_found(keys: list, public_key: bytes):
    """(found, name) of public_key among keys"""
    for name, key in keys:
        if key == public_key:
            return True, name
    return False, None


def signed_data(chip_id: bytes, index: int, data: bytes) -> bytes:
    """What block index's signature covers: data, the block's bytes"""
    return chip_id + f"-otp{index}-".encode() + data


def write_new(path: str, data: bytes, mode: int):
    """Create a file that does not exist yet, with these permissions whatever the umask"""
    try:
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode)
    except FileExistsError:
        raise SystemExit(f"{path} exists: remove it to make a new one")
    with os.fdopen(fd, "wb") as f:
        f.write(data)


def cmd_generate_key(args):
    from cryptography.hazmat.primitives import serialization
    from cryptography.hazmat.primitives.asymmetric import ec

    # Neither file is written if one of them exists
    for path in (args.private_key, args.public_key):
        if path and os.path.lexists(path):
            raise SystemExit(f"{path} exists: remove it to make a new one")
    key = ec.generate_private_key(ec.SECP256R1())
    pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
    public_hex = public_bytes(key.public_key()).hex()
    write_new(args.private_key, pem, 0o600)
    print(f"Private key saved to: {args.private_key}")
    if args.public_key:
        write_new(args.public_key, f"{public_hex}\n".encode(), 0o644)
        print(f"Public key (hex) saved to: {args.public_key}")
    print(f"Public key hex: {public_hex}")


def cmd_create_otp1(args):
    show(Otp1(args.timestamp, args.hw_version, args.target, args.body, args.connect, args.display, args.chip_id), args.output, args.hex)


def cmd_create_otp2(args):
    macs = [getattr(args, name) for name in MAC_NAMES]
    block = Otp2(args.timestamp, macs, args.name, args.model, args.color, args.region, args.cpu_id, args.ram_gb, args.ufs_gb)
    show(block, args.output, args.hex)


def cmd_create_otp3(args):
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature

    key = load_private_key(args.private_key)
    (otp1, otp1_data), (_, otp2_data) = read_block(args.otp1, Otp1), read_block(args.otp2, Otp2)
    signatures = []
    for index, data in ((1, otp1_data), (2, otp2_data)):
        # Deterministic (RFC 6979): the same blocks and key give the same OTP3
        ecdsa = ec.ECDSA(hashes.SHA256(), deterministic_signing=True)
        r, s = decode_dss_signature(key.sign(signed_data(otp1.chip_id, index, data), ecdsa))
        signatures.append(r.to_bytes(32, "big") + s.to_bytes(32, "big"))
    show(Otp3(args.timestamp, CURVE_SECP256R1, public_bytes(key.public_key()), *signatures), args.output, args.hex)


def cmd_verify(args):
    from cryptography.exceptions import InvalidSignature
    from cryptography.hazmat.primitives import hashes
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.asymmetric.utils import encode_dss_signature

    (otp1, otp1_data), (_, otp2_data), (otp3, _) = read_block(args.otp1, Otp1), read_block(args.otp2, Otp2), read_block(args.otp3, Otp3)
    if otp3.curve != CURVE_SECP256R1:
        raise SystemExit(f"OTP3 curve {otp3.curve}: only {CURVE_SECP256R1} (P-256) is known")
    keys, source = expected_keys(args)
    ok, name = key_found(keys, otp3.public_key)
    if ok:
        print(f"Key: {name or 'the key'} of {source}")
    else:
        print(f"Key: OTP3 carries a key not in {source}")
    # With the key OTP3 carries, as the firmware checks them
    public = ec.EllipticCurvePublicKey.from_encoded_point(ec.SECP256R1(), b"\x04" + otp3.public_key)
    for index, data, signature in ((1, otp1_data, otp3.otp1_signature), (2, otp2_data, otp3.otp2_signature)):
        der = encode_dss_signature(int.from_bytes(signature[:32], "big"), int.from_bytes(signature[32:], "big"))
        try:
            public.verify(der, signed_data(otp1.chip_id, index, data), ec.ECDSA(hashes.SHA256()))
            print(f"OTP{index} signature: valid")
        except InvalidSignature:
            print(f"OTP{index} signature: INVALID")
            ok = False
    sys.exit(0 if ok else 1)


def cmd_load(args):
    block, data = read_block(args.block)
    show(block, hex_only=args.hex, data=data)
    if args.public_key and isinstance(block, Otp3) and not args.hex:
        keys, source = expected_keys(args)
        found, name = key_found(keys, block.public_key)
        print(f"  key            {(name or 'the key') if found else 'unknown'} ({source})")


def parse_mac(text: str) -> bytes:
    parts = text.split(":")
    mac = bytes(int(p, 16) for p in parts)
    if len(parts) != 6 or len(mac) != 6 or not any(mac) or mac[0] & 1:
        raise argparse.ArgumentTypeError(f"not an interface MAC address: {text}")
    return mac


def parse_str(text: str) -> str:
    if len(text.encode("ascii")) > 31:
        raise argparse.ArgumentTypeError(f"longer than 31 chars: {text}")
    return text


def parse_region(text: str) -> str:
    region = text.upper()
    if not re.fullmatch(r"[A-Z]{2}|00", region):
        raise argparse.ArgumentTypeError("two letters (ISO 3166-1 alpha-2), or 00 for the whole world")
    return region


def parse_code(table: dict):
    """A code of table, by its name (any case) or its number"""

    def parse(text: str) -> int:
        code = table.get(text.lower())
        if code is None and text.isdigit() and int(text) in table.values():
            code = int(text)
        if code is None:
            raise argparse.ArgumentTypeError(f"{text}: one of " + ", ".join(f"{name} ({code})" for name, code in table.items()))
        return code

    parse.__name__ = "code"
    return parse


def parse_uint(bits: int):
    def parse(text: str) -> int:
        value = int(text)
        if not 0 <= value < 1 << bits:
            raise argparse.ArgumentTypeError(f"{text}: out of 0..{(1 << bits) - 1}")
        return value

    parse.__name__ = f"uint{bits}"
    return parse


def parse_hex(size: int):
    def parse(text: str) -> bytes:
        raw = bytes.fromhex(text)
        if len(raw) != size:
            raise argparse.ArgumentTypeError(f"{size} bytes of hex expected")
        return raw

    return parse


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)
    now = int(time.time())
    block_help = "a file, or hex as `otp dump` prints it"

    def add_output(s):
        s.add_argument("-o", "--output", help="save to this file, which must not exist")
        s.add_argument("--hex", action="store_true", help="print only the block's hex")
        s.add_argument("--timestamp", type=parse_uint(64), default=now, help="(default: now)")

    s = sub.add_parser("generate-key", help="a P-256 key pair: private PEM to a new file, public key printed")
    s.add_argument("--private-key", required=True, help="private key file (PEM), created readable by its owner only")
    s.add_argument("--public-key", help="also save the public key: X || Y as one line of hex")
    s.set_defaults(func=cmd_generate_key)

    s = sub.add_parser("create-otp1", help="OTP1, the board")
    add_output(s)
    s.add_argument("--hw-version", type=parse_uint(16), required=True)
    s.add_argument("--target", type=parse_uint(16), required=True, help="FW_TARGET number: f2 is 2")
    s.add_argument("--body", type=parse_uint(16), required=True)
    s.add_argument("--connect", type=parse_uint(16), required=True)
    s.add_argument("--display", type=parse_code(DISPLAYS), required=True, help="name or number: " + ", ".join(f"{n} ({c})" for n, c in DISPLAYS.items()))
    s.add_argument("--chip-id", type=parse_hex(8), required=True, help="rp2350_hardware_uid, as `device_info` prints it")
    s.set_defaults(func=cmd_create_otp1)

    s = sub.add_parser("create-otp2", help="OTP2, the device")
    add_output(s)
    for name in MAC_NAMES:
        s.add_argument(f"--{name.replace('_', '-')}", dest=name, type=parse_mac, required=True)
    s.add_argument("--name", type=parse_str, required=True)
    s.add_argument("--model", type=parse_str, required=True)
    s.add_argument("--color", type=parse_code(COLORS), required=True, help="name or number: " + ", ".join(f"{n} ({c})" for n, c in COLORS.items()))
    s.add_argument("--region", type=parse_region, required=True, help="ISO 3166-1 alpha-2, 00 for the whole world; any case")
    s.add_argument("--cpu-id", type=parse_hex(16), required=True)
    s.add_argument("--ram-gb", type=parse_uint(32), required=True)
    s.add_argument("--ufs-gb", type=parse_uint(32), required=True)
    s.set_defaults(func=cmd_create_otp2)

    s = sub.add_parser("create-otp3", help="OTP3, the signatures of OTP1 and OTP2")
    add_output(s)
    s.add_argument("--private-key", required=True, help="private key file (PEM)")
    s.add_argument("--otp1", required=True, help=f"OTP1 as the device holds it: {block_help}")
    s.add_argument("--otp2", required=True, help=f"OTP2 as the device holds it: {block_help}")
    s.set_defaults(func=cmd_create_otp3)

    s = sub.add_parser("verify", help="check OTP3's signatures and that it carries the expected public key")
    s.add_argument("--otp1", required=True, help=f"OTP1: {block_help}")
    s.add_argument("--otp2", required=True, help=f"OTP2: {block_help}")
    s.add_argument("--otp3", required=True, help=f"OTP3: {block_help}")
    s.add_argument("--public-key", help="public key file: PEM, 64 raw bytes, hex, or furi_hal_otp_keys.h (default: that of this tree)")
    s.set_defaults(func=cmd_verify)

    s = sub.add_parser("load", help="print an OTP block")
    s.add_argument("block", help=block_help)
    s.add_argument("--hex", action="store_true", help="print only the block's hex")
    s.add_argument("--public-key", help="for OTP3, name the key it carries among this file's (PEM, 64 raw bytes, hex, or furi_hal_otp_keys.h)")
    s.set_defaults(func=cmd_load)

    args = p.parse_args(argv)
    try:
        args.func(args)
    except ImportError as error:
        raise SystemExit(f"error: {error.name or error}: this command needs the cryptography package")
    except (ValueError, OSError) as error:
        raise SystemExit(f"error: {error}")


if __name__ == "__main__":
    main()
