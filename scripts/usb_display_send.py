#!/usr/bin/env python3
"""Send 256x144 L8 frames to Flipper One Control's display port and report the rate.
Frames are length-delimited RpcMessage{frame} protobuf, PLAIN or one LZ4 block each.

    usb_display_send.py [PORT] [--seconds N] [--width 256|258] [--lz4 LEVEL] [--pattern bar|ui|noise|bwnoise|photo] [--keys-only] [--fps N] [--bits 6|8]

LZ4 needs the `lz4` package; LEVEL 0 is LZ4 fast, 1-12 LZ4 HC.
The panel shows 6 bits per pixel (the JD9853 runs in RGB666), so by default the low 2 bits
of every pixel are cleared before compression: same picture, smaller frames. --bits 8 keeps them.
"""
import argparse
import glob
import os
import random
import sys
import termios
import time

HEIGHT = 144


def varint(n):
    out = bytearray()
    while True:
        b = n & 0x7F
        n >>= 7
        if n:
            out.append(b | 0x80)
        else:
            out.append(b)
            return bytes(out)


LZ4 = 4


# Clears the 2 low bits of each pixel, which the panel drops anyway
TO_6BIT = bytes(v & 0xFC for v in range(256))


def frame_message(width, pixels, level=None, bits=6):
    # Frame: 1 width, 2 height, 3 encoding (PLAIN = 0 omitted), 4 pixel_format (L8 = 0, omitted), 5 data
    if bits == 6:
        pixels = pixels.translate(TO_6BIT)
    encoding = b""
    if level is not None:
        import lz4.block

        if level == 0:
            pixels = lz4.block.compress(pixels, mode="default", store_size=False)
        else:
            pixels = lz4.block.compress(pixels, mode="high_compression", compression=level, store_size=False)
        encoding = b"\x18" + varint(LZ4)
    frame = b"\x08" + varint(width) + b"\x10" + varint(HEIGHT) + encoding + b"\x2a" + varint(len(pixels)) + pixels
    msg = b"\x0a" + varint(len(frame)) + frame  # RpcMessage.frame = 1
    return varint(len(msg)) + msg


# flipctl's native painter palette
PALETTE = [0x00, 0x22, 0x6D, 0x88, 0x99, 0xCC, 0xD0, 0xEE, 0xFF]


def ui_frames(width, count):
    """A UI-like scene: panels, rows of glyph-like 5x7 bit patterns, a highlight that moves."""
    rnd = random.Random(1)
    base = bytearray(b"\x00" * (width * HEIGHT))

    def rect(buf, x0, y0, w, h, c):
        for y in range(y0, min(y0 + h, HEIGHT)):
            buf[y * width + x0 : y * width + min(x0 + w, width)] = bytes([c]) * (min(x0 + w, width) - x0)

    rect(base, 0, 0, width, 16, 0x22)
    rect(base, 4, 20, 120, 120, 0x22)
    rect(base, 132, 20, 120, 120, 0x22)
    glyphs = [[rnd.getrandbits(5) for _ in range(7)] for _ in range(40)]

    def text(buf, x0, y0, n, c):
        for i in range(n):
            g = glyphs[rnd.randrange(len(glyphs))]
            for gy, bits in enumerate(g):
                for gx in range(5):
                    if bits >> gx & 1 and x0 + i * 6 + gx < width:
                        buf[(y0 + gy) * width + x0 + i * 6 + gx] = c

    text(base, 4, 4, 30, 0xEE)
    rows = []
    for r in range(10):
        y = 24 + r * 11
        text(base, 8, y, 18, 0xCC)
        text(base, 136, y, 18, PALETTE[1 + r % 8])
        rows.append(y)
    frames = []
    for i in range(count):
        buf = bytearray(base)
        y = rows[i % len(rows)] - 2
        rect(buf, 4, y, 120, 11, 0xFF)
        rnd.seed(i)
        text(buf, 6, y + 2, 18, 0x00)
        frames.append(bytes(buf))
    return frames


def noise_frames(width, count):
    rnd = random.Random(2)
    return [bytes(rnd.getrandbits(8) for _ in range(width * HEIGHT)) for _ in range(count)]


