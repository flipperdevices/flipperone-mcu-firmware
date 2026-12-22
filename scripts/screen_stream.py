#!/usr/bin/env python3
r"""Show the Flipper One screen in a window and drive it with the keyboard and mouse.

Keys (click the window first):
  arrows, W A S D        up, left, down, right
  Enter, Space, O        OK
  Esc, Backspace, B      Back
  Tab, X                 SW
  P, ~                   PTT
  1 2 3 4 5              Key 1, Key 2, Power, Key 4, Key 5

Holding a key sends long and repeat events, as a held button does. Dragging with
the mouse over the screen is a touch on the touchpad.

Run it with the toolchain's Python, which has Tk:

  source scripts/toolchain/fbtenv.sh     # PowerShell: . .\scripts\toolchain\fbtenv.ps1
  python3 scripts/screen_stream.py
"""

import os
import queue
import signal
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from flipperone.app import App  # noqa: E402
from flipperone.packets import rpc  # noqa: E402

KEYS = {
    "Up": "up", "w": "up", "Down": "down", "s": "down",
    "Left": "left", "a": "left", "Right": "right", "d": "right",
    "Return": "ok", "space": "ok", "o": "ok",
    "Escape": "back", "BackSpace": "back", "b": "back",
    "Tab": "sw", "x": "sw", "p": "ptt", "asciitilde": "ptt", "grave": "ptt",
    "1": "key1", "2": "key2", "3": "power", "4": "key4", "5": "key5",
}  # fmt: skip

# The input service's timing (applications/services/input/input.c): long after two
# 150 ms periods of holding, then a repeat every period
LONG_MS = 300
REPEAT_MS = 150
# The OS repeats a held key as release + press pairs; a press this soon after a
# release continues the hold
KEY_REPEAT_GAP_MS = 40
TOUCH_PRESSURE = 8000
TOUCH_MOVE_MS = 20

# Grayscale to the display's colours: black to dark brown, white to orange
TINT_DARK, TINT_LIGHT = (0x1A, 0x08, 0x00), (0xFF, 0x8C, 0x00)


