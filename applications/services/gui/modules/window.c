#include "window.h"
#include <furi.h>
#include <gui/clay_helper.h>

#define WINDOW_CORNER       3
#define WINDOW_HEADER_COLOR 0xE4
#define WINDOW_ICON_X       5
#define WINDOW_ICON_Y       4
#define WINDOW_TITLE_Y      7

#define WINDOW_SCROLLBAR_X 5 // From the window's right edge, the shadow not included

// The frame's IDs carry the window: one module lays out every window
#define WINDOW_ID(window, label) CLAY_IDI(label, (uint32_t)(uintptr_t)(window))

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

static void window_render(Canvas* canvas, const Clay_BoundingBox* box, void* context) {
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

void window_render_selector(Canvas* canvas, const Clay_BoundingBox* box, void* context) {
    UNUSED(context);
    const int32_t x = box->x;
    const int32_t y = box->y;
    const int32_t r = x + box->width - 1;
    const int32_t b = y + box->height - 1;

    render_draw_line(canvas, x + 2, y, r - 3, y, WINDOW_BLACK);
    render_draw_line(canvas, x + 1, y + 1, x + 1, y + 1, WINDOW_BLACK);
    render_draw_line(canvas, r - 2, y + 1, r - 2, y + 1, WINDOW_BLACK);
    render_draw_line(canvas, x, y + 2, x, b - 3, WINDOW_BLACK);
    render_draw_line(canvas, r - 1, y + 2, r - 1, b - 3, WINDOW_BLACK);
    render_draw_line(canvas, r, y + 3, r, b - 3, WINDOW_BLACK);
    render_draw_line(canvas, x + 1, b - 2, x + 1, b - 2, WINDOW_BLACK);
    render_draw_line(canvas, r - 2, b - 2, r - 1, b - 2, WINDOW_BLACK);
    render_draw_line(canvas, x + 2, b - 1, r - 2, b - 1, WINDOW_BLACK);
    render_draw_line(canvas, x + 3, b, r - 3, b, WINDOW_BLACK);
}

void window_init(Window* window) {
    furi_check(window);
    window->frame = (ClayCustomElement){.render = window_render};
    window->scrollbar = (ClayCustomElement){.render = window_render_scrollbar, .context = &window->scroll};
}

void window_layout_begin(Window* window, const WindowLayout* layout) {
    furi_check(window);
    furi_check(layout);

    Clay__OpenElementWithId(WINDOW_ID(window, "WindowOverlay"));
    Clay__ConfigureOpenElement((Clay_ElementDeclaration){
        .backgroundColor = (Clay_Color){0xFF, 0xFF, 0xFF, 0xFF / 2},
        .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
        .floating = {.attachTo = CLAY_ATTACH_TO_ROOT, .zIndex = WINDOW_Z_INDEX},
    });

    Clay__OpenElementWithId(WINDOW_ID(window, "Window"));
    Clay__ConfigureOpenElement((Clay_ElementDeclaration){
        .layout = layout->layout,
        .floating =
            {
                .offset = layout->offset,
                .attachPoints = layout->attach_points,
                .attachTo = CLAY_ATTACH_TO_ROOT,
                .zIndex = WINDOW_Z_INDEX,
            },
        .custom = {.customData = &window->frame},
    });

    if(layout->icon) {
        CLAY(
            WINDOW_ID(window, "WindowIcon"),
            {
                .layout = {.sizing = {.width = CLAY_SIZING_FIXED(layout->icon->width), .height = CLAY_SIZING_FIXED(layout->icon->height)}},
                .floating = {.offset = {WINDOW_ICON_X, WINDOW_ICON_Y}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX},
                .image = {.imageData = (void*)layout->icon},
            }){};
    }
    if(layout->title) {
        CLAY(
            WINDOW_ID(window, "WindowTitle"),
            {.floating = {.offset = {layout->title_x, WINDOW_TITLE_Y}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX}}) {
            CLAY_TEXT(
                clay_helper_string_from_chars(layout->title),
                CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
        }
    }
}

void window_layout_scrollbar(Window* window, WindowScroll scroll, uint16_t width, uint16_t height, uint16_t top, uint16_t bottom) {
    furi_check(window);
    window->scroll = scroll;
    CLAY(
        WINDOW_ID(window, "WindowScrollbar"),
        {
            .layout = {.sizing = {.width = CLAY_SIZING_FIXED(WINDOW_SCROLLBAR_WIDTH), .height = CLAY_SIZING_FIXED(height - top - bottom + 1)}},
            .floating = {.offset = {width - WINDOW_SCROLLBAR_X, top}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX},
            .custom = {.customData = &window->scrollbar},
        }){};
}

void window_layout_end(void) {
    Clay__CloseElement(); // The window
    Clay__CloseElement(); // The overlay
}
