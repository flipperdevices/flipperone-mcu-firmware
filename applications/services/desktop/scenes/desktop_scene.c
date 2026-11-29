#include <assets.h>
#include <gui/gui.h>
#include <gui/clay_helper.h>
#include <gui/modules/elements.h>
#include <gui/modules/parallax.h>
#include <version.h>
#include <furi_hal_flash.h>
#include <power/power.h>
#include "../scene.h"
#include "../desktop_i.h"

#define TAG "Desktop"

/* Home screen: an underwater scene in the artist's coordinates, centred on the
 * 258 px display and lifted by HOME_SCENE_Y. Layers are drawn bottom to top.
 * The scene stands still for now: its speed is meant to follow charging. */
#define HOME_SCENE_WIDTH 256
#define HOME_SCENE_X     1
#define HOME_SCENE_Y     -2

static const Image* const home_bg_frames[] = {&home_bg};
static const Image* const home_ship_frames[] = {&home_ship};
static const Image* const home_fishr_frames[] = {&home_fishr1, &home_fishr2};
static const Image* const home_fishl_frames[] = {&home_fishl1, &home_fishl2};
static const Image* const home_ground_frames[] = {&home_ground};
static const Image* const home_water_top_frames[] = {&home_water_top};
static const Image* const home_foliage_frames[] = {&home_foliage_1, &home_foliage_2};

/* The fish wrap with the width of their wider frame, so the 34 px one does not jitter */
#define HOME_FISH_WIDTH 35

/* The sleeping dolphin: 14 composite frames on the artist's 113 px canvas,
 * three body poses bobbing by a pixel and bubbles rising from the blowhole
 * (right) and the tail (left) that fade as they go. The canvas sits at scene
 * (71, 39), which puts sleepd_1 at (71, 43) as in the scene layout. */
#define HOME_DOLPHIN_X     71
#define HOME_DOLPHIN_Y     39
#define HOME_DOLPHIN_WIDTH 113
#define HOME_DOLPHIN_FPS   2

#define DOLPHIN_1                {.image = &sleepd_1, .x = 0, .y = 4, .alpha = 255}
#define DOLPHIN_2                {.image = &sleepd_2, .x = 1, .y = 5, .alpha = 255}
#define DOLPHIN_3                {.image = &sleepd_3, .x = 1, .y = 6, .alpha = 255}
#define BUBBLE(img, bx, by, pct) {.image = &img, .x = bx, .y = by, .alpha = (uint8_t)((pct) * 255 / 100)}

static const ParallaxSprite home_dolphin_f1[] = {DOLPHIN_1};
static const ParallaxSprite home_dolphin_f2[] = {DOLPHIN_2, BUBBLE(bubble_mid, 99, 19, 100)};
static const ParallaxSprite home_dolphin_f3[] = {DOLPHIN_3, BUBBLE(bubble_mid, 102, 13, 75), BUBBLE(bubble_small, 100, 21, 100)};
static const ParallaxSprite home_dolphin_f4[] = {DOLPHIN_2, BUBBLE(bubble_mid, 100, 6, 55), BUBBLE(bubble_small, 103, 16, 50)};
static const ParallaxSprite home_dolphin_f5[] = {DOLPHIN_1, BUBBLE(bubble_mid, 97, 0, 15), BUBBLE(bubble_small, 102, 5, 5)};
static const ParallaxSprite home_dolphin_f6[] = {DOLPHIN_2, BUBBLE(bubble_small, 100, 21, 100)};
static const ParallaxSprite home_dolphin_f7[] = {DOLPHIN_3, BUBBLE(bubble_small, 104, 13, 60), BUBBLE(bubble_mid, 100, 20, 100)};
static const ParallaxSprite home_dolphin_f8[] = {DOLPHIN_2, BUBBLE(bubble_small, 102, 3, 20), BUBBLE(bubble_mid, 102, 13, 60)};
static const ParallaxSprite home_dolphin_f9[] = {DOLPHIN_1, BUBBLE(bubble_mid, 98, 6, 25)};
static const ParallaxSprite home_dolphin_f10[] = {DOLPHIN_2, BUBBLE(bubble_mid, 6, 32, 100)};
static const ParallaxSprite home_dolphin_f11[] = {DOLPHIN_3, BUBBLE(bubble_mid, 8, 27, 100)};
static const ParallaxSprite home_dolphin_f12[] = {DOLPHIN_2, BUBBLE(bubble_mid, 5, 18, 75)};
static const ParallaxSprite home_dolphin_f13[] = {DOLPHIN_3, BUBBLE(bubble_mid, 8, 8, 50)};
static const ParallaxSprite home_dolphin_f14[] = {DOLPHIN_2, BUBBLE(bubble_mid, 4, 1, 15)};

