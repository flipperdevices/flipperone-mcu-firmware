#include "../desktop_i.h"
#include "../scene.h"
#include <assets.h>
#include <gui/clay_helper.h>
#include <power/power.h>

#define TAG "BatteryInfo"

// Positions from the mock-up, which starts at the screen's x 1
#define BATTERY_INFO_X         1
#define BATTERY_INFO_PATH_X    (BATTERY_INFO_X + 4)
#define BATTERY_INFO_PATH_Y    13
#define BATTERY_INFO_BATTERY_X (BATTERY_INFO_X + 17)
#define BATTERY_INFO_BATTERY_Y 29
#define BATTERY_INFO_HEALTH_X  (BATTERY_INFO_X + 83)
#define BATTERY_INFO_HEALTH_Y  44
#define BATTERY_INFO_BOX_Y     78
#define BATTERY_INFO_LABEL_Y   (-4)
#define BATTERY_INFO_VALUE_Y   15
#define BATTERY_INFO_NOTE_Y    33
#define BATTERY_INFO_NOTE_LINE 9
#define BATTERY_INFO_DEGREE_Y  1

// The battery's layers, from the mock-up
#define BATTERY_INFO_SURFACE_Y  80
#define BATTERY_INFO_LIQUID_Y   86
#define BATTERY_INFO_LEVEL_RISE 78
#define BATTERY_INFO_BOLT_X     15
#define BATTERY_INFO_BOLT_Y     32
#define BATTERY_INFO_UNKNOWN_Y  5 // Below the picture's middle: the body's, under the cap

static const Clay_Color COLOR_PATH = {0x69, 0x69, 0x69, 0xFF};
static const Clay_Color COLOR_NOTE = {0xAA, 0xAA, 0xAA, 0xFF};

typedef enum {
    BatteryInfoBoxCapacity,
    BatteryInfoBoxTemp,
    BatteryInfoBoxCycles,
    BatteryInfoBoxCount,
} BatteryInfoBox;

static const struct {
    float x;
    const Image* frame;
    const char* label;
} battery_info_boxes[BatteryInfoBoxCount] = {
    [BatteryInfoBoxCapacity] = {BATTERY_INFO_X + 83, &battery_info_capacity_box, "Capacity"},
    [BatteryInfoBoxTemp] = {BATTERY_INFO_X + 144, &battery_info_temp_box, "Temp"},
    [BatteryInfoBoxCycles] = {BATTERY_INFO_X + 198, &battery_info_cycles_box, "Cycles"},
};

// The battery's operating range, from the mock-up
static const char* const battery_info_temp_notes[] = {"MIN -25", "MAX +65"};

typedef struct {
    bool charge_known;
    uint8_t charge_percent;
    bool charging;
} BatteryInfoBattery;

typedef struct {
    BatteryInfoBattery battery;
    ClayCustomElement battery_element;
    FuriString* health;
    FuriString* capacity;
    FuriString* design_capacity;
    FuriString* temp;
    FuriString* cycles;
} BatteryInfoModel;

typedef struct {
    Desktop* desktop;
} BatteryInfoData;

static void battery_info_image(Clay_ElementId id, float x, float y, const Image* image) {
    CLAY(
        id,
        {
            .layout = {.sizing = {.width = CLAY_SIZING_FIXED(image->width), .height = CLAY_SIZING_FIXED(image->height)}},
            .floating = {.offset = {x, y}, .attachTo = CLAY_ATTACH_TO_ROOT},
            .image = {.imageData = (void*)image},
        }){};
}

static void battery_info_render_battery(Canvas* canvas, const Clay_BoundingBox* box, void* context) {
    const BatteryInfoBattery* battery = context;
    const int32_t x = box->x;
    const int32_t y = box->y;
    const int32_t rise = battery->charge_percent * BATTERY_INFO_LEVEL_RISE / 100;

    canvas_draw_image(canvas, x, y, &battery_info_empty, false, 0xFF);
    const uint32_t liquid_y = BATTERY_INFO_LIQUID_Y - rise;
    const Image liquid = image_from_row(&battery_info_full, liquid_y);
    canvas_draw_image(canvas, x, y + liquid_y, &liquid, false, 0xFF);
    canvas_draw_image(canvas, x, y + BATTERY_INFO_SURFACE_Y - rise, &battery_info_surface, false, 0xFF);
    // The outline goes last: its cap and bottom hide the surface at both ends
    canvas_draw_image(canvas, x, y, &battery_info_front, false, 0xFF);
    // The question mark stands in for the bolt too
    if(battery->charging && battery->charge_known) {
        canvas_draw_image(canvas, x + BATTERY_INFO_BOLT_X, y + BATTERY_INFO_BOLT_Y, &battery_info_bolt, false, 0xFF);
    }
}

static void battery_info_text(Clay_String text, uint16_t font, Clay_Color color) {
    CLAY_TEXT(text, CLAY_TEXT_CONFIG({.fontId = font, .textColor = color, .wrapMode = CLAY_TEXT_WRAP_NONE}));
}

