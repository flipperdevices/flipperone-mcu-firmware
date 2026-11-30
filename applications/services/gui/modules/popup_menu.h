/** @file
 * Popup menu: a list of items in a window over the screen, opened and closed by a softkey.
 */
#pragma once

#include <furi.h>
#include <gui/view.h>
#include <gui/image.h>
#include <input/input.h>
#include <gui/modules/window.h>

#define POPUP_MENU_EXIT_ID SIZE_MAX // Back closed the menu, not a real item ID
#define POPUP_MENU_KEY_ID  (SIZE_MAX - 1) // Its key closed the menu, not a real item ID

// The softkey that opens the menu, drawn active over it and its selector
#define POPUP_MENU_KEY_Z_INDEX (WINDOW_Z_INDEX + 100)

typedef struct PopupMenu PopupMenu;
typedef struct PopupMenuItem PopupMenuItem;

typedef void (*PopupMenuCallback)(size_t item_id, void* context);

/** Look of the key the menu draws, matching the screen the menu opens over */
typedef enum {
    PopupMenuSoftkeyStyleClassic,
    PopupMenuSoftkeyStyleHomeTab,
} PopupMenuSoftkeyStyle;

typedef enum {
    PopupMenuAlignCenter, /**< Power Menu style */
    PopupMenuAlignLeft, /**< Help style */
} PopupMenuAlign;

PopupMenu* popup_menu_alloc(View* view);

void popup_menu_free(PopupMenu* menu);

/** The key that opens and closes the menu, and the softkey drawn active over it
 * as the screen under the menu draws it. Default: the Power key, classic
 * softkey 2 "Power". The label must outlive the menu. */
void popup_menu_set_softkey(PopupMenu* menu, PopupMenuSoftkeyStyle style, size_t index, const char* label, InputKey key);

/** Whether the hidden menu shows itself on its key, by default it does. A menu
 * that its owner shows lets the key through to the views under it instead. */
void popup_menu_set_key_opens(PopupMenu* menu, bool opens);

/** Only while the menu is hidden: the last layout's pointer to the old title lives until its render */
void popup_menu_set_title(PopupMenu* menu, const char* title);

/** Icon before the title, none by default. It must outlive the menu. */
void popup_menu_set_icon(PopupMenu* menu, const Image* icon);

/** Default PopupMenuAlignCenter */
void popup_menu_set_align(PopupMenu* menu, PopupMenuAlign align);

void popup_menu_set_position(PopupMenu* menu, size_t item_id);

/** Show the menu. key_pressed: its key opened it and is down, drawn pressed
 * until released; a menu shown by another key draws its own lifted. */
void popup_menu_show(PopupMenu* menu, bool key_pressed);

void popup_menu_hide(PopupMenu* menu);

void popup_menu_set_callback(PopupMenu* menu, PopupMenuCallback callback, void* context);

void popup_menu_add_item(PopupMenu* menu, const char* label, size_t id);

// TODO: popup_menu_remove_item for dynamic menus, needs dict instead of array