def bw_noise_frames(width, count):
    rnd = random.Random(3)
    return [bytes(0xFF if rnd.getrandbits(1) else 0x00 for _ in range(width * HEIGHT)) for _ in range(count)]


PHOTOS = ["/usr/share/pixmaps/faces/tomatoes.jpg", "/usr/share/pixmaps/faces/bicycle.jpg", "/usr/share/pixmaps/faces/book.jpg"]


def photo_frames(width, count):
    """A game-like view: photos tiled into a wide texture, a camera panning and zooming over
    it so every pixel changes every frame, and a fixed status bar at the bottom. Needs Pillow."""
    import math
    from PIL import Image, ImageDraw

    tiles = [Image.open(p).convert("L").resize((360, 360)) for p in PHOTOS]
    world = Image.new("L", (360 * len(tiles), 360))
    for i, t in enumerate(tiles):
        world.paste(t, (i * 360, 0))
    view_h = HEIGHT - 24
    frames = []
    for i in range(count):
        a = i / count * 2 * math.pi
        zoom = 1.5 + 0.5 * math.sin(a * 2)
        w, h = width * zoom, view_h * zoom
        cx = (world.width - w) / 2 * (1 + math.sin(a)) + w / 2
        cy = (world.height - h) / 2 * (1 + math.cos(a * 3)) + h / 2
        view = world.crop((int(cx - w / 2), int(cy - h / 2), int(cx + w / 2), int(cy + h / 2))).resize((width, view_h))
        frame = Image.new("L", (width, HEIGHT), 0x22)
        frame.paste(view, (0, 0))
        d = ImageDraw.Draw(frame)
        d.rectangle((0, view_h, width - 1, HEIGHT - 1), fill=0x6D)
        d.text((4, view_h + 6), f"AMMO 50  HEALTH 100%  ARMOR {i % 100:3d}%", fill=0xEE)
        frames.append(frame.tobytes())
    return frames


