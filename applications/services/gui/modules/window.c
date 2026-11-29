#include "window.h"
#include <furi.h>

#define WINDOW_CORNER       3
#define WINDOW_HEADER_COLOR 0xE4

static const ColorA WINDOW_BLACK = {.color = 0x00, .alpha = 0xFF};
static const ColorA WINDOW_WHITE = {.color = 0xFF, .alpha = 0xFF};
static const ColorA WINDOW_GRAY = {.color = WINDOW_HEADER_COLOR, .alpha = 0xFF};

// Row y of a shape whose corners are cut: x0 and x1 of its edge
static void window_cut_row(int32_t width, int32_t height, int32_t row, int32_t* x0, int32_t* x1) {
    int32_t inset = 0;
    if(row < WINDOW_CORNER) {
        inset = WINDOW_CORNER - row;
    } else if(row >= height - WINDOW_CORNER) {
        inset = WINDOW_CORNER - (height - 1 - row);
    }
    *x0 = inset;
    *x1 = width - 1 - inset;
}

static void window_fill_cut_box(Canvas* canvas, int32_t x, int32_t y, int32_t width, int32_t height, ColorA color) {
    for(int32_t row = 0; row < height; row++) {
        int32_t x0, x1;
        window_cut_row(width, height, row, &x0, &x1);
        render_draw_line(canvas, x + x0, y + row, x + x1, y + row, color);
    }
}

void window_render(Canvas* canvas, const Clay_BoundingBox* box, void* context) {
    UNUSED(context);
    const int32_t x = box->x;
    const int32_t y = box->y;
    const int32_t width = box->width - WINDOW_SHADOW;
    const int32_t height = box->height - WINDOW_SHADOW;

    window_fill_cut_box(canvas, x + WINDOW_SHADOW, y + WINDOW_SHADOW, width, height, WINDOW_BLACK);
    window_fill_cut_box(canvas, x, y, width, height, WINDOW_BLACK);

    // The inside: the header, then white
    for(int32_t row = 1; row < height - 1; row++) {
        int32_t x0, x1;
        window_cut_row(width, height, row, &x0, &x1);
        const ColorA color = row < WINDOW_HEADER_BOTTOM ? WINDOW_GRAY : WINDOW_WHITE;
        render_draw_line(canvas, x + x0 + 1, y + row, x + x1 - 1, y + row, color);
    }
}

void window_render_scrollbar(Canvas* canvas, const Clay_BoundingBox* box, void* context) {
    const WindowScroll* scroll = context;
    const int32_t x = box->x;
    const int32_t y = box->y;
    const int32_t height = box->height;

    for(int32_t row = 0; row < height; row += 2) {
        render_draw_line(canvas, x + 1, y + row, x + 1, y + row, WINDOW_BLACK);
    }
    if(!scroll->total) return;
    const int32_t area = height - 2;
    const int32_t thumb_y0 = 1 + (int32_t)((area * scroll->first + scroll->total / 2) / scroll->total);
    const int32_t thumb_y1 = 1 + (int32_t)((area * (scroll->first + scroll->visible) + scroll->total / 2) / scroll->total);
    for(int32_t row = thumb_y0; row < thumb_y1; row++) {
        render_draw_line(canvas, x, y + row, x + WINDOW_SCROLLBAR_WIDTH - 1, y + row, WINDOW_BLACK);
    }
}
