#include "flipbook_i.h"

#include <furi.h>
#include <gui/gui.h>
#include <gui/clay_helper.h>
#include <gui/modules/elements.h>
#include <stdio.h>

#define TAG                    "Flipbook"
#define FLIPBOOK_STAGE_X       (6)
#define FLIPBOOK_STAGE_Y       (25)
#define FLIPBOOK_SCALE         (3)
#define FLIPBOOK_SHEET_VERSION (0x46420100U)

typedef enum {
    FlipbookModeDraw,
    FlipbookModeSheet,
    FlipbookModePlay,
    FlipbookModeDiscard,
    FlipbookModeMax,
} FlipbookMode;

typedef struct {
    Flipbook book;
    FlipbookMode mode;
    bool ghost;
    uint8_t fps;
    uint32_t play_start;
    bool scrubbing;
    uint8_t scrub_index;
    ClayCustomElement surface;
    char frame_text[12];
    char speed_text[12];
} FlipbookModel;

typedef struct {
    View* view;
    FuriThread* thread;
} FlipbookApp;

static const ColorA flipbook_black = {0, 255};
static const ColorA flipbook_grey = {180, 255};
static const ColorA flipbook_light = {226, 255};
static const ColorA flipbook_white = {255, 255};

static void flipbook_draw_frame(const FlipbookFrame* instance, Canvas* canvas, int x, int y, int scale, ColorA color) {
    furi_assert(instance);
    for(int row = 0; row < FLIPBOOK_HEIGHT; row++) {
        for(int col = 0; col < FLIPBOOK_WIDTH; col++) {
            if(flipbook_pixel(instance, col, row)) {
                render_fill_round_rectangle(canvas, x + col * scale, y + row * scale, scale, scale, 0, color);
            }
        }
    }
}

static void flipbook_draw_sheet(const FlipbookModel* instance, Canvas* canvas) {
    furi_assert(instance);
    const FlipbookReel* reel = flipbook_reel(&instance->book);
    // scripts/flipbook.py reads the 32 perforations and all 12 cells from one RPC screenshot.
    const uint32_t strip = FLIPBOOK_SHEET_VERSION | (reel->count << 4) | instance->fps;
    for(int i = 0; i < 32; i++) {
        render_fill_round_rectangle(canvas, 3 + 8 * i, 14, 5, 2, 0, strip & (1U << i) ? flipbook_black : flipbook_light);
    }
    for(int i = 0; i < FLIPBOOK_LIMIT; i++) {
        const int x = 5 + (i % 4) * 64;
        const int y = 20 + (i / 4) * 36;
        render_fill_round_rectangle(canvas, x - 2, y - 2, FLIPBOOK_WIDTH + 4, FLIPBOOK_HEIGHT + 4, 2, i == reel->index ? flipbook_black : flipbook_light);
        if(i < reel->count) {
            render_fill_round_rectangle(canvas, x, y, FLIPBOOK_WIDTH, FLIPBOOK_HEIGHT, 0, flipbook_white);
            flipbook_draw_frame(&reel->frames[i], canvas, x, y, 1, flipbook_black);
        }
    }
}

static void flipbook_draw_editor(const FlipbookModel* instance, Canvas* canvas) {
    furi_assert(instance);
    const FlipbookReel* reel = flipbook_reel(&instance->book);
    for(int i = 0; i < FLIPBOOK_LIMIT; i++) {
        const int x = 75 + 15 * i;
        const ColorA color = i == reel->index ? flipbook_black : i < reel->count ? flipbook_grey : flipbook_light;
        render_fill_round_rectangle(canvas, x, 5, 12, 9, 2, color);
        if(i == reel->index) {
            render_fill_round_rectangle(canvas, x + 3, 16, 6, 2, 0, flipbook_black);
        }
    }
    render_draw_round_rectangle(
        canvas, FLIPBOOK_STAGE_X - 2, FLIPBOOK_STAGE_Y - 2, FLIPBOOK_WIDTH * FLIPBOOK_SCALE + 4, FLIPBOOK_HEIGHT * FLIPBOOK_SCALE + 4, 2, 1, flipbook_black);
    if(instance->ghost && reel->index) {
        flipbook_draw_frame(&reel->frames[reel->index - 1], canvas, FLIPBOOK_STAGE_X, FLIPBOOK_STAGE_Y, FLIPBOOK_SCALE, flipbook_grey);
    }
    flipbook_draw_frame(&reel->frames[reel->index], canvas, FLIPBOOK_STAGE_X, FLIPBOOK_STAGE_Y, FLIPBOOK_SCALE, flipbook_black);
    render_fill_round_rectangle(canvas, 182, 23, 72, 100, 4, flipbook_light);
}

