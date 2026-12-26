#include "desktop_screens.h"
#include <gui/gui.h>
#include "scenes/scenes.h"

// The auto power off countdown shows seconds in its last minute
#define DESKTOP_POWER_UPDATE_PERIOD_MS 1000

#define TAG "DesktopScreens"

#define DESKTOP_FRAME_BASE_FLAG (1U << 0)

struct DesktopScreens {
    Desktop* desktop;
    Gui* gui;

    Scene* main_scene;
    Scene* header_scene;
    Scene* power_menu_scene;
    Scene* help_menu_scene;
    Scene* settings_menu_scene;
    Scene* display_settings_scene;
    Scene* power_settings_scene;
    Scene* system_menu_scene;
    Scene* about_scene;
    Scene* battery_info_scene;
    Scene* haptics_leds_menu_scene;
    Scene* cpu_recovery_menu_scene;
    Scene* testing_menu_scene;
    Scene* leds_menu_scene;

    FuriEventLoopTimer* power_update_timer;

    // After Start, until a frame stands on the started app's view
    bool power_menu_awaits_app;
    FuriPubSubSubscription* frame_base_subscription;
    FuriEventFlag* frame_base_flag;
    FuriThread* frame_base_owner; // set by the GUI thread
};

static void desktop_power_menu_close(DesktopScreens* screens) {
    screens->power_menu_awaits_app = false;
    if(scene_is_active(screens->power_menu_scene)) {
        scene_exit(screens->power_menu_scene, screens->desktop);
    }
}

void desktop_screens_app_closed(DesktopScreens* screens) {
    furi_check(screens);
    // Closed before it drew a frame
    if(screens->power_menu_awaits_app) {
        desktop_power_menu_close(screens);
    }
}

static bool desktop_home_is_foreground(DesktopScreens* screens) {
    return scene_is_active(screens->main_scene) && !scene_is_active(screens->power_menu_scene) && !scene_is_active(screens->help_menu_scene) &&
           !desktop_app_is_running(screens->desktop);
}

// Keys keep coming until this thread handles their events: one queued behind
// an event that changed the screen comes from a scene no longer in front
static bool desktop_scene_event_is_current(DesktopScreens* screens, uint32_t event, void* data) {
    switch(event) {
    case DesktopSceneEventTypeTogglePowerMenu:
        return data ? scene_is_active(screens->power_menu_scene) : desktop_home_is_foreground(screens);
    case DesktopSceneEventTypeToggleHelpMenu:
        return data ? scene_is_active(screens->help_menu_scene) : desktop_home_is_foreground(screens);
    case DesktopSceneEventTypeReturnToDesktop:
    case DesktopSceneEventTypeEnterSettingsMenu:
    case DesktopSceneEventTypeEnterDisplaySettings:
    case DesktopSceneEventTypeEnterPowerSettings:
    case DesktopSceneEventTypeEnterSystemMenu:
    case DesktopSceneEventTypeEnterAbout:
    case DesktopSceneEventTypeEnterHapticsLedsMenu:
    case DesktopSceneEventTypeEnterCpuRecoveryMenu:
    case DesktopSceneEventTypeEnterTestingMenu:
    case DesktopSceneEventTypeEnterLedsMenu:
    case DesktopSceneEventTypeEnterBatteryInfo:
        // Their data is the scene they leave
        if(data == screens->main_scene) {
            return desktop_home_is_foreground(screens);
        }
        return !data || scene_is_active(data);
    case DesktopSceneEventTypeStartSelfCheckApp:
    case DesktopSceneEventTypeStartMaskromApp:
    case DesktopSceneEventTypeStartKeypadApp:
    case DesktopSceneEventTypeStartTouchpadApp:
    case DesktopSceneEventTypeStartHapticApp:
    case DesktopSceneEventTypeStartDisplayTestApp:
        // Their data is the menu they are picked in
        return !data || scene_is_active(data);
    case DesktopSceneEventTypeStartCpuApp:
        // Picked in the power menu, not again while it waits for the app
        return scene_is_active(screens->power_menu_scene) && !screens->power_menu_awaits_app;
    default:
        return true;
    }
}

// The home screen draws its own top line
static void desktop_update_header(DesktopScreens* screens) {
    const bool shown = !scene_is_active(screens->main_scene);
    if(shown == scene_is_active(screens->header_scene)) {
        return;
    }
    if(shown) {
        scene_enter(screens->header_scene, screens->desktop);
    } else {
        scene_exit(screens->header_scene, screens->desktop);
    }
}

