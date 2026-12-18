#include <furi.h>
#include <string.h>
#include "clay_render.h"
#include "font/font_render.h"
#include "font/fonts.h"

#define TAG "Render"

#define CANARY_VALUE ((uint32_t)0xDEADBEEF)

#ifdef RENDER_DEBUG_ENABLE
#define RENDER_DEBUG(...) FURI_LOG_I(__VA_ARGS__)
#else
#define RENDER_DEBUG(...)
#endif

struct Canvas {
    uint8_t* canary_pre;
    Color* data;
    uint8_t* canary_post;

    size_t width;
    size_t height;

    int32_t scissors_x0;
    int32_t scissors_y0;
    int32_t scissors_x1;
    int32_t scissors_y1;

    bool allocated_by_malloc;

    // One clay_render_do_render() pass: the clock its animations are drawn at,
    // and the shortest time until one of them wants another pass
    uint32_t render_time_ms;
    uint32_t redraw_delay_ms;
    bool redraw_pending;
};

typedef struct {
    Canvas* canvas;
    ColorA color;
    int32_t x, y; // The text's origin, for FontBig2x
} RenderTextContext;

#define RENDER_FONT_SCALE_2X 2

static U8G2FontRender render_font_renderers[FontMax];

static const void* render_get_font_by_id(Font font_id) {
    switch(font_id) {
    case FontBody:
        return u8g2_font_haxrcorp4090_tr;
    case FontButton:
        return u8g2_font_helvB08_tr;
    case FontKeyboard:
        return u8g2_font_profont11_mr;
    case FontBusy9:
        return u8g2_font_busy9_tr;
    case FontBig:
    case FontBig2x:
        return u8g2_font_born2bsporty2_tn;
    default:
        return u8g2_font_haxrcorp4090_tr;
    }
}

static inline ColorA render_color(Clay_Color color) {
    return (ColorA){.color = color.r, .alpha = color.a};
}

static inline void render_set_pixel_unsafe(Canvas* canvas, int32_t x, int32_t y, ColorA color) {
    uint32_t dst = canvas->data[y * canvas->width + x];
    uint32_t src = color.color;
    uint8_t alpha = color.alpha;
    uint8_t inv_alpha = 255 - alpha;

    uint32_t blended = src * alpha + dst * inv_alpha + 128;
    canvas->data[y * canvas->width + x] = (blended + (blended >> 8)) >> 8;
}

static inline void render_set_pixel(Canvas* canvas, int32_t x, int32_t y, ColorA color) {
    if(x < canvas->scissors_x0 || x >= canvas->scissors_x1 || y < canvas->scissors_y0 || y >= canvas->scissors_y1) {
        return;
    }

    switch(color.alpha) {
    case 0:
        break;
    case 255:
        canvas->data[y * canvas->width + x] = color.color;
        break;
    default:
        render_set_pixel_unsafe(canvas, x, y, color);
        break;
    }
}

static void render_draw_pixel_fg(int32_t x, int32_t y, void* context) {
    RenderTextContext* ctx = context;
    render_set_pixel(ctx->canvas, x, y, ctx->color);
}

static void render_draw_pixel_fg_2x(int32_t x, int32_t y, void* context) {
    RenderTextContext* ctx = context;
    const int32_t x0 = ctx->x + (x - ctx->x) * RENDER_FONT_SCALE_2X;
    const int32_t y0 = ctx->y + (y - ctx->y) * RENDER_FONT_SCALE_2X;
    for(int32_t dy = 0; dy < RENDER_FONT_SCALE_2X; dy++) {
        for(int32_t dx = 0; dx < RENDER_FONT_SCALE_2X; dx++) {
            render_set_pixel(ctx->canvas, x0 + dx, y0 + dy, ctx->color);
        }
    }
}

static inline void render_draw_hline(Canvas* canvas, int32_t x0, int32_t y, int32_t x1, ColorA color) {
    if(y < canvas->scissors_y0 || y >= canvas->scissors_y1) return;
    if(x0 < canvas->scissors_x0 && x1 < canvas->scissors_x0) return;
    if(x0 >= canvas->scissors_x1 && x1 >= canvas->scissors_x1) return;

    if(x0 > x1) M_SWAP(int32_t, x0, x1);
    if(x0 < canvas->scissors_x0) x0 = canvas->scissors_x0;
    if(x1 > canvas->scissors_x1) x1 = canvas->scissors_x1;
    if(x0 > x1) M_SWAP(int32_t, x0, x1);

    switch(color.alpha) {
    case 0:
        break;
    case 255:
        memset(&canvas->data[y * canvas->width + x0], color.color, x1 - x0);
        break;
    default:
        for(int32_t x = x0; x < x1; x++) {
            render_set_pixel_unsafe(canvas, x, y, color);
        }
    }
}

