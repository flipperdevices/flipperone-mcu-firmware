#include <assets.h>
#include <gui/gui.h>
#include <gui/clay_helper.h>
#include "../scene.h"
#include <power/power.h>
#include "../desktop_i.h"

#define TAG "Header"

/* Positions from the mock, which starts at the screen's x 1: the charge in
 * percent with its right edge on the battery, the battery in the top right */
#define HEADER_HEIGHT      11
#define HEADER_TEXT_RIGHT  (1 + 238)
#define HEADER_TEXT_Y      2
#define HEADER_BATTERY_X   (1 + 238)
#define HEADER_BATTERY_Y   1
#define HEADER_FILL_X      2
#define HEADER_FILL_Y      2
#define HEADER_FILL_HEIGHT 5
#define HEADER_FILL_STEPS  10 // One pixel each

typedef struct {
    bool charge_known;
    FuriString* charge_text;
    uint8_t fill_width;
} HeaderViewModel;

static bool header_layout(void* _model) {
    furi_assert(_model);
    HeaderViewModel* model = _model;

    CLAY(
        CLAY_APP_ID("Container"),
        {
            .backgroundColor = COLOR_WHITE,
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_FIXED(HEADER_HEIGHT)}},
        }) {
        if(model->charge_known) {
            CLAY(
                CLAY_APP_ID("Charge"),
                {
                    .floating =
                        {
                            .offset = {HEADER_TEXT_RIGHT, HEADER_TEXT_Y},
                            .attachPoints = {.element = CLAY_ATTACH_POINT_RIGHT_TOP, .parent = CLAY_ATTACH_POINT_LEFT_TOP},
                            .attachTo = CLAY_ATTACH_TO_PARENT,
                        },
                }) {
                CLAY_TEXT(
                    clay_helper_string_from(model->charge_text),
                    CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
            }
        }
        const Image* battery = model->charge_known ? &header_battery : &header_battery_unknown;
        CLAY(
            CLAY_APP_ID("Battery"),
            {
                .layout = {.sizing = {.width = CLAY_SIZING_FIXED(battery->width), .height = CLAY_SIZING_FIXED(battery->height)}},
                .floating = {.offset = {HEADER_BATTERY_X, HEADER_BATTERY_Y}, .attachTo = CLAY_ATTACH_TO_PARENT},
                .image = {.imageData = (void*)battery},
            }) {
            if(model->fill_width) {
                CLAY(
                    CLAY_APP_ID("BatteryFill"),
                    {
                        .backgroundColor = COLOR_BLACK,
                        .layout = {.sizing = {.width = CLAY_SIZING_FIXED(model->fill_width), .height = CLAY_SIZING_FIXED(HEADER_FILL_HEIGHT)}},
                        .floating = {.offset = {HEADER_FILL_X, HEADER_FILL_Y}, .attachTo = CLAY_ATTACH_TO_PARENT},
                    }){};
            }
        }
    }
    return false;
}

// The charge read once at start, or none: then the battery is crossed out.
// It does not change, so it is set once, before the header is shown.
static void header_update_battery_state(Scene* scene) {
    uint8_t charge = 0;
    Power* power = furi_record_open(RECORD_POWER);
    const bool known = power_get_battery_charge(power, &charge);
    furi_record_close(RECORD_POWER);

    with_view_model(
        scene_get_view(scene),
        HeaderViewModel * model,
        {
            model->charge_known = known;
            furi_string_printf(model->charge_text, "%u%%", charge);
            // Rounded up, as the mock draws its steps
            model->fill_width = known ? (charge * HEADER_FILL_STEPS + 99) / 100 : 0;
        },
        true);
}

static void header_on_alloc(Scene* scene, void* context) {
    UNUSED(context);

    View* view = scene_get_view(scene);

    view_allocate_model(view, ViewModelTypeLockFree, sizeof(HeaderViewModel));
    view_set_layout_callback(view, header_layout);

    with_view_model(view, HeaderViewModel * model, { model->charge_text = furi_string_alloc(); }, false);
    header_update_battery_state(scene);
}

const SceneCallbacks scene_header_callbacks = {
    .on_alloc = header_on_alloc,
    .on_enter = NULL,
    .on_exit = NULL,
    .on_event = NULL,
};
