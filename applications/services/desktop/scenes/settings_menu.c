#include <desktop/desktop_i.h>
#include <desktop/scene.h>
#include <gui/modules/menu.h>
#include <assets.h>

#define TAG "SettingsMenu"

typedef enum {
    SettingsMenuItemDisplay = 0,
    SettingsMenuItemPower,
    SettingsMenuItemHapticsLeds,
    SettingsMenuItemSystem,
    SettingsMenuItemAbout,
} SettingsMenuItem;

typedef struct {
    Desktop* desktop;
    Menu* menu;
} SettingsMenuData;

static void settings_menu_item_callback(MenuItem* item, size_t item_id, void* context) {
    furi_check(context);
    Scene* scene = context;
    SettingsMenuData* scene_data = scene_get_data(scene);

    if(item == NULL) {
        FURI_LOG_I(TAG, "Exit");
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeReturnToDesktop, scene);
    } else if(item_id == SettingsMenuItemDisplay) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterDisplaySettings, scene);
    } else if(item_id == SettingsMenuItemPower) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterPowerSettings, scene);
    } else if(item_id == SettingsMenuItemHapticsLeds) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterHapticsLedsMenu, scene);
    } else if(item_id == SettingsMenuItemSystem) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterSystemMenu, scene);
    } else if(item_id == SettingsMenuItemAbout) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterAbout, scene);
    }
}

static void settings_menu_on_enter(Scene* scene, void* context) {
    View* view = scene_get_view(scene);
    SettingsMenuData* scene_data = malloc(sizeof(SettingsMenuData));
    scene_data->desktop = context;
    scene_set_data(scene, scene_data);

    scene_data->menu = menu_alloc(view);
    menu_set_callback(scene_data->menu, settings_menu_item_callback, scene);
    menu_set_title(scene_data->menu, "> Settings");

    static const struct {
        const char* label;
        const Image* icon;
    } items[] = {
        [SettingsMenuItemDisplay] = {"Display", &settings_display_icon},
        [SettingsMenuItemPower] = {"Power", &settings_power_icon},
        [SettingsMenuItemHapticsLeds] = {"Haptics & LEDs", &settings_haptics_leds_icon},
        [SettingsMenuItemSystem] = {"System", &settings_system_icon},
        [SettingsMenuItemAbout] = {"About", &settings_about_icon},
    };
    for(size_t i = 0; i < COUNT_OF(items); i++) {
        MenuItem* item = menu_add_item(scene_data->menu, items[i].label, i, MenuItemSubTypeNone);
        menu_item_set_icon(scene_data->menu, item, items[i].icon);
    }
    menu_set_position(scene_data->menu, scene_get_state(scene));
}

static void settings_menu_on_exit(Scene* scene, void* context) {
    UNUSED(context);
    SettingsMenuData* scene_data = scene_get_data(scene);
    scene_set_state(scene, menu_get_selected_id(scene_data->menu));
    menu_free(scene_data->menu);
    free(scene_data);
    scene_set_data(scene, NULL);
}

const SceneCallbacks scene_settings_menu_callbacks = {
    .on_alloc = NULL,
    .on_enter = settings_menu_on_enter,
    .on_exit = settings_menu_on_exit,
    .on_event = NULL,
};