static inline void render_draw_vline(Canvas* canvas, int32_t x, int32_t y0, int32_t y1, ColorA color) {
    if(x < canvas->scissors_x0 || x >= canvas->scissors_x1) return;
    if(y0 < canvas->scissors_y0 && y1 < canvas->scissors_y0) return;
    if(y0 >= canvas->scissors_y1 && y1 >= canvas->scissors_y1) return;

    if(y0 > y1) M_SWAP(int32_t, y0, y1);
    if(y0 < canvas->scissors_y0) y0 = canvas->scissors_y0;
    if(y1 > canvas->scissors_y1) y1 = canvas->scissors_y1;
    if(y0 > y1) M_SWAP(int32_t, y0, y1);

    for(int32_t y = y0; y < y1; y++) {
        switch(color.alpha) {
        case 0:
            break;
        case 255:
            canvas->data[y * canvas->width + x] = color.color;
            break;
        default:
            render_set_pixel_unsafe(canvas, x, y, color);
            break;
        }
    }
}

static inline void render_draw_circle(Canvas* canvas, int32_t xc, int32_t yc, int32_t r, ColorA color) {
    int32_t x = 0;
    int32_t y = r;
    int32_t d = 3 - 2 * r;
    while(x <= y) {
        render_set_pixel(canvas, xc + x, yc + y, color);
        render_set_pixel(canvas, xc - x, yc + y, color);
        render_set_pixel(canvas, xc + x, yc - y, color);
        render_set_pixel(canvas, xc - x, yc - y, color);
        render_set_pixel(canvas, xc + y, yc + x, color);
        render_set_pixel(canvas, xc - y, yc + x, color);
        render_set_pixel(canvas, xc + y, yc - x, color);
        render_set_pixel(canvas, xc - y, yc - x, color);
        if(d < 0) {
            d = d + 4 * x + 6;
        } else {
            d = d + 4 * (x - y) + 10;
            y--;
        }
        x++;
    }
}

static inline void render_draw_circle_filled(Canvas* canvas, int32_t xc, int32_t yc, int32_t r, ColorA color) {
    int32_t x = 0;
    int32_t y = r;
    int32_t d = 3 - 2 * r;
    while(x <= y) {
        render_draw_hline(canvas, xc - x, yc - y, xc + x + 1, color);
        render_draw_hline(canvas, xc - x, yc + y, xc + x + 1, color);
        render_draw_hline(canvas, xc - y, yc - x, xc + y + 1, color);
        render_draw_hline(canvas, xc - y, yc + x, xc + y + 1, color);
        if(d < 0) {
            d = d + 4 * x + 6;
        } else {
            d = d + 4 * (x - y) + 10;
            y--;
        }
        x++;
    }
}

/*
 * Fast-path helpers for 90-degree quadrant arcs (used by rounded rectangles).
 *
 * The original implementation computed atan2f()/fmodf() for every pixel/point,
 * which is very expensive on the MCU (soft-libm calls, ~200-500 cycles each).
 * Since all rounded-rectangle arcs are exact 90-degree quadrants, we can draw
 * them with integer midpoint arithmetic (draw outline) or per-row sqrtf
 * (fill) — producing byte-identical output but at a fraction of the cost.
 */

/** Detect an exact 90-degree quadrant arc. Returns false for any other arc. */
static inline bool render_arc_is_quadrant(float deg_start, float deg_stop, int32_t* quad_out) {
    // Must align to 90-degree boundaries and span exactly 90 degrees
    if(fabsf(fmodf(deg_start, 90.0f)) > 0.001f) return false;
    if(fabsf(fmodf(deg_stop, 90.0f)) > 0.001f) return false;
    float span = fmodf(deg_stop - deg_start + 360.0f, 360.0f);
    if(fabsf(span - 90.0f) > 0.001f) return false;
    // Quadrant: 0=BR (0-90), 1=BL (90-180), 2=TL (180-270), 3=TR (270-360)
    *quad_out = ((int32_t)(deg_start / 90.0f + 0.5f)) % 4;
    return true;
}

/** Draw an arc outline using midpoint circle + direct quadrant point selection. */
static inline void render_draw_arc_quadrant(Canvas* canvas, int32_t xc, int32_t yc, int32_t r, int32_t quad, ColorA color) {
    int32_t x = 0;
    int32_t y = r;
    int32_t d = 3 - 2 * r;
    while(x <= y) {
        switch(quad) {
        case 0: /* BR 0-90 */
            render_set_pixel(canvas, xc + x, yc + y, color);
            render_set_pixel(canvas, xc + y, yc + x, color);
            break;
        case 1: /* BL 90-180 */
            render_set_pixel(canvas, xc - x, yc + y, color);
            render_set_pixel(canvas, xc - y, yc + x, color);
            break;
        case 2: /* TL 180-270 */
            render_set_pixel(canvas, xc - x, yc - y, color);
            render_set_pixel(canvas, xc - y, yc - x, color);
            break;
        default: /* TR 270-360 */
            render_set_pixel(canvas, xc + x, yc - y, color);
            render_set_pixel(canvas, xc + y, yc - x, color);
            break;
        }
        if(d < 0) {
            d = d + 4 * x + 6;
        } else {
            d = d + 4 * (x - y) + 10;
            y--;
        }
        x++;
    }
}

