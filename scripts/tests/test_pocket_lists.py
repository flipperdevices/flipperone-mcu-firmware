"""Pocket Lists Markdown and console record tests."""

import pytest

from pocket_lists import decode, encode, read_slot, write_slot

MARKET = "# Market\n- [ ] Oranges\n- [x] Rice & beans\n- [ ] 1% milk\n"


def test_pocket_lists_round_trip():
    data = encode(MARKET)
    assert len(data) == 408
    assert data[:11] == b"\x01\x03\x02\x00Market\x00"
    assert data[24:32] == b"Oranges\x00"
    assert decode(data) == MARKET
    maximum = "# " + "x" * 19 + "\n" + ("- [x] " + "a" * 31 + "\n") * 12
    assert decode(encode(maximum)) == maximum


@pytest.mark.parametrize("text", [
    "", "No heading", "# A", "# A\n- [ ] ", "# A\n- [x] café", "# A\n- [ ] tea\tbag",
    "# A\n* bread", "# A\n- [ ] " + "b" * 32, "# " + "a" * 20 + "\n- [ ] ok",
    "# A\n" + "- [ ] item\n" * 13,
])
def test_pocket_lists_reject_input(text):
    with pytest.raises(ValueError):
        encode(text)


@pytest.mark.parametrize("index,value", [(0, 2), (1, 0), (1, 13), (3, 255), (6, 0), (24, 27), (407, 1)])
def test_pocket_lists_corrupt_record(index, value):
    data = bytearray(encode(MARKET))
    data[index] = value
    with pytest.raises(ValueError):
        decode(data)


class Console:
    def __init__(self, *answers):
        self.commands = []
        self.answers = iter(answers)

    def command(self, line, timeout):
        self.commands.append(line)
        return next(self.answers)


def test_pocket_lists_transfer():
    data = encode(MARKET)
    device = Console("OK", "LIST " + data.hex())
    write_slot(device, 3, data)
    assert device.commands == ["lists put 3 " + data.hex(), "lists get 3"]
    with pytest.raises(RuntimeError, match="readback"):
        write_slot(Console("OK", "LIST " + bytes(len(data)).hex()), 1, data)
    with pytest.raises(RuntimeError, match="Close"):
        read_slot(Console("BUSY Close Pocket Lists first"), 2)
    with pytest.raises(RuntimeError, match="read"):
        read_slot(Console("LIST 00"), 2)
