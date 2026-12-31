/** @file
 * Packed monochrome frames and the editor's single undo checkpoint.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define FLIPBOOK_WIDTH   (56)
#define FLIPBOOK_HEIGHT  (32)
#define FLIPBOOK_LIMIT   (12)
#define FLIPBOOK_FPS_MAX (12)

typedef struct {
    uint8_t bits[FLIPBOOK_HEIGHT][FLIPBOOK_WIDTH / 8];
} FlipbookFrame;

typedef struct {
    FlipbookFrame frames[FLIPBOOK_LIMIT];
    uint8_t count;
    uint8_t index;
} FlipbookReel;

typedef enum {
    FlipbookToolPen,
    FlipbookToolBrush,
    FlipbookToolEraser,
    FlipbookToolMax,
} FlipbookTool;

typedef struct {
    FlipbookReel reels[2];
    uint8_t current;
    bool can_undo;
    bool redo;
    FlipbookTool tool;
    bool drawing;
    bool changed;
    int last_x;
    int last_y;
} Flipbook;

void flipbook_init(Flipbook* instance);

const FlipbookReel* flipbook_reel(const Flipbook* instance);

bool flipbook_pixel(const FlipbookFrame* instance, int x, int y);

void flipbook_stroke(Flipbook* instance, int x, int y, bool start);

void flipbook_lift(Flipbook* instance);

void flipbook_step(Flipbook* instance, bool forward);

void flipbook_insert(Flipbook* instance, bool copy);

void flipbook_delete(Flipbook* instance);

void flipbook_undo(Flipbook* instance);