/** Fill a 90-degree quadrant sector using per-row sqrtf (no trig). */
static inline void render_fill_arc_quadrant(Canvas* canvas, int32_t xc, int32_t yc, int32_t r, int32_t quad, ColorA color) {
    const int32_t r2 = r * r;
    for(int32_t y = 0; y <= r; y++) {
        int32_t x_ext = (int32_t)sqrtf((float)(r2 - y * y));
        switch(quad) {
        case 0: /* BR 0-90: x>=0, y>=0 */
            for(int32_t x = 0; x <= x_ext; x++)
                render_set_pixel(canvas, xc + x, yc + y, color);
            break;
        case 1: /* BL 90-180: x<=0, y>=0 */
            for(int32_t x = 0; x <= x_ext; x++)
                render_set_pixel(canvas, xc - x, yc + y, color);
            break;
        case 2: /* TL 180-270: x<=0, y<=0 */
            for(int32_t x = 0; x <= x_ext; x++)
                render_set_pixel(canvas, xc - x, yc - y, color);
            break;
        default: /* TR 270-360: x>=0, y<=0 */
            for(int32_t x = 0; x <= x_ext; x++)
                render_set_pixel(canvas, xc + x, yc - y, color);
            break;
        }
    }
}

static inline void render_draw_arc(Canvas* canvas, int32_t xc, int32_t yc, int32_t r, float deg_start, float deg_stop, ColorA color) {
    // Normalize angles to [0, 360)
    while(deg_start < 0)
        deg_start += 360.0f;
    while(deg_stop < 0)
        deg_stop += 360.0f;
    deg_start = fmodf(deg_start, 360.0f);
    deg_stop = fmodf(deg_stop, 360.0f);

    int32_t quad;
    if(render_arc_is_quadrant(deg_start, deg_stop, &quad)) {
        render_draw_arc_quadrant(canvas, xc, yc, r, quad, color);
        return;
    }

    // General path (arbitrary angles) — kept for full functionality
    int32_t x = 0;
    int32_t y = r;
    int32_t d = 3 - 2 * r;
    while(x <= y) {
        // 8 octant points
        int32_t points[8][2] = {
            {xc + x, yc + y},
            {xc - x, yc + y},
            {xc + x, yc - y},
            {xc - x, yc - y},
            {xc + y, yc + x},
            {xc - y, yc + x},
            {xc + y, yc - x},
            {xc - y, yc - x},
        };

        for(int i = 0; i < 8; i++) {
            float angle = atan2f((float)(points[i][1] - yc), (float)(points[i][0] - xc)) * (180.0f / 3.14159265f);
            if(angle < 0) angle += 360.0f;

            // Check if angle is within arc range
            bool in_range = false;
            if(deg_start < deg_stop) {
                in_range = (angle >= deg_start && angle <= deg_stop);
            } else {
                in_range = (angle >= deg_start || angle <= deg_stop);
            }

            if(in_range) {
                render_set_pixel(canvas, points[i][0], points[i][1], color);
            }
        }

        if(d < 0) {
            d = d + 4 * x + 6;
        } else {
            d = d + 4 * (x - y) + 10;
            y--;
        }
        x++;
    }
}

static inline void render_fill_arc(Canvas* canvas, int32_t xc, int32_t yc, int32_t r, float deg_start, float deg_stop, ColorA color) {
    while(deg_start < 0)
        deg_start += 360.0f;
    while(deg_stop < 0)
        deg_stop += 360.0f;
    deg_start = fmodf(deg_start, 360.0f);
    deg_stop = fmodf(deg_stop, 360.0f);

    int32_t quad;
    if(render_arc_is_quadrant(deg_start, deg_stop, &quad)) {
        render_fill_arc_quadrant(canvas, xc, yc, r, quad, color);
        return;
    }

    // General path (arbitrary angles) — kept for full functionality
    for(int32_t y = -r; y <= r; y++) {
        for(int32_t x = -r; x <= r; x++) {
            int32_t dx = x;
            int32_t dy = y;
            if(dx * dx + dy * dy <= r * r) {
                float angle = atan2f((float)dy, (float)dx) * (180.0f / 3.14159265f);
                if(angle < 0) angle += 360.0f;

                // Check if angle is within arc range
                bool in_range = false;
                if(deg_start < deg_stop) {
                    in_range = (angle >= deg_start && angle <= deg_stop);
                } else {
                    in_range = (angle >= deg_start || angle <= deg_stop);
                }

                if(in_range) {
                    render_set_pixel(canvas, xc + x, yc + y, color);
                }
            }
        }
    }
}

static inline void render_draw_rectangle(Canvas* canvas, int32_t x, int32_t y, int32_t width, int32_t height, ColorA color) {
    render_draw_hline(canvas, x, y, x + width, color);
    render_draw_hline(canvas, x, y + height - 1, x + width, color);
    render_draw_vline(canvas, x, y, y + height, color);
    render_draw_vline(canvas, x + width - 1, y, y + height, color);
}