#define BATTERY_INFO_ROW(id, box, y)                                                                                                                \
    CLAY(                                                                                                                                           \
        id,                                                                                                                                         \
        {                                                                                                                                           \
            .layout = {.sizing = {.width = CLAY_SIZING_FIXED(battery_info_boxes[box].frame->width)}, .childAlignment = {.x = CLAY_ALIGN_X_CENTER}}, \
            .floating = {.offset = {battery_info_boxes[box].x, BATTERY_INFO_BOX_Y + (y)}, .attachTo = CLAY_ATTACH_TO_ROOT},                         \
        })

static void battery_info_box(BatteryInfoBox box, FuriString* value, FuriString* note) {
    battery_info_image(CLAY_IDI("BatteryInfoBox", box), battery_info_boxes[box].x, BATTERY_INFO_BOX_Y, battery_info_boxes[box].frame);
    BATTERY_INFO_ROW(CLAY_IDI("BatteryInfoLabel", box), box, BATTERY_INFO_LABEL_Y) {
        battery_info_text(clay_helper_string_from_chars(battery_info_boxes[box].label), FontBody, COLOR_BLACK);
    }
    if(value) {
        BATTERY_INFO_ROW(CLAY_IDI("BatteryInfoValue", box), box, BATTERY_INFO_VALUE_Y) {
            battery_info_text(clay_helper_string_from(value), FontButton, COLOR_BLACK);
        }
    }
    if(note) {
        BATTERY_INFO_ROW(CLAY_IDI("BatteryInfoNote", box), box, BATTERY_INFO_NOTE_Y) {
            battery_info_text(clay_helper_string_from(note), FontBody, COLOR_NOTE);
        }
    }
}

static void battery_info_temp(BatteryInfoModel* model) {
    battery_info_box(BatteryInfoBoxTemp, NULL, NULL);
    BATTERY_INFO_ROW(CLAY_ID("BatteryInfoTempValue"), BatteryInfoBoxTemp, BATTERY_INFO_VALUE_Y) {
        battery_info_text(clay_helper_string_from(model->temp), FontButton, COLOR_BLACK);
        CLAY(
            CLAY_ID("BatteryInfoDegree"),
            {
                .layout =
                    {.sizing = {.width = CLAY_SIZING_FIXED(battery_info_degree.width + 2), .height = CLAY_SIZING_FIXED(battery_info_degree.height)},
                     .padding = {.left = 1, .top = BATTERY_INFO_DEGREE_Y}},
            }) {
            CLAY(
                CLAY_ID("BatteryInfoDegreeImage"),
                {
                    .layout = {.sizing = {.width = CLAY_SIZING_FIXED(battery_info_degree.width), .height = CLAY_SIZING_FIXED(battery_info_degree.height)}},
                    .image = {.imageData = (void*)&battery_info_degree},
                }){};
        }
        battery_info_text(CLAY_STRING("C"), FontButton, COLOR_BLACK);
    }
    for(size_t i = 0; i < COUNT_OF(battery_info_temp_notes); i++) {
        BATTERY_INFO_ROW(
            CLAY_IDI("BatteryInfoTempNote", i), BatteryInfoBoxTemp, BATTERY_INFO_NOTE_Y - BATTERY_INFO_NOTE_LINE / 2 + i * BATTERY_INFO_NOTE_LINE) {
            battery_info_text(clay_helper_string_from_chars(battery_info_temp_notes[i]), FontBody, COLOR_NOTE);
        }
    }
}

static bool battery_info_layout(void* _model) {
    BatteryInfoModel* model = _model;
    furi_assert(model);

    CLAY(
        CLAY_APP_ID("Root"),
        {
            .backgroundColor = COLOR_WHITE,
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
        }) {
        CLAY(CLAY_APP_ID("Path"), {.floating = {.offset = {BATTERY_INFO_PATH_X, BATTERY_INFO_PATH_Y}, .attachTo = CLAY_ATTACH_TO_ROOT}}) {
            battery_info_text(CLAY_STRING("> Settings > Power > Battery Info"), FontBody, COLOR_PATH);
        }
        CLAY(
            CLAY_APP_ID("Battery"),
            {
                .layout = {.sizing = {.width = CLAY_SIZING_FIXED(battery_info_full.width), .height = CLAY_SIZING_FIXED(battery_info_full.height)}},
                .floating = {.offset = {BATTERY_INFO_BATTERY_X, BATTERY_INFO_BATTERY_Y}, .attachTo = CLAY_ATTACH_TO_ROOT},
                .custom = {.customData = &model->battery_element},
            }) {
            if(!model->battery.charge_known) {
                CLAY(
                    CLAY_APP_ID("BatteryUnknown"),
                    {.floating = {
                         .offset = {0, BATTERY_INFO_UNKNOWN_Y},
                         .attachPoints = {.element = CLAY_ATTACH_POINT_CENTER_CENTER, .parent = CLAY_ATTACH_POINT_CENTER_CENTER},
                         .attachTo = CLAY_ATTACH_TO_PARENT}}) {
                    battery_info_text(CLAY_STRING("?"), FontBig2x, COLOR_BLACK);
                }
            }
        }
        CLAY(CLAY_APP_ID("Health"), {.floating = {.offset = {BATTERY_INFO_HEALTH_X, BATTERY_INFO_HEALTH_Y}, .attachTo = CLAY_ATTACH_TO_ROOT}}) {
            battery_info_text(clay_helper_string_from(model->health), FontBig2x, COLOR_BLACK);
        }
        battery_info_box(BatteryInfoBoxCapacity, model->capacity, model->design_capacity);
        battery_info_temp(model);
        battery_info_box(BatteryInfoBoxCycles, model->cycles, NULL);
    }
    return false;
}

