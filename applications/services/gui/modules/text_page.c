#include "text_page.h"
#include <gui/clay_helper.h>
#include <gui/modules/window.h>

#define TAG "GuiTextPage"

#define ROW_ID(x) CLAY_SIDI(CLAY_STRING("TextPageRow"), x)

/* The window from the mock: always this wide, as tall as its text, centered
 * over the tabs; a taller text scrolls in the tallest window, which stands a
 * little lower and covers them. Pixels from the window's top left corner. */
#define TEXT_PAGE_X           (1 + 5) // The screen is two pixels wider than the mock, which starts at its x 1
#define TEXT_PAGE_WIDTH       244
#define TEXT_PAGE_AREA_HEIGHT 130 // Over the tabs
#define TEXT_PAGE_MAX_HEIGHT  131
#define TEXT_PAGE_TALL_Y      5
#define TEXT_PAGE_TITLE_X     23
#define TEXT_PAGE_TEXT_X      8
#define TEXT_PAGE_TEXT_WIDTH  229
#define TEXT_PAGE_TEXT_Y      25 // The heading's top
#define TEXT_PAGE_BOTTOM      3 // Below the last line, the border included: the text ends above the cut corners

// Rows of the text, from the heading's top
#define TEXT_PAGE_HEADING_HEIGHT 14
#define TEXT_PAGE_LINE_HEIGHT    11
#define TEXT_PAGE_SPAN_GAP       3 // Between a piece of text and an image, ink to ink
#define TEXT_PAGE_IMAGE_TOP      4
#define TEXT_PAGE_IMAGE_BOTTOM   2
#define TEXT_PAGE_IMAGE_TEXT_GAP 8 // From the image to the text beside it

// The scrollbar from 2 pixels above the text to 3 pixels above the bottom edge
#define TEXT_PAGE_SCROLLBAR_TOP    (TEXT_PAGE_TEXT_Y - 2)
#define TEXT_PAGE_SCROLLBAR_BOTTOM 3

// A swipe across the whole touchpad scrolls by this many pixels
#define TEXT_PAGE_TOUCH_SCROLL 192

#define TEXT_PAGE_MAX_ROWS  48
#define TEXT_PAGE_MAX_SPANS 8 // In a line: the spans' IDs count rows by this

typedef enum {
    TextPageRowHeading,
    TextPageRowText,
    TextPageRowSpans,
    TextPageRowImage,
} TextPageRowType;

// A row of the laid out text: a wrapped line, or a block that is one row
typedef struct {
    TextPageRowType type;
    uint16_t y; // From the heading's top
    uint16_t height;
    const char* text;
    uint16_t length;
    const TextPageBlock* block;
} TextPageRow;

struct TextPage {
    View* view;
    InputKey key;
    TextPageCallback callback;
    void* context;
};

typedef struct {
    const TextPageContent* content;
    const Image* icon;
    TextPageRow rows[TEXT_PAGE_MAX_ROWS];
    size_t row_count;
    uint16_t text_height;
    uint16_t height; // The window without its shadow
    int32_t scroll;
    int32_t scroll_max;
    Window window;
    bool touching; // A touch started on the page: a touch that started under it moves nothing
    int32_t touch_y;
    int32_t touch_remainder;
} TextPageModel;

static uint16_t text_page_text_width(const char* text, size_t length, uint16_t font) {
    Clay_TextElementConfig config = {.fontId = font};
    const Clay_StringSlice slice = {.length = length, .chars = text, .baseChars = text};
    return clay_render_measure_text(slice, &config, NULL).width;
}

static void text_page_add_row(TextPageModel* model, TextPageRowType type, uint16_t height, const char* text, size_t length, const TextPageBlock* block) {
    furi_check(model->row_count < TEXT_PAGE_MAX_ROWS);
    model->rows[model->row_count++] = (TextPageRow){
        .type = type,
        .y = model->text_height,
        .height = height,
        .text = text,
        .length = length,
        .block = block,
    };
    model->text_height += height;
}

