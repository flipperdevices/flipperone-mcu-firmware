#include "../desktop_i.h"
#include "../scene.h"
#include <gui/modules/menu.h>
#include <led/led_batch.h>

#define TAG "LedsMenu"

typedef enum {
    LedsMenuItemLeds = 0,
} LedsMenuItem;

typedef struct {
    Desktop* desktop;
    Menu* menu;
} LedsMenuData;

static const struct {
    const char* text;
    const LedBatch* items;
} led_batches[] = {
    {"Off", &led_batch_all_off},
    {"Pw Red", &led_batch_power_red},
    {"On", &led_batch_all_on},
    {"White", &led_batch_all_white},
};

static void leds_menu_callback(MenuItem* item, size_t item_id, void* context) {
    furi_check(context);
    Scene* scene = context;
    LedsMenuData* scene_data = scene_get_data(scene);

    if(item == NULL) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterTestingMenu, scene);
    }
}

static void led_batches_select_callback(MenuItem* item, size_t selector_index, void* context) {
    furi_check(context);
    Scene* scene = context;
    LedsMenuData* scene_data = scene_get_data(scene);

    led_set_color_batch_simple(led_batches[selector_index].items);
    menu_item_selector_set_value(scene_data->menu, item, selector_index, led_batches[selector_index].text);
}

static void leds_menu_on_enter(Scene* scene, void* context) {
    View* view = scene_get_view(scene);
    LedsMenuData* scene_data = malloc(sizeof(LedsMenuData));
    scene_data->desktop = context;
    scene_set_data(scene, scene_data);

    scene_data->menu = menu_alloc(view);
    menu_set_callback(scene_data->menu, leds_menu_callback, scene);
    menu_set_title(scene_data->menu, "> Settings > System > Testing > LEDs");

    MenuItem* item = menu_add_item(scene_data->menu, "LEDs", LedsMenuItemLeds, MenuItemSubTypeSelector);
    menu_item_selector_configure(scene_data->menu, item, COUNT_OF(led_batches), led_batches_select_callback);
    // Shown is applied: the menu calls back only on a change
    led_set_color_batch_simple(led_batches[0].items);
    menu_item_selector_set_value(scene_data->menu, item, 0, led_batches[0].text);
    menu_set_position(scene_data->menu, scene_get_state(scene));
}

static void leds_menu_on_exit(Scene* scene, void* context) {
    UNUSED(context);
    LedsMenuData* scene_data = scene_get_data(scene);
    scene_set_state(scene, menu_get_selected_id(scene_data->menu));
    menu_free(scene_data->menu);
    free(scene_data);
    scene_set_data(scene, NULL);
}

const SceneCallbacks scene_leds_menu_callbacks = {
    .on_alloc = NULL,
    .on_enter = leds_menu_on_enter,
    .on_exit = leds_menu_on_exit,
    .on_event = NULL,
};
