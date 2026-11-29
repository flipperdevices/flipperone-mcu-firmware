#pragma once

#include <gui/clay_render.h>
#include <gui/image.h>

#ifdef __cplusplus
extern "C" {
#endif

// Clay sorts floating elements across the whole screen: above any app's
#define WINDOW_Z_INDEX 1000

/* The window of the popup menu and the text pages, from the mock, in pixels
 * from its top left corner: a white box with a black border, corners cut by 3
 * pixels, a gray header with an icon and a title, and the same shape in black
 * 3 pixels down and right as its shadow. */
#define WINDOW_SHADOW        3
#define WINDOW_HEADER_BOTTOM 21 // The header is gray from below the border to here

/* The scrollbar from the mock: a dotted track and a 3 pixel wide thumb over
 * it, a pixel inside the track at both ends */
#define WINDOW_SCROLLBAR_WIDTH 3

/** What a scrollbar shows: visible of total, from first, in any unit */
typedef struct {
    size_t first;
    size_t visible;
    size_t total;
} WindowScroll;

/** A window's state for the render, which runs after the layout: keep it in
 * the view's model */
typedef struct {
    ClayCustomElement frame;
    ClayCustomElement scrollbar;
    WindowScroll scroll;
} Window;

typedef struct {
    const Image* icon; // 14x14, or NULL
    const char* title; // Or NULL
    uint16_t title_x;
    // The window's box, its shadow included, and its children's layout
    Clay_LayoutConfig layout;
    // Where it stands, attached to the screen
    Clay_Vector2 offset;
    Clay_FloatingAttachPoints attach_points;
} WindowLayout;

void window_init(Window* window);

/** Render callback of a ClayCustomElement: the selection frame of a menu line,
 * a popup menu line or a button in the element's box, an outline with corners
 * cut by 2 pixels and a 1 pixel shadow right and below */
void window_render_selector(Canvas* canvas, const Clay_BoundingBox* box, void* context);

/** Render callback of a ClayCustomElement: a scrollbar outside a window in
 * the element's box, the context a WindowScroll that outlives the render */
void window_render_scrollbar(Canvas* canvas, const Clay_BoundingBox* box, void* context);

/** Open the dimmed screen and the window over it, with its header. Lay out the
 * content, then close both with window_layout_end(). */
void window_layout_begin(Window* window, const WindowLayout* layout);

/** The scrollbar in the window's right padding, from top to bottom pixels
 * above the bottom edge. Width and height are the window's without its shadow. */
void window_layout_scrollbar(Window* window, WindowScroll scroll, uint16_t width, uint16_t height, uint16_t top, uint16_t bottom);

void window_layout_end(void);

#ifdef __cplusplus
}
#endif