// Breaks at \n, then greedy by words: as many as fit the width
static void text_page_wrap(TextPageModel* model, const char* text, const TextPageBlock* block) {
    if(!*text) {
        text_page_add_row(model, TextPageRowText, TEXT_PAGE_LINE_HEIGHT, text, 0, block);
        return;
    }
    while(*text) {
        size_t length = 0;
        while(text[length] && text[length] != '\n') {
            size_t next = length;
            while(text[next] == ' ')
                next++;
            while(text[next] && text[next] != ' ' && text[next] != '\n')
                next++;
            if(length && text_page_text_width(text, next, FontBody) > TEXT_PAGE_TEXT_WIDTH) break;
            length = next;
        }
        text_page_add_row(model, TextPageRowText, TEXT_PAGE_LINE_HEIGHT, text, length, block);
        text += length;
        while(*text == ' ')
            text++;
        if(*text == '\n') text++;
    }
}

// The lines beside the image, one per \n
static size_t text_page_line_count(const char* text) {
    size_t count = 0;
    for(; *text; count++) {
        const char* end = strchr(text, '\n');
        text = end ? end + 1 : text + strlen(text);
    }
    return count;
}

static void text_page_lay_out(TextPageModel* model, const TextPageContent* content) {
    model->content = content;
    model->row_count = 0;
    model->text_height = 0;
    model->scroll = 0;
    model->touching = false;

    text_page_add_row(model, TextPageRowHeading, TEXT_PAGE_HEADING_HEIGHT, content->heading, strlen(content->heading), NULL);
    for(size_t i = 0; i < content->block_count; i++) {
        const TextPageBlock* block = &content->blocks[i];
        switch(block->type) {
        case TextPageBlockParagraph:
            text_page_wrap(model, block->text, block);
            break;
        case TextPageBlockLine:
            furi_check(block->span_count <= TEXT_PAGE_MAX_SPANS);
            text_page_add_row(model, TextPageRowSpans, TEXT_PAGE_LINE_HEIGHT, NULL, 0, block);
            break;
        case TextPageBlockImage: {
            const uint16_t text_bottom = block->text_y + text_page_line_count(block->text) * TEXT_PAGE_LINE_HEIGHT;
            const uint16_t height = MAX((uint16_t)block->image->height, text_bottom);
            text_page_add_row(model, TextPageRowImage, TEXT_PAGE_IMAGE_TOP + height + TEXT_PAGE_IMAGE_BOTTOM, NULL, 0, block);
            break;
        }
        }
    }

    const uint16_t full_height = TEXT_PAGE_TEXT_Y + model->text_height + TEXT_PAGE_BOTTOM;
    model->height = MIN(full_height, TEXT_PAGE_MAX_HEIGHT);
    model->scroll_max = full_height - model->height;
}

