/** @file
 * What the desktop shows: the home screen and the menus. A board with other
 * screens has its own implementation. Called on the desktop thread.
 */
#pragma once
#include "desktop_i.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DesktopScreens DesktopScreens;

DesktopScreens* desktop_screens_alloc(Desktop* desktop);

/** An event sent with desktop_send_scene_event(). */
void desktop_screens_event(DesktopScreens* screens, uint32_t event, void* data);

/** The app the desktop started has exited; its slot is still taken. */
void desktop_screens_app_closed(DesktopScreens* screens);

#ifdef __cplusplus
}
#endif
