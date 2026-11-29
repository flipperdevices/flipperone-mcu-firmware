#include <assets.h>
#include <gui/gui.h>
#include <gui/modules/popup_menu.h>
#include <gui/modules/text_page.h>
#include "../scene.h"
#include "../desktop_i.h"
#include "help_pages.h"

#define TAG "DesktopHelpMenu"

typedef enum {
    HelpMenuItemQuickStart = 0,
    HelpMenuItemPorts,
    HelpMenuItemTroubleshooting,
} HelpMenuItem;

typedef enum {
    HelpSubmenuPorts,
    HelpSubmenuTroubleshooting,
    HelpSubmenuCount,
} HelpSubmenuId;

struct HelpMenuData;

typedef struct {
    struct HelpMenuData* help;
    const HelpSection* section;
    View* view;
    PopupMenu* menu;
} HelpSubmenu;

/* Over the home screen, each over the one it opens from: the menu, a submenu,
 * a page. Only the one in front shows: the menu and a submenu hide while
 * something opened from them is up. */
typedef struct HelpMenuData {
    Desktop* desktop;
    Gui* gui;
    PopupMenu* menu;
    HelpSubmenu submenus[HelpSubmenuCount];
    HelpSubmenu* open_submenu; // The page's way back, or NULL for the menu
    View* page_view;
    TextPage* page;
} HelpMenuData;

static const HelpSection* const help_sections[HelpSubmenuCount] = {
    [HelpSubmenuPorts] = &help_ports,
    [HelpSubmenuTroubleshooting] = &help_troubleshooting,
};

// The callbacks below run in the GUI thread, from the menus' and the page's input

static void help_menu_open_page(HelpMenuData* help, const TextPageContent* content) {
    text_page_set_content(help->page, content);
    view_set_enabled(help->page_view, true);
    popup_menu_hide(help->open_submenu ? help->open_submenu->menu : help->menu);
}

static void help_menu_close_submenu(HelpMenuData* help) {
    if(!help->open_submenu) return;
    popup_menu_hide(help->open_submenu->menu);
    view_set_enabled(help->open_submenu->view, false);
    help->open_submenu = NULL;
}

/* Everything closes here at once, before the scene exits in the desktop thread:
 * a key pressed in between finds no menu or page to open more from */
static void help_menu_close(HelpMenuData* help) {
    view_set_enabled(help->page_view, false);
    help_menu_close_submenu(help);
    popup_menu_hide(help->menu);
    desktop_send_scene_event(help->desktop, DesktopSceneEventTypeToggleHelpMenu, help->desktop);
}

// Help closes it all, Back goes back to the menu the page opened from
static void help_menu_page_closed(TextPageExit exit, void* context) {
    HelpMenuData* help = context;
    if(exit == TextPageExitKey) {
        help_menu_close(help);
    } else {
        view_set_enabled(help->page_view, false);
        popup_menu_show(help->open_submenu ? help->open_submenu->menu : help->menu, false);
    }
}

static void help_menu_submenu_selected(size_t item_id, void* context) {
    HelpSubmenu* submenu = context;
    HelpMenuData* help = submenu->help;
    if(item_id == POPUP_MENU_KEY_ID) {
        help_menu_close(help);
    } else if(item_id == POPUP_MENU_EXIT_ID) {
        help_menu_close_submenu(help);
        popup_menu_show(help->menu, false);
    } else {
        help_menu_open_page(help, &submenu->section->pages[item_id]);
    }
}

static void help_menu_open_submenu(HelpMenuData* help, HelpSubmenuId id) {
    HelpSubmenu* submenu = &help->submenus[id];
    help->open_submenu = submenu;
    popup_menu_set_position(submenu->menu, 0);
    popup_menu_show(submenu->menu, false);
    view_set_enabled(submenu->view, true);
    popup_menu_hide(help->menu);
}

