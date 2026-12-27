#include "../desktop_i.h"
#include "../scene.h"
#include <gui/modules/menu.h>
#include <gui/modules/confirm.h>

#define TAG "CpuRecoveryMenu"

typedef enum {
    CpuRecoveryMenuItemStartRecovery = 0,
    CpuRecoveryMenuItemMaskRomMode = 1,
    CpuRecoveryMenuItemMAX,
} CpuRecoveryMenuItem;

typedef struct {
    Desktop* desktop;
    Menu* menu;
    View* confirm_view; // The scene's layer
    Confirm* confirm;
} CpuRecoveryMenuData;

static const ConfirmLine cpu_maskrom_confirm_lines[] = {
    {.text = "MaskROM Mode may", .bold = true},
    {.text = "erase all your user data", .bold = true},
    {.text = "Learn more: r.flipper.net/maskrom"},
};

static const ConfirmContent cpu_maskrom_confirm_content = {
    .title = "MaskROM Mode",
    .lines = cpu_maskrom_confirm_lines,
    .line_count = COUNT_OF(cpu_maskrom_confirm_lines),
};

// In the GUI thread
static void cpu_recovery_menu_confirm_callback(bool confirmed, void* context) {
    Scene* scene = context;
    CpuRecoveryMenuData* scene_data = scene_get_data(scene);
    view_set_enabled(scene_data->confirm_view, false);
    if(confirmed) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeStartMaskromApp, scene);
    }
}

static void cpu_recovery_menu_callback(MenuItem* item, size_t item_id, void* context) {
    furi_check(context);
    Scene* scene = context;
    CpuRecoveryMenuData* scene_data = scene_get_data(scene);

    if(item == NULL) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterSystemMenu, scene);
    } else if(item_id == CpuRecoveryMenuItemStartRecovery) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeStartRecoveryApp, scene);
    } else if(item_id == CpuRecoveryMenuItemMaskRomMode) {
        confirm_set_content(scene_data->confirm, &cpu_maskrom_confirm_content);
        view_set_enabled(scene_data->confirm_view, true);
    }
}

static void cpu_recovery_menu_on_alloc(Scene* scene, void* context) {
    CpuRecoveryMenuData* scene_data = malloc(sizeof(CpuRecoveryMenuData));
    scene_data->desktop = context;
    scene_data->menu = NULL;
    scene_set_data(scene, scene_data);

    scene_data->confirm_view = scene_add_layer(scene);
    scene_data->confirm = confirm_alloc(scene_data->confirm_view);
    confirm_set_callback(scene_data->confirm, cpu_recovery_menu_confirm_callback, scene);
}

static void cpu_recovery_menu_on_enter(Scene* scene, void* context) {
    UNUSED(context);
    CpuRecoveryMenuData* scene_data = scene_get_data(scene);
    scene_data->menu = menu_alloc(scene_get_view(scene));
    menu_set_callback(scene_data->menu, cpu_recovery_menu_callback, scene);
    menu_set_title(scene_data->menu, "> Settings > System > CPU Recovery");

    menu_add_item(scene_data->menu, "Start Recovery", CpuRecoveryMenuItemStartRecovery, MenuItemSubTypeNone);
    menu_add_item(scene_data->menu, "MaskROM Mode", CpuRecoveryMenuItemMaskRomMode, MenuItemSubTypeNone);
    menu_set_position(scene_data->menu, scene_get_state(scene));
}

static void cpu_recovery_menu_on_exit(Scene* scene, void* context) {
    UNUSED(context);
    CpuRecoveryMenuData* scene_data = scene_get_data(scene);
    scene_set_state(scene, menu_get_selected_id(scene_data->menu));
    menu_free(scene_data->menu);
    scene_data->menu = NULL;
}

const SceneCallbacks scene_cpu_recovery_menu_callbacks = {
    .on_alloc = cpu_recovery_menu_on_alloc,
    .on_enter = cpu_recovery_menu_on_enter,
    .on_exit = cpu_recovery_menu_on_exit,
    .on_event = NULL,
};