// From home the settings start at the top
static void desktop_settings_reset_positions(DesktopScreens* screens) {
    Scene* const scenes[] = {
        screens->settings_menu_scene,
        screens->display_settings_scene,
        screens->power_settings_scene,
        screens->system_menu_scene,
        screens->haptics_leds_menu_scene,
        screens->cpu_recovery_menu_scene,
        screens->testing_menu_scene,
        screens->leds_menu_scene,
    };
    for(size_t i = 0; i < COUNT_OF(scenes); i++) {
        scene_set_state(scenes[i], 0);
    }
}

void desktop_screens_event(DesktopScreens* screens, uint32_t event, void* data) {
    furi_check(screens);

    if(!desktop_scene_event_is_current(screens, event, data)) {
        FURI_LOG_D(TAG, "Stale scene event %lu dropped", event);
        return;
    }

    bool consumed = false;

    // TODO: think about a better way to handle this, maybe a scene stack or something
    switch(event) {
    case DesktopSceneEventTypeTogglePowerMenu:
        if(data) {
            desktop_power_menu_close(screens);
        } else {
            scene_enter(screens->power_menu_scene, screens->desktop);
        }
        consumed = true;
        break;
    case DesktopSceneEventTypeToggleHelpMenu:
        if(data) {
            scene_exit(screens->help_menu_scene, screens->desktop);
        } else {
            scene_enter(screens->help_menu_scene, screens->desktop);
        }
        consumed = true;
        break;
    case DesktopSceneEventTypeReturnToDesktop:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->main_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterSettingsMenu:
        if(data == screens->main_scene) {
            desktop_settings_reset_positions(screens);
        }
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->settings_menu_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterDisplaySettings:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->display_settings_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterPowerSettings:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->power_settings_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterSystemMenu:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->system_menu_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterHapticsLedsMenu:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->haptics_leds_menu_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterAbout:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->about_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterBatteryInfo:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->battery_info_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterCpuRecoveryMenu:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->cpu_recovery_menu_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterTestingMenu:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->testing_menu_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeEnterLedsMenu:
        if(data) {
            scene_exit(data, screens->desktop);
        }
        scene_enter(screens->leds_menu_scene, screens->desktop);
        consumed = true;
        break;
    case DesktopSceneEventTypeStartSelfCheckApp:
        desktop_start_app_by_id(screens->desktop, "self_check");
        consumed = true;
        break;
    case DesktopSceneEventTypeStartMaskromApp:
        desktop_start_app_by_id(screens->desktop, "cpu_app_maskrom");
        consumed = true;
        break;
    case DesktopSceneEventTypeStartCpuApp:
        if(desktop_start_app_by_id(screens->desktop, "cpu_app_start")) {
            screens->power_menu_awaits_app = true;
        } else {
            desktop_power_menu_close(screens);
        }
        consumed = true;
        break;
    case DesktopSceneEventTypeStartKeypadApp:
        desktop_start_app_by_id(screens->desktop, "keypad_test");
        consumed = true;
        break;
    case DesktopSceneEventTypeStartTouchpadApp:
        desktop_start_app_by_id(screens->desktop, "touchpad_test");
        consumed = true;
        break;
    case DesktopSceneEventTypeStartHapticApp:
        desktop_start_app_by_id(screens->desktop, "haptic_test");
        consumed = true;
        break;
    case DesktopSceneEventTypeStartDisplayTestApp:
        desktop_start_app_by_id(screens->desktop, "display_test");
        consumed = true;
        break;
    case DesktopSceneEventTypeStartAppById: {
        const char* appid = (const char*)data;
        furi_check(appid);
        desktop_start_app_by_id(screens->desktop, appid);
        consumed = true;
        break;
    }
    }

    desktop_update_header(screens);

    if(event == DesktopSceneEventTypePowerUpdate) {
        scene_event(screens->main_scene, event, data);
    }
    if(!consumed) {
        consumed = scene_event(screens->header_scene, event, data);
    }
}

static void desktop_frame_base_callback(const void* message, void* context) {
    const GuiFrameBase* base = message;
    DesktopScreens* screens = context;
    __atomic_store_n(&screens->frame_base_owner, base->owner, __ATOMIC_RELEASE);
    furi_event_flag_set(screens->frame_base_flag, DESKTOP_FRAME_BASE_FLAG);
}

static void desktop_frame_base_logic(FuriEventLoopObject* object, void* context) {
    furi_check(context);
    DesktopScreens* screens = context;
    furi_check(object == screens->frame_base_flag);
    furi_event_flag_clear(screens->frame_base_flag, DESKTOP_FRAME_BASE_FLAG);

    FuriThread* owner = __atomic_load_n(&screens->frame_base_owner, __ATOMIC_ACQUIRE);
    if(screens->power_menu_awaits_app && desktop_app_is_running(screens->desktop) && owner == desktop_get_app_thread(screens->desktop)) {
        desktop_power_menu_close(screens);
    }
}

