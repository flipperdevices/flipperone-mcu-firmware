"""Flipbook sheet layout and GIF export."""

from io import BytesIO

import pytest
from PIL import Image, ImageSequence

from flipbook import DARK, LIGHT, decode_sheet, encode_gif


def sheet(count=12, fps=6, version=0x46420100):
    screen = Image.new("L", (258, 144), 255)
    bits = version | count << 4 | fps
    for i in range(32):
        x = 3 + i * 8
        screen.paste(0 if bits & (1 << i) else 226, (x, 14, x + 5, 16))
    for i in range(12):
        x, y = 5 + 64 * (i % 4), 20 + 36 * (i // 4)
        if i < count:
            screen.putpixel((x + i, y + 31), 0)
        else:
            screen.paste(226, (x, y, x + 56, y + 32))
    return screen


@pytest.mark.parametrize("count,fps", [(1, 1), (5, 7), (12, 12)])
def test_flipbook_loop(count, fps):
    screen = sheet(count, fps)
    frames, rate = decode_sheet(*screen.size, screen.tobytes())
    assert len(frames) == count and rate == fps
    with Image.open(BytesIO(encode_gif(frames, rate, 3))) as gif:
        assert gif.size == (168, 96)
        assert gif.n_frames == count and gif.info["loop"] == 0
        duration = 0
        for i in range(count):
            gif.seek(i)
            duration += gif.info["duration"]
            rgb = gif.convert("RGB")
            assert rgb.getpixel((3 * i, 95)) == DARK
            assert rgb.getpixel((3 * i + 3, 95)) == LIGHT
        assert abs(duration - count * 1000 / fps) <= 5


@pytest.mark.parametrize("count,fps,version", [(0, 6, 0x46420100), (13, 8, 0x46420100), (8, 0, 0x46420100), (4, 13, 0x46420100), (4, 8, 0x46420200)])
def test_flipbook_bad_strip(count, fps, version):
    screen = sheet(count, fps, version)
    with pytest.raises(ValueError, match="Unrecognized"):
        decode_sheet(*screen.size, screen.tobytes())


def test_flipbook_copied_frame_holds():
    frame = Image.new("L", (56, 32), 255)
    with Image.open(BytesIO(encode_gif([frame] * 12, 6, 1))) as gif:
        assert sum(image.info["duration"] for image in ImageSequence.Iterator(gif)) == 2000


def test_flipbook_wrong_screen():
    with pytest.raises(ValueError, match="size"):
        decode_sheet(258, 144, b"")
    with pytest.raises(ValueError, match="Open Sheet"):
        decode_sheet(258, 144, bytes([255]) * (258 * 144))
    for x, y in [(4, 14), (5, 20), (252, 123)]:
        screen = sheet(count=2)
        screen.putpixel((x, y), 125)
        with pytest.raises(ValueError):
            decode_sheet(*screen.size, screen.tobytes())
