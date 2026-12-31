#!/usr/bin/env python3
"""Save a Flipper One flipbook as a looping GIF.

Open Sheet in Flipbook and leave it visible. Connect the MCU console, then run
    python scripts/flipbook.py sketch.gif [--port PORT]
The sheet contains the original frames. The tracing layer is never exported.
"""

import sys
from io import BytesIO
from pathlib import Path

from PIL import Image, ImageOps

from flipperone.app import App

WIDTH, HEIGHT = 56, 32
SHEET_WIDTH, SHEET_HEIGHT = 258, 144
SHEET_VERSION = 0x46420100
DARK, LIGHT = (0x1A, 0x08, 0x00), (0xFF, 0x8C, 0x00)


def decode_sheet(width, height, pixels):
    """Decode the visible strip and unscaled cells drawn by flipbook_draw_sheet."""
    if (width, height) != (SHEET_WIDTH, SHEET_HEIGHT) or len(pixels) != width * height:
        raise ValueError("Unexpected screen size for a Flipbook sheet")
    screen = Image.frombytes("L", (width, height), pixels)
    strip = 0
    for i in range(32):
        x = 3 + 8 * i
        low, high = screen.crop((x, 14, x + 5, 16)).getextrema()
        if low != high or low not in (0, 226):
            raise ValueError("Open Sheet in Flipbook before exporting")
        if low == 0:
            strip |= 1 << i
    count, fps = (strip >> 4) & 15, strip & 15
    if strip & ~0xFF != SHEET_VERSION or not 1 <= count <= 12 or not 1 <= fps <= 12:
        raise ValueError("Unrecognized Flipbook sheet or playback settings")

    frames = []
    for i in range(12):
        x, y = 5 + 64 * (i % 4), 20 + 36 * (i // 4)
        frame = screen.crop((x, y, x + WIDTH, y + HEIGHT))
        if i >= count:
            if frame.getextrema() != (226, 226):
                raise ValueError("Unexpected content in an empty frame slot")
            continue
        if any(frame.histogram()[1:255]):
            raise ValueError("A frame is obscured. Close any overlays and try again")
        frames.append(frame)
    return frames, fps


def encode_gif(frames, fps, scale):
    """Use cumulative centisecond boundaries to limit GIF timing drift."""
    images = []
    for frame in frames:
        image = frame.resize((WIDTH * scale, HEIGHT * scale), Image.Resampling.NEAREST)
        images.append(ImageOps.colorize(image, DARK, LIGHT))
    times = [round(i * 100 / fps) for i in range(len(images) + 1)]
    durations = [(end - start) * 10 for start, end in zip(times, times[1:])]
    output = BytesIO()
    images[0].save(output, format="GIF", save_all=True, append_images=images[1:], duration=durations, loop=0)
    return output.getvalue()


class Main(App):
    def init(self):
        self.add_device_arguments()
        self.parser.add_argument("output", type=Path, help="new GIF file to create")
        self.parser.add_argument("--scale", type=int, choices=range(1, 17), default=8, metavar="1..16", help="integer pixel scale (default 8)")

    def run(self):
        with self.device_session() as device, device.rpc() as session:
            frames, fps = decode_sheet(*session.screenshot())
        data = encode_gif(frames, fps, self.args.scale)
        with self.args.output.open("xb") as output:
            output.write(data)
        self.logger.info("Saved %s (%d frames at %d fps)", self.args.output, len(frames), fps)


if __name__ == "__main__":
    sys.exit(Main()())
