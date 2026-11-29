#pragma once
#include "desktop.h"
#include <input/input.h>
#include <gui/gui.h>

typedef struct Desktop Desktop;

/* The help menu over the home screen it opens from, and its own views over it:
 * a submenu, then a page opened from the menu or a submenu */
#define DESKTOP_VIEW_PRIORITY_HELP_MENU    (GuiViewPriorityDesktop + 1)
#define DESKTOP_VIEW_PRIORITY_HELP_SUBMENU (GuiViewPriorityDesktop + 2)
#define DESKTOP_VIEW_PRIORITY_HELP_PAGE    (GuiViewPriorityDesktop + 3)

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
    DesktopSceneEventTypeEnterTestingMenu,
    DesktopSceneEventTypeEnterLedsMenu,

    DesktopSceneEventTypeOpenDebugMenu,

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

/** A home screen tab: the menu that opens from it draws it active with the same values */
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
