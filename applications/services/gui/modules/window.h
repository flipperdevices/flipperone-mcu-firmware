/** @file
 * Window from the mock-up for the popup menu and the text page: frame, shadow,
 * gray header and scrollbar over a dimmed screen.
 */
#pragma once

#include <gui/clay_render.h>
#include <gui/image.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Clay sorts floating elements across the whole screen: above any app's */
#define WINDOW_Z_INDEX       1000
#define WINDOW_SHADOW        3
/** The header is gray from below the border to here */
#define WINDOW_HEADER_BOTTOM 21

/** Scrollbar width from the mock-up */
#define WINDOW_SCROLLBAR_WIDTH 3

/** What a scrollbar shows, in any unit */
typedef struct {
    size_t first;
    size_t visible;
    size_t total;
} WindowScroll;

/** Read by the render after the layout: keep it in the view's model */
typedef struct {
    ClayCustomElement frame;
    ClayCustomElement scrollbar;
    WindowScroll scroll;
} Window;

typedef struct {
    const Image* icon; /**< 14x14, or NULL */
    const char* title; /**< Or NULL */
    uint16_t title_x;
    Clay_LayoutConfig layout; /**< Shadow included */
    Clay_Vector2 offset; /**< From the screen */
    Clay_FloatingAttachPoints attach_points;
} WindowLayout;

void window_init(Window* window);

/** Render callback of a ClayCustomElement: the selection frame of a line or a button, from the mock-up */
void window_render_selector(Canvas* canvas, const Clay_BoundingBox* box, void* context);

/** Render callback of a ClayCustomElement: a scrollbar; the context is a WindowScroll that outlives the render */
void window_render_scrollbar(Canvas* canvas, const Clay_BoundingBox* box, void* context);

/** Open the dimmed screen and the window with its header; close both with window_layout_end() */
void window_layout_begin(Window* window, const WindowLayout* layout);

/** In the window's right padding. Width and height are the window's without its
 * shadow; top and bottom are from its top and bottom edges. */
void window_layout_scrollbar(Window* window, WindowScroll scroll, uint16_t width, uint16_t height, uint16_t top, uint16_t bottom);

void window_layout_end(void);

#ifdef __cplusplus
}
#endif