#define DOLPHIN_FRAME(f) {.sprites = f, .sprite_count = COUNT_OF(f)}

static const ParallaxComposite home_dolphin_frames[] = {
    DOLPHIN_FRAME(home_dolphin_f1),
    DOLPHIN_FRAME(home_dolphin_f2),
    DOLPHIN_FRAME(home_dolphin_f3),
    DOLPHIN_FRAME(home_dolphin_f4),
    DOLPHIN_FRAME(home_dolphin_f5),
    DOLPHIN_FRAME(home_dolphin_f6),
    DOLPHIN_FRAME(home_dolphin_f7),
    DOLPHIN_FRAME(home_dolphin_f8),
    DOLPHIN_FRAME(home_dolphin_f9),
    DOLPHIN_FRAME(home_dolphin_f10),
    DOLPHIN_FRAME(home_dolphin_f11),
    DOLPHIN_FRAME(home_dolphin_f12),
    DOLPHIN_FRAME(home_dolphin_f13),
    DOLPHIN_FRAME(home_dolphin_f14),
};

/* The swimming dolphin: three poses of one tail stroke (down, mid, up, mid),
 * aligned on the eye so the head pitches with the stroke. Its 130 px canvas is
 * centred on the sleeping dolphin's (71 + 113 / 2), mid-water. */
#define HOME_SWIM_X     62
#define HOME_SWIM_Y     47
#define HOME_SWIM_WIDTH 130
#define HOME_SWIM_FPS   4

static const ParallaxSprite home_swim_f1[] = {{.image = &swim1s, .x = 0, .y = 0, .alpha = 255}};
static const ParallaxSprite home_swim_f2[] = {{.image = &swim2s, .x = 4, .y = 4, .alpha = 255}};
static const ParallaxSprite home_swim_f3[] = {{.image = &swim3s, .x = 8, .y = 2, .alpha = 255}};

static const ParallaxComposite home_swim_frames[] = {
    DOLPHIN_FRAME(home_swim_f1),
    DOLPHIN_FRAME(home_swim_f3),
    DOLPHIN_FRAME(home_swim_f2),
    DOLPHIN_FRAME(home_swim_f3),
};

/* Once after the MCU boots, the first time the screen is shown, the dolphin
 * swims in from beyond the left edge to its place and falls asleep there. */
#define HOME_SWIM_IN_FROM  (-(HOME_SWIM_X + HOME_SWIM_WIDTH))
#define HOME_SWIM_IN_SPEED 120.f

