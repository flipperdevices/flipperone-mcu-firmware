#include <assets.h>
#include <gui/gui.h>
#include <gui/modules/popup_menu.h>
#include <gui/modules/window.h>
#include <gui/clay_helper.h>
#include <power/power.h>
#include "../scene.h"
#include "../desktop_i.h"

#define TAG "DesktopPowerMenu"

#define POWER_MENU_NOTICE_WIDTH       183
#define POWER_MENU_NOTICE_TITLE_X     5
#define POWER_MENU_NOTICE_TITLE_Y     7
#define POWER_MENU_NOTICE_LINES_X     6
#define POWER_MENU_NOTICE_LINES_WIDTH 171
#define POWER_MENU_NOTICE_LINES_Y     28
#define POWER_MENU_NOTICE_LINE_HEIGHT 11
#define POWER_MENU_NOTICE_LINE_Y      2
#define POWER_MENU_NOTICE_BOTTOM      8

typedef enum {
    PowerMenuItemStartCpu = 0,
    PowerMenuItemPowerOff,
} PowerMenuItem;

typedef struct {
    Desktop* desktop;
    PopupMenu* menu;
    View* notice_view;
} PowerMenuData;

typedef struct {
    Window window;
} PowerMenuNoticeModel;

static const char* const power_menu_notice_lines[] = {
    "Disconnect USB to",
    "fully power off.",
};

static bool power_menu_notice_layout(void* _model) {
    PowerMenuNoticeModel* model = _model;
    furi_assert(model);

    const uint16_t height = POWER_MENU_NOTICE_LINES_Y + COUNT_OF(power_menu_notice_lines) * POWER_MENU_NOTICE_LINE_HEIGHT + POWER_MENU_NOTICE_BOTTOM;
    // Centered without the shadow, on whole pixels
    const float x = (WINDOW_SHADOW - POWER_MENU_NOTICE_WIDTH % 2) / 2.0f;
    const float y = (WINDOW_SHADOW - height % 2) / 2.0f;

    const WindowLayout window = {
        .layout = {.sizing = {.width = CLAY_SIZING_FIXED(POWER_MENU_NOTICE_WIDTH + WINDOW_SHADOW), .height = CLAY_SIZING_FIXED(height + WINDOW_SHADOW)}},
        .offset = {x, y},
        .attach_points = {.element = CLAY_ATTACH_POINT_CENTER_CENTER, .parent = CLAY_ATTACH_POINT_CENTER_CENTER},
    };
    window_layout_begin(&model->window, &window);
    CLAY(
        CLAY_ID("NoticeTitle"),
        {.floating = {.offset = {POWER_MENU_NOTICE_TITLE_X, POWER_MENU_NOTICE_TITLE_Y}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX}}) {
        CLAY_TEXT(CLAY_STRING("Power OFF"), CLAY_TEXT_CONFIG({.fontId = FontBig, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
    }
    for(size_t i = 0; i < COUNT_OF(power_menu_notice_lines); i++) {
        CLAY(
            CLAY_IDI("NoticeLine", i),
            {
                .layout = {.sizing = {.width = CLAY_SIZING_FIXED(POWER_MENU_NOTICE_LINES_WIDTH)}, .childAlignment = {.x = CLAY_ALIGN_X_CENTER}},
                .floating =
                    {
                        .offset = {POWER_MENU_NOTICE_LINES_X, POWER_MENU_NOTICE_LINES_Y + i * POWER_MENU_NOTICE_LINE_HEIGHT + POWER_MENU_NOTICE_LINE_Y},
                        .attachTo = CLAY_ATTACH_TO_PARENT,
                        .zIndex = WINDOW_Z_INDEX,
                    },
            }) {
            CLAY_TEXT(
                clay_helper_string_from_chars(power_menu_notice_lines[i]),
                CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
        }
    }
    window_layout_end();
    return false;
}

static bool power_menu_notice_input(InputEvent* event, void* context) {
    furi_check(context);
    Scene* scene = context;
    PowerMenuData* scene_data = scene_get_data(scene);

    if(event->type == InputTypePress) {
        view_set_enabled(scene_data->notice_view, false);
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeTogglePowerMenu, scene_data->desktop);
    }
    return true;
}

static void power_menu_item_selected(size_t item_id, void* context) {
    Scene* scene = context;
    PowerMenuData* scene_data = scene_get_data(scene);
    Desktop* desktop = scene_data->desktop;
    if(item_id == POPUP_MENU_EXIT_ID || item_id == POPUP_MENU_KEY_ID) {
        FURI_LOG_I(TAG, "Exit");
        desktop_send_scene_event(desktop, DesktopSceneEventTypeTogglePowerMenu, desktop);
    } else if(item_id == PowerMenuItemStartCpu) {
        // The desktop closes the menu once the app is on screen
        desktop_send_scene_event(desktop, DesktopSceneEventTypeStartCpuApp, desktop);
    } else if(item_id == PowerMenuItemPowerOff) {
        Power* power = furi_record_open(RECORD_POWER);
        const PowerOffResult result = power_off(power);
        furi_record_close(RECORD_POWER);
        if(result == PowerOffResultUsbConnected) {
            view_set_enabled(scene_data->notice_view, true);
        }
    }
}

static void power_menu_on_alloc(Scene* scene, void* context) {
    PowerMenuData* scene_data = malloc(sizeof(PowerMenuData));
    scene_data->desktop = context;
    scene_data->notice_view = scene_add_layer(scene);
    scene_set_data(scene, scene_data);

    view_allocate_model(scene_data->notice_view, ViewModelTypeLocking, sizeof(PowerMenuNoticeModel));
    with_view_model(scene_data->notice_view, PowerMenuNoticeModel * model, { window_init(&model->window); }, false);
    view_set_layout_callback(scene_data->notice_view, power_menu_notice_layout);
    view_set_input_callback(scene_data->notice_view, power_menu_notice_input, scene);

    View* view = scene_get_view(scene);
    furi_check(view);

    scene_data->menu = popup_menu_alloc(view);
    const DesktopHomeTab* tab = &desktop_home_tab_power;
    popup_menu_set_softkey(scene_data->menu, PopupMenuSoftkeyStyleHomeTab, tab->index, tab->label, tab->key);
    popup_menu_set_title(scene_data->menu, "Power Menu");
    popup_menu_set_icon(scene_data->menu, &popup_menu_power_icon);
    popup_menu_set_callback(scene_data->menu, power_menu_item_selected, scene);
    popup_menu_add_item(scene_data->menu, "Start", PowerMenuItemStartCpu);
    popup_menu_add_item(scene_data->menu, "Power OFF", PowerMenuItemPowerOff);
}

static void power_menu_on_enter(Scene* scene, void* app) {
    PowerMenuData* scene_data = scene_get_data(scene);
    furi_check(scene_data);

    popup_menu_set_position(scene_data->menu, PowerMenuItemStartCpu);
    popup_menu_show(scene_data->menu, true);
}

const SceneCallbacks scene_power_menu_callbacks = {
    .on_alloc = power_menu_on_alloc,
    .on_enter = power_menu_on_enter,
    .on_exit = NULL,
    .on_event = NULL,
};
