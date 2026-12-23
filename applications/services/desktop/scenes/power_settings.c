#include "../desktop_i.h"
#include "../scene.h"
#include <gui/modules/menu.h>
#include <gui/modules/popup_menu.h>
#include <led/led.h>
#include <power/power.h>

#define TAG "PowerSettings"

#define POWER_SETTINGS_NOTICE_ID 0

typedef enum {
    PowerSettingsItemAutoOff = 0,
    PowerSettingsItemUpPorts,
    PowerSettingsItemGpio5v0,
    PowerSettingsItemGpio3v3,
    PowerSettingsItemBatteryInfo,
} PowerSettingsItem;

static const char* const output_values[] = {"OFF", "ON"};

static const struct {
    const char* text;
    const char* help; // Or NULL
    PowerOutput output;
} output_items[] = {
    {"USB-A & USB-C2 5V", "Energy usage will be higher when\nUSB-A & USB-C2 power is ON", PowerOutputUpPorts},
    {"GPIO 5V", NULL, PowerOutputGpio5v0},
    {"GPIO 3.3V", NULL, PowerOutputGpio3v3},
};

static const struct {
    const char* text;
    uint32_t value;
} auto_off_time_values[] = {
    {"1 min", 1 * 60},
    {"3 min", 3 * 60},
    {"5 min", 5 * 60},
    {"10 min", 10 * 60},
    {"15 min", 15 * 60},
    {"30 min", 30 * 60},
    {"1 hour", 60 * 60},
    {"Never", 0},
};

typedef struct {
    Desktop* desktop;
    Menu* menu;
    MenuItem* auto_off_item;
    MenuItem* output_items[COUNT_OF(output_items)];
    View* notice_view;
    PopupMenu* notice;
} PowerSettingsData;

static void power_settings_notice_callback(size_t item_id, void* context) {
    UNUSED(item_id);
    furi_check(context);
    Scene* scene = context;
    PowerSettingsData* scene_data = scene_get_data(scene);

    popup_menu_hide(scene_data->notice);
    view_set_enabled(scene_data->notice_view, false);
}

static void power_settings_menu_callback(MenuItem* item, size_t item_id, void* context) {
    UNUSED(item_id);
    furi_check(context);
    Scene* scene = context;
    PowerSettingsData* scene_data = scene_get_data(scene);

    if(item == NULL) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterSettingsMenu, scene);
    } else if(item_id == PowerSettingsItemBatteryInfo) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterBatteryInfo, scene);
    }
}

static void power_settings_auto_off_callback(MenuItem* item, size_t selector_index, void* context) {
    UNUSED(item);
    furi_check(context);
    Scene* scene = context;
    PowerSettingsData* scene_data = scene_get_data(scene);

    Power* power = furi_record_open(RECORD_POWER);
    const bool kept = power_auto_off_set_time_kept(power, auto_off_time_values[selector_index].value);
    furi_record_close(RECORD_POWER);
    // Shown even when not kept: the countdown uses the new time until a reset
    menu_item_selector_set_value(scene_data->menu, scene_data->auto_off_item, selector_index, auto_off_time_values[selector_index].text);
    if(!kept) {
        popup_menu_show(scene_data->notice, false);
        view_set_enabled(scene_data->notice_view, true);
    }
}

static void power_settings_output_callback(MenuItem* item, size_t selector_index, void* context) {
    furi_check(context);
    Scene* scene = context;
    PowerSettingsData* scene_data = scene_get_data(scene);

    for(size_t i = 0; i < COUNT_OF(output_items); i++) {
        if(scene_data->output_items[i] != item) {
            continue;
        }
        Power* power = furi_record_open(RECORD_POWER);
        const bool switched = power_output_set_enabled(power, output_items[i].output, selector_index == 1);
        furi_record_close(RECORD_POWER);
        if(switched) {
            menu_item_selector_set_value(scene_data->menu, item, selector_index, output_values[selector_index]);
        }
    }
}