static const ParallaxLayer home_scene_layers[] = {
    {.frames = home_bg_frames, .frame_count = 1, .x = 0, .y = 42, .speed_mult = 0.8f, .wrap = ParallaxWrapTile, .wrap_width = 256},
    {.frames = home_ship_frames, .frame_count = 1, .x = 99, .y = 44, .speed_mult = 0.7f, .wrap = ParallaxWrapPeriod, .wrap_width = 73},
    {.frames = home_fishr_frames,
     .frame_count = 2,
     .fps = 3,
     .x = -HOME_FISH_WIDTH,
     .y = 41,
     .speed_mult = 0.9f,
     .swim = 10.f,
     .wrap = ParallaxWrapPeriod,
     .wrap_width = HOME_FISH_WIDTH},
    {.frames = home_fishl_frames,
     .frame_count = 2,
     .fps = 3,
     .x = HOME_SCENE_WIDTH,
     .y = 73,
     .speed_mult = 0.9f,
     .swim = -10.f,
     .wrap = ParallaxWrapPeriod,
     .wrap_width = HOME_FISH_WIDTH},
    {.frames = home_ground_frames, .frame_count = 1, .x = 0, .y = 99, .speed_mult = 0.8f, .wrap = ParallaxWrapTile, .wrap_width = 256},
    {.frames = home_water_top_frames, .frame_count = 1, .x = 0, .y = 27, .speed_mult = 0.8f, .wrap = ParallaxWrapTile, .wrap_width = 256},
    {.frames = home_foliage_frames, .frame_count = 2, .fps = 2, .x = 0, .y = 84, .speed_mult = 1.0f, .wrap = ParallaxWrapTile, .wrap_width = 256},
    {.composites = home_dolphin_frames,
     .frame_count = COUNT_OF(home_dolphin_frames),
     .fps = HOME_DOLPHIN_FPS,
     .x = HOME_DOLPHIN_X,
     .y = HOME_DOLPHIN_Y,
     .wrap = ParallaxWrapNone,
     .wrap_width = HOME_DOLPHIN_WIDTH,
     .face_against_motion = true,
     .show = ParallaxShowStill},
    {.composites = home_swim_frames,
     .frame_count = COUNT_OF(home_swim_frames),
     .fps = HOME_SWIM_FPS,
     .x = HOME_SWIM_X,
     .y = HOME_SWIM_Y,
     .wrap = ParallaxWrapNone,
     .wrap_width = HOME_SWIM_WIDTH,
     .face_against_motion = true,
     .show = ParallaxShowMoving},
    {.composites = home_swim_frames,
     .frame_count = COUNT_OF(home_swim_frames),
     .fps = HOME_SWIM_FPS,
     .x = HOME_SWIM_X,
     .y = HOME_SWIM_Y,
     .wrap = ParallaxWrapNone,
     .wrap_width = HOME_SWIM_WIDTH,
     .show = ParallaxShowArriving,
     .arrive_from = HOME_SWIM_IN_FROM,
     .arrive_speed = HOME_SWIM_IN_SPEED},
};

// Firmware version over the scene, as the mock places it on the 256 px screen
#define DESKTOP_VERSION_X (5 + HOME_SCENE_X)
#define DESKTOP_VERSION_Y 112

static const Clay_Color COLOR_VERSION = {0xAA, 0xAA, 0xAA, 0xFF};

const DesktopHomeTab desktop_home_tab_help = {.index = 1, .label = "Help", .key = InputKey2};
const DesktopHomeTab desktop_home_tab_power = {.index = 2, .label = "Power", .key = InputKeyPower};
const DesktopHomeTab desktop_home_tab_settings = {.index = 3, .label = "Settings", .key = InputKey4};

// The auto power off countdown in the top left corner, as the mock places it
#define DESKTOP_AUTO_OFF_ICON_X (5 + HOME_SCENE_X)
#define DESKTOP_AUTO_OFF_ICON_Y 4
#define DESKTOP_AUTO_OFF_TEXT_X (22 + HOME_SCENE_X)
#define DESKTOP_AUTO_OFF_TEXT_Y 7

static const Clay_Color COLOR_AUTO_OFF = {0xAA, 0xAA, 0xAA, 0xFF};

typedef struct {
    Desktop* desktop;
    Parallax* scene;
    FuriString* version_text;
    bool battery_known;
    uint8_t battery_fill;
    FuriString* battery_text;
    // "Charge: ..." or "Discharge: ...", no source yet: hidden while it has no text
    FuriString* power_flow_text;
    bool auto_off_shown;
    FuriString* auto_off_text;
} DesktopViewModel;

/* The battery in the top right corner and the power flow before it, as the
 * mock places them: the fill grows from the left, the charge is written in
 * the middle, white over the fill and black over the rest */