static inline void render_fill_rectangle(Canvas* canvas, int32_t x, int32_t y, int32_t width, int32_t height, ColorA color) {
    for(int32_t j = y; j < y + height; j++) {
        render_draw_hline(canvas, x, j, x + width, color);
    }
}

void canvas_clear(Canvas* canvas, Color color) {
    if(sizeof(Color) == sizeof(uint8_t)) {
        memset(canvas->data, color, canvas->width * canvas->height);
    } else {
        for(size_t i = 0; i < (canvas->width * canvas->height); i++) {
            canvas->data[i] = color;
        }
    }
}

static float render_clamp_corner_radius(float y_size, float radius) {
    if(radius < 1.0f) {
        return 0.0f;
    }
    if(radius > y_size / 2) {
        return y_size / 2;
    }
    // Trying to draw a 2x2 ellipse seems to result in just a dot, so if
    // there is a corner radius at minimum it must be 2
    return CLAY__MAX(2, radius);
}

void render_draw_line(Canvas* canvas, int32_t x0, int32_t y0, int32_t x1, int32_t y1, ColorA color) {
    // classic bresenham's line algorithm
    int32_t dx = abs(x1 - x0);
    int32_t dy = abs(y1 - y0);
    int32_t sx = (x0 < x1) ? 1 : -1;
    int32_t sy = (y0 < y1) ? 1 : -1;
    int32_t err = dx - dy;

    while(true) {
        render_set_pixel(canvas, x0, y0, color);
        if(x0 == x1 && y0 == y1) break;
        int32_t err2 = err * 2;
        if(err2 > -dy) {
            err -= dy;
            x0 += sx;
        }
        if(err2 < dx) {
            err += dx;
            y0 += sy;
        }
    }
}

void render_fill_round_rectangle(Canvas* canvas, int32_t x, int32_t y, int32_t width, int32_t height, int32_t radius, ColorA color) {
    render_fill_round_rectangle_ext(canvas, x, y, width, height, radius, radius, radius, radius, color);
}

void render_fill_round_rectangle_ext(
    Canvas* canvas,
    int32_t x,
    int32_t y,
    int32_t width,
    int32_t height,
    int32_t radius_top_left,
    int32_t radius_top_right,
    int32_t radius_bottom_right,
    int32_t radius_bottom_left,
    ColorA color) {
    if(color.alpha == 0) {
        return;
    }

    uint32_t r_top_left = render_clamp_corner_radius(height, radius_top_left);
    uint32_t r_top_right = render_clamp_corner_radius(height, radius_top_right);
    uint32_t r_bottom_right = render_clamp_corner_radius(height, radius_bottom_right);
    uint32_t r_bottom_left = render_clamp_corner_radius(height, radius_bottom_left);

    RENDER_DEBUG(TAG, "Rectangle");
    RENDER_DEBUG(TAG, "    [x: %.1f, y: %.1f, w: %.1f, h: %.1f] c%X", x, y, width, height, color);
    RENDER_DEBUG(TAG, "    [%lu, %lu, %lu, %lu]", r_top_left, r_top_right, r_bottom_right, r_bottom_left);

    if(!r_top_left && !r_top_right && !r_bottom_right && !r_bottom_left) {
        render_fill_rectangle(canvas, x, y, width, height, color);
        return;
    }

    {
        render_fill_arc(canvas, x + r_top_left, y + r_top_left, r_top_left, 180.f, 270.f, color);
        render_fill_arc(canvas, x + width - r_top_right - 1, y + r_top_right, r_top_right, 270.0f, 0.0f, color);
        render_fill_arc(canvas, x + width - r_bottom_right - 1, y + height - r_bottom_right - 1, r_bottom_right, 0.f, 90.f, color);
        render_fill_arc(canvas, x + r_bottom_left, y + height - r_bottom_left - 1, r_bottom_left, 90.f, 180.f, color);
    }

    {
        render_fill_rectangle(canvas, x + r_top_left, y, width - r_top_left - r_top_right, MAX(r_top_left, r_top_right), color);

        int32_t bottom_height = MAX(r_bottom_left, r_bottom_right);
        render_fill_rectangle(canvas, x + r_bottom_left, y + height - bottom_height, width - r_bottom_left - r_bottom_right, bottom_height, color);

        int32_t middle_height = height - MIN(r_bottom_right, r_bottom_left) - MIN(r_top_right, r_top_left);
        render_fill_rectangle(
            canvas, x + MIN(r_top_left, r_bottom_left), y + MIN(r_top_right, r_top_left), width - r_bottom_left - r_bottom_right, middle_height, color);

        int32_t left_height = height - r_top_left - r_bottom_left;
        int32_t left_width = MAX(r_top_left, r_bottom_left);
        render_fill_rectangle(canvas, x, y + r_top_left, left_width, left_height, color);

        int32_t right_height = height - r_top_right - r_bottom_right;
        int32_t right_width = MAX(r_top_right, r_bottom_right);
        render_fill_rectangle(canvas, x + width - right_width, y + r_top_right, right_width, right_height, color);
    }
}

