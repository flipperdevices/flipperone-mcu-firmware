/** @file
 * Scene events and desktop-thread state shared by desktop views.
 */
#pragma once
#include "desktop.h"
#include "scenes/pocket_timers_i.h"
#include <input/input.h>

typedef struct Desktop Desktop;

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    DesktopSceneEventTypeTogglePowerMenu,
    DesktopSceneEventTypeToggleHelpMenu,
    DesktopSceneEventTypeReturnToDesktop,
    DesktopSceneEventTypeEnterTimers,
    DesktopSceneEventTypeTimerAction,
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

void desktop_send_timer_action(Desktop* instance, PocketTimersAction action);

/** Desktop thread only. Copy into the view model before drawing. */
const PocketTimers* desktop_get_timers(Desktop* instance);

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