static void power_settings_on_alloc(Scene* scene, void* context) {
    PowerSettingsData* scene_data = malloc(sizeof(PowerSettingsData));
    scene_data->desktop = context;
    scene_data->menu = NULL;
    scene_set_data(scene, scene_data);

    scene_data->notice_view = scene_add_layer(scene);
    scene_data->notice = popup_menu_alloc(scene_data->notice_view);
    popup_menu_set_key_opens(scene_data->notice, false);
    popup_menu_set_title(scene_data->notice, "Power OFF Timeout");
    popup_menu_add_item(scene_data->notice, "Not saved. Lost on restart", POWER_SETTINGS_NOTICE_ID);
    popup_menu_set_callback(scene_data->notice, power_settings_notice_callback, scene);
}

static void power_settings_on_enter(Scene* scene, void* context) {
    UNUSED(context);
    View* view = scene_get_view(scene);
    PowerSettingsData* scene_data = scene_get_data(scene);

    scene_data->menu = menu_alloc(view);
    menu_set_callback(scene_data->menu, power_settings_menu_callback, scene);
    menu_set_title(scene_data->menu, "> Settings > Power");

    scene_data->auto_off_item = menu_add_item(scene_data->menu, "Power OFF Timeout", PowerSettingsItemAutoOff, MenuItemSubTypeSelector);
    menu_item_set_help(scene_data->menu, scene_data->auto_off_item, "Energy usage will be higher\nif the Flipper One never turns OFF");
    menu_item_selector_configure(scene_data->menu, scene_data->auto_off_item, COUNT_OF(auto_off_time_values), power_settings_auto_off_callback);

    Power* power = furi_record_open(RECORD_POWER);
    const uint32_t time = power_auto_off_get_time(power);
    furi_record_close(RECORD_POWER);
    // A time not in the list shows as the next longer one
    size_t index = COUNT_OF(auto_off_time_values) - 1;
    for(size_t i = 0; i < COUNT_OF(auto_off_time_values) - 1; i++) {
        if(time && time <= auto_off_time_values[i].value) {
            index = i;
            break;
        }
    }
    menu_item_selector_set_value(scene_data->menu, scene_data->auto_off_item, index, auto_off_time_values[index].text);

    power = furi_record_open(RECORD_POWER);
    for(size_t i = 0; i < COUNT_OF(output_items); i++) {
        MenuItem* item = menu_add_item(scene_data->menu, output_items[i].text, PowerSettingsItemUpPorts + i, MenuItemSubTypeSelector);
        if(output_items[i].help) {
            menu_item_set_help(scene_data->menu, item, output_items[i].help);
        }
        menu_item_selector_configure(scene_data->menu, item, COUNT_OF(output_values), power_settings_output_callback);
        const size_t value = power_output_is_enabled(power, output_items[i].output) ? 1 : 0;
        menu_item_selector_set_value(scene_data->menu, item, value, output_values[value]);
        scene_data->output_items[i] = item;
    }
    furi_record_close(RECORD_POWER);

    menu_add_item(scene_data->menu, "Battery Info", PowerSettingsItemBatteryInfo, MenuItemSubTypeNone);
    menu_set_position(scene_data->menu, scene_get_state(scene));
}

static void power_settings_on_exit(Scene* scene, void* context) {
    UNUSED(context);
    PowerSettingsData* scene_data = scene_get_data(scene);
    popup_menu_hide(scene_data->notice);
    scene_set_state(scene, menu_get_selected_id(scene_data->menu));
    menu_free(scene_data->menu);
    scene_data->menu = NULL;
}

const SceneCallbacks scene_power_settings_callbacks = {
    .on_alloc = power_settings_on_alloc,
    .on_enter = power_settings_on_enter,
    .on_exit = power_settings_on_exit,
    .on_event = NULL,
};