void render_draw_round_rectangle(Canvas* canvas, int32_t x, int32_t y, int32_t width, int32_t height, int32_t radius, int32_t border_width, ColorA color) {
    render_draw_round_rectangle_ext(canvas, x, y, width, height, radius, radius, radius, radius, border_width, border_width, border_width, border_width, color);
}

void render_draw_round_rectangle_ext(
    Canvas* canvas,
    int32_t x,
    int32_t y,
    int32_t width,
    int32_t height,
    int32_t radius_top_left,
    int32_t radius_top_right,
    int32_t radius_bottom_right,
    int32_t radius_bottom_left,
    int32_t border_width_top,
    int32_t border_width_right,
    int32_t border_width_bottom,
    int32_t border_width_left,
    ColorA color) {
    if(color.alpha == 0) {
        return;
    }

    uint32_t r_top_left = render_clamp_corner_radius(height, radius_top_left);
    uint32_t r_top_right = render_clamp_corner_radius(height, radius_top_right);
    uint32_t r_bottom_right = render_clamp_corner_radius(height, radius_bottom_right);
    uint32_t r_bottom_left = render_clamp_corner_radius(height, radius_bottom_left);

    RENDER_DEBUG(TAG, "Border");
    RENDER_DEBUG(TAG, "    [x: %.1f, y: %.1f, w: %.1f, h: %.1f] c%X", x, y, width, height, color);
    RENDER_DEBUG(TAG, "    [%lu, %lu, %lu, %lu]", r_top_left, r_top_right, r_bottom_right, r_bottom_left);
    RENDER_DEBUG(TAG, "    [%d, %d, %d, %d]", border_width_top, border_width_right, border_width_bottom, border_width_left);

    if(border_width_top > 0) {
        render_draw_arc(canvas, x + r_top_left, y + r_top_left, r_top_left, 180.f, 270.f, color);
        render_fill_rectangle(canvas, x + r_top_left, y, width - r_top_left - r_top_right, border_width_top, color);
        render_draw_arc(canvas, x + width - r_top_right - 1, y + r_top_right, r_top_right, 270.f, 0.f, color);
    }

    if(border_width_right > 0 && r_top_right + r_bottom_right <= height) {
        render_fill_rectangle(canvas, x + width - border_width_right, y + r_top_right, border_width_right, height - r_top_right - r_bottom_right, color);
    }

    if(border_width_bottom > 0) {
        render_draw_arc(canvas, x + width - r_bottom_right - 1, y + height - r_bottom_right - 1, r_bottom_right, 0.f, 90.f, color);
        render_fill_rectangle(canvas, x + r_bottom_left, y + height - border_width_bottom, width - r_bottom_left - r_bottom_right, border_width_bottom, color);
        render_draw_arc(canvas, x + r_bottom_left, y + height - r_bottom_left - 1, r_bottom_left, 90.f, 180.f, color);
    }

    if(border_width_left > 0 && r_bottom_left + r_top_left < height) {
        render_fill_rectangle(canvas, x, y + r_top_left, border_width_left, height - r_top_left - r_bottom_left, color);
    }
}

static void render_text(Canvas* canvas, Clay_BoundingBox* bb, Clay_TextRenderData* text_data) {
    RENDER_DEBUG(TAG, "Text: '%.*s'", (int)text_data->stringContents.length, text_data->stringContents.chars);
    RENDER_DEBUG(TAG, "    [x: %.1f, y: %.1f, w: %.1f, h: %.1f] c%X", bb->x, bb->y, bb->width, bb->height, render_color(text_data->textColor));
    RENDER_DEBUG(TAG, "    i[d: %d, size: %d, spacing: %d, line: %d]", text_data->fontId, text_data->fontSize, text_data->letterSpacing, text_data->lineHeight);

    RenderTextContext ctx = {
        .canvas = canvas,
        .color = render_color(text_data->textColor),
        .x = bb->x,
        .y = bb->y,
    };

    if(ctx.color.alpha == 0) {
        return;
    }

    furi_check(text_data->fontId < FontMax);

    U8G2FontRender* font_render = &render_font_renderers[text_data->fontId];

    u8g2_font_render_print_multiline(font_render, bb->x, bb->y, text_data->stringContents.chars, text_data->stringContents.length, &ctx);
}

/* Mono1 to Gray8 for 4 pixels: a nibble of source bits, the most significant
 * bit first, becomes 4 bytes stored little endian. */
#define MONO1_NIBBLE(n) ((((n) & 8) ? 0u : 0xFFu) | (((n) & 4) ? 0u : 0xFF00u) | (((n) & 2) ? 0u : 0xFF0000u) | (((n) & 1) ? 0u : 0xFF000000u))

static const uint32_t mono1_nibble[16] = {
    MONO1_NIBBLE(0),
    MONO1_NIBBLE(1),
    MONO1_NIBBLE(2),
    MONO1_NIBBLE(3),
    MONO1_NIBBLE(4),
    MONO1_NIBBLE(5),
    MONO1_NIBBLE(6),
    MONO1_NIBBLE(7),
    MONO1_NIBBLE(8),
    MONO1_NIBBLE(9),
    MONO1_NIBBLE(10),
    MONO1_NIBBLE(11),
    MONO1_NIBBLE(12),
    MONO1_NIBBLE(13),
    MONO1_NIBBLE(14),
    MONO1_NIBBLE(15),
};

