#include "battery_scope_i.h"
#include "../desktop_i.h"
#include "../scene.h"
#include <gui/clay_helper.h>
#include <power/power.h>
#include <stdio.h>
#include <string.h>

#define TAG "BatteryScope"

typedef struct {
    BatteryScopeTrace live;
    bool held;
    size_t cursor;

    // Clay renders after releasing the model lock. Only the GUI thread writes the frame.
    BatteryScopeTrace frame;
    size_t mark;
    bool show_cursor;
    ClayCustomElement graph;
    char mode[20];
    char reading[24];
    char low[16];
    char average[16];
    char high[18];
} BatteryScopeModel;

void battery_scope_record(BatteryScopeTrace* instance, uint32_t now_ms, bool known, int16_t current_ma) {
    furi_check(instance);
    const uint32_t steps = (now_ms - instance->bucket_ms) / 1000;
    if(!instance->count || steps >= BATTERY_SCOPE_SAMPLES) {
        // Center the first sample in its second so timer jitter does not shift the trace.
        instance->bucket_ms = now_ms - 500;
        instance->count = 1;
    } else if(steps) {
        const size_t keep = MIN(instance->count, BATTERY_SCOPE_SAMPLES - steps);
        memmove(instance->ma + steps, instance->ma, keep * sizeof(instance->ma[0]));
        for(size_t i = 1; i < steps; i++) {
            instance->ma[i] = BATTERY_SCOPE_GAP;
        }
        instance->count = keep + steps;
        instance->bucket_ms += steps * 1000;
    }
    instance->ma[0] = known ? current_ma : BATTERY_SCOPE_GAP;

    int32_t sum = 0;
    instance->valid = 0;
    for(size_t i = 0; i < instance->count; i++) {
        const int32_t ma = instance->ma[i];
        if(ma == BATTERY_SCOPE_GAP) {
            continue;
        }
        if(!instance->valid || ma < instance->ma[instance->low]) {
            instance->low = i;
        }
        if(!instance->valid || ma > instance->ma[instance->high]) {
            instance->high = i;
        }
        sum += ma;
        instance->valid++;
    }
    instance->average_ma = instance->valid ? sum / (int32_t)instance->valid : 0;
}

static void battery_scope_render(Canvas* canvas, const Clay_BoundingBox* box, void* context) {
    const BatteryScopeModel* model = context;
    furi_assert(model);
    const BatteryScopeTrace* trace = &model->frame;
    const ColorA ink = {0, 255};
    const ColorA grid = {205, 255};
    const ColorA fill = {173, 255};
    const int32_t left = box->x + 3;
    const int32_t right = box->x + box->width - 4;
    const int32_t top = box->y + 3;
    const int32_t middle = box->y + (int32_t)box->height / 2;
    const int32_t bottom = middle + (middle - top);
    render_fill_round_rectangle(canvas, box->x, box->y, box->width, box->height, 4, (ColorA){241, 255});
    for(int32_t i = 0; i < BATTERY_SCOPE_SAMPLES; i += 10) {
        const int32_t x = right - i * (right - left) / (BATTERY_SCOPE_SAMPLES - 1);
        render_draw_line(canvas, x, top, x, bottom, grid);
    }
    render_draw_line(canvas, left, middle, right, middle, (ColorA){106, 255});
    const int32_t peak = trace->valid ? MAX(1, MAX(trace->ma[trace->high], -trace->ma[trace->low])) : 1;
    int32_t prev_x = 0;
    int32_t prev_y = 0;
    int32_t mark_x = 0;
    int32_t mark_y = 0;
    for(size_t i = 0; i < trace->count; i++) {
        const int32_t x = right - (int32_t)i * (right - left) / (BATTERY_SCOPE_SAMPLES - 1);
        if(i == model->mark) {
            mark_x = x;
        }
        if(trace->ma[i] == BATTERY_SCOPE_GAP) {
            continue;
        }
        const int32_t y = middle - trace->ma[i] * (middle - top) / peak;
        if(i == model->mark) {
            mark_y = y;
        }
        render_draw_line(canvas, x, middle, x, y, fill);
        if(i && trace->ma[i - 1] != BATTERY_SCOPE_GAP) {
            render_draw_line(canvas, prev_x, prev_y, x, y, ink);
        } else {
            render_draw_line(canvas, x, y, x, y, ink);
        }
        prev_x = x;
        prev_y = y;
    }
    if(trace->count) {
        if(model->show_cursor) {
            render_draw_line(canvas, mark_x, top, mark_x, bottom, ink);
        }
        if(trace->ma[model->mark] != BATTERY_SCOPE_GAP) {
            render_fill_round_rectangle(canvas, mark_x - 3, mark_y - 3, 7, 7, 3, ink);
            render_fill_round_rectangle(canvas, mark_x - 1, mark_y - 1, 3, 3, 0, (ColorA){255, 255});
        }
    }
}