def make_frames(width, count, pattern="bar", level=None, bits=6):
    if pattern == "ui":
        return [frame_message(width, p, level, bits) for p in ui_frames(width, count)]
    if pattern == "photo":
        return [frame_message(width, p, level, bits) for p in photo_frames(width, count)]
    if pattern == "bwnoise":
        return [frame_message(width, p, level, bits) for p in bw_noise_frames(width, min(count, 8))]
    if pattern == "noise":
        return [frame_message(width, p, level, bits) for p in noise_frames(width, min(count, 8))]
    frames = []
    bar = 16
    for i in range(count):
        x0 = (i * 4) % width
        row = bytearray(b"\xff" * width)
        for x in range(x0, min(x0 + bar, width)):
            row[x] = 0x00
        # a grey ramp in the bottom quarter, to see the levels
        ramp = bytes((x * 255) // (width - 1) for x in range(width))
        rows = [bytes(row)] * (HEIGHT - HEIGHT // 4) + [ramp] * (HEIGHT // 4)
        frames.append(frame_message(width, b"".join(rows), level, bits))
    return frames


BUTTONS = ["OK", "BACK", "KEY_1", "KEY_2", "POWER", "KEY_4", "KEY_5", "SW", "DOWN", "RIGHT", "LEFT", "UP", "PTT", "KEY_3"]
ACTIONS = ["PRESS", "RELEASE", "SHORT", "LONG", "REPEAT"]


def read_varint(data, i):
    value = shift = 0
    while True:
        b = data[i]
        i += 1
        value |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return value, i


def parse_fields(data):
    """Top-level fields of a protobuf message: {field: value}, varints and bytes only."""
    fields = {}
    i = 0
    while i < len(data):
        key, i = read_varint(data, i)
        if key & 7 == 0:
            fields[key >> 3], i = read_varint(data, i)
        elif key & 7 == 2:
            n, i = read_varint(data, i)
            fields[key >> 3] = data[i : i + n]
            i += n
        else:
            raise ValueError(f"wire type {key & 7}")
    return fields


def key_reader(fd, start, stop):
    """Prints the ButtonEvents the board sends: length-delimited RpcMessage{button_event = 2}."""
    import select

    buf = b""
    while not stop.is_set():
        if not select.select([fd], [], [], 0.1)[0]:
            continue
        chunk = os.read(fd, 4096)
        if not chunk:
            return
        buf += chunk
        while buf:
            try:
                n, i = read_varint(buf, 0)
            except IndexError:
                break
            if len(buf) < i + n:
                break
            msg, buf = buf[i : i + n], buf[i + n :]
            event = parse_fields(msg).get(2)
            if event is None:
                print("  (not a button event)")
                continue
            f = parse_fields(event)
            button, action = f.get(1, 0), f.get(2, 0)
            name = BUTTONS[button] if button < len(BUTTONS) else str(button)
            act = ACTIONS[action] if action < len(ACTIONS) else str(action)
            print(f"  key {time.monotonic() - start:7.3f}s {name} {act}", flush=True)


def find_port():
    ports = sorted(glob.glob("/dev/serial/by-id/*Flipper_One_Control*-if02"))
    if not ports:
        sys.exit("display port not found (looked for /dev/serial/by-id/*Flipper_One_Control*-if02)")
    return ports[0]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port", nargs="?")
    ap.add_argument("--seconds", type=float, default=10)
    ap.add_argument("--width", type=int, default=256)
    ap.add_argument("--lz4", type=int, metavar="LEVEL", help="compress each frame with LZ4: 0 fast, 1-12 HC")
    ap.add_argument("--pattern", choices=["bar", "ui", "noise", "bwnoise", "photo"], default="bar")
    ap.add_argument("--fps", type=float, default=63, help="frame rate cap, 0 for none (default 63)")
    ap.add_argument("--bits", type=int, choices=[6, 8], default=6, help="pixel depth sent (default 6, what the panel shows)")
    ap.add_argument("--keys-only", action="store_true", help="send no frames, only print the board's buttons")
    args = ap.parse_args()
    port = args.port or find_port()

    fd = os.open(port, os.O_RDWR | os.O_NOCTTY)
    attrs = termios.tcgetattr(fd)
    attrs[0] = attrs[1] = attrs[3] = 0  # raw: no input/output/local processing
    attrs[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
    termios.tcsetattr(fd, termios.TCSANOW, attrs)

    import threading

    start = time.monotonic()
    stop = threading.Event()
    reader = threading.Thread(target=key_reader, args=(fd, start, stop), daemon=True)
    reader.start()
    if args.keys_only:
        print(f"{port}: listening for buttons for {args.seconds:.0f} s")
        try:
            time.sleep(args.seconds)
        finally:
            stop.set()
            reader.join()
            os.close(fd)
        return

    frames = make_frames(args.width, 64, args.pattern, args.lz4, args.bits)
    avg = sum(map(len, frames)) / len(frames)
    mode = f"lz4 {args.lz4}" if args.lz4 is not None else "plain"
    cap = f"capped at {args.fps:g} fps" if args.fps > 0 else "uncapped"
    print(f"{port}: {args.pattern}, {mode}, {args.bits}-bit, {avg:.0f} bytes per frame on average, {cap}, sending for {args.seconds:.0f} s")
    period = 1 / args.fps if args.fps > 0 else 0
    start = last = time.monotonic()
    sent = total = 0
    i = 0
    try:
        due = time.monotonic()
        while time.monotonic() - start < args.seconds:
            if period:
                # Fixed deadlines, so the rate does not drift; a late frame does not bunch up the next ones
                delay = due - time.monotonic()
                if delay > 0:
                    time.sleep(delay)
                due = max(due + period, time.monotonic() - period)
            data = frames[i % len(frames)]
            view = memoryview(data)
            while view:
                n = os.write(fd, view)
                view = view[n:]
            i += 1
            sent += 1
            total += len(data)
            now = time.monotonic()
            if now - last >= 1:
                print(f"{sent / (now - last):6.1f} fps  {total / (now - last) / 1024:7.1f} KB/s")
                sent = total = 0
                last = now
    finally:
        stop.set()
        reader.join()
        os.close(fd)


if __name__ == "__main__":
    main()