// Draw width pixels of one Mono1 row starting at image column sx
static void render_mono1_row(Color* dst, const uint8_t* src, const uint8_t* mask, int32_t sx, int32_t width) {
    int32_t i = 0;
    while(i < width) {
        const uint8_t bits = src[sx >> 3];
        const uint8_t visible = mask ? mask[sx >> 3] : 0xFF;
        // Whole source bytes, 8 pixels at a time
        if((sx & 7) == 0 && width - i >= 8 && (visible == 0xFF || visible == 0x00)) {
            if(visible) {
                memcpy(&dst[i], &mono1_nibble[bits >> 4], 4);
                memcpy(&dst[i + 4], &mono1_nibble[bits & 0x0F], 4);
            }
            i += 8;
            sx += 8;
            continue;
        }
        const uint8_t bit = 0x80 >> (sx & 7);
        if(visible & bit) dst[i] = (bits & bit) ? 0x00 : 0xFF;
        i++;
        sx++;
    }
}

// Rounded to the nearest, exact at both ends
static inline Color render_blend(Color dst, Color src, uint8_t alpha) {
    return (Color)((dst * (255 - alpha) + src * alpha + 127) / 255);
}

static inline bool render_mask_bit(const uint8_t* row, int32_t x) {
    return row[x >> 3] & (0x80 >> (x & 7));
}

void canvas_draw_image(Canvas* canvas, int32_t x, int32_t y, const Image* image, bool mirror_x, uint8_t alpha) {
    furi_check(image);
    if(alpha == 0) {
        return;
    }

    // A non-empty intersection with the scissors lies inside the canvas: no checks below
    const int32_t x0 = MAX(x, canvas->scissors_x0);
    const int32_t y0 = MAX(y, canvas->scissors_y0);
    const int32_t x1 = MIN(x + (int32_t)image->width, canvas->scissors_x1);
    const int32_t y1 = MIN(y + (int32_t)image->height, canvas->scissors_y1);
    if(x0 >= x1 || y0 >= y1) return;

    // Image coordinates of the first drawn pixel
    const int32_t src_x0 = x0 - x;
    const int32_t src_y0 = y0 - y;
    const uint32_t mono1_stride = image_mono1_stride(image->width);
    const bool gray8 = image->format == ImageFormatRawGray8;
    if(!gray8 && image->format != ImageFormatMono1) {
        FURI_LOG_E(TAG, "Unsupported image format: %d", image->format);
        return;
    }

    Color* dst = &canvas->data[y0 * canvas->width + x0];
    const uint8_t* mask = image->mask ? image->mask + src_y0 * mono1_stride : NULL;
    const uint8_t* src = (const uint8_t*)image->data + src_y0 * image_stride(image);

    for(int32_t row = y0; row < y1; row++) {
        if(!mirror_x && alpha == 255) {
            if(!gray8) {
                render_mono1_row(dst, src, mask, src_x0, x1 - x0);
            } else if(!mask) {
                memcpy(dst, src + src_x0, x1 - x0);
            } else {
                for(int32_t i = 0, sx = src_x0; i < x1 - x0; i++, sx++) {
                    if(render_mask_bit(mask, sx)) {
                        dst[i] = src[sx];
                    }
                }
            }
        } else {
            for(int32_t i = 0; i < x1 - x0; i++) {
                const int32_t sx = mirror_x ? (int32_t)image->width - 1 - (src_x0 + i) : src_x0 + i;
                if(mask && !render_mask_bit(mask, sx)) {
                    continue;
                }
                const Color pixel = gray8 ? src[sx] : (render_mask_bit(src, sx) ? 0x00 : 0xFF);
                dst[i] = alpha == 255 ? pixel : render_blend(dst[i], pixel, alpha);
            }
        }
        src += gray8 ? image->width : mono1_stride;
        if(mask) {
            mask += mono1_stride;
        }
        dst += canvas->width;
    }
}

uint32_t canvas_get_render_time(Canvas* canvas) {
    return canvas->render_time_ms;
}

void canvas_request_redraw(Canvas* canvas, uint32_t delay_ms) {
    if(!canvas->redraw_pending || delay_ms < canvas->redraw_delay_ms) {
        canvas->redraw_delay_ms = delay_ms;
    }
    canvas->redraw_pending = true;
}

bool canvas_get_redraw_delay(Canvas* canvas, uint32_t* delay_ms) {
    if(canvas->redraw_pending) {
        *delay_ms = canvas->redraw_delay_ms;
    }
    return canvas->redraw_pending;
}

typedef struct {
    int32_t x0, y0, x1, y1;
} RenderScissors;