static bool battery_info_input(InputEvent* event, void* context) {
    Scene* scene = context;
    BatteryInfoData* data = scene_get_data(scene);
    if(event->key == InputKeyBack && event->type == InputTypePress) {
        desktop_send_scene_event(data->desktop, DesktopSceneEventTypeEnterPowerSettings, scene);
        return true;
    }
    return false;
}

static void battery_info_on_alloc(Scene* scene, void* context) {
    BatteryInfoData* data = malloc(sizeof(BatteryInfoData));
    data->desktop = context;
    scene_set_data(scene, data);

    View* view = scene_get_view(scene);
    view_allocate_model(view, ViewModelTypeLocking, sizeof(BatteryInfoModel));
    with_view_model(
        view,
        BatteryInfoModel * model,
        {
            model->battery_element.render = battery_info_render_battery;
            model->battery_element.context = &model->battery;
            model->health = furi_string_alloc();
            model->capacity = furi_string_alloc();
            model->design_capacity = furi_string_alloc();
            model->temp = furi_string_alloc();
            model->cycles = furi_string_alloc();
        },
        false);
    view_set_layout_callback(view, battery_info_layout);
    view_set_input_callback(view, battery_info_input, scene);
}

static void battery_info_update_battery(Scene* scene) {
    // The header's charge, not a fresh gauge read, so the page agrees with it
    uint8_t charge = 0;
    Power* power = furi_record_open(RECORD_POWER);
    const bool charge_known = power_get_battery_charge(power, &charge);
    PowerChargeState charge_state = PowerChargeStateDischarging;
    const bool charging = power_get_charge_state(power, &charge_state) && charge_state == PowerChargeStateCharging;
    furi_record_close(RECORD_POWER);

    with_view_model(
        scene_get_view(scene),
        BatteryInfoModel * model,
        {
            model->battery.charge_known = charge_known;
            model->battery.charge_percent = MIN(charge, 100);
            model->battery.charging = charging;
        },
        true);
}

static bool battery_info_on_event(Scene* scene, uint32_t event, void* data) {
    UNUSED(data);
    if(event != DesktopSceneEventTypeBatteryUpdate) {
        return false;
    }
    battery_info_update_battery(scene);
    return true;
}

static void battery_info_on_enter(Scene* scene, void* context) {
    UNUSED(context);
    uint8_t health = 0;
    uint16_t capacity = 0, design_capacity = 0, cycles = 0;
    float temp = 0;
    // Settings show only with the host off: the shared I2C bus is free
    Power* power = furi_record_open(RECORD_POWER);
    const bool health_known = power_bq28z620_get_state_of_health(power, &health);
    const bool capacity_known = power_bq28z620_get_full_charge_capacity(power, &capacity);
    const bool design_capacity_known = power_bq28z620_get_design_capacity(power, &design_capacity);
    const bool temp_known = power_bq28z620_get_temperature(power, &temp);
    const bool cycles_known = power_bq28z620_get_cycle_count(power, &cycles);
    furi_record_close(RECORD_POWER);

    with_view_model(
        scene_get_view(scene),
        BatteryInfoModel * model,
        {
            if(health_known) {
                furi_string_printf(model->health, "Health: %u%%", health);
            } else {
                furi_string_set(model->health, "Health: -");
            }
            if(capacity_known) {
                furi_string_printf(model->capacity, "%u mAh", capacity);
            } else {
                furi_string_set(model->capacity, "- mAh");
            }
            if(design_capacity_known) {
                furi_string_printf(model->design_capacity, "/ %u", design_capacity);
            } else {
                furi_string_set(model->design_capacity, "/ -");
            }
            if(temp_known) {
                furi_string_printf(model->temp, "%d", (int)(temp + (temp < 0 ? -0.5f : 0.5f)));
            } else {
                furi_string_set(model->temp, "-");
            }
            if(cycles_known) {
                furi_string_printf(model->cycles, "%u", cycles);
            } else {
                furi_string_set(model->cycles, "-");
            }
        },
        true);
    battery_info_update_battery(scene);
}

const SceneCallbacks scene_battery_info_callbacks = {
    .on_alloc = battery_info_on_alloc,
    .on_enter = battery_info_on_enter,
    .on_exit = NULL,
    .on_event = battery_info_on_event,
};
