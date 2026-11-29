#include "confirm.h"
#include <gui/clay_helper.h>
#include <gui/modules/window.h>

#define TAG "GuiConfirm"

/* The window from the mock, in pixels from its top left corner: this wide, as
 * tall as its lines, centered on the screen. The title in the header, the
 * lines centered below it, then the two buttons. */
#define CONFIRM_WIDTH          183
#define CONFIRM_TITLE_X        5
#define CONFIRM_TITLE_Y        7
#define CONFIRM_LINES_X        6
#define CONFIRM_LINES_WIDTH    171
#define CONFIRM_LINES_Y        28 // The first line's top
#define CONFIRM_LINE_HEIGHT    11
#define CONFIRM_LINE_Y         2 // The text's top in its line
#define CONFIRM_BOLD_LINE_Y    1
#define CONFIRM_BUTTONS_GAP    7 // From the last line to the buttons
#define CONFIRM_BUTTON_X       12 // Cancel; Continue follows it
#define CONFIRM_BUTTON_STEP    77
#define CONFIRM_BUTTON_WIDTH   73
#define CONFIRM_BUTTON_HEIGHT  17
#define CONFIRM_BUTTON_LABEL_Y 4
#define CONFIRM_BOTTOM         6 // Below the buttons, the border included

struct Confirm {
    View* view;
    ConfirmCallback callback;
    void* context;
};

typedef struct {
    const ConfirmContent* content;
    bool continue_chosen;
    Window window;
    ClayCustomElement selector;
} ConfirmModel;

static void confirm_text(const char* text, uint16_t font) {
    CLAY_TEXT(clay_helper_string_from_chars(text), CLAY_TEXT_CONFIG({.fontId = font, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
}

static uint16_t confirm_buttons_y(const ConfirmContent* content) {
    return CONFIRM_LINES_Y + content->line_count * CONFIRM_LINE_HEIGHT + CONFIRM_BUTTONS_GAP;
}

static void confirm_button(ConfirmModel* model, size_t index, const char* label, bool chosen) {
    CLAY(
        CLAY_IDI("ConfirmButton", index),
        {
            .layout =
                {
                    .sizing = {.width = CLAY_SIZING_FIXED(CONFIRM_BUTTON_WIDTH), .height = CLAY_SIZING_FIXED(CONFIRM_BUTTON_HEIGHT)},
                    .childAlignment = {.x = CLAY_ALIGN_X_CENTER},
                    // An unchosen label a pixel left, as the mock places it
                    .padding = {.top = CONFIRM_BUTTON_LABEL_Y, .right = chosen ? 0 : 2},
                },
            .floating =
                {
                    .offset = {CONFIRM_BUTTON_X + index * CONFIRM_BUTTON_STEP, confirm_buttons_y(model->content)},
                    .attachTo = CLAY_ATTACH_TO_PARENT,
                    .zIndex = WINDOW_Z_INDEX,
                },
        }) {
        confirm_text(label, chosen ? FontButton : FontBody);
        if(chosen) {
            CLAY(
                CLAY_ID("ConfirmSelector"),
                {
                    .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
                    .floating = {.attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX + 1},
                    .custom = {.customData = &model->selector},
                }){};
        }
    }
}

static bool confirm_layout_callback(void* _model) {
    ConfirmModel* model = _model;
    furi_assert(model);
    const ConfirmContent* content = model->content;
    if(!content) return false;

    const uint16_t height = confirm_buttons_y(content) + CONFIRM_BUTTON_HEIGHT + CONFIRM_BOTTOM;
    // Centered without its shadow, on whole pixels of the screen with even sides
    const float x = (WINDOW_SHADOW - CONFIRM_WIDTH % 2) / 2.0f;
    const float y = (WINDOW_SHADOW - height % 2) / 2.0f;

    const WindowLayout window = {
        .layout = {.sizing = {.width = CLAY_SIZING_FIXED(CONFIRM_WIDTH + WINDOW_SHADOW), .height = CLAY_SIZING_FIXED(height + WINDOW_SHADOW)}},
        .offset = {x, y},
        .attach_points = {.element = CLAY_ATTACH_POINT_CENTER_CENTER, .parent = CLAY_ATTACH_POINT_CENTER_CENTER},
    };
    window_layout_begin(&model->window, &window);
    // The title in the bold font: not the window's own
    CLAY(CLAY_APP_ID("Title"), {.floating = {.offset = {CONFIRM_TITLE_X, CONFIRM_TITLE_Y}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX}}) {
        confirm_text(content->title, FontBig);
    }
    for(size_t i = 0; i < content->line_count; i++) {
        const ConfirmLine* line = &content->lines[i];
        CLAY(
            CLAY_IDI("ConfirmLine", i),
            {
                .layout = {.sizing = {.width = CLAY_SIZING_FIXED(CONFIRM_LINES_WIDTH)}, .childAlignment = {.x = CLAY_ALIGN_X_CENTER}},
                .floating =
                    {
                        .offset = {CONFIRM_LINES_X, CONFIRM_LINES_Y + i * CONFIRM_LINE_HEIGHT + (line->bold ? CONFIRM_BOLD_LINE_Y : CONFIRM_LINE_Y)},
                        .attachTo = CLAY_ATTACH_TO_PARENT,
                        .zIndex = WINDOW_Z_INDEX,
                    },
            }) {
            confirm_text(line->text, line->bold ? FontButton : FontBody);
        }
    }
    confirm_button(model, 0, "Cancel", !model->continue_chosen);
    confirm_button(model, 1, "Continue", model->continue_chosen);
    window_layout_end();
    return false;
}

static bool confirm_input_callback(InputEvent* event, void* context) {
    Confirm* confirm = context;
    if(event->type != InputTypePress) return true;
    if(event->key == InputKeyLeft || event->key == InputKeyRight) {
        with_view_model(confirm->view, ConfirmModel * model, { model->continue_chosen = event->key == InputKeyRight; }, true);
    } else if(event->key == InputKeyOk || event->key == InputKeyBack) {
        bool confirmed = false;
        if(event->key == InputKeyOk) {
            with_view_model(confirm->view, ConfirmModel * model, { confirmed = model->continue_chosen; }, false);
        }
        if(confirm->callback) confirm->callback(confirmed, confirm->context);
    }
    // The window has all the keys while it is open
    return true;
}

Confirm* confirm_alloc(View* view) {
    furi_check(view);
    Confirm* confirm = malloc(sizeof(Confirm));
    confirm->view = view;

    view_allocate_model(view, ViewModelTypeLocking, sizeof(ConfirmModel));
    with_view_model(
        view,
        ConfirmModel * model,
        {
            window_init(&model->window);
            model->selector.render = window_render_selector;
        },
        false);
    view_set_layout_callback(view, confirm_layout_callback);
    view_set_input_callback(view, confirm_input_callback, confirm);
    view_set_transparent(view, true);
    return confirm;
}

void confirm_free(Confirm* confirm) {
    furi_check(confirm);
    view_set_layout_callback(confirm->view, NULL);
    view_set_input_callback(confirm->view, NULL, NULL);
    view_free_model(confirm->view);
    free(confirm);
}

void confirm_set_content(Confirm* confirm, const ConfirmContent* content) {
    furi_check(confirm);
    furi_check(content);
    with_view_model(
        confirm->view,
        ConfirmModel * model,
        {
            model->content = content;
            model->continue_chosen = false;
        },
        true);
}

void confirm_set_callback(Confirm* confirm, ConfirmCallback callback, void* context) {
    furi_check(confirm);
    confirm->callback = callback;
    confirm->context = context;
}