static RenderScissors render_scissors_narrow(Canvas* canvas, const Clay_BoundingBox* bb) {
    const RenderScissors saved = {canvas->scissors_x0, canvas->scissors_y0, canvas->scissors_x1, canvas->scissors_y1};
    canvas->scissors_x0 = MAX(canvas->scissors_x0, (int32_t)bb->x);
    canvas->scissors_y0 = MAX(canvas->scissors_y0, (int32_t)bb->y);
    canvas->scissors_x1 = MIN(canvas->scissors_x1, (int32_t)(bb->x + bb->width));
    canvas->scissors_y1 = MIN(canvas->scissors_y1, (int32_t)(bb->y + bb->height));
    return saved;
}

static void render_scissors_restore(Canvas* canvas, const RenderScissors* saved) {
    canvas->scissors_x0 = saved->x0;
    canvas->scissors_y0 = saved->y0;
    canvas->scissors_x1 = saved->x1;
    canvas->scissors_y1 = saved->y1;
}

static void render_image(Canvas* canvas, Clay_BoundingBox* bb, Clay_ImageRenderData* image_data) {
    Image* image = (Image*)image_data->imageData;
    furi_check(image);

    RENDER_DEBUG(TAG, "Image");
    RENDER_DEBUG(TAG, "    [x: %.1f, y: %.1f, w: %.1f, h: %.1f] c%X", bb->x, bb->y, bb->width, bb->height, render_color(image_data->backgroundColor));
    RENDER_DEBUG(TAG, "    [img w: %lu, h: %lu]", image->width, image->height);

    // Unscaled from the box's top left corner: a smaller box crops it
    const RenderScissors saved = render_scissors_narrow(canvas, bb);
    canvas_draw_image(canvas, (int32_t)bb->x, (int32_t)bb->y, image, false, 255);
    render_scissors_restore(canvas, &saved);
}

static void render_custom(Canvas* canvas, Clay_BoundingBox* bb, Clay_CustomRenderData* custom_data) {
    const ClayCustomElement* element = custom_data->customData;
    furi_check(element && element->render);

    RENDER_DEBUG(TAG, "Custom");
    RENDER_DEBUG(TAG, "    [x: %.1f, y: %.1f, w: %.1f, h: %.1f]", bb->x, bb->y, bb->width, bb->height);

    const RenderScissors saved = render_scissors_narrow(canvas, bb);
    element->render(canvas, bb, element->context);
    render_scissors_restore(canvas, &saved);
}

static void render_scissor_start(Canvas* canvas, Clay_BoundingBox* bb) {
    RENDER_DEBUG(TAG, "Scissor start");
    RENDER_DEBUG(TAG, "    [x: %.1f, y: %.1f, w: %.1f, h: %.1f]", bb->x, bb->y, bb->width, bb->height);

    canvas->scissors_x0 = bb->x;
    canvas->scissors_y0 = bb->y;
    canvas->scissors_x1 = bb->x + bb->width;
    canvas->scissors_y1 = bb->y + bb->height;

    // Clamp scissors to canvas dimensions
    if(canvas->scissors_x0 < 0) canvas->scissors_x0 = 0;
    if(canvas->scissors_y0 < 0) canvas->scissors_y0 = 0;
    if(canvas->scissors_x1 > (int32_t)canvas->width) canvas->scissors_x1 = canvas->width;
    if(canvas->scissors_y1 > (int32_t)canvas->height) canvas->scissors_y1 = canvas->height;
}

static void render_scissor_reset(Canvas* canvas) {
    RENDER_DEBUG(TAG, "Scissor reset");
    canvas->scissors_x0 = 0;
    canvas->scissors_y0 = 0;
    canvas->scissors_x1 = canvas->width;
    canvas->scissors_y1 = canvas->height;
}

void clay_render_do_render(Canvas* canvas, Clay_RenderCommandArray* render_commands) {
    canvas->render_time_ms = furi_get_tick();
    canvas->redraw_pending = false;

    for(int i = 0; i < render_commands->length; i++) {
        Clay_RenderCommand* render_command = &render_commands->internalArray[i];
        Clay_BoundingBox bounding_box = render_command->boundingBox;

        switch(render_command->commandType) {
        case CLAY_RENDER_COMMAND_TYPE_NONE:
            break;
        case CLAY_RENDER_COMMAND_TYPE_RECTANGLE:
            Clay_RectangleRenderData* rectangle_data = &render_command->renderData.rectangle;
            render_fill_round_rectangle_ext(
                canvas,
                bounding_box.x,
                bounding_box.y,
                bounding_box.width,
                bounding_box.height,
                rectangle_data->cornerRadius.topLeft,
                rectangle_data->cornerRadius.topRight,
                rectangle_data->cornerRadius.bottomRight,
                rectangle_data->cornerRadius.bottomLeft,
                render_color(rectangle_data->backgroundColor));
            break;
        case CLAY_RENDER_COMMAND_TYPE_BORDER:
            Clay_BorderRenderData* border_data = &render_command->renderData.border;
            render_draw_round_rectangle_ext(
                canvas,
                bounding_box.x,
                bounding_box.y,
                bounding_box.width,
                bounding_box.height,
                border_data->cornerRadius.topLeft,
                border_data->cornerRadius.topRight,
                border_data->cornerRadius.bottomRight,
                border_data->cornerRadius.bottomLeft,
                border_data->width.top,
                border_data->width.right,
                border_data->width.bottom,
                border_data->width.left,
                render_color(border_data->color));
            break;
        case CLAY_RENDER_COMMAND_TYPE_TEXT:
            render_text(canvas, &bounding_box, &render_command->renderData.text);
            break;
        case CLAY_RENDER_COMMAND_TYPE_IMAGE:
            render_image(canvas, &bounding_box, &render_command->renderData.image);
            break;
        case CLAY_RENDER_COMMAND_TYPE_SCISSOR_START:
            render_scissor_start(canvas, &bounding_box);
            break;
        case CLAY_RENDER_COMMAND_TYPE_SCISSOR_END:
            render_scissor_reset(canvas);
            break;
        case CLAY_RENDER_COMMAND_TYPE_CUSTOM:
            render_custom(canvas, &bounding_box, &render_command->renderData.custom);
            break;
        }
    }
}

