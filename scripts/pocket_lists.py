#!/usr/bin/env python3
"""Move a Markdown checklist between a computer and Flipper One.

Close Pocket Lists on the device before transferring. Use a heading and 1–12
task lines, for example "# Market", "- [ ] Bread" and "- [x] Apples".
Use plain printable ASCII. The console keeps history, so omit private data.

  python scripts/pocket_lists.py put 2 groceries.md --port PORT
  python scripts/pocket_lists.py get 2 checked.md --port PORT

Put replaces one slot including checkmarks. Get creates a new file.
"""

import re
import struct
import sys
from pathlib import Path

from flipperone.app import App

CAPACITY = 12
RECORD = struct.Struct("<BBH20s" + "32s" * CAPACITY)


def field(text, limit):
    if not text.strip() or len(text) > limit or not text.isascii() or not text.isprintable():
        raise ValueError(f"Expected 1–{limit} printable ASCII characters per field")
    return text.encode("ascii")


def encode(markdown):
    lines = [line for line in markdown.splitlines() if line.strip()]
    if not lines or not lines[0].startswith("# "):
        raise ValueError("Start with a '# Title' heading")
    title = field(lines[0][2:], 19)
    if not 1 <= len(lines) - 1 <= CAPACITY:
        raise ValueError("A list needs 1–12 tasks")
    items = []
    done = 0
    for line in lines[1:]:
        match = re.fullmatch(r"- \[([ xX])\] (.+)", line)
        if not match:
            raise ValueError("Use '- [ ] item' or '- [x] item' for each task")
        if match[1] != " ":
            done |= 1 << len(items)
        items.append(field(match[2], 31))
    return RECORD.pack(1, len(items), done, title, *items, *([b""] * (CAPACITY - len(items))))


def decode(data):
    if len(data) != RECORD.size:
        raise ValueError("Unexpected list size")
    version, count, done, title, *items = RECORD.unpack(data)
    if version != 1 or not 1 <= count <= CAPACITY or done >> count or any(item.strip(b"\0") for item in items[count:]):
        raise ValueError("Invalid list header or unused rows")

    def label(raw):
        text = raw.rstrip(b"\0").decode("ascii")
        field(text, len(raw) - 1)
        return text

    lines = ["# " + label(title)]
    for index, item in enumerate(items[:count]):
        tick = "x" if done & (1 << index) else " "
        lines.append(f"- [{tick}] {label(item)}")
    return "\n".join(lines) + "\n"


def read_slot(device, slot):
    reply = device.command(f"lists get {slot}", timeout=10)
    if not re.fullmatch(rf"LIST [0-9a-f]{{{2 * RECORD.size}}}", reply):
        raise RuntimeError("Close Pocket Lists before transferring" if reply.startswith("BUSY") else "Could not read list")
    return bytes.fromhex(reply[5:])


def write_slot(device, slot, data):
    reply = device.command(f"lists put {slot} {data.hex()}", timeout=10)
    if reply != "OK":
        raise RuntimeError("Close Pocket Lists before transferring" if reply.startswith("BUSY") else "Could not save list")
    if read_slot(device, slot) != data:
        raise RuntimeError("Device readback did not match the uploaded list")


class Main(App):
    def init(self):
        self.add_device_arguments()
        self.parser.add_argument("action", choices=("get", "put"))
        self.parser.add_argument("slot", type=int, choices=range(1, 4))
        self.parser.add_argument("file", type=Path)

    def run(self):
        if self.args.action == "put":
            data = encode(self.args.file.read_text(encoding="utf-8-sig"))
            with self.device_session() as device:
                write_slot(device, self.args.slot, data)
            self.logger.info("Verified slot %d on device", self.args.slot)
        else:
            with self.device_session() as device:
                text = decode(read_slot(device, self.args.slot))
            with self.args.file.open("x", encoding="utf-8") as output:
                output.write(text)
            self.logger.info("Saved %s", self.args.file)


if __name__ == "__main__":
    sys.exit(Main()())