static void battery_scope_text(Clay_ElementId id, float x, float y, const char* text, Font font, bool right) {
    furi_assert(text);
    CLAY(
        id,
        {
            .floating =
                {
                    .offset = {x, y},
                    .attachPoints = {.element = right ? CLAY_ATTACH_POINT_RIGHT_TOP : CLAY_ATTACH_POINT_LEFT_TOP, .parent = CLAY_ATTACH_POINT_LEFT_TOP},
                    .attachTo = CLAY_ATTACH_TO_ROOT,
                },
        }) {
        CLAY_TEXT(clay_helper_string_from_chars(text), CLAY_TEXT_CONFIG({.fontId = font, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
    }
}

static bool battery_scope_layout(void* context) {
    BatteryScopeModel* model = context;
    furi_assert(model);
    model->mark = model->cursor;
    model->show_cursor = model->held;
    if(!model->held) {
        model->frame = model->live;
    }
    const BatteryScopeTrace* trace = &model->frame;
    if(model->held) {
        snprintf(model->mode, sizeof(model->mode), "HOLD %ds", -(int)model->cursor);
    }
    const int32_t ma = trace->count ? trace->ma[model->cursor] : BATTERY_SCOPE_GAP;
    if(ma != BATTERY_SCOPE_GAP) {
        snprintf(model->reading, sizeof(model->reading), "%s%+d mA", ma > 0 ? "IN " : ma < 0 ? "OUT " : "", (int)ma);
    }
    if(trace->valid) {
        snprintf(model->low, sizeof(model->low), "Low %+d", (int)trace->ma[trace->low]);
        snprintf(model->average, sizeof(model->average), "Avg %+d", (int)trace->average_ma);
        snprintf(model->high, sizeof(model->high), "High %+d", (int)trace->ma[trace->high]);
    }

    CLAY(
        CLAY_APP_ID("Root"),
        {
            .backgroundColor = COLOR_WHITE,
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
        }) {
        battery_scope_text(CLAY_APP_ID("Title"), 8, 15, "Battery Scope", FontButton, false);
        CLAY(
            CLAY_APP_ID("Mode"),
            {
                .layout =
                    {
                        .sizing = {.width = CLAY_SIZING_FIXED(64), .height = CLAY_SIZING_FIXED(15)},
                        .childAlignment = {.x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER},
                    },
                .backgroundColor = model->held ? COLOR_BLACK : (Clay_Color){215, 215, 215, 255},
                .cornerRadius = CLAY_CORNER_RADIUS(3),
                .floating = {.offset = {94, 13}, .attachTo = CLAY_ATTACH_TO_ROOT},
            }) {
            CLAY_TEXT(
                clay_helper_string_from_chars(model->held ? model->mode : "LIVE 60s"),
                CLAY_TEXT_CONFIG({.fontId = FontKeyboard, .textColor = model->held ? COLOR_WHITE : COLOR_BLACK}));
        }
        const char* reading = ma != BATTERY_SCOPE_GAP ? model->reading : trace->count ? "No reading" : "Waiting...";
        battery_scope_text(CLAY_APP_ID("Current"), 250, 15, reading, FontButton, true);
        CLAY(
            CLAY_APP_ID("Graph"),
            {
                .layout = {.sizing = {.width = CLAY_SIZING_FIXED(243), .height = CLAY_SIZING_FIXED(75)}},
                .floating = {.offset = {8, 31}, .attachTo = CLAY_ATTACH_TO_ROOT},
                .custom = {.customData = &model->graph},
            }) {
        }
        battery_scope_text(CLAY_APP_ID("Low"), 8, 110, trace->valid ? model->low : "Low --", FontKeyboard, false);
        battery_scope_text(CLAY_APP_ID("Average"), 96, 110, trace->valid ? model->average : "Avg --", FontKeyboard, false);
        battery_scope_text(CLAY_APP_ID("High"), 250, 110, trace->valid ? model->high : "High --", FontKeyboard, true);
        battery_scope_text(CLAY_APP_ID("Action"), 8, 129, model->held ? "OK Resume" : "OK Hold", FontButton, false);
        battery_scope_text(CLAY_APP_ID("Seek"), 95, 130, "Left/Right Scan", FontBody, false);
        battery_scope_text(CLAY_APP_ID("Peaks"), 250, 130, "Up/Down Peaks", FontBody, true);
    }
    return false;
}

static bool battery_scope_input(InputEvent* event, void* context) {
    Scene* scene = context;
    furi_assert(scene);
    if(event->key == InputKeyBack && event->type == InputTypePress) {
        desktop_send_scene_event(scene_get_data(scene), DesktopSceneEventTypeEnterPowerSettings, scene);
        return true;
    }
    if(event->type != InputTypePress && event->type != InputTypeRepeat) {
        return false;
    }

    bool changed = false;
    with_view_model(
        scene_get_view(scene),
        BatteryScopeModel * model,
        {
            const BatteryScopeTrace* trace = &model->frame;
            if(model->live.count && trace->count) {
                if(event->key == InputKeyOk && event->type == InputTypePress) {
                    model->held = !model->held;
                    model->cursor = 0;
                    changed = true;
                } else if(event->key == InputKeyLeft || event->key == InputKeyRight) {
                    model->held = true;
                    if(event->key == InputKeyLeft && model->cursor + 1 < trace->count) {
                        model->cursor++;
                    } else if(event->key == InputKeyRight && model->cursor) {
                        model->cursor--;
                    }
                    changed = true;
                } else if(trace->valid && (event->key == InputKeyUp || event->key == InputKeyDown)) {
                    model->held = true;
                    model->cursor = event->key == InputKeyUp ? trace->high : trace->low;
                    changed = true;
                }
            }
        },
        changed);
    return changed;
}

static void battery_scope_on_alloc(Scene* scene, void* context) {
    furi_assert(scene);
    scene_set_data(scene, context);
    View* view = scene_get_view(scene);
    view_allocate_model(view, ViewModelTypeLocking, sizeof(BatteryScopeModel));
    with_view_model(
        view,
        BatteryScopeModel * model,
        {
            model->graph.render = battery_scope_render;
            model->graph.context = model;
        },
        false);
    view_set_layout_callback(view, battery_scope_layout);
    view_set_input_callback(view, battery_scope_input, scene);
}

static void battery_scope_on_enter(Scene* scene, void* context) {
    furi_assert(scene);
    UNUSED(context);
    with_view_model(
        scene_get_view(scene),
        BatteryScopeModel * model,
        {
            model->live = (BatteryScopeTrace){0};
            model->held = false;
            model->cursor = 0;
        },
        false);
}

static bool battery_scope_on_event(Scene* scene, uint32_t event, void* data) {
    furi_assert(scene);
    UNUSED(data);
    if(event != DesktopSceneEventTypePowerUpdate) {
        return false;
    }
    Power* power = furi_record_open(RECORD_POWER);
    int16_t ma = 0;
    const bool known = power_get_battery_current(power, &ma);
    furi_record_close(RECORD_POWER);

    bool redraw;
    with_view_model(
        scene_get_view(scene),
        BatteryScopeModel * model,
        {
            battery_scope_record(&model->live, furi_get_tick(), known, ma);
            redraw = !model->held;
        },
        redraw);
    return true;
}

const SceneCallbacks scene_battery_scope_callbacks = {
    .on_alloc = battery_scope_on_alloc,
    .on_enter = battery_scope_on_enter,
    .on_event = battery_scope_on_event,
};
