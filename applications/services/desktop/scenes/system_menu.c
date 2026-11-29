#include "../desktop_i.h"
#include "../scene.h"
#include <gui/modules/menu.h>
#include <gui/modules/confirm.h>
#include <furi_hal_power.h>
#include <furi_hal_flash.h>

#define TAG "SystemMenu"

typedef enum {
    SystemMenuItemSelfCheck = 0,
    SystemMenuItemCpuRecovery,
    SystemMenuItemMcuRecovery,
    SystemMenuItemMcuRollback,
    SystemMenuItemTesting,
} SystemMenuItem;

typedef struct {
    Desktop* desktop;
    Menu* menu;
    View* confirm_view; // A layer of the scene
    Confirm* confirm;
    SystemMenuItem confirming; // The line whose action the window asks about
} SystemMenuData;

static const ConfirmLine mcu_recovery_lines[] = {
    {.text = "Upload .UF2 firmware to FlipperOneMCU"},
    {.text = "Mass Storage Device through USB-C1"},
};

static const ConfirmContent mcu_recovery_content = {
    .title = "MCU Recovery",
    .lines = mcu_recovery_lines,
    .line_count = COUNT_OF(mcu_recovery_lines),
};

static const ConfirmLine mcu_rollback_lines[] = {
    {.text = "Restart into the previous"},
    {.text = "MCU firmware"},
};

static const ConfirmContent mcu_rollback_content = {
    .title = "MCU Rollback",
    .lines = mcu_rollback_lines,
    .line_count = COUNT_OF(mcu_rollback_lines),
};

// The other firmware slot holds a valid image to go back to
static bool system_menu_rollback_available(void) {
    FlashPartitionId active;
    if(!furi_hal_flash_get_active_fw_partition(&active)) return false;
    return furi_hal_flash_fw_partition_is_valid(active == FlashPartitionIdFwA ? FlashPartitionIdFwB : FlashPartitionIdFwA);
}

// Invalidated, the active image boots no more: the boot ROM starts the other
static void system_menu_rollback(void) {
    FlashPartitionId active;
    if(!furi_hal_flash_get_active_fw_partition(&active) || !furi_hal_flash_fw_partition_invalidate(active)) {
        FURI_LOG_E(TAG, "Failed to invalidate the active firmware");
        return;
    }
    furi_hal_power_reset();
}

// In the GUI thread, from the window's input
static void system_menu_confirm_callback(bool confirmed, void* context) {
    Scene* scene = context;
    SystemMenuData* scene_data = scene_get_data(scene);
    view_set_enabled(scene_data->confirm_view, false);
    if(!confirmed) return;
    if(scene_data->confirming == SystemMenuItemMcuRecovery) {
        // The boot ROM's USB mass storage takes a .UF2
        furi_hal_power_enter_bootsel();
    } else if(scene_data->confirming == SystemMenuItemMcuRollback) {
        system_menu_rollback();
    }
}

static void system_menu_callback(MenuItem* item, size_t item_id, void* context) {
    furi_check(context);
    Scene* scene = context;
    SystemMenuData* scene_data = scene_get_data(scene);

    if(item == NULL) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterSettingsMenu, scene);
    } else if(item_id == SystemMenuItemSelfCheck) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeStartSelfCheckApp, scene);
    } else if(item_id == SystemMenuItemCpuRecovery) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterCpuRecoveryMenu, scene);
    } else if(item_id == SystemMenuItemMcuRecovery || item_id == SystemMenuItemMcuRollback) {
        scene_data->confirming = item_id;
        confirm_set_content(scene_data->confirm, item_id == SystemMenuItemMcuRecovery ? &mcu_recovery_content : &mcu_rollback_content);
        view_set_enabled(scene_data->confirm_view, true);
    } else if(item_id == SystemMenuItemTesting) {
        desktop_send_scene_event(scene_data->desktop, DesktopSceneEventTypeEnterTestingMenu, scene);
    }
}

static void system_menu_on_alloc(Scene* scene, void* context) {
    SystemMenuData* scene_data = malloc(sizeof(SystemMenuData));
    scene_data->desktop = context;
    scene_data->menu = NULL;
    scene_set_data(scene, scene_data);

    // Over the menu while it asks
    scene_data->confirm_view = scene_add_layer(scene);
    scene_data->confirm = confirm_alloc(scene_data->confirm_view);
    confirm_set_callback(scene_data->confirm, system_menu_confirm_callback, scene);
}

static void system_menu_on_enter(Scene* scene, void* context) {
    UNUSED(context);
    SystemMenuData* scene_data = scene_get_data(scene);
    scene_data->menu = menu_alloc(scene_get_view(scene));
    menu_set_callback(scene_data->menu, system_menu_callback, scene);
    menu_set_title(scene_data->menu, "> Settings > System");

    menu_add_item(scene_data->menu, "Self Check", SystemMenuItemSelfCheck, MenuItemSubTypeNone);
    menu_add_item(scene_data->menu, "CPU Recovery", SystemMenuItemCpuRecovery, MenuItemSubTypeNone);
    menu_add_item(scene_data->menu, "MCU Recovery", SystemMenuItemMcuRecovery, MenuItemSubTypeNone);
    if(system_menu_rollback_available()) {
        menu_add_item(scene_data->menu, "MCU Rollback", SystemMenuItemMcuRollback, MenuItemSubTypeNone);
    }
    menu_add_item(scene_data->menu, "Testing", SystemMenuItemTesting, MenuItemSubTypeNone);
    menu_set_position(scene_data->menu, scene_get_state(scene));
}

static void system_menu_on_exit(Scene* scene, void* context) {
    UNUSED(context);
    SystemMenuData* scene_data = scene_get_data(scene);
    scene_set_state(scene, menu_get_selected_id(scene_data->menu));
    menu_free(scene_data->menu);
    scene_data->menu = NULL;
}

const SceneCallbacks scene_system_menu_callbacks = {
    .on_alloc = system_menu_on_alloc,
    .on_enter = system_menu_on_enter,
    .on_exit = system_menu_on_exit,
    .on_event = NULL,
};
