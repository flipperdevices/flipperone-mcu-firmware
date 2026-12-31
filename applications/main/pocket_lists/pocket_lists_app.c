#include "pocket_lists_i.h"

#include <furi.h>
#include <gui/gui.h>
#include <gui/clay_helper.h>
#include <gui/modules/elements.h>
#include <qrcodegen/c/qrcodegen.h>
#include <stdio.h>

#define TAG                     "PocketLists"
#define POCKET_LISTS_ROWS       (5)
#define POCKET_LISTS_QR_VERSION (5)
#define POCKET_LISTS_SAVE_MS    (1500)

typedef enum {
    PocketListsModeBrowse,
    PocketListsModeShare,
    PocketListsModeReset,
    PocketListsModeReadError,
    PocketListsModeWriteError,
    PocketListsModeBusy,
    PocketListsModeMax,
} PocketListsMode;

typedef struct {
    PocketList list;
    uint8_t slot;
    uint8_t selection;
    bool open_only;
    bool can_undo;
    bool dirty;
    PocketListsMode mode;
    uint8_t page;
    uint8_t pages;
    uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(POCKET_LISTS_QR_VERSION)];
} PocketListsScreen;

typedef struct {
    PocketListsScreen pending;
    // Only the GUI writes the snapshot referenced by Clay after layout.
    PocketListsScreen frame;
    ClayCustomElement surface;
    char status[24];
    char count[16];
} PocketListsModel;

typedef struct {
    View* view;
    FuriEventLoop* loop;
    FuriEventLoopTimer* save_timer;
    FuriMessageQueue* keys;
    PocketListsScreen screen;
    uint16_t undo;
    uint16_t saved_done;
} PocketListsApp;

static const ColorA pocket_lists_black = {0, 255};
static const ColorA pocket_lists_white = {255, 255};
static const ColorA pocket_lists_gray = {220, 255};

static void pocket_lists_text(int x, int y, const char* text, Font font, Clay_Color color) {
    furi_assert(text);
    CLAY(
        CLAY_IDI(TAG "Text", y * 258 + x),
        {
            .floating = {.offset = {x, y}, .attachTo = CLAY_ATTACH_TO_ROOT},
        }) {
        CLAY_TEXT(clay_helper_string_from_chars(text), CLAY_TEXT_CONFIG({.fontId = font, .textColor = color, .wrapMode = CLAY_TEXT_WRAP_NONE}));
    }
}

static int pocket_lists_first(const PocketListsScreen* instance, int visible) {
    furi_assert(instance);
    return MAX(0, MIN((int)instance->selection - POCKET_LISTS_ROWS / 2, visible - POCKET_LISTS_ROWS));
}

static void pocket_lists_render(Canvas* canvas, const Clay_BoundingBox* box, void* context) {
    furi_assert(context);
    const PocketListsScreen* screen = context;
    render_fill_round_rectangle(canvas, box->x, box->y, box->width, box->height, 0, pocket_lists_white);
    if(screen->mode == PocketListsModeShare) {
        const int size = qrcodegen_getSize(screen->qr);
        // Leave at least four light modules around the code.
        const int scale = 144 / (size + 8);
        const int offset = (144 - size * scale) / 2;
        for(int y = 0; y < size; y++) {
            for(int x = 0; x < size; x++) {
                if(qrcodegen_getModule(screen->qr, x, y)) {
                    render_fill_round_rectangle(canvas, offset + x * scale, offset + y * scale, scale, scale, 0, pocket_lists_black);
                }
            }
        }
    } else if(screen->mode == PocketListsModeBrowse) {
        uint8_t indices[POCKET_LISTS_CAPACITY];
        const int visible = pocket_lists_visible(&screen->list, screen->open_only, indices);
        const int completed = __builtin_popcount(screen->list.done);
        render_fill_round_rectangle(canvas, 5, 18, 248, 3, 0, pocket_lists_gray);
        if(completed) {
            render_fill_round_rectangle(canvas, 5, 18, 248 * completed / screen->list.count, 3, 0, pocket_lists_black);
        }
        const int first = pocket_lists_first(screen, visible);
        if(visible > POCKET_LISTS_ROWS) {
            const int thumb = 98 * POCKET_LISTS_ROWS / visible;
            const int top = 25 + (98 - thumb) * first / (visible - POCKET_LISTS_ROWS);
            render_fill_round_rectangle(canvas, 251, 25, 3, 98, 0, pocket_lists_gray);
            render_fill_round_rectangle(canvas, 251, top, 3, thumb, 0, pocket_lists_black);
        }
        for(int row = 0; row < POCKET_LISTS_ROWS && first + row < visible; row++) {
            const bool selected = first + row == screen->selection;
            const ColorA ink = selected ? pocket_lists_white : pocket_lists_black;
            const int y = 25 + row * 20;
            if(selected) {
                render_fill_round_rectangle(canvas, 4, y, 243, 18, 3, pocket_lists_black);
            }
            render_draw_round_rectangle(canvas, 10, y + 3, 12, 12, 2, 1, ink);
            if(screen->list.done & (1U << indices[first + row])) {
                render_draw_line(canvas, 12, y + 9, 15, y + 12, ink);
                render_draw_line(canvas, 15, y + 12, 20, y + 6, ink);
            }
        }
    }
}

