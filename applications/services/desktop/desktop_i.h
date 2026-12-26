#pragma once
#include "desktop.h"
#include <input/input.h>

typedef struct Desktop Desktop;

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DesktopSceneEventTypeTogglePowerMenu,
    DesktopSceneEventTypeToggleHelpMenu,
    DesktopSceneEventTypeReturnToDesktop,
    DesktopSceneEventTypeEnterSettingsMenu,

    DesktopSceneEventTypeEnterDisplaySettings,
    DesktopSceneEventTypeEnterPowerSettings,
    DesktopSceneEventTypeEnterSystemMenu,
    DesktopSceneEventTypeEnterAbout,
    DesktopSceneEventTypeEnterHapticsLedsMenu,
    DesktopSceneEventTypeEnterCpuRecoveryMenu,
    DesktopSceneEventTypeEnterTestingMenu,
    DesktopSceneEventTypeEnterLedsMenu,
    DesktopSceneEventTypeEnterBatteryInfo,

    DesktopSceneEventTypePowerUpdate,

    DesktopSceneEventTypeStartSelfCheckApp,
    DesktopSceneEventTypeStartMaskromApp,
    DesktopSceneEventTypeStartCpuApp,
    DesktopSceneEventTypeStartKeypadApp,
    DesktopSceneEventTypeStartTouchpadApp,
    DesktopSceneEventTypeStartHapticApp,
    DesktopSceneEventTypeStartDisplayTestApp,

    DesktopSceneEventTypeStartAppById,

} DesktopSceneEvent;

void desktop_send_scene_event(Desktop* desktop, uint32_t event, void* data);

// On the desktop thread only
bool desktop_start_app_by_id(Desktop* desktop, const char* appid);
bool desktop_app_is_running(Desktop* desktop);
FuriThread* desktop_get_app_thread(Desktop* desktop);
FuriEventLoop* desktop_get_event_loop(Desktop* desktop);

// The menu that opens from a home screen tab draws it active with the same values
typedef struct {
    size_t index;
    const char* label;
    InputKey key;
} DesktopHomeTab;

extern const DesktopHomeTab desktop_home_tab_help;
extern const DesktopHomeTab desktop_home_tab_power;
extern const DesktopHomeTab desktop_home_tab_settings;

#ifdef __cplusplus
}
#endif
