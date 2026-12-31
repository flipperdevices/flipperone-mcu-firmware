# Flipbook sheet

## Counterpart

[`scripts/flipbook.py`](../../scripts/flipbook.py) saves a looping GIF. Run `python scripts/flipbook.py sketch.gif --port PORT` with the sheet visible on the MCU. The output file must be new. The drawing lives in RAM until the app exits or the device powers off.

## Transport

One [RPC](RPC.md) screenshot carries every frame at native resolution. The host reads the 258 × 144 grayscale pixels directly, without capturing playback or sending button presses.

## Source of truth

[`flipbook_draw_sheet`](../../applications/main/flipbook/flipbook_app.c) draws the strip and cells. [`flipbook_i.h`](../../applications/main/flipbook/flipbook_i.h) defines the frame bounds.

## Versioning

The 32-bit strip has the value `0x46420100 | (count << 4) | fps`. The high two bytes identify Flipbook. The next byte is the layout version, currently 1. Reject unknown versions.

## Contract

Coordinates start at the top left. Strip bit `i`, least significant first, occupies a 5 × 2 rectangle at `(3 + 8i, 14)`. Black (0) means one and light gray (226) means zero. Frame count and frames per second each range from 1 through 12.

Frame `i` starts at `(5 + 64 × (i % 4), 20 + 36 × (i / 4))`, using zero-based indices and integer division. Each 56 × 32 cell contains black ink (0) on white (255). Unused cells are solid light gray (226). Selection outlines, labels and the editor's tracing layer are outside the frame data. The exporter rejects invalid dimensions, strip values, counts, rates or cell colors.

## Changing it

Bump the layout version for incompatible changes. Update the drawer, decoder, [export tests](../../scripts/tests/test_flipbook.py) and this contract together.
