#include <desktop/desktop_i.h>
#include <desktop/scene.h>
#include <gui/modules/menu.h>
#include <led/led.h>
#include <haptic/haptic.h>

#define TAG "HapticsLedsMenu"

typedef enum {
    HapticsLedsMenuItemHaptic = 0,
    HapticsLedsMenuItemLinkBrightness,
    HapticsLedsMenuItemPowerBrightness,
    HapticsLedsMenuItemWattmeterBrightness,
} HapticsLedsMenuItem;

typedef struct {
    Desktop* desktop;
    Menu* menu;
} HapticsLedsMenuData;

static const char* const haptic_values[] = {"OFF", "ON"};
static const uint8_t brightness_values[] = {0, 2, 5, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100};

static void haptics_leds_menu_callback(MenuItem* item, size_t item_id, void* context) {
    UNUSED(item_id);
    furi_check(context);
    Scene* scene = context;
    HapticsLedsMenuData* scene_data = scene_get_data(scene);

    if(item == NULL) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterSettingsMenu, scene);
    }
}

static void haptic_select_callback(MenuItem* item, size_t selector_index, void* context) {
    HapticsLedsMenuData* scene_data = scene_get_data(context);
    Haptic* haptic = furi_record_open(RECORD_HAPTIC);
    haptic_set_enabled(haptic, selector_index == 1);
    furi_record_close(RECORD_HAPTIC);
    menu_item_selector_set_value(scene_data->menu, item, selector_index, haptic_values[selector_index]);
}

static void brightness_set_value(Menu* menu, MenuItem* item, uint8_t* value) {
    size_t nearest_index = 0;
    for(size_t i = 1; i < COUNT_OF(brightness_values); i++) {
        if(abs((int)brightness_values[i] - *value) <= abs((int)brightness_values[nearest_index] - *value)) {
            nearest_index = i;
        }
    }
    *value = brightness_values[nearest_index];
    FuriString* text = furi_string_alloc_printf("%u%%", *value);
    menu_item_selector_set_value(menu, item, nearest_index, furi_string_get_cstr(text));
    furi_string_free(text);
}

static void brightness_select(void* context, MenuItem* item, size_t selector_index, LedGroup group) {
    HapticsLedsMenuData* scene_data = scene_get_data(context);
    uint8_t brightness = brightness_values[selector_index];
    brightness_set_value(scene_data->menu, item, &brightness);
    Led* led = furi_record_open(RECORD_LEDS);
    led_set_brightness(led, group, brightness * 255 / 100);
    furi_record_close(RECORD_LEDS);
}

static void brightness_lnk_select_callback(MenuItem* item, size_t selector_index, void* context) {
    brightness_select(context, item, selector_index, LedGroupLink);
}

static void brightness_pwr_select_callback(MenuItem* item, size_t selector_index, void* context) {
    brightness_select(context, item, selector_index, LedGroupPower);
}

static void brightness_wtm_select_callback(MenuItem* item, size_t selector_index, void* context) {
    brightness_select(context, item, selector_index, LedGroupWattmeter);
}

static void brightness_add_item(Menu* menu, Led* led, const char* label, size_t id, LedGroup group, MenuItemSelectorCallback callback) {
    MenuItem* item = menu_add_item(menu, label, id, MenuItemSubTypeSelector);
    menu_item_selector_configure(menu, item, COUNT_OF(brightness_values), callback);
    uint8_t brightness = 0;
    furi_state_get(led_get_brightness_state(led, group), &brightness);
    brightness = brightness * 100 / 255;
    brightness_set_value(menu, item, &brightness);
}

static void haptics_leds_menu_on_enter(Scene* scene, void* context) {
    View* view = scene_get_view(scene);
    HapticsLedsMenuData* scene_data = malloc(sizeof(HapticsLedsMenuData));
    scene_data->desktop = context;
    scene_set_data(scene, scene_data);

    scene_data->menu = menu_alloc(view);
    menu_set_callback(scene_data->menu, haptics_leds_menu_callback, scene);
    menu_set_title(scene_data->menu, "> Settings > Haptics & LEDs");

    Haptic* haptic = furi_record_open(RECORD_HAPTIC);
    const size_t haptic_index = haptic_is_enabled(haptic) ? 1 : 0;
    furi_record_close(RECORD_HAPTIC);
    MenuItem* item = menu_add_item(scene_data->menu, "Haptic", HapticsLedsMenuItemHaptic, MenuItemSubTypeSelector);
    menu_item_selector_configure(scene_data->menu, item, COUNT_OF(haptic_values), haptic_select_callback);
    menu_item_selector_set_value(scene_data->menu, item, haptic_index, haptic_values[haptic_index]);

    Led* led = furi_record_open(RECORD_LEDS);
    brightness_add_item(scene_data->menu, led, "Link LED", HapticsLedsMenuItemLinkBrightness, LedGroupLink, brightness_lnk_select_callback);
    brightness_add_item(scene_data->menu, led, "Power LED", HapticsLedsMenuItemPowerBrightness, LedGroupPower, brightness_pwr_select_callback);
    brightness_add_item(scene_data->menu, led, "Wattmeter LED", HapticsLedsMenuItemWattmeterBrightness, LedGroupWattmeter, brightness_wtm_select_callback);
    furi_record_close(RECORD_LEDS);
    menu_set_position(scene_data->menu, scene_get_state(scene));
}

static void haptics_leds_menu_on_exit(Scene* scene, void* context) {
    UNUSED(context);
    HapticsLedsMenuData* scene_data = scene_get_data(scene);
    scene_set_state(scene, menu_get_selected_id(scene_data->menu));
    menu_free(scene_data->menu);
    free(scene_data);
    scene_set_data(scene, NULL);
}

const SceneCallbacks scene_haptics_leds_menu_callbacks = {
    .on_alloc = NULL,
    .on_enter = haptics_leds_menu_on_enter,
    .on_exit = haptics_leds_menu_on_exit,
    .on_event = NULL,
};