Clay_Dimensions clay_render_measure_text(Clay_StringSlice text, Clay_TextElementConfig* config, void* userData) {
    UNUSED(userData);
    furi_check(config->fontId < FontMax);
    U8G2FontRender* font_render = &render_font_renderers[config->fontId];

    Clay_Dimensions dimensions = {
        .width = u8g2_font_render_get_string_width_multiline(font_render, text.chars, text.length),
        .height = u8g2_font_render_get_height(font_render),
    };
    if(config->fontId == FontBig2x) {
        dimensions.width *= RENDER_FONT_SCALE_2X;
        dimensions.height *= RENDER_FONT_SCALE_2X;
    }

    return dimensions;
}

void canvas_init(void) {
    for(int i = 0; i < FontMax; i++) {
        const void* font = render_get_font_by_id(i);
        render_font_renderers[i] = u8g2_font_render_init(font, i == FontBig2x ? render_draw_pixel_fg_2x : render_draw_pixel_fg, NULL);
    }
}

static Canvas* canvas_alloc_in_place_internal(void* buffer, size_t width, size_t height, bool allocated_by_malloc) {
    Canvas* canvas = buffer;
    canvas->canary_pre = (uint8_t*)buffer + sizeof(Canvas);
    canvas->data = (Color*)(canvas->canary_pre + sizeof(CANARY_VALUE));
    memset(canvas->data, 0xFF, sizeof(*canvas->data) * width * height);
    canvas->canary_post = (uint8_t*)(canvas->data + width * height);
    // canary_post can be unaligned (data is byte-sized), so access canaries via memcpy
    const uint32_t canary = CANARY_VALUE;
    memcpy(canvas->canary_pre, &canary, sizeof(canary));
    memcpy(canvas->canary_post, &canary, sizeof(canary));
    canvas->width = width;
    canvas->height = height;
    render_scissor_reset(canvas);
    canvas->allocated_by_malloc = allocated_by_malloc;
    canvas->render_time_ms = 0;
    canvas->redraw_delay_ms = 0;
    canvas->redraw_pending = false;

    return canvas;
}

Canvas* canvas_alloc(size_t width, size_t height) {
    void* buffer = malloc(canvas_get_required_buffer_size(width, height));
    return canvas_alloc_in_place_internal(buffer, width, height, true);
}

Canvas* canvas_alloc_in_place(void* buffer, size_t width, size_t height) {
    return canvas_alloc_in_place_internal(buffer, width, height, false);
}

size_t canvas_get_required_buffer_size(size_t width, size_t height) {
    // Canvas + canary_pre + data(WxH) + canary_post
    size_t total_size = sizeof(Canvas) + sizeof(CANARY_VALUE) + (SIZEOF_MEMBER(Canvas, data[0]) * width * height) + sizeof(CANARY_VALUE);
    return total_size;
}

void canvas_free(Canvas* canvas) {
    if(canvas->allocated_by_malloc) {
        free(canvas);
    }
}

Color* canvas_get_data(Canvas* canvas) {
    // canary_post can be unaligned (data is byte-sized), so access canaries via memcpy
    uint32_t canary_pre;
    uint32_t canary_post;
    memcpy(&canary_pre, canvas->canary_pre, sizeof(canary_pre));
    memcpy(&canary_post, canvas->canary_post, sizeof(canary_post));
    furi_check(canary_pre == CANARY_VALUE, "Canvas pre-canary corrupted");
    furi_check(canary_post == CANARY_VALUE, "Canvas post-canary corrupted");

    return canvas->data;
}

size_t canvas_get_width(Canvas* canvas) {
    return canvas->width;
}

size_t canvas_get_height(Canvas* canvas) {
    return canvas->height;
}

Image canvas_to_image(Canvas* canvas) {
    Image image = {
        .width = canvas->width,
        .height = canvas->height,
        .format = ImageFormatRawGray8,
        .data = (uint8_t*)canvas->data,
    };
    return image;
}