static void pocket_lists_browse(PocketListsModel* instance) {
    furi_assert(instance);
    const PocketListsScreen* screen = &instance->frame;
    const PocketList* list = &screen->list;
    const int done = __builtin_popcount(list->done);
    snprintf(instance->status, sizeof(instance->status), "< %u/3 >", screen->slot + 1U);
    snprintf(instance->count, sizeof(instance->count), "%d/%u%s", done, (unsigned)list->count, screen->dirty ? "*" : "");
    pocket_lists_text(6, 4, instance->status, FontBody, COLOR_BLACK);
    pocket_lists_text(55, 3, list->title, FontKeyboard, COLOR_BLACK);
    pocket_lists_text(215, 4, instance->count, FontBody, COLOR_BLACK);
    uint8_t indices[POCKET_LISTS_CAPACITY];
    const int visible = pocket_lists_visible(list, screen->open_only, indices);
    const int first = pocket_lists_first(screen, visible);
    if(!visible) {
        pocket_lists_text(91, 57, "All done!", FontButton, COLOR_BLACK);
        pocket_lists_text(62, 76, "Reset to use this list again", FontBody, COLOR_BLACK);
    }
    for(int row = 0; row < POCKET_LISTS_ROWS && first + row < visible; row++) {
        const int index = indices[first + row];
        const bool selected = first + row == screen->selection;
        const Clay_Color ink = selected ? COLOR_WHITE : COLOR_BLACK;
        pocket_lists_text(30, 28 + row * 20, list->items[index], FontKeyboard, ink);
    }
    elements_softkey_button_element(0, screen->open_only ? "Show all" : "To do", false, false);
    if(done) {
        elements_softkey_button_element(1, "Reset", false, false);
    }
    if(visible) {
        const bool checked = list->done & (1U << indices[screen->selection]);
        pocket_lists_text(104, 131, checked ? "OK Untick" : "OK Tick", FontButton, COLOR_BLACK);
    }
    if(screen->can_undo) {
        elements_softkey_button_element(3, "Undo", false, false);
    }
    if(done < list->count) {
        elements_softkey_button_element(4, "Share", false, false);
    }
}

static bool pocket_lists_layout(void* context) {
    furi_assert(context);
    PocketListsModel* model = context;
    model->frame = model->pending;
    const PocketListsScreen* screen = &model->frame;
    CLAY(
        CLAY_APP_ID("Page"),
        {
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
            .custom = {.customData = &model->surface},
        }) {
        if(screen->mode == PocketListsModeBrowse) {
            pocket_lists_browse(model);
        } else if(screen->mode == PocketListsModeShare) {
            snprintf(model->status, sizeof(model->status), "%u / %u", screen->page + 1U, (unsigned)screen->pages);
            pocket_lists_text(149, 14, "Scan to take", FontButton, COLOR_BLACK);
            pocket_lists_text(149, 28, "what's left", FontButton, COLOR_BLACK);
            pocket_lists_text(149, 56, model->status, FontButton, COLOR_BLACK);
            if(screen->pages > 1) {
                pocket_lists_text(149, 74, "< > Change page", FontBody, COLOR_BLACK);
            }
            pocket_lists_text(149, 117, "Back to list", FontBody, COLOR_BLACK);
        } else if(screen->mode == PocketListsModeReset) {
            pocket_lists_text(36, 50, "Uncheck every item?", FontButton, COLOR_BLACK);
            pocket_lists_text(36, 76, "Back cancels     OK resets", FontBody, COLOR_BLACK);
        } else if(screen->mode == PocketListsModeWriteError) {
            pocket_lists_text(36, 50, "Changes not saved", FontButton, COLOR_BLACK);
            pocket_lists_text(36, 76, "OK retries     Back discards", FontBody, COLOR_BLACK);
        } else if(screen->mode == PocketListsModeReadError) {
            pocket_lists_text(36, 50, "Cannot load this list", FontButton, COLOR_BLACK);
            pocket_lists_text(36, 76, "Left/Right switch lists    Back exits", FontBody, COLOR_BLACK);
        } else {
            pocket_lists_text(36, 50, "USB transfer in progress", FontButton, COLOR_BLACK);
            pocket_lists_text(36, 76, "Back to exit", FontBody, COLOR_BLACK);
        }
    }
    return false;
}

