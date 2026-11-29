#include "../desktop_i.h"
#include "../scene.h"
#include <gui/modules/menu.h>
#include <led/led.h>

#define TAG "TestingMenu"

typedef enum {
    TestingMenuItemLeds = 0,
    TestingMenuItemKeypad,
    TestingMenuItemTouchpad,
    TestingMenuItemHaptic,
    TestingMenuItemTouchpadV2,
    TestingMenuItemDisplay,
    TestingMenuItemFont,
} TestingMenuItem;

typedef struct {
    Desktop* desktop;
    Menu* menu;
} TestingMenuData;

static void testing_menu_callback(MenuItem* item, size_t item_id, void* context) {
    furi_check(context);
    Scene* scene = context;
    TestingMenuData* scene_data = scene_get_data(scene);

    if(item == NULL) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterSystemMenu, scene);
    } else if(item_id == TestingMenuItemLeds) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterLedsMenu, scene);
    } else if(item_id == TestingMenuItemKeypad) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeStartKeypadApp, scene);
    } else if(item_id == TestingMenuItemTouchpad) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeStartTouchpadApp, scene);
    } else if(item_id == TestingMenuItemHaptic) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeStartHapticApp, scene);
    } else if(item_id == TestingMenuItemTouchpadV2) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeStartAppById, (void*)"touchpad_test_v2");
    } else if(item_id == TestingMenuItemDisplay) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeStartDisplayTestApp, scene);
    } else if(item_id == TestingMenuItemFont) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeStartAppById, (void*)"font_test");
    }
}

static void testing_menu_on_enter(Scene* scene, void* context) {
    View* view = scene_get_view(scene);
    TestingMenuData* scene_data = malloc(sizeof(TestingMenuData));
    scene_data->desktop = context;
    scene_set_data(scene, scene_data);

    scene_data->menu = menu_alloc(view);
    menu_set_callback(scene_data->menu, testing_menu_callback, scene);
    menu_set_title(scene_data->menu, "> Settings > System > Testing");

    menu_add_item(scene_data->menu, "LEDs", TestingMenuItemLeds, MenuItemSubTypeNone);
    menu_add_item(scene_data->menu, "Keypad Test", TestingMenuItemKeypad, MenuItemSubTypeNone);
    menu_add_item(scene_data->menu, "Touchpad Test", TestingMenuItemTouchpad, MenuItemSubTypeNone);
    menu_add_item(scene_data->menu, "Haptic Test", TestingMenuItemHaptic, MenuItemSubTypeNone);
    // Not in the mock: the tests that had only the debug menu
    menu_add_item(scene_data->menu, "Touchpad Test V2", TestingMenuItemTouchpadV2, MenuItemSubTypeNone);
    menu_add_item(scene_data->menu, "Display Test", TestingMenuItemDisplay, MenuItemSubTypeNone);
    menu_add_item(scene_data->menu, "Font Test", TestingMenuItemFont, MenuItemSubTypeNone);
    menu_set_position(scene_data->menu, scene_get_state(scene));
}

static void testing_menu_on_exit(Scene* scene, void* context) {
    UNUSED(context);
    TestingMenuData* scene_data = scene_get_data(scene);
    scene_set_state(scene, menu_get_selected_id(scene_data->menu));
    menu_free(scene_data->menu);
    free(scene_data);
    scene_set_data(scene, NULL);
}

const SceneCallbacks scene_testing_menu_callbacks = {
    .on_alloc = NULL,
    .on_enter = testing_menu_on_enter,
    .on_exit = testing_menu_on_exit,
    .on_event = NULL,
};
