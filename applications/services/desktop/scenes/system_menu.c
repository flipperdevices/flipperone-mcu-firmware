#include "../desktop_i.h"
#include "../scene.h"
#include <gui/modules/menu.h>
#include <gui/modules/confirm.h>
#include <host/host.h>
#include <updater/updater.h>
#include <furi_hal_otp.h>
#include <furi_hal_otp_names.h>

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
    View* confirm_view; // The scene's layer
    Confirm* confirm;
    SystemMenuItem confirming;
} SystemMenuData;

static const ConfirmLine mcu_recovery_lines[] = {
    {.text = "Upload .UF2 firmware to " FURI_HAL_OTP_USB_VOLUME_LABEL},
    {.text = "Mass Storage Device through USB-C1"},
};

static const ConfirmContent mcu_recovery_content = {
    .title = "MCU Recovery",
    .lines = mcu_recovery_lines,
    .line_count = COUNT_OF(mcu_recovery_lines),
};

// Without the white label the boot ROM names its drive so
static const ConfirmLine mcu_recovery_plain_lines[] = {
    {.text = "Upload .UF2 firmware to RP2350"},
    {.text = "Mass Storage Device through USB-C1"},
};

static const ConfirmContent mcu_recovery_plain_content = {
    .title = "MCU Recovery",
    .lines = mcu_recovery_plain_lines,
    .line_count = COUNT_OF(mcu_recovery_plain_lines),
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

// In the GUI thread
static void system_menu_confirm_callback(bool confirmed, void* context) {
    Scene* scene = context;
    SystemMenuData* scene_data = scene_get_data(scene);
    view_set_enabled(scene_data->confirm_view, false);
    if(!confirmed) {
        return;
    }
    if(scene_data->confirming == SystemMenuItemMcuRecovery) {
        Host* host = furi_record_open(RECORD_HOST);
        host_enter_bootloader(host);
        furi_record_close(RECORD_HOST);
    } else if(scene_data->confirming == SystemMenuItemMcuRollback) {
        Updater* updater = furi_record_open(RECORD_UPDATER);
        updater_rollback(updater);
        furi_record_close(RECORD_UPDATER);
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
        const ConfirmContent* recovery = furi_hal_otp_usb_white_label_enabled() ? &mcu_recovery_content : &mcu_recovery_plain_content;
        confirm_set_content(scene_data->confirm, item_id == SystemMenuItemMcuRecovery ? recovery : &mcu_rollback_content);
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
    Updater* updater = furi_record_open(RECORD_UPDATER);
    const bool rollback = updater_can_rollback(updater);
    furi_record_close(RECORD_UPDATER);
    if(rollback) {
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