#define DESKTOP_BATTERY_X           (212 + HOME_SCENE_X)
#define DESKTOP_BATTERY_Y           3
#define DESKTOP_BATTERY_FILL_X      2
#define DESKTOP_BATTERY_FILL_Y      3
#define DESKTOP_BATTERY_FILL_WIDTH  34
#define DESKTOP_BATTERY_FILL_HEIGHT 11
#define DESKTOP_BATTERY_TEXT_Y      5
#define DESKTOP_POWER_FLOW_RIGHT    (210 + HOME_SCENE_X)
#define DESKTOP_POWER_FLOW_Y        8

// The charge at the frame's middle, in white or black
static void desktop_battery_text(DesktopViewModel* model, Clay_ElementId id, Clay_Color color) {
    CLAY(
        id,
        {
            .layout =
                {
                    .sizing = {.width = CLAY_SIZING_FIXED(desktop_battery_frame.width), .height = CLAY_SIZING_FIXED(desktop_battery_frame.height)},
                    .childAlignment = {.x = CLAY_ALIGN_X_CENTER},
                    .padding = {.top = DESKTOP_BATTERY_TEXT_Y},
                },
        }) {
        CLAY_TEXT(clay_helper_string_from(model->battery_text), CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = color, .wrapMode = CLAY_TEXT_WRAP_NONE}));
    }
}

// A one pixel row of the fill above or below its main part, a pixel shorter at the rounded corner
static void desktop_battery_fill_edge(Clay_ElementId id, uint8_t width, float y) {
    CLAY(
        id,
        {
            .backgroundColor = COLOR_BLACK,
            .layout = {.sizing = {.width = CLAY_SIZING_FIXED(width - 1), .height = CLAY_SIZING_FIXED(1)}},
            .floating = {.offset = {DESKTOP_BATTERY_FILL_X + 1, y}, .attachTo = CLAY_ATTACH_TO_PARENT},
        }){};
}

static void desktop_battery_layout(DesktopViewModel* model) {
    CLAY(
        CLAY_APP_ID("Battery"),
        {
            .layout = {.sizing = {.width = CLAY_SIZING_FIXED(desktop_battery_frame.width), .height = CLAY_SIZING_FIXED(desktop_battery_frame.height)}},
            .floating = {.offset = {DESKTOP_BATTERY_X, DESKTOP_BATTERY_Y}, .attachTo = CLAY_ATTACH_TO_ROOT},
            .image = {.imageData = (void*)&desktop_battery_frame},
        }) {
        if(model->battery_known) {
            desktop_battery_text(model, CLAY_APP_ID("BatteryTextBlack"), COLOR_BLACK);
            if(model->battery_fill > 1) {
                desktop_battery_fill_edge(CLAY_APP_ID("BatteryFillTop"), model->battery_fill, DESKTOP_BATTERY_FILL_Y - 1);
                desktop_battery_fill_edge(CLAY_APP_ID("BatteryFillBottom"), model->battery_fill, DESKTOP_BATTERY_FILL_Y + DESKTOP_BATTERY_FILL_HEIGHT);
            }
            if(model->battery_fill) {
                // The white copy of the text sits where the black one does, cut to the fill
                CLAY(
                    CLAY_APP_ID("BatteryFill"),
                    {
                        .backgroundColor = COLOR_BLACK,
                        .layout = {.sizing = {.width = CLAY_SIZING_FIXED(model->battery_fill), .height = CLAY_SIZING_FIXED(DESKTOP_BATTERY_FILL_HEIGHT)}},
                        .floating = {.offset = {DESKTOP_BATTERY_FILL_X, DESKTOP_BATTERY_FILL_Y}, .attachTo = CLAY_ATTACH_TO_PARENT},
                        .clip = {.horizontal = true, .vertical = true, .childOffset = {-DESKTOP_BATTERY_FILL_X, -DESKTOP_BATTERY_FILL_Y}},
                    }) {
                    desktop_battery_text(model, CLAY_APP_ID("BatteryTextWhite"), COLOR_WHITE);
                }
            }
        }
    }
    if(furi_string_size(model->power_flow_text)) {
        CLAY(
            CLAY_APP_ID("PowerFlow"),
            {
                .floating =
                    {
                        .offset = {DESKTOP_POWER_FLOW_RIGHT, DESKTOP_POWER_FLOW_Y},
                        .attachPoints = {.element = CLAY_ATTACH_POINT_RIGHT_TOP, .parent = CLAY_ATTACH_POINT_LEFT_TOP},
                        .attachTo = CLAY_ATTACH_TO_ROOT,
                    },
            }) {
            CLAY_TEXT(
                clay_helper_string_from(model->power_flow_text),
                CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
        }
    }
}

static void desktop_auto_off_layout(DesktopViewModel* model) {
    if(!model->auto_off_shown) return;
    CLAY(
        CLAY_APP_ID("AutoOffIcon"),
        {
            .layout = {.sizing = {.width = CLAY_SIZING_FIXED(desktop_auto_off_icon.width), .height = CLAY_SIZING_FIXED(desktop_auto_off_icon.height)}},
            .floating = {.offset = {DESKTOP_AUTO_OFF_ICON_X, DESKTOP_AUTO_OFF_ICON_Y}, .attachTo = CLAY_ATTACH_TO_ROOT},
            .image = {.imageData = (void*)&desktop_auto_off_icon},
        }){};
    CLAY(CLAY_APP_ID("AutoOffText"), {.floating = {.offset = {DESKTOP_AUTO_OFF_TEXT_X, DESKTOP_AUTO_OFF_TEXT_Y}, .attachTo = CLAY_ATTACH_TO_ROOT}}) {
        CLAY_TEXT(
            clay_helper_string_from(model->auto_off_text),
            CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_AUTO_OFF, .wrapMode = CLAY_TEXT_WRAP_NONE}));
    }
}