static void help_menu_item_selected(size_t item_id, void* context) {
    HelpMenuData* help = context;
    if(item_id == POPUP_MENU_EXIT_ID || item_id == POPUP_MENU_KEY_ID) {
        help_menu_close(help);
    } else if(item_id == HelpMenuItemQuickStart) {
        help_menu_open_page(help, &help_quick_start);
    } else if(item_id == HelpMenuItemPorts) {
        help_menu_open_submenu(help, HelpSubmenuPorts);
    } else if(item_id == HelpMenuItemTroubleshooting) {
        help_menu_open_submenu(help, HelpSubmenuTroubleshooting);
    }
}

// The menus here open over the home screen, whose keys are the tabs
static PopupMenu* help_menu_alloc_menu(View* view, const char* title) {
    PopupMenu* menu = popup_menu_alloc(view);
    const DesktopHomeTab* tab = &desktop_home_tab_help;
    popup_menu_set_softkey(menu, PopupMenuSoftkeyStyleHomeTab, tab->index, tab->label, tab->key);
    // Only the scene opens them: Help on the home screen, under them
    popup_menu_set_key_opens(menu, false);
    popup_menu_set_title(menu, title);
    popup_menu_set_icon(menu, &popup_menu_help_icon);
    popup_menu_set_align(menu, PopupMenuAlignLeft);
    return menu;
}

static void help_menu_on_alloc(Scene* scene, void* context) {
    HelpMenuData* help = malloc(sizeof(HelpMenuData));
    help->desktop = context;
    help->gui = furi_record_open(RECORD_GUI);
    scene_set_data(scene, help);

    View* view = scene_get_view(scene);
    furi_check(view);
    help->menu = help_menu_alloc_menu(view, "Flipper One - Help");
    popup_menu_set_callback(help->menu, help_menu_item_selected, help);
    popup_menu_add_item(help->menu, "Quick start", HelpMenuItemQuickStart);
    popup_menu_add_item(help->menu, "Ports", HelpMenuItemPorts);
    popup_menu_add_item(help->menu, "Troubleshooting", HelpMenuItemTroubleshooting);

    for(size_t i = 0; i < HelpSubmenuCount; i++) {
        HelpSubmenu* submenu = &help->submenus[i];
        submenu->help = help;
        submenu->section = help_sections[i];
        submenu->view = view_alloc();
        view_set_enabled(submenu->view, false);
        submenu->menu = help_menu_alloc_menu(submenu->view, submenu->section->title);
        popup_menu_set_callback(submenu->menu, help_menu_submenu_selected, submenu);
        for(size_t item = 0; item < submenu->section->count; item++) {
            popup_menu_add_item(submenu->menu, submenu->section->labels[item], item);
        }
        gui_add_view(help->gui, submenu->view, DESKTOP_VIEW_PRIORITY_HELP_SUBMENU);
    }

    help->page_view = view_alloc();
    view_set_enabled(help->page_view, false);
    help->page = text_page_alloc(help->page_view);
    text_page_set_icon(help->page, &popup_menu_help_icon);
    text_page_set_key(help->page, desktop_home_tab_help.key);
    text_page_set_callback(help->page, help_menu_page_closed, help);
    gui_add_view(help->gui, help->page_view, DESKTOP_VIEW_PRIORITY_HELP_PAGE);
}

static void help_menu_on_enter(Scene* scene, void* app) {
    UNUSED(app);
    HelpMenuData* help = scene_get_data(scene);
    furi_check(help);

    popup_menu_set_position(help->menu, HelpMenuItemQuickStart);
    popup_menu_show(help->menu, true);
}

static void help_menu_on_exit(Scene* scene, void* app) {
    UNUSED(app);
    HelpMenuData* help = scene_get_data(scene);
    furi_check(help);

    view_set_enabled(help->page_view, false);
    help_menu_close_submenu(help);
}

const SceneCallbacks scene_help_menu_callbacks = {
    .on_alloc = help_menu_on_alloc,
    .on_enter = help_menu_on_enter,
    .on_exit = help_menu_on_exit,
    .on_event = NULL,
};