static void text_page_text(const char* text, size_t length, uint16_t font) {
    CLAY_TEXT(((Clay_String){.length = length, .chars = text}), CLAY_TEXT_CONFIG({.fontId = font, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
}

// An image in the line's flow, raised by its offset
static void text_page_inline_image(size_t row, size_t index, const TextPageSpan* span) {
    CLAY(
        CLAY_SIDI(CLAY_STRING("TextPageSpan"), row * TEXT_PAGE_MAX_SPANS + index),
        {.layout = {.sizing = {.width = CLAY_SIZING_FIXED(span->image->width), .height = CLAY_SIZING_FIXED(TEXT_PAGE_LINE_HEIGHT)}}}) {
        CLAY_AUTO_ID({
            .layout = {.sizing = {.width = CLAY_SIZING_FIXED(span->image->width), .height = CLAY_SIZING_FIXED(span->image->height)}},
            .floating = {.offset = {0, span->image_y}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX, .clipTo = CLAY_CLIP_TO_ATTACHED_PARENT},
            .image = {.imageData = (void*)span->image},
        }){};
    }
}

static void text_page_row(const TextPageRow* row, size_t index) {
    CLAY(
        ROW_ID(index),
        {
            .layout =
                {
                    .sizing = {.width = CLAY_SIZING_FIXED(TEXT_PAGE_TEXT_WIDTH), .height = CLAY_SIZING_FIXED(row->height)},
                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                },
        }) {
        switch(row->type) {
        case TextPageRowHeading:
            text_page_text(row->text, row->length, FontBig);
            break;
        case TextPageRowText:
            text_page_text(row->text, row->length, FontBody);
            break;
        case TextPageRowSpans:
            for(size_t i = 0; i < row->block->span_count; i++) {
                const TextPageSpan* span = &row->block->spans[i];
                if(i) {
                    // A text's width ends with its letter spacing
                    const uint16_t gap = TEXT_PAGE_SPAN_GAP - (row->block->spans[i - 1].image ? 0 : 1);
                    CLAY_AUTO_ID({.layout = {.sizing = {.width = CLAY_SIZING_FIXED(gap)}}}){};
                }
                if(span->image) {
                    text_page_inline_image(index, i, span);
                } else {
                    text_page_text(span->text, strlen(span->text), FontBody);
                }
            }
            break;
        case TextPageRowImage: {
            const Image* image = row->block->image;
            CLAY_AUTO_ID({
                .layout = {.sizing = {.width = CLAY_SIZING_FIXED(image->width), .height = CLAY_SIZING_FIXED(image->height)}},
                .floating =
                    {.offset = {0, TEXT_PAGE_IMAGE_TOP}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX, .clipTo = CLAY_CLIP_TO_ATTACHED_PARENT},
                .image = {.imageData = (void*)image},
            }){};
            const char* text = row->block->text;
            const uint16_t x = image->width + TEXT_PAGE_IMAGE_TEXT_GAP;
            for(uint16_t y = TEXT_PAGE_IMAGE_TOP + row->block->text_y; *text; y += TEXT_PAGE_LINE_HEIGHT) {
                const char* end = strchr(text, '\n');
                const size_t length = end ? (size_t)(end - text) : strlen(text);
                CLAY_AUTO_ID(
                    {.floating = {.offset = {x, y}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX, .clipTo = CLAY_CLIP_TO_ATTACHED_PARENT}}) {
                    text_page_text(text, length, FontBody);
                }
                text += length;
                if(*text) text++;
            }
            break;
        }
        }
    }
}

static bool text_page_layout_callback(void* _model) {
    TextPageModel* model = _model;
    furi_assert(model);
    if(!model->content) return false;

    const uint16_t outer_height = model->height + WINDOW_SHADOW;
    // A window too tall for the space over the tabs covers them
    const float y = outer_height > TEXT_PAGE_AREA_HEIGHT ? TEXT_PAGE_TALL_Y : (TEXT_PAGE_AREA_HEIGHT - outer_height) / 2;
    // Between the header and the bottom border
    const uint16_t view_top = WINDOW_HEADER_BOTTOM;
    const uint16_t view_height = model->height - TEXT_PAGE_BOTTOM - view_top;

    const WindowLayout window = {
        .icon = model->icon,
        .title = model->content->title,
        .title_x = TEXT_PAGE_TITLE_X,
        .layout = {.sizing = {.width = CLAY_SIZING_FIXED(TEXT_PAGE_WIDTH + WINDOW_SHADOW), .height = CLAY_SIZING_FIXED(outer_height)}},
        .offset = {TEXT_PAGE_X, y},
    };
    window_layout_begin(&model->window, &window);
    CLAY(
        CLAY_APP_ID("Text"),
        {
            .layout =
                {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = {.width = CLAY_SIZING_FIXED(TEXT_PAGE_WIDTH - 2), .height = CLAY_SIZING_FIXED(view_height)},
                    .padding = {.left = TEXT_PAGE_TEXT_X - 1},
                },
            .floating = {.offset = {1, view_top}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX},
            .clip = {.vertical = true, .childOffset = {0, -model->scroll}},
        }) {
        // Only the rows in view, after a gap for those above it
        const int32_t top = model->scroll - (TEXT_PAGE_TEXT_Y - view_top);
        size_t first = 0;
        while(first < model->row_count && model->rows[first].y + model->rows[first].height <= top)
            first++;
        CLAY(
            CLAY_APP_ID("TextGap"),
            {.layout = {.sizing = {.height = CLAY_SIZING_FIXED(TEXT_PAGE_TEXT_Y - view_top + (first < model->row_count ? model->rows[first].y : 0))}}}){};
        for(size_t i = first; i < model->row_count && (int32_t)model->rows[i].y < top + view_height; i++) {
            text_page_row(&model->rows[i], i);
        }
    }
    if(model->scroll_max) {
        window_layout_scrollbar(
            &model->window,
            (WindowScroll){.first = model->scroll, .visible = view_height, .total = view_height + model->scroll_max},
            TEXT_PAGE_WIDTH,
            model->height,
            TEXT_PAGE_SCROLLBAR_TOP,
            TEXT_PAGE_SCROLLBAR_BOTTOM);
    }
    window_layout_end();
    return false;
}

static void text_page_scroll_by(TextPage* page, int32_t delta) {
    with_view_model(page->view, TextPageModel * model, { model->scroll = CLAMP(model->scroll + delta, model->scroll_max, 0); }, true);
}

static bool text_page_input_callback(InputEvent* event, void* context) {
    TextPage* page = context;
    if(event->type != InputTypePress && event->type != InputTypeRepeat) return true;
    if(event->key == InputKeyUp) {
        text_page_scroll_by(page, -TEXT_PAGE_LINE_HEIGHT);
    } else if(event->key == InputKeyDown) {
        text_page_scroll_by(page, TEXT_PAGE_LINE_HEIGHT);
    } else if((event->key == InputKeyBack || event->key == page->key) && event->type == InputTypePress) {
        if(page->callback) page->callback(event->key == InputKeyBack ? TextPageExitBack : TextPageExitKey, page->context);
    }
    // The page has all the keys while it is open
    return true;
}

// The text follows the finger
static bool text_page_input_touch_callback(InputTouchEvent* event, void* context) {
    TextPage* page = context;
    int32_t delta = 0;
    with_view_model(
        page->view,
        TextPageModel * model,
        {
            if(event->type == InputTouchTypeStart) {
                model->touching = true;
                model->touch_y = event->y;
                model->touch_remainder = 0;
            } else if(event->type == InputTouchTypeEnd) {
                model->touching = false;
            } else if(event->type == InputTouchTypeMove && model->touching) {
                const int32_t moved = (model->touch_y - event->y) * TEXT_PAGE_TOUCH_SCROLL + model->touch_remainder;
                model->touch_y = event->y;
                delta = moved / TOUCHPAD_RESOLUTION_Y;
                model->touch_remainder = moved % TOUCHPAD_RESOLUTION_Y;
            }
        },
        false);
    if(delta) text_page_scroll_by(page, delta);
    return true;
}

TextPage* text_page_alloc(View* view) {
    furi_check(view);
    TextPage* page = malloc(sizeof(TextPage));
    page->view = view;
    page->key = InputKeyBack; // None but Back

    view_allocate_model(view, ViewModelTypeLocking, sizeof(TextPageModel));
    with_view_model(view, TextPageModel * model, { window_init(&model->window); }, false);
    view_set_layout_callback(view, text_page_layout_callback);
    view_set_input_callback(view, text_page_input_callback, page);
    view_set_input_touch_callback(view, text_page_input_touch_callback, page);
    view_set_transparent(view, true);
    return page;
}

void text_page_free(TextPage* page) {
    furi_check(page);
    view_set_layout_callback(page->view, NULL);
    view_set_input_callback(page->view, NULL, NULL);
    view_set_input_touch_callback(page->view, NULL, NULL);
    view_free_model(page->view);
    free(page);
}

void text_page_set_icon(TextPage* page, const Image* icon) {
    furi_check(page);
    with_view_model(page->view, TextPageModel * model, { model->icon = icon; }, true);
}

void text_page_set_content(TextPage* page, const TextPageContent* content) {
    furi_check(page);
    furi_check(content);
    with_view_model(page->view, TextPageModel * model, { text_page_lay_out(model, content); }, true);
}

void text_page_set_key(TextPage* page, InputKey key) {
    furi_check(page);
    page->key = key;
}

void text_page_set_callback(TextPage* page, TextPageCallback callback, void* context) {
    furi_check(page);
    page->callback = callback;
    page->context = context;
}