def tint_tables():
    """Per-channel lookup tables for bytes.translate()."""
    return [bytes(dark + (light - dark) * value // 255 for value in range(256)) for dark, light in zip(TINT_DARK, TINT_LIGHT)]


def to_ppm(width, height, pixels, tables):
    """Binary PPM of a grayscale frame, coloured through `tables`."""
    rgb = bytearray(width * height * 3)
    for channel, table in enumerate(tables):
        rgb[channel::3] = pixels.translate(table)
    return b"P6\n%d %d\n255\n" % (width, height) + bytes(rgb)


class Main(App):
    def init(self):
        self.add_device_arguments()
        self.parser.add_argument("--scale", type=int, default=3, help="window pixels per screen pixel (default 3)")

    def run(self):
        try:
            import tkinter
        except ImportError:
            raise RuntimeError("This Python has no Tk: source scripts/toolchain/fbtenv.sh and run the toolchain's python3") from None

        with self.device_session() as device, device.rpc() as session:
            window = Window(tkinter, session, self.args.scale, self.logger)
            session.start_stream()
            try:
                window.run()
            finally:
                window.stop_reader()
                session.stop_stream()
                self.logger.debug("%d frames shown", window.frames_shown)
            if window.error:
                raise window.error


class Window:
    def __init__(self, tkinter, session, scale, logger):
        self.session = session
        self.scale = max(1, scale)
        self.logger = logger
        self.tables = tint_tables()
        self.frames = queue.Queue(maxsize=1)
        self.stop = threading.Event()
        self.error = None
        self.size = None
        self.held = {}  # button: {"long": bool, "timer": after id, "release": after id}
        self.touching = False
        self.touch_at = (0, 0)
        self.last_move = 0.0
        self.frame_times = []
        self.frames_shown = 0
        self.quit_requested = False

        self.tk = tkinter
        self.root = tkinter.Tk()
        self.root.title("Flipper One")
        self.label = tkinter.Label(self.root, borderwidth=0, background="black")
        self.label.pack()
        self.image = None
        self.root.bind("<KeyPress>", self.key_press)
        self.root.bind("<KeyRelease>", self.key_release)
        # A key let go in another window never reaches this one
        self.root.bind("<FocusOut>", lambda event: self.release_all())
        self.label.bind("<ButtonPress-1>", lambda event: self.touch("start", event))
        self.label.bind("<B1-Motion>", lambda event: self.touch("move", event))
        self.label.bind("<ButtonRelease-1>", lambda event: self.touch("end", event))
        self.root.protocol("WM_DELETE_WINDOW", self.root.quit)
        self.reader = threading.Thread(target=self.read_frames, daemon=True)

    def run(self):
        # Ctrl+C in the terminal closes the window, so the session still ends cleanly
        previous = signal.signal(signal.SIGINT, lambda *_: setattr(self, "quit_requested", True))
        try:
            self.reader.start()
            self.root.after(10, self.show_frames)
            self.root.mainloop()
        finally:
            signal.signal(signal.SIGINT, previous)
        self.release_all()
        self.root.destroy()

    def stop_reader(self):
        self.stop.set()
        self.reader.join(timeout=5)

    # ── Frames: read in a thread, shown in the Tk thread ──────────────────

    def read_frames(self):
        try:
            while not self.stop.is_set():
                frame = self.session.receive_frame(0.2)
                if frame is None:
                    continue
                try:
                    self.frames.get_nowait()  # only the newest frame is worth showing
                except queue.Empty:
                    pass
                self.frames.put(frame)
        except Exception as error:
            self.error = error  # Tk is not thread-safe: show_frames() ends the window

    def show_frames(self):
        if self.error is not None or self.quit_requested:
            self.root.quit()
            return
        try:
            width, height, pixels = self.frames.get_nowait()
        except queue.Empty:
            pass
        else:
            try:
                ppm = to_ppm(width, height, pixels, self.tables)
                image = self.tk.PhotoImage(data=ppm, format="PPM")
                self.image = image.zoom(self.scale) if self.scale > 1 else image
                self.label.configure(image=self.image)
            except Exception as error:
                # Raised out of a Tk callback, it would stop this loop and leave the window hanging
                self.error = error
                self.root.quit()
                return
            self.root.geometry(f"{width * self.scale}x{height * self.scale}")
            self.size = (width, height)
            self.count_frame()
        self.root.after(10, self.show_frames)

    def count_frame(self):
        self.frames_shown += 1
        now = time.monotonic()
        self.frame_times = [t for t in self.frame_times if now - t < 1.0] + [now]
        self.root.title(f"Flipper One · {len(self.frame_times)} fps")

    # ── Buttons: what the input service sends for a held button ──────────

    def send_button(self, button, action):
        try:
            self.session.button(button, action)
        except OSError as error:
            self.error = error
            self.root.quit()

    def key_press(self, event):
        button = KEYS.get(event.keysym) or KEYS.get(event.keysym.lower())
        if button is None:
            return
        state = self.held.get(button)
        if state is not None:
            # The OS repeating the held key: keep holding
            if state["release"] is not None:
                self.root.after_cancel(state["release"])
                state["release"] = None
            return
        self.send_button(button, "press")
        self.held[button] = {"long": False, "release": None, "timer": self.root.after(LONG_MS, self.hold, button)}

    def hold(self, button):
        state = self.held.get(button)
        if state is None:
            return
        if state["release"] is not None:
            # Let go already, unless the OS is repeating the key: decide once that is known
            state["timer"] = self.root.after(KEY_REPEAT_GAP_MS, self.hold, button)
            return
        self.send_button(button, "repeat" if state["long"] else "long")
        state["long"] = True
        state["timer"] = self.root.after(REPEAT_MS, self.hold, button)

    def key_release(self, event):
        button = KEYS.get(event.keysym) or KEYS.get(event.keysym.lower())
        state = self.held.get(button)
        if state is not None and state["release"] is None:
            state["release"] = self.root.after(KEY_REPEAT_GAP_MS, self.release, button)

    def release_all(self):
        for button in list(self.held):
            self.release(button)
        if self.touching:
            self.send_touch("end", *self.touch_at)

    def release(self, button):
        state = self.held.pop(button, None)
        if state is None:
            return
        self.root.after_cancel(state["timer"])
        if state["release"] is not None:
            self.root.after_cancel(state["release"])  # from this hold, not from the next one
        if not state["long"]:
            self.send_button(button, "short")
        self.send_button(button, "release")

    # ── Touch: the screen stands for the touchpad ─────────────────────────

    def touch(self, kind, event):
        if self.size is None:
            return
        now = time.monotonic()
        if kind == "start":
            self.touching = True
        elif not self.touching:
            return
        elif kind == "move" and now - self.last_move < TOUCH_MOVE_MS / 1000:
            return
        self.last_move = now
        width, height = self.size[0] * self.scale, self.size[1] * self.scale
        x = min(max(event.x, 0), width - 1) * rpc.TOUCH_MAX_X // (width - 1)
        y = min(max(event.y, 0), height - 1) * rpc.TOUCH_MAX_Y // (height - 1)
        self.send_touch(kind, x, y)

    def send_touch(self, kind, x, y):
        self.touch_at = (x, y)
        self.touching = kind != "end"
        try:
            self.session.touch(kind, x, y, 0 if kind == "end" else TOUCH_PRESSURE)
        except OSError as error:
            self.error = error
            self.root.quit()


if __name__ == "__main__":
    sys.exit(Main()())