static void pocket_lists_refresh(PocketListsApp* instance) {
    furi_assert(instance);
    with_view_model(instance->view, PocketListsModel * model, { model->pending = instance->screen; }, true);
}

static bool pocket_lists_flush(PocketListsApp* instance) {
    furi_assert(instance);
    PocketListsScreen* screen = &instance->screen;
    if(screen->dirty && !pocket_lists_save(&screen->list, screen->slot)) {
        screen->mode = PocketListsModeWriteError;
        return false;
    }
    instance->saved_done = screen->list.done;
    screen->dirty = false;
    return true;
}

static void pocket_lists_save_callback(void* context) {
    furi_assert(context);
    PocketListsApp* app = context;
    // An explicit save may have failed while this callback was already queued.
    if(!app->screen.dirty || app->screen.mode == PocketListsModeWriteError) {
        return;
    }
    pocket_lists_flush(app);
    pocket_lists_refresh(app);
}

static void pocket_lists_open(PocketListsApp* instance, uint8_t slot) {
    furi_assert(instance);
    instance->screen = (PocketListsScreen){.slot = slot};
    if(!pocket_lists_load(&instance->screen.list, slot)) {
        instance->screen.mode = PocketListsModeReadError;
    } else {
        instance->saved_done = instance->screen.list.done;
    }
}

static void pocket_lists_share(PocketListsScreen* instance, size_t page) {
    furi_assert(instance);
    uint8_t data[qrcodegen_BUFFER_LEN_FOR_VERSION(POCKET_LISTS_QR_VERSION)];
    instance->pages = pocket_lists_page(&instance->list, page, (char*)data);
    if(page < instance->pages) {
        const size_t length = strlen((char*)data);
        if(qrcodegen_encodeBinary(data, length, instance->qr, qrcodegen_Ecc_LOW, 1, POCKET_LISTS_QR_VERSION, qrcodegen_Mask_AUTO, true)) {
            instance->page = page;
            instance->mode = PocketListsModeShare;
        } else {
            FURI_LOG_E(TAG, "Cannot encode page %u", (unsigned)page + 1);
        }
    }
}

static void pocket_lists_change(PocketListsApp* instance, uint16_t done, bool undo) {
    furi_assert(instance);
    PocketListsScreen* screen = &instance->screen;
    instance->undo = screen->list.done;
    screen->can_undo = !undo;
    screen->list.done = done;
    screen->dirty = done != instance->saved_done;
    uint8_t indices[POCKET_LISTS_CAPACITY];
    const int count = pocket_lists_visible(&screen->list, screen->open_only, indices);
    if(screen->selection >= count) {
        screen->selection = count ? count - 1 : 0;
    }
    furi_event_loop_timer_start(instance->save_timer, furi_ms_to_ticks(POCKET_LISTS_SAVE_MS));
}

