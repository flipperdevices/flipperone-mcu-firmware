/** @file
 * Settings-style menu from the mock-up: lines with icons, values, selectors and
 * a help window; it scrolls to the selected line.
 */
#pragma once

#include <furi.h>
#include <gui/view.h>
#include <gui/image.h>

typedef struct Menu Menu;
typedef struct MenuItem MenuItem;

/* Secondary element types */
typedef enum {
    MenuItemSubTypeNone = 0,
    MenuItemSubTypeLabel,
    MenuItemSubTypeSelector,
} MenuItemSubType;

typedef void (*MenuItemCallback)(MenuItem* item, size_t item_id, void* context);

typedef void (*MenuItemSelectorCallback)(MenuItem* item, size_t selector_index, void* context);

Menu* menu_alloc(View* view);

void menu_free(Menu* menu);

void menu_set_title(Menu* menu, const char* title);

/** Selects the line with this id; with no such line the selection stays */
void menu_set_position(Menu* menu, size_t item_id);

/** The selected line's id, 0 in an empty menu */
size_t menu_get_selected_id(Menu* menu);

void menu_set_callback(Menu* menu, MenuItemCallback callback, void* context);

MenuItem* menu_add_item(Menu* menu, const char* label, size_t id, MenuItemSubType type);

// TODO: menu_remove_item for dynamic menus, needs dict instead of array

/** A 14x14 icon before the label; it must outlive the menu */
void menu_item_set_icon(Menu* menu, MenuItem* item, const Image* icon);

/** Help text, lines split by \n, shown in a window by a key while the line is
 * selected; NULL removes it */
void menu_item_set_help(Menu* menu, MenuItem* item, const char* help);

void menu_item_sublabel_set(Menu* menu, MenuItem* item, const char* text);

void menu_item_selector_configure(Menu* menu, MenuItem* item, size_t max_count, MenuItemSelectorCallback callback);

void menu_item_selector_set_value(Menu* menu, MenuItem* item, size_t index, const char* text);

size_t menu_item_selector_get_value(Menu* menu, MenuItem* item);