static void flipbook_render(Canvas* canvas, const Clay_BoundingBox* box, void* context) {
    furi_assert(context);
    render_fill_round_rectangle(canvas, box->x, box->y, box->width, box->height, 0, flipbook_white);
    const FlipbookModel* model = context;
    const FlipbookReel* reel = flipbook_reel(&model->book);
    if(model->mode == FlipbookModePlay) {
        const uint32_t elapsed = canvas_get_render_time(canvas) - model->play_start;
        const uint64_t phase = (uint64_t)elapsed * model->fps;
        const size_t index = model->scrubbing ? model->scrub_index : (phase / 1000) % reel->count;
        flipbook_draw_frame(&reel->frames[index], canvas, 17, 8, 4, flipbook_black);
        if(model->scrubbing) {
            for(size_t i = 0; i < reel->count; i++) {
                const int width = 224 / reel->count;
                render_fill_round_rectangle(canvas, 17 + i * width, 139, width - 2, 3, 0, i == index ? flipbook_black : flipbook_grey);
            }
        } else if(reel->count > 1) {
            canvas_request_redraw(canvas, (1000 - phase % 1000 + model->fps - 1) / model->fps);
        }
    } else if(model->mode == FlipbookModeSheet) {
        flipbook_draw_sheet(model, canvas);
    } else if(model->mode == FlipbookModeDraw) {
        flipbook_draw_editor(model, canvas);
    }
}