static void pocket_lists_key(PocketListsApp* instance, InputKey key) {
    furi_assert(instance);
    PocketListsScreen* screen = &instance->screen;
    const bool horizontal = key == InputKeyLeft || key == InputKeyRight;
    if(screen->mode == PocketListsModeShare) {
        if(horizontal) {
            const int delta = key == InputKeyRight ? 1 : screen->pages - 1;
            pocket_lists_share(screen, (screen->page + delta) % screen->pages);
        } else if(key == InputKeyBack || key == InputKeyOk || key == InputKey5) {
            screen->mode = PocketListsModeBrowse;
        }
    } else if(screen->mode == PocketListsModeReset) {
        if(key == InputKeyOk) {
            pocket_lists_change(instance, 0, false);
            screen->selection = 0;
        }
        screen->mode = PocketListsModeBrowse;
    } else if(screen->mode == PocketListsModeWriteError) {
        if(key == InputKeyOk && pocket_lists_flush(instance)) {
            screen->mode = PocketListsModeBrowse;
        } else if(key == InputKeyBack) {
            screen->dirty = false;
            furi_event_loop_stop(instance->loop);
        }
    } else if(key == InputKeyBack) {
        if(pocket_lists_flush(instance)) {
            furi_event_loop_stop(instance->loop);
        }
    } else if(horizontal && screen->mode != PocketListsModeBusy) {
        if(pocket_lists_flush(instance)) {
            const int delta = key == InputKeyRight ? 1 : POCKET_LISTS_SLOTS - 1;
            pocket_lists_open(instance, (screen->slot + delta) % POCKET_LISTS_SLOTS);
        }
    } else if(screen->mode == PocketListsModeBrowse) {
        uint8_t indices[POCKET_LISTS_CAPACITY];
        const int count = pocket_lists_visible(&screen->list, screen->open_only, indices);
        if(key == InputKey1) {
            screen->open_only = !screen->open_only;
            screen->selection = 0;
        } else if(key == InputKey2 && screen->list.done) {
            screen->mode = PocketListsModeReset;
        } else if(key == InputKey4 && screen->can_undo) {
            pocket_lists_change(instance, instance->undo, true);
        } else if(key == InputKey5) {
            pocket_lists_share(screen, 0);
        } else if(key == InputKeyOk && count) {
            const uint16_t bit = 1U << indices[screen->selection];
            pocket_lists_change(instance, screen->list.done ^ bit, false);
        } else if(count && (key == InputKeyDown || key == InputKeyUp)) {
            screen->selection = (screen->selection + (key == InputKeyDown ? 1 : count - 1)) % count;
        }
    }
}

static void pocket_lists_dispatch(FuriEventLoopObject* object, void* context) {
    furi_assert(context);
    PocketListsApp* app = context;
    InputKey key;
    if(furi_message_queue_get(object, &key, 0) == FuriStatusOk) {
        pocket_lists_key(app, key);
        pocket_lists_refresh(app);
    }
}

static bool pocket_lists_input(InputEvent* event, void* context) {
    furi_assert(context);
    PocketListsApp* app = context;
    const bool arrow = event->key == InputKeyUp || event->key == InputKeyDown;
    if(!arrow && event->key != InputKeyLeft && event->key != InputKeyRight && event->key != InputKeyOk && event->key != InputKeyBack &&
       event->key != InputKey1 && event->key != InputKey2 && event->key != InputKey4 && event->key != InputKey5) {
        return false;
    }
    if(event->type == InputTypePress || (arrow && event->type == InputTypeRepeat)) {
        furi_message_queue_put(app->keys, &event->key, 0);
    }
    return true;
}

int32_t pocket_lists_app(void* context) {
    UNUSED(context);
    Gui* gui = furi_record_open(RECORD_GUI);
    PocketListsApp* app = malloc(sizeof(PocketListsApp));
    app->loop = furi_event_loop_alloc();
    app->keys = furi_message_queue_alloc(8, sizeof(InputKey));
    app->save_timer = furi_event_loop_timer_alloc(app->loop, pocket_lists_save_callback, FuriEventLoopTimerTypeOnce, app);
    furi_event_loop_subscribe_message_queue(app->loop, app->keys, FuriEventLoopEventIn, pocket_lists_dispatch, app);
    const bool owner = pocket_lists_acquire();
    if(owner) {
        pocket_lists_open(app, 0);
    } else {
        app->screen.mode = PocketListsModeBusy;
    }
    app->view = view_alloc();
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(PocketListsModel));
    with_view_model(
        app->view,
        PocketListsModel * model,
        {
            model->pending = app->screen;
            model->surface.render = pocket_lists_render;
            model->surface.context = &model->frame;
        },
        false);
    view_set_layout_callback(app->view, pocket_lists_layout);
    view_set_input_callback(app->view, pocket_lists_input, app);
    gui_add_view(gui, app->view, GuiViewPriorityApplication);
    furi_event_loop_run(app->loop);
    gui_remove_view(gui, app->view);
    view_free(app->view);
    furi_event_loop_timer_free(app->save_timer);
    furi_event_loop_unsubscribe(app->loop, app->keys);
    furi_message_queue_free(app->keys);
    furi_event_loop_free(app->loop);
    if(owner) {
        if(app->screen.mode != PocketListsModeWriteError) {
            pocket_lists_flush(app);
        }
        pocket_lists_release();
    }
    free(app);
    furi_record_close(RECORD_GUI);
    return 0;
}
