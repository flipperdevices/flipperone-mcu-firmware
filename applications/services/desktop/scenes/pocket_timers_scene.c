#include "../desktop_i.h"
#include "../scene.h"
#include <gui/clay_helper.h>
#include <gui/modules/elements.h>
#include <stdio.h>

#define TAG                     "PocketTimers"
#define POCKET_TIMERS_BAR_WIDTH (71U)

static const Clay_Color pocket_timers_row_color = {0xEA, 0xEA, 0xEA, 0xFF};
static const Clay_Color pocket_timers_track_color = {0xAA, 0xAA, 0xAA, 0xFF};
static const Clay_Color pocket_timers_dark_track_color = {0x55, 0x55, 0x55, 0xFF};

typedef struct {
    PocketTimers timers;
    // Only the GUI writes these. Clay reads them after layout returns.
    char times[POCKET_TIMERS_COUNT][8];
} PocketTimersModel;

static void pocket_timers_text(const char* text, Font font, Clay_Color color) {
    furi_assert(text);
    CLAY_TEXT(clay_helper_string_from_chars(text), CLAY_TEXT_CONFIG({.fontId = font, .textColor = color, .wrapMode = CLAY_TEXT_WRAP_NONE}));
}

static const char* pocket_timers_status(const PocketTimer* instance, bool linked) {
    furi_assert(instance);
    switch(instance->state) {
    case PocketTimerReady:
        return "Ready";
    case PocketTimerRunning:
        if(instance->remaining_ms > instance->duration_ms) {
            return "Start in";
        }
        return linked && pocket_timer_starting(instance) ? "Start now!" : "Running";
    case PocketTimerPaused:
        return instance->remaining_ms > instance->duration_ms ? "On hold" : "Paused";
    case PocketTimerDone:
        return "Done";
    default:
        furi_crash("Invalid timer state");
    }
}

static void pocket_timers_row(PocketTimersModel* instance, size_t index, uint32_t longest) {
    furi_assert(instance);
    const PocketTimer* timer = &instance->timers.slots[index];
    const bool selected = instance->timers.linked ? pocket_timer_starting(timer) : instance->timers.selected == index;
    const Clay_Color ink = selected ? COLOR_WHITE : COLOR_BLACK;
    const uint16_t seconds = pocket_timer_seconds(timer);
    char* time = instance->times[index];
    snprintf(time, sizeof(instance->times[index]), "%02u:%02u", (unsigned)(seconds / 60), (unsigned)(seconds % 60));
    // Right-aligned bars share a finish edge and the same scale.
    const uint32_t duration = MIN(timer->duration_ms, timer->remaining_ms);
    const uint32_t width = (duration * POCKET_TIMERS_BAR_WIDTH + longest - 1) / longest;
    static const char* const names[] = {"A", "B", "C"};

    CLAY(
        CLAY_IDI(TAG "Row", index),
        {
            .layout =
                {
                    .sizing = {.width = CLAY_SIZING_FIXED(242), .height = CLAY_SIZING_FIXED(24)},
                    .padding = {.left = 9, .right = 9},
                    .childAlignment = {.y = CLAY_ALIGN_Y_CENTER},
                },
            .floating = {.offset = {8, 29 + 27 * index}, .attachTo = CLAY_ATTACH_TO_ROOT},
            .backgroundColor = selected ? COLOR_BLACK : pocket_timers_row_color,
            .cornerRadius = CLAY_CORNER_RADIUS(4),
        }) {
        CLAY(CLAY_ID_LOCAL("Name"), {.layout = {.sizing = {.width = CLAY_SIZING_FIXED(23)}}}) {
            pocket_timers_text(names[index], FontButton, ink);
        }
        CLAY(CLAY_ID_LOCAL("State"), {.layout = {.sizing = {.width = CLAY_SIZING_FIXED(60)}}}) {
            pocket_timers_text(pocket_timers_status(timer, instance->timers.linked), FontButton, ink);
        }
        CLAY(
            CLAY_ID_LOCAL("Track"),
            {
                .layout =
                    {
                        .sizing = {.width = CLAY_SIZING_FIXED(POCKET_TIMERS_BAR_WIDTH), .height = CLAY_SIZING_FIXED(5)},
                        .childAlignment = {.x = CLAY_ALIGN_X_RIGHT},
                    },
                .backgroundColor = selected ? pocket_timers_dark_track_color : pocket_timers_track_color,
            }) {
            if(width) {
                CLAY(
                    CLAY_ID_LOCAL("Remaining"),
                    {
                        .layout = {.sizing = {.width = CLAY_SIZING_FIXED(width), .height = CLAY_SIZING_GROW(0)}},
                        .backgroundColor = ink,
                    }) {
                }
            }
        }
        CLAY(
            CLAY_ID_LOCAL("Time"), {.layout = {.sizing = {.width = CLAY_SIZING_GROW(0)}, .padding = {.top = 4}, .childAlignment = {.x = CLAY_ALIGN_X_RIGHT}}}) {
            pocket_timers_text(time, FontBig2x, ink);
        }
    }
}