static void flipbook_text(int x, int y, const char* text, Font font) {
    furi_assert(text);
    CLAY(
        CLAY_IDI(TAG "Text", y * 258 + x),
        {
            .floating =
                {
                    .offset = {x, y},
                    .attachPoints = {.parent = CLAY_ATTACH_POINT_LEFT_TOP, .element = CLAY_ATTACH_POINT_CENTER_TOP},
                    .attachTo = CLAY_ATTACH_TO_ROOT,
                },
        }) {
        CLAY_TEXT(clay_helper_string_from_chars(text), CLAY_TEXT_CONFIG({.fontId = font, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
    }
}

static void flipbook_editor_labels(FlipbookModel* instance) {
    furi_assert(instance);
    const FlipbookReel* reel = flipbook_reel(&instance->book);
    static const char* const tools[] = {"Pen", "Brush", "Eraser"};
    flipbook_text(35, 4, "Flipbook", FontButton);
    flipbook_text(218, 30, "< Frame >", FontBody);
    flipbook_text(218, 42, instance->frame_text, FontButton);
    flipbook_text(218, 64, "Up/Down", FontBody);
    flipbook_text(218, 76, instance->speed_text, FontButton);
    flipbook_text(218, 104, instance->ghost ? "Ghost on" : "Ghost off", FontBody);
    if(!instance->book.can_undo) {
        flipbook_text(90, 60, "Draw on the touchpad", FontButton);
        flipbook_text(90, 77, "New adds a frame", FontBody);
    }
    elements_softkey_button_element(0, tools[instance->book.tool], false, false);
    if(instance->book.can_undo) {
        elements_softkey_button_element(1, instance->book.redo ? "Redo" : "Undo", false, false);
    }
    elements_softkey_button_element(3, reel->count == FLIPBOOK_LIMIT ? "Full" : "New", false, false);
    elements_softkey_button_element(4, "Sheet", false, false);
}

static bool flipbook_layout(void* context) {
    furi_assert(context);
    FlipbookModel* model = context;
    const FlipbookReel* reel = flipbook_reel(&model->book);
    snprintf(model->frame_text, sizeof(model->frame_text), "%02u / %02u", reel->index + 1U, (unsigned)reel->count);
    snprintf(model->speed_text, sizeof(model->speed_text), "%u fps", (unsigned)model->fps);
    CLAY(
        CLAY_APP_ID("Page"),
        {
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
            .custom = {.customData = &model->surface},
        }) {
        if(model->mode == FlipbookModeDraw) {
            flipbook_editor_labels(model);
        } else if(model->mode == FlipbookModeSheet) {
            flipbook_text(39, 1, "USB sheet", FontButton);
            flipbook_text(129, 1, model->frame_text, FontButton);
            flipbook_text(219, 1, model->speed_text, FontButton);
            if(reel->count < FLIPBOOK_LIMIT) {
                elements_softkey_button_element(0, "Copy", false, false);
            }
            elements_softkey_button_element(1, reel->count == 1 ? "Clear" : "Delete", false, false);
            elements_softkey_button_element(3, model->ghost ? "Ghost off" : "Ghost on", false, false);
            elements_softkey_button_element(4, "Edit", false, false);
        } else if(model->mode == FlipbookModeDiscard) {
            flipbook_text(129, 34, "Discard this flipbook?", FontButton);
            flipbook_text(129, 56, "Export the sheet over USB before leaving.", FontBody);
            flipbook_text(129, 88, "Back to edit       OK discard", FontButton);
        }
        if(model->mode == FlipbookModeDraw || model->mode == FlipbookModeSheet) {
            flipbook_text(129, 131, "OK Play", FontButton);
        }
    }
    return false;
}

static bool flipbook_key(FlipbookModel* instance, InputKey key) {
    furi_assert(instance);
    Flipbook* book = &instance->book;
    flipbook_lift(book);
    if(instance->mode == FlipbookModeDiscard) {
        instance->mode = FlipbookModeDraw;
        return key == InputKeyOk;
    }
    if(instance->mode == FlipbookModePlay) {
        instance->scrubbing = false;
        instance->mode = FlipbookModeDraw;
        return false;
    }
    const bool sheet = instance->mode == FlipbookModeSheet;
    switch(key) {
    case InputKeyBack:
        if(!sheet && !book->can_undo) {
            return true;
        }
        instance->mode = sheet ? FlipbookModeDraw : FlipbookModeDiscard;
        break;
    case InputKeyOk:
        instance->play_start = furi_get_tick();
        instance->mode = FlipbookModePlay;
        break;
    case InputKeyLeft:
    case InputKeyRight:
        flipbook_step(book, key == InputKeyRight);
        break;
    case InputKeyUp:
        instance->fps = MIN(instance->fps + 1, FLIPBOOK_FPS_MAX);
        break;
    case InputKeyDown:
        instance->fps = MAX(instance->fps - 1, 1);
        break;
    case InputKey1:
        if(sheet) {
            if(flipbook_reel(book)->count < FLIPBOOK_LIMIT) {
                flipbook_insert(book, true);
                instance->mode = FlipbookModeDraw;
            }
        } else {
            book->tool = (book->tool + 1) % FlipbookToolMax;
        }
        break;
    case InputKey2:
        if(sheet) {
            flipbook_delete(book);
            instance->mode = FlipbookModeDraw;
        } else {
            flipbook_undo(book);
        }
        break;
    case InputKey4:
        if(sheet) {
            instance->ghost = !instance->ghost;
        } else {
            flipbook_insert(book, false);
        }
        break;
    case InputKey5:
        instance->mode = sheet ? FlipbookModeDraw : FlipbookModeSheet;
        break;
    default:
        break;
    }
    return false;
}

static bool flipbook_input(InputEvent* event, void* context) {
    furi_assert(context);
    FlipbookApp* app = context;
    const bool arrow = event->key == InputKeyLeft || event->key == InputKeyRight || event->key == InputKeyUp || event->key == InputKeyDown;
    if(!arrow && event->key != InputKeyBack && event->key != InputKeyOk && event->key != InputKey1 && event->key != InputKey2 && event->key != InputKey4 &&
       event->key != InputKey5) {
        return false;
    }
    if(event->type == InputTypePress || (arrow && event->type == InputTypeRepeat)) {
        bool exit = false;
        with_view_model(app->view, FlipbookModel * model, { exit = flipbook_key(model, event->key); }, true);
        if(exit) {
            furi_thread_signal(app->thread, FuriSignalExit, NULL);
        }
    }
    return true;
}

static int flipbook_coordinate(int value, int resolution, int extent, int percent) {
    furi_assert(resolution > 0);
    // Use the centre of the oval pad so all four corners are reachable.
    const int span = resolution * percent / 100;
    const int delta = value - (resolution - span) / 2;
    return MIN(MAX(delta, 0) * extent / span, extent - 1);
}

static bool flipbook_apply_touch(FlipbookModel* instance, const InputTouchEvent* event) {
    furi_assert(instance);
    furi_assert(event);
    const bool start = event->type == InputTouchTypeStart;
    if(event->type == InputTouchTypeEnd || (unsigned)event->x >= TOUCHPAD_RESOLUTION_X || (unsigned)event->y >= TOUCHPAD_RESOLUTION_Y) {
        flipbook_lift(&instance->book);
        if(instance->scrubbing) {
            // Round up to the first millisecond of the frame under the finger.
            instance->play_start = furi_get_tick() - (instance->scrub_index * 1000U + instance->fps - 1) / instance->fps;
            instance->scrubbing = false;
            return true;
        }
        return false;
    }
    if(!start && event->type != InputTouchTypeMove) {
        return false;
    }
    if(instance->mode == FlipbookModePlay && (start || instance->scrubbing)) {
        const uint8_t count = flipbook_reel(&instance->book)->count;
        instance->scrub_index = flipbook_coordinate(event->x, TOUCHPAD_RESOLUTION_X, count, 70);
        instance->scrubbing = true;
        return true;
    }
    if(instance->mode == FlipbookModeDraw) {
        const int x = flipbook_coordinate(event->x, TOUCHPAD_RESOLUTION_X, FLIPBOOK_WIDTH, 70);
        const int y = flipbook_coordinate(event->y, TOUCHPAD_RESOLUTION_Y, FLIPBOOK_HEIGHT, 60);
        flipbook_stroke(&instance->book, x, y, start);
        return instance->book.drawing;
    }
    return false;
}

static bool flipbook_touch(InputTouchEvent* event, void* context) {
    furi_assert(context);
    FlipbookApp* app = context;
    bool redraw = false;
    with_view_model(app->view, FlipbookModel * model, { redraw = flipbook_apply_touch(model, event); }, redraw);
    return true;
}

int32_t flipbook_app(void* context) {
    UNUSED(context);
    Gui* gui = furi_record_open(RECORD_GUI);
    FuriEventLoop* loop = furi_event_loop_alloc();
    FlipbookApp app = {.view = view_alloc(), .thread = furi_thread_get_current()};
    // Input, layout and the custom render callback all run on the GUI thread.
    view_allocate_model(app.view, ViewModelTypeLockFree, sizeof(FlipbookModel));
    with_view_model(
        app.view,
        FlipbookModel * model,
        {
            flipbook_init(&model->book);
            model->fps = 6;
            model->ghost = true;
            model->surface.render = flipbook_render;
            model->surface.context = model;
        },
        false);
    view_set_layout_callback(app.view, flipbook_layout);
    view_set_input_callback(app.view, flipbook_input, &app);
    view_set_input_touch_callback(app.view, flipbook_touch, &app);
    gui_add_view(gui, app.view, GuiViewPriorityApplication);
    furi_event_loop_run(loop);
    gui_remove_view(gui, app.view);
    view_free(app.view);
    furi_event_loop_free(loop);
    furi_record_close(RECORD_GUI);
    return 0;
}
