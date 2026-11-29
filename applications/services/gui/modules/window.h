#pragma once

#include <gui/clay_render.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The window of the popup menu and the text pages, from the mock, in pixels
 * from its top left corner: a white box with a black border, corners cut by 3
 * pixels, a gray header with an icon and a title, and the same shape in black
 * 3 pixels down and right as its shadow. */
#define WINDOW_SHADOW        3
#define WINDOW_HEADER_BOTTOM 21 // The header is gray from below the border to here
#define WINDOW_ICON_X        5
#define WINDOW_ICON_Y        4
#define WINDOW_TITLE_Y       7

/* The scrollbar from the mock, in the window's right padding: a dotted track
 * and a 3 pixel wide thumb over it, a pixel inside the track at both ends */
#define WINDOW_SCROLLBAR_X     5 // From the window's right edge, the shadow not included
#define WINDOW_SCROLLBAR_WIDTH 3

/** What a scrollbar shows: visible of total, from first, in any unit */
typedef struct {
    size_t first;
    size_t visible;
    size_t total;
} WindowScroll;

/** Render callback of a ClayCustomElement: the window in the element's box,
 * its shadow included */
void window_render(Canvas* canvas, const Clay_BoundingBox* box, void* context);

/** Render callback of a ClayCustomElement: the scrollbar in the element's box,
 * the context a WindowScroll that outlives the render */
void window_render_scrollbar(Canvas* canvas, const Clay_BoundingBox* box, void* context);

#ifdef __cplusplus
}
#endif