static bool pocket_timers_layout(void* context) {
    furi_assert(context);
    PocketTimersModel* model = context;
    const PocketTimers* timers = &model->timers;
    const bool can_sync = pocket_timers_can_sync(timers);
    const PocketTimerState state = timers->slots[timers->selected].state;
    const bool editable = state == PocketTimerReady || state == PocketTimerDone;
    const char* action;
    const char* help;
    if(timers->linked) {
        action = state == PocketTimerPaused ? "OK Resume all" : "OK Pause all";
        help = state == PocketTimerPaused ? "Reset all to edit times" : "Back to home    Timers keep running";
    } else {
        action = state == PocketTimerRunning ? "OK Pause" : state == PocketTimerPaused ? "OK Resume" : state == PocketTimerDone ? "OK Repeat" : "OK Start";
        help = editable ? "Up/Down select    Left/Right set time" : "Up/Down select    Back to home";
    }
    const char* hint = timers->linked ? "Finish together" : can_sync ? "Sync all to finish together" : "Independent timers";
    uint32_t longest = 0;
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        longest = MAX(longest, timers->slots[i].duration_ms);
    }

    CLAY(
        CLAY_APP_ID("Panel"),
        {
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
            .backgroundColor = COLOR_WHITE,
        }) {
        CLAY(CLAY_APP_ID("Title"), {.floating = {.offset = {9, 14}, .attachTo = CLAY_ATTACH_TO_ROOT}}) {
            pocket_timers_text("Pocket timers", FontButton, COLOR_BLACK);
        }
        CLAY(
            CLAY_APP_ID("Mode"),
            {
                .floating =
                    {
                        .offset = {-9, 15},
                        .attachPoints = {.element = CLAY_ATTACH_POINT_RIGHT_TOP, .parent = CLAY_ATTACH_POINT_RIGHT_TOP},
                        .attachTo = CLAY_ATTACH_TO_ROOT,
                    },
            }) {
            pocket_timers_text(hint, FontBody, COLOR_BLACK);
        }
        for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
            pocket_timers_row(model, i, longest);
        }
        CLAY(
            CLAY_APP_ID("Help"),
            {
                .floating =
                    {
                        .offset = {0, 113},
                        .attachPoints = {.element = CLAY_ATTACH_POINT_CENTER_TOP, .parent = CLAY_ATTACH_POINT_CENTER_TOP},
                        .attachTo = CLAY_ATTACH_TO_ROOT,
                    },
            }) {
            pocket_timers_text(help, FontBody, COLOR_BLACK);
        }
        if(can_sync) {
            elements_softkey_button_element(0, "Sync all", false, false);
        }
        CLAY(
            CLAY_APP_ID("Toggle"),
            {
                .floating =
                    {
                        .offset = {0, 130},
                        .attachPoints = {.element = CLAY_ATTACH_POINT_CENTER_TOP, .parent = CLAY_ATTACH_POINT_CENTER_TOP},
                        .attachTo = CLAY_ATTACH_TO_ROOT,
                    },
            }) {
            pocket_timers_text(action, FontButton, COLOR_BLACK);
        }
        if(state != PocketTimerReady) {
            elements_softkey_button_element(4, timers->linked ? "Reset all" : "Reset", false, false);
        }
    }
    return false;
}

static bool pocket_timers_input(InputEvent* event, void* context) {
    furi_assert(event);
    furi_assert(context);
    Scene* scene = context;
    Desktop* desktop = scene_get_data(scene);
    const bool repeat = event->type == InputTypeRepeat;
    if(event->type != InputTypePress && !(repeat && (event->key == InputKeyLeft || event->key == InputKeyRight))) {
        return false;
    }
    PocketTimersAction action;
    switch(event->key) {
    case InputKeyUp:
        action = PocketTimersActionPrevious;
        break;
    case InputKeyDown:
        action = PocketTimersActionNext;
        break;
    case InputKeyLeft:
        action = repeat ? PocketTimersActionMinuteLess : PocketTimersActionLess;
        break;
    case InputKeyRight:
        action = repeat ? PocketTimersActionMinuteMore : PocketTimersActionMore;
        break;
    case InputKeyOk:
        action = PocketTimersActionToggle;
        break;
    case InputKey1:
        action = PocketTimersActionSync;
        break;
    case InputKey5:
        action = PocketTimersActionReset;
        break;
    case InputKeyBack:
        desktop_send_scene_event(desktop, DesktopSceneEventTypeReturnToDesktop, scene);
        return true;
    default:
        return false;
    }
    desktop_send_timer_action(desktop, action);
    return true;
}

static void pocket_timers_on_alloc(Scene* scene, void* context) {
    furi_assert(scene);
    View* view = scene_get_view(scene);
    scene_set_data(scene, context);
    view_allocate_model(view, ViewModelTypeLocking, sizeof(PocketTimersModel));
    view_set_layout_callback(view, pocket_timers_layout);
    view_set_input_callback(view, pocket_timers_input, scene);
}

static void pocket_timers_on_enter(Scene* scene, void* app) {
    furi_assert(scene);
    const PocketTimers* timers = desktop_get_timers(app);
    with_view_model(scene_get_view(scene), PocketTimersModel * model, { model->timers = *timers; }, true);
}

static bool pocket_timers_on_event(Scene* scene, uint32_t event, void* data) {
    furi_assert(scene);
    UNUSED(data);
    if(event != DesktopSceneEventTypeTimerAction) {
        return false;
    }
    pocket_timers_on_enter(scene, scene_get_data(scene));
    return true;
}

const SceneCallbacks scene_pocket_timers_callbacks = {
    .on_alloc = pocket_timers_on_alloc,
    .on_enter = pocket_timers_on_enter,
    .on_event = pocket_timers_on_event,
};