// Whole hours, then minutes, then seconds in the last one, each rounded up
static void desktop_format_auto_off(FuriString* text, uint32_t remaining_s) {
    const uint32_t minutes = (remaining_s + 59) / 60;
    if(minutes >= 60) {
        furi_string_printf(text, "Power OFF in %luh", (unsigned long)((minutes + 59) / 60));
    } else if(remaining_s >= 60) {
        furi_string_printf(text, "Power OFF in %lum", (unsigned long)minutes);
    } else {
        furi_string_printf(text, "Power OFF in %lus", (unsigned long)remaining_s);
    }
}

// Redraws only when the text changes
static void desktop_update_auto_off(Scene* scene) {
    Power* power = furi_record_open(RECORD_POWER);
    uint32_t remaining_s = 0;
    const bool shown = power_auto_off_get_remaining(power, &remaining_s);
    furi_record_close(RECORD_POWER);

    FuriString* text = furi_string_alloc();
    if(shown) desktop_format_auto_off(text, remaining_s);
    bool changed = false;
    with_view_model(
        scene_get_view(scene),
        DesktopViewModel * model,
        {
            changed = model->auto_off_shown != shown || !furi_string_equal(model->auto_off_text, text);
            if(changed) {
                // The layout reads the text only while shown
                model->auto_off_shown = false;
                furi_string_set(model->auto_off_text, text);
                model->auto_off_shown = shown;
            }
        },
        changed);
    furi_string_free(text);
}

static bool desktop_layout(void* _model) {
    DesktopViewModel* model = _model;
    furi_assert(model);

    CLAY(
        CLAY_APP_ID("Container"),
        {
            .backgroundColor = COLOR_WHITE,
            .layout =
                {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)},
                    .childAlignment = {.x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER},
                },
            .clip = {.vertical = true, .childOffset = Clay_GetScrollOffset()},
        }) {
        CLAY(
            CLAY_APP_ID("FaceWrapper"),
            {
                .layout =
                    {
                        .sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)},
                        .childAlignment = {.x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER},
                    },
            }) {
            parallax_element(CLAY_ID_LOCAL("Scene"), model->scene);
        }

        CLAY(
            CLAY_APP_ID("Version"),
            {
                .floating =
                    {
                        .offset = {.x = DESKTOP_VERSION_X, .y = DESKTOP_VERSION_Y},
                        .attachTo = CLAY_ATTACH_TO_ROOT,
                    },
            }) {
            CLAY_TEXT(
                clay_helper_string_from(model->version_text),
                CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_VERSION, .wrapMode = CLAY_TEXT_WRAP_NONE}));
        }

        desktop_auto_off_layout(model);
        desktop_battery_layout(model);

        elements_home_tab_element(desktop_home_tab_help.index, desktop_home_tab_help.label, false, false);
        elements_home_tab_element(desktop_home_tab_power.index, desktop_home_tab_power.label, false, false);
        elements_home_tab_element(desktop_home_tab_settings.index, desktop_home_tab_settings.label, false, false);
    }

    return false;
}

