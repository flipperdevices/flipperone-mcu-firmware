#include "flipbook_i.h"
#include <furi.h>
#include <stdlib.h>
#include <string.h>

void flipbook_init(Flipbook* instance) {
    furi_check(instance);
    memset(instance, 0, sizeof(*instance));
    instance->reels[0].count = 1;
}

const FlipbookReel* flipbook_reel(const Flipbook* instance) {
    furi_check(instance);
    return &instance->reels[instance->current];
}

static FlipbookReel* flipbook_checkpoint(Flipbook* instance) {
    furi_assert(instance);
    FlipbookReel* reel = &instance->reels[instance->current];
    instance->reels[instance->current ^ 1] = *reel;
    instance->can_undo = true;
    instance->redo = false;
    return reel;
}

bool flipbook_pixel(const FlipbookFrame* instance, int x, int y) {
    furi_check(instance);
    furi_check((unsigned)x < FLIPBOOK_WIDTH && (unsigned)y < FLIPBOOK_HEIGHT);
    return (instance->bits[y][x / 8] & (1U << (x % 8))) != 0;
}

static void flipbook_stamp(Flipbook* instance, int x, int y) {
    furi_assert(instance);
    FlipbookReel* reel = &instance->reels[instance->current];
    FlipbookFrame* frame = &reel->frames[reel->index];
    const bool ink = instance->tool != FlipbookToolEraser;
    const int radius = instance->tool == FlipbookToolPen ? 0 : 1;
    for(int row = MAX(0, y - radius); row <= MIN(FLIPBOOK_HEIGHT - 1, y + radius); row++) {
        for(int col = MAX(0, x - radius); col <= MIN(FLIPBOOK_WIDTH - 1, x + radius); col++) {
            if(flipbook_pixel(frame, col, row) != ink) {
                // Checkpoint only on the first changed pixel of a stroke.
                if(!instance->changed) {
                    flipbook_checkpoint(instance);
                    instance->changed = true;
                }
                frame->bits[row][col / 8] ^= 1U << (col % 8);
            }
        }
    }
}

void flipbook_stroke(Flipbook* instance, int x, int y, bool start) {
    furi_check(instance);
    if((unsigned)x >= FLIPBOOK_WIDTH || (unsigned)y >= FLIPBOOK_HEIGHT) {
        instance->drawing = false;
        return;
    }
    if(start) {
        instance->drawing = true;
        instance->changed = false;
        instance->last_x = x;
        instance->last_y = y;
    } else if(!instance->drawing) {
        return;
    }

    // Join sparse touch samples with an integer line, including both endpoints.
    int col = instance->last_x;
    int row = instance->last_y;
    const int dx = abs(x - col);
    const int dy = -abs(y - row);
    const int sx = col < x ? 1 : -1;
    const int sy = row < y ? 1 : -1;
    int error = dx + dy;
    while(true) {
        flipbook_stamp(instance, col, row);
        if(col == x && row == y) {
            break;
        }
        const int twice = 2 * error;
        if(twice >= dy) {
            error += dy;
            col += sx;
        }
        if(twice <= dx) {
            error += dx;
            row += sy;
        }
    }
    instance->last_x = x;
    instance->last_y = y;
}

void flipbook_lift(Flipbook* instance) {
    furi_check(instance);
    instance->drawing = false;
}

void flipbook_step(Flipbook* instance, bool forward) {
    furi_check(instance);
    flipbook_lift(instance);
    FlipbookReel* reel = &instance->reels[instance->current];
    reel->index = (reel->index + (forward ? 1 : reel->count - 1)) % reel->count;
}

void flipbook_insert(Flipbook* instance, bool copy) {
    furi_check(instance);
    flipbook_lift(instance);
    if(flipbook_reel(instance)->count == FLIPBOOK_LIMIT) {
        return;
    }
    FlipbookReel* reel = flipbook_checkpoint(instance);
    const size_t next = reel->index + 1;
    FlipbookFrame* frame = &reel->frames[next];
    memmove(frame + 1, frame, (reel->count - next) * sizeof(*frame));
    if(copy) {
        *frame = reel->frames[reel->index];
    } else {
        memset(frame, 0, sizeof(*frame));
    }
    reel->index = next;
    reel->count++;
}

void flipbook_delete(Flipbook* instance) {
    furi_check(instance);
    flipbook_lift(instance);
    static const FlipbookFrame empty = {0};
    const FlipbookReel* current = flipbook_reel(instance);
    if(current->count == 1 && memcmp(&current->frames[0], &empty, sizeof(empty)) == 0) {
        return;
    }
    FlipbookReel* reel = flipbook_checkpoint(instance);
    FlipbookFrame* frame = &reel->frames[reel->index];
    if(reel->count == 1) {
        *frame = empty;
    } else {
        reel->count--;
        memmove(frame, frame + 1, (reel->count - reel->index) * sizeof(*frame));
        if(reel->index == reel->count) {
            reel->index--;
        }
    }
}

void flipbook_undo(Flipbook* instance) {
    furi_check(instance);
    flipbook_lift(instance);
    if(instance->can_undo) {
        instance->current ^= 1;
        instance->redo = !instance->redo;
    }
}