static void desktop_power_update_timer_callback(void* context) {
    furi_check(context);
    DesktopScreens* screens = context;
    desktop_send_scene_event(screens->desktop, DesktopSceneEventTypePowerUpdate, NULL);
}

DesktopScreens* desktop_screens_alloc(Desktop* desktop) {
    DesktopScreens* screens = malloc(sizeof(DesktopScreens));
    screens->desktop = desktop;
    screens->gui = furi_record_open(RECORD_GUI);
    FuriEventLoop* event_loop = desktop_get_event_loop(desktop);
    screens->power_update_timer = furi_event_loop_timer_alloc(event_loop, desktop_power_update_timer_callback, FuriEventLoopTimerTypePeriodic, screens);

    screens->power_menu_awaits_app = false;
    screens->frame_base_owner = NULL;
    screens->frame_base_flag = furi_event_flag_alloc();
    furi_event_loop_subscribe_event_flag(event_loop, screens->frame_base_flag, FuriEventLoopEventIn, desktop_frame_base_logic, screens);
    screens->frame_base_subscription = furi_pubsub_subscribe(gui_get_frame_base_pubsub(screens->gui), desktop_frame_base_callback, screens);

    screens->header_scene = scene_alloc(&scene_header_callbacks, desktop);
    screens->main_scene = scene_alloc(&scene_desktop_callbacks, desktop);
    screens->power_menu_scene = scene_alloc(&scene_power_menu_callbacks, desktop);
    screens->help_menu_scene = scene_alloc(&scene_help_menu_callbacks, desktop);
    screens->settings_menu_scene = scene_alloc(&scene_settings_menu_callbacks, desktop);
    screens->display_settings_scene = scene_alloc(&scene_display_settings_callbacks, desktop);
    screens->power_settings_scene = scene_alloc(&scene_power_settings_callbacks, desktop);
    screens->system_menu_scene = scene_alloc(&scene_system_menu_callbacks, desktop);
    screens->about_scene = scene_alloc(&scene_about_callbacks, desktop);
    screens->battery_info_scene = scene_alloc(&scene_battery_info_callbacks, desktop);
    screens->haptics_leds_menu_scene = scene_alloc(&scene_haptics_leds_menu_callbacks, desktop);
    screens->cpu_recovery_menu_scene = scene_alloc(&scene_cpu_recovery_menu_callbacks, desktop);
    screens->testing_menu_scene = scene_alloc(&scene_testing_menu_callbacks, desktop);
    screens->leds_menu_scene = scene_alloc(&scene_leds_menu_callbacks, desktop);

    scene_add_to_gui(screens->header_scene, screens->gui, GuiViewPriorityStatusBar);

    scene_add_to_gui(screens->main_scene, screens->gui, GuiViewPriorityDesktop);

    scene_add_to_gui(screens->settings_menu_scene, screens->gui, GuiViewPriorityDesktop);
    scene_add_to_gui(screens->display_settings_scene, screens->gui, GuiViewPriorityDesktop);
    scene_add_to_gui(screens->power_settings_scene, screens->gui, GuiViewPriorityDesktop);
    scene_add_to_gui(screens->system_menu_scene, screens->gui, GuiViewPriorityDesktop);
    scene_add_to_gui(screens->about_scene, screens->gui, GuiViewPriorityDesktop);
    scene_add_to_gui(screens->battery_info_scene, screens->gui, GuiViewPriorityDesktop);
    scene_add_to_gui(screens->haptics_leds_menu_scene, screens->gui, GuiViewPriorityDesktop);
    scene_add_to_gui(screens->cpu_recovery_menu_scene, screens->gui, GuiViewPriorityDesktop);
    scene_add_to_gui(screens->testing_menu_scene, screens->gui, GuiViewPriorityDesktop);
    scene_add_to_gui(screens->leds_menu_scene, screens->gui, GuiViewPriorityDesktop);
    // Over the home screen it opens from
    scene_add_to_gui(screens->help_menu_scene, screens->gui, GuiViewPriorityDesktop + 1);

    scene_add_to_gui(screens->power_menu_scene, screens->gui, GuiViewPriorityPowerMenu);

    scene_enter(screens->main_scene, desktop);
    desktop_update_header(screens);

    furi_event_loop_timer_start(screens->power_update_timer, DESKTOP_POWER_UPDATE_PERIOD_MS);

    return screens;
}