static bool desktop_input(InputEvent* event, void* context) {
    bool consumed = false;
    Desktop* desktop = scene_get_data(context);

    if(event->type == InputTypePress) {
        consumed = true;
        if(event->key == desktop_home_tab_help.key) {
            desktop_send_scene_event(desktop, DesktopSceneEventTypeToggleHelpMenu, NULL);
        } else if(event->key == desktop_home_tab_power.key) {
            desktop_send_scene_event(desktop, DesktopSceneEventTypeTogglePowerMenu, NULL);
        } else if(event->key == desktop_home_tab_settings.key) {
            desktop_send_scene_event(desktop, DesktopSceneEventTypeEnterSettingsMenu, context);
        } else if(event->key == InputKeySw) {
            desktop_send_scene_event(desktop, DesktopSceneEventTypeOpenDebugMenu, NULL);
        } else {
            consumed = false;
        }
    } else if(event->type == InputTypeRelease && event->key == desktop_home_tab_settings.key) {
        consumed = true;
    }

    return consumed;
}

static void desktop_on_alloc(Scene* scene, void* context) {
    View* view = scene_get_view(scene);
    scene_set_data(scene, context);

    view_allocate_model(view, ViewModelTypeLockFree, sizeof(DesktopViewModel));
    with_view_model(
        view,
        DesktopViewModel * model,
        {
            model->desktop = context;
            model->scene = parallax_alloc(home_scene_layers, COUNT_OF(home_scene_layers), HOME_SCENE_WIDTH);
            parallax_set_origin(model->scene, HOME_SCENE_X, HOME_SCENE_Y);
            FlashPartitionId partition;
            const char slot = !furi_hal_flash_get_active_fw_partition(&partition) ? '?' : partition == FlashPartitionIdFwA ? 'A' : 'B';
            const Version* version = version_get();
            model->version_text =
                furi_string_alloc_printf("[%c] %s %s /%s", slot, version_get_version(version), version_get_githash(version), version_get_gitbranch(version));
            model->auto_off_text = furi_string_alloc();
            model->power_flow_text = furi_string_alloc();
            // Read once at start: it does not change after
            uint8_t charge = 0;
            Power* power = furi_record_open(RECORD_POWER);
            model->battery_known = power_get_battery_charge(power, &charge);
            furi_record_close(RECORD_POWER);
            model->battery_text = furi_string_alloc_printf("%u", charge);
            // Rounded up, as the mock draws it
            model->battery_fill = (charge * DESKTOP_BATTERY_FILL_WIDTH + 99) / 100;
        },
        false);

    view_set_layout_callback(view, desktop_layout);
    view_set_input_callback(view, desktop_input, scene);
}

static void desktop_on_enter(Scene* scene, void* app) {
    UNUSED(app);
    desktop_update_auto_off(scene);
}

static bool desktop_on_event(Scene* scene, uint32_t event, void* data) {
    UNUSED(data);
    if(event != DesktopSceneEventTypePowerUpdate) return false;
    desktop_update_auto_off(scene);
    return true;
}

const SceneCallbacks scene_desktop_callbacks = {
    .on_alloc = desktop_on_alloc,
    .on_enter = desktop_on_enter,
    .on_exit = NULL,
    .on_event = desktop_on_event,
};
