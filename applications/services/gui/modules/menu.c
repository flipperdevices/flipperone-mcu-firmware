#include "menu.h"
#include <m-array.h>
#include <gui/clay_helper.h>
#include <gui/gui.h>
#include <assets.h>
#include <gui/modules/window.h>

#define TAG "GuiMenu"

#define MENU_ID(x)           CLAY_SIDI(CLAY_STRING("Menu"), x)
// Clay keeps a scroll by its container's ID: one per view, or a menu opens scrolled as the last one was
#define MENU_ITEMS_ID(model) CLAY_IDI("MenuItems", (model)->view_id)

/* The settings style from the mock, which starts at the screen's x 1: the
 * path in gray, then lines 16 pixels tall, 21 apart, gray dividers between
 * them. A line: an optional 14 pixel icon and the label, the value at the right
 * edge; the selected one in the bold font in a frame, its value between < and >. */
#define MENU_X               1
#define MENU_TITLE_X         (MENU_X + 4)
#define MENU_TITLE_Y         17
#define MENU_LIST_X          (MENU_X + 7) // The dividers' left end, a pixel left of the lines
#define MENU_LIST_Y          30
#define MENU_LIST_WIDTH      241
#define MENU_LINE_HEIGHT     16
#define MENU_LINE_GAP        5
#define MENU_DIVIDER_Y       2 // In the gap between two lines
#define MENU_ICON_Y          1
#define MENU_ICON_GAP        4
#define MENU_TEXT_Y          3
#define MENU_VALUE_GAP       5
#define MENU_SELECTOR_X      (-4)
#define MENU_SELECTOR_Y      (-3)
#define MENU_SELECTOR_WIDTH  248
#define MENU_SELECTOR_HEIGHT 23
#define MENU_SCROLLBAR_X     (MENU_X + 252)
#define MENU_LIST_HEIGHT     (144 - MENU_LIST_Y) // To the bottom of the screen
#define MENU_SCROLL_STEP     15 // Pixels a frame

/* The list's box takes in the selection frame around any line, so the frame
 * is cut where the list scrolls and shows whole at either end of it */
#define MENU_LINE_X     (MENU_LIST_X + 1)
#define MENU_LINE_WIDTH (MENU_LIST_WIDTH - 2)
#define MENU_BOX_LEFT   (-MENU_SELECTOR_X)
#define MENU_BOX_RIGHT  (MENU_SELECTOR_WIDTH + MENU_SELECTOR_X - MENU_LINE_WIDTH)
#define MENU_BOX_TOP    (-MENU_SELECTOR_Y)
#define MENU_BOX_BOTTOM (MENU_SELECTOR_HEIGHT + MENU_SELECTOR_Y - MENU_LINE_HEIGHT)

/* The help of a line: a key at the bottom while the line is selected, and a
 * window over the menu while it is open, as the mock places them */
#define MENU_HELP_KEY_X       (MENU_X + 52)
#define MENU_HELP_KEY_Y       130
#define MENU_HELP_KEY         InputKey2
#define MENU_HELP_X           (MENU_X + 48)
#define MENU_HELP_Y           39
#define MENU_HELP_WIDTH       156
#define MENU_HELP_TITLE_X     23
#define MENU_HELP_TEXT_X      8
#define MENU_HELP_TEXT_Y      24
#define MENU_HELP_LINE_HEIGHT 11
#define MENU_HELP_BOTTOM      3 // Below the last line, the border included

static const Clay_Color COLOR_TITLE = {0xCC, 0xCC, 0xCC, 0xFF};
static const Clay_Color COLOR_DIVIDER = {0xCC, 0xCC, 0xCC, 0xFF};
static const Clay_Color COLOR_VALUE = {0x99, 0x99, 0x99, 0xFF};

struct Menu {
    View* view;
    MenuItemCallback callback;
    void* context;
};

struct MenuItem {
    char* label;
    size_t id;
    MenuItemSubType type;
    const Image* icon;
    char* help;
    union {
        char* sub_label;
        struct {
            FuriString* value_text;
            size_t value_index;
            size_t max_index;
            MenuItemSelectorCallback callback;
        } selector;
    };
};

ARRAY_DEF(MenuItemArray, MenuItem, M_POD_OPLIST); // TODO: dict, use id as key, sort by id

typedef struct {
    char* title;
    uint32_t view_id;
    MenuItemArray_t items;
    size_t position;
    bool help_open;

    // What the scrollbar shows, written after a layout and read by the next one's render
    bool show_scrollbar;
    WindowScroll scroll;
    ClayCustomElement selector;
    ClayCustomElement scrollbar;
    Window help_window;
} MenuViewModel;

static void menu_text(const char* text, uint16_t font, Clay_Color color) {
    CLAY_TEXT(clay_helper_string_from_chars(text), CLAY_TEXT_CONFIG({.fontId = font, .textColor = color, .wrapMode = CLAY_TEXT_WRAP_NONE}));
}

// The value at the right edge: gray, or between < and > on the selected line
static void menu_draw_value(MenuItem* item, bool selected) {
    const char* value = NULL;
    bool has_previous = false;
    bool has_next = false;
    if(item->type == MenuItemSubTypeLabel) {
        value = item->sub_label;
    } else if(item->type == MenuItemSubTypeSelector) {
        value = furi_string_get_cstr(item->selector.value_text);
        has_previous = item->selector.value_index > 0;
        has_next = item->selector.value_index + 1 < item->selector.max_index;
    }
    if(!value) return;

    CLAY(CLAY_ID_LOCAL("Value"), {.layout = {.layoutDirection = CLAY_LEFT_TO_RIGHT, .childGap = MENU_VALUE_GAP, .padding = {.top = MENU_TEXT_Y}}}) {
        const Clay_Color color = selected ? COLOR_BLACK : COLOR_VALUE;
        if(selected && has_previous) menu_text("<", FontBusy9, color);
        menu_text(value, FontBusy9, color);
        if(selected && has_next) menu_text(">", FontBusy9, color);
    }
}

static void menu_draw_item(MenuViewModel* model, MenuItem* item, size_t line_index, bool selected) {
    CLAY(
        MENU_ID(line_index),
        {
            .layout =
                {
                    .sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_FIXED(MENU_LINE_HEIGHT)},
                    .layoutDirection = CLAY_LEFT_TO_RIGHT,
                    .childGap = MENU_ICON_GAP,
                },
        }) {
        if(item->icon) {
            CLAY(CLAY_ID_LOCAL("IconSlot"), {.layout = {.padding = {.top = MENU_ICON_Y}}}) {
                CLAY(
                    CLAY_ID_LOCAL("Icon"),
                    {
                        .layout = {.sizing = {.width = CLAY_SIZING_FIXED(item->icon->width), .height = CLAY_SIZING_FIXED(item->icon->height)}},
                        .image = {.imageData = (void*)item->icon},
                    }){};
            }
        }
        CLAY(CLAY_ID_LOCAL("Label"), {.layout = {.padding = {.top = MENU_TEXT_Y}}}) {
            menu_text(item->label, selected ? FontBig : FontBusy9, COLOR_BLACK);
        }
        CLAY(CLAY_ID_LOCAL("Spacer"), {.layout = {.sizing = {.width = CLAY_SIZING_GROW(0)}}}){};
        menu_draw_value(item, selected);

        if(selected) {
            /* An explicit, line-independent ID: only one line is ever selected,
             * so it keeps one slot in Clay's element-id hashmap */
            CLAY(
                CLAY_ID("MenuSelector"),
                {
                    .layout = {.sizing = {.width = CLAY_SIZING_FIXED(MENU_SELECTOR_WIDTH), .height = CLAY_SIZING_FIXED(MENU_SELECTOR_HEIGHT)}},
                    .floating =
                        {
                            .offset = {MENU_SELECTOR_X, MENU_SELECTOR_Y},
                            .attachTo = CLAY_ATTACH_TO_PARENT,
                            // Over the dividers
                            .zIndex = 1,
                            .clipTo = CLAY_CLIP_TO_ATTACHED_PARENT,
                        },
                    .custom = {.customData = &model->selector},
                }){};
        }
    }
}

// The gap above a line with a divider across the list
static void menu_draw_divider(size_t line_index) {
    CLAY(CLAY_SIDI(CLAY_STRING("MenuGap"), line_index), {.layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_FIXED(MENU_LINE_GAP)}}}) {
        CLAY(
            CLAY_SIDI(CLAY_STRING("MenuDivider"), line_index),
            {
                .backgroundColor = COLOR_DIVIDER,
                .layout = {.sizing = {.width = CLAY_SIZING_FIXED(MENU_LIST_WIDTH), .height = CLAY_SIZING_FIXED(1)}},
                // Out of the list's padding, cut where the list scrolls
                .floating = {.offset = {-1, MENU_DIVIDER_Y}, .attachTo = CLAY_ATTACH_TO_PARENT, .clipTo = CLAY_CLIP_TO_ATTACHED_PARENT},
            }){};
    }
}

static MenuItem* menu_selected(MenuViewModel* model) {
    return model->position < MenuItemArray_size(model->items) ? MenuItemArray_get(model->items, model->position) : NULL;
}

// The window with the selected line's help, its label as the title
static void menu_draw_help(MenuItem* item, Window* window) {
    size_t lines = 1;
    for(const char* c = item->help; *c; c++)
        if(*c == '\n') lines++;
    const uint16_t height = MENU_HELP_TEXT_Y + lines * MENU_HELP_LINE_HEIGHT + MENU_HELP_BOTTOM;

    const WindowLayout layout = {
        .icon = &popup_menu_help_icon,
        .title = item->label,
        .title_x = MENU_HELP_TITLE_X,
        .layout = {.sizing = {.width = CLAY_SIZING_FIXED(MENU_HELP_WIDTH + WINDOW_SHADOW), .height = CLAY_SIZING_FIXED(height + WINDOW_SHADOW)}},
        .offset = {MENU_HELP_X, MENU_HELP_Y},
    };
    window_layout_begin(window, &layout);
    const char* line = item->help;
    for(size_t i = 0; i < lines; i++) {
        const char* end = strchr(line, '\n');
        const size_t length = end ? (size_t)(end - line) : strlen(line);
        CLAY(
            CLAY_IDI("MenuHelpLine", i),
            {.floating = {
                 .offset = {MENU_HELP_TEXT_X, MENU_HELP_TEXT_Y + i * MENU_HELP_LINE_HEIGHT}, .attachTo = CLAY_ATTACH_TO_PARENT, .zIndex = WINDOW_Z_INDEX}}) {
            CLAY_TEXT(
                ((Clay_String){.length = length, .chars = line}),
                CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
        }
        line += length + (end ? 1 : 0);
    }
    window_layout_end();
}

static bool menu_layout_callback(void* _model) {
    MenuViewModel* model = _model;
    furi_assert(model);

    CLAY(
        CLAY_APP_ID("Root"),
        {
            .backgroundColor = COLOR_WHITE,
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
        }) {
        if(model->title) {
            CLAY(CLAY_APP_ID("Title"), {.floating = {.offset = {MENU_TITLE_X, MENU_TITLE_Y}, .attachTo = CLAY_ATTACH_TO_ROOT}}) {
                menu_text(model->title, FontBody, COLOR_TITLE);
            }
        }
        CLAY(
            MENU_ITEMS_ID(model),
            {
                .layout =
                    {
                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                        .sizing =
                            {.width = CLAY_SIZING_FIXED(MENU_BOX_LEFT + MENU_LINE_WIDTH + MENU_BOX_RIGHT),
                             .height = CLAY_SIZING_FIXED(MENU_LIST_HEIGHT + MENU_BOX_TOP)},
                        .padding = {.left = MENU_BOX_LEFT, .right = MENU_BOX_RIGHT, .top = MENU_BOX_TOP, .bottom = MENU_BOX_BOTTOM},
                    },
                .floating = {.offset = {MENU_LINE_X - MENU_BOX_LEFT, MENU_LIST_Y - MENU_BOX_TOP}, .attachTo = CLAY_ATTACH_TO_ROOT},
                .clip = {.vertical = true, .childOffset = Clay_GetScrollOffset()},
            }) {
            size_t line_index = 0;
            MenuItemArray_it_t it;
            for(MenuItemArray_it(it, model->items); !MenuItemArray_end_p(it); MenuItemArray_next(it)) {
                if(line_index) menu_draw_divider(line_index);
                menu_draw_item(model, MenuItemArray_ref(it), line_index, line_index == model->position);
                line_index++;
            }
        }
        MenuItem* selected = menu_selected(model);
        if(selected && selected->help) {
            CLAY(
                CLAY_ID("MenuHelpKey"),
                {
                    .layout = {.sizing = {.width = CLAY_SIZING_FIXED(menu_help_key.width), .height = CLAY_SIZING_FIXED(menu_help_key.height)}},
                    .floating = {.offset = {MENU_HELP_KEY_X, MENU_HELP_KEY_Y}, .attachTo = CLAY_ATTACH_TO_ROOT},
                    .image = {.imageData = (void*)&menu_help_key},
                }){};
            if(model->help_open) menu_draw_help(selected, &model->help_window);
        }
        if(model->show_scrollbar) {
            CLAY(
                CLAY_ID("Scrollbar"),
                {
                    .layout = {.sizing = {.width = CLAY_SIZING_FIXED(WINDOW_SCROLLBAR_WIDTH), .height = CLAY_SIZING_FIXED(MENU_LIST_HEIGHT)}},
                    .floating = {.offset = {MENU_SCROLLBAR_X, MENU_LIST_Y}, .attachTo = CLAY_ATTACH_TO_ROOT},
                    .custom = {.customData = &model->scrollbar},
                }){};
        }
    }

    return false;
}

static bool menu_post_layout_callback(void* _model) {
    MenuViewModel* model = _model;
    furi_check(model);

    bool need_redraw = false;

    Clay_ElementId scrollable_container = MENU_ITEMS_ID(model);
    Clay_ScrollContainerData scroll_data = Clay_GetScrollContainerData(scrollable_container);
    Clay_ElementData box = Clay_GetElementData(scrollable_container);
    Clay_ElementData line = Clay_GetElementData(MENU_ID(model->position));
    if(scroll_data.found && box.found && line.found) {
        /* Toward the selected line's frame in view. The box's padding holds the
         * frame of the first and the last line, so this stays within the
         * scroll Clay allows. */
        const float offset = -scroll_data.scrollPosition->y;
        const float frame_top = line.boundingBox.y - box.boundingBox.y + offset + MENU_SELECTOR_Y;
        const float frame_bottom = frame_top + MENU_SELECTOR_HEIGHT;
        float target = offset;
        if(frame_top < offset) {
            target = frame_top;
        } else if(frame_bottom > offset + box.boundingBox.height) {
            target = frame_bottom - box.boundingBox.height;
        }
        if(target != offset) {
            const float step = CLAY__MAX(-MENU_SCROLL_STEP, CLAY__MIN(MENU_SCROLL_STEP, target - offset));
            scroll_data.scrollPosition->y = -(offset + step);
            need_redraw = true;
        }
    }

    if(scroll_data.found) {
        const float container_height = scroll_data.scrollContainerDimensions.height;
        const float content_height = scroll_data.contentDimensions.height;
        const bool show = content_height > container_height;
        if(show != model->show_scrollbar) need_redraw = true;
        model->show_scrollbar = show;
        if(show) {
            model->scroll = (WindowScroll){
                .first = (size_t)(-scroll_data.scrollPosition->y),
                .visible = (size_t)container_height,
                .total = (size_t)content_height,
            };
        }
    }

    return need_redraw;
}

static void menu_process_up_down(Menu* menu, int8_t delta) {
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            size_t items_count = MenuItemArray_size(model->items);
            if(items_count > 0) {
                size_t new_position = (model->position + delta + items_count) % items_count;
                model->position = new_position;
            }
        },
        true);
}

static void menu_process_left_right(Menu* menu, int8_t delta) {
    MenuItem* selected_item = NULL;
    size_t new_index = 0;
    MenuItemSelectorCallback callback = NULL;

    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            selected_item = MenuItemArray_get(model->items, model->position);
            furi_check(selected_item);
            if(selected_item->type == MenuItemSubTypeSelector) {
                size_t index_max = selected_item->selector.max_index;
                new_index = selected_item->selector.value_index;
                const size_t old_index = new_index;
                if(new_index < -delta && delta < 0) {
                    new_index = 0;
                } else if(new_index + delta >= index_max && delta > 0) {
                    new_index = index_max - 1;
                } else {
                    new_index += delta;
                }
                // At the end of the values a press changes nothing
                if(new_index != old_index) {
                    callback = selected_item->selector.callback;
                    furi_check(callback);
                }
            }
        },
        false);
    if(callback) {
        callback(selected_item, new_index, menu->context);
    }
}

static bool menu_input_callback(InputEvent* event, void* context) {
    furi_check(context);
    Menu* menu = context;
    bool consumed = false;

    // The help key opens the selected line's help; while it is open, it or Back closes it
    bool help_open = false;
    bool has_help = false;
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            help_open = model->help_open;
            MenuItem* selected = menu_selected(model);
            has_help = selected && selected->help;
        },
        false);
    if(help_open) {
        if(event->type == InputTypePress && (event->key == InputKeyBack || event->key == MENU_HELP_KEY)) {
            with_view_model(menu->view, MenuViewModel * model, { model->help_open = false; }, true);
        }
        return true;
    }
    if(has_help && event->type == InputTypePress && event->key == MENU_HELP_KEY) {
        with_view_model(menu->view, MenuViewModel * model, { model->help_open = true; }, true);
        return true;
    }

    if(event->type == InputTypePress && event->key == InputKeyOk) {
        size_t selected_id = 0;
        MenuItem* selected_item = NULL;
        with_view_model(
            menu->view,
            MenuViewModel * model,
            {
                selected_item = MenuItemArray_get(model->items, model->position);
                furi_check(selected_item);
                selected_id = selected_item->id;
            },
            false);
        if(menu->callback) {
            menu->callback(selected_item, selected_id, menu->context);
        }
        consumed = true;
    } else if(event->type == InputTypePress && event->key == InputKeyBack) {
        if(menu->callback) {
            menu->callback(NULL, 0, menu->context);
        }
        consumed = true;
    } else if(event->type == InputTypePress || event->type == InputTypeRepeat) {
        if(event->key == InputKeyUp || event->key == InputKeyDown) {
            menu_process_up_down(menu, event->key == InputKeyUp ? -1 : 1);
            consumed = true;
        } else if(event->key == InputKeyLeft || event->key == InputKeyRight) {
            menu_process_left_right(menu, event->key == InputKeyLeft ? -1 : 1);
            consumed = true;
        }
    }

    return consumed;
}

Menu* menu_alloc(View* view) {
    furi_check(view);
    Menu* menu = malloc(sizeof(Menu));
    menu->view = view;

    view_allocate_model(menu->view, ViewModelTypeLockFree, sizeof(MenuViewModel));
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            model->view_id = (uint32_t)(uintptr_t)view;
            MenuItemArray_init(model->items);
            model->selector.render = window_render_selector;
            model->scrollbar.render = window_render_scrollbar;
            model->scrollbar.context = &model->scroll;
            window_init(&model->help_window);
        },
        false);

    view_set_layout_callback(menu->view, menu_layout_callback);
    view_set_post_layout_callback(menu->view, menu_post_layout_callback);
    view_set_input_callback(menu->view, menu_input_callback, menu);

    return menu;
}

void menu_free(Menu* menu) {
    furi_check(menu);
    menu->callback = NULL;
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            if(model->title) free(model->title);
            MenuItemArray_it_t it;
            for(MenuItemArray_it(it, model->items); !MenuItemArray_end_p(it); MenuItemArray_next(it)) {
                MenuItem* item = MenuItemArray_ref(it);

                if(item->label) free(item->label);
                if(item->help) free(item->help);

                if(item->type == MenuItemSubTypeLabel) {
                    if(item->sub_label) free(item->sub_label);
                } else if(item->type == MenuItemSubTypeSelector) {
                    furi_string_free(item->selector.value_text);
                }
            }
            MenuItemArray_clear(model->items);
        },
        false);
    view_set_layout_callback(menu->view, NULL);
    view_set_post_layout_callback(menu->view, NULL);
    view_set_input_callback(menu->view, NULL, NULL);
    view_free_model(menu->view);
    free(menu);
}

void menu_set_title(Menu* menu, const char* title) {
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            if(model->title) free(model->title);
            model->title = title ? strdup(title) : NULL;
        },
        true);
}

void menu_set_position(Menu* menu, size_t item_id) {
    furi_check(menu);
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            size_t position = 0;
            MenuItemArray_it_t it;
            for(MenuItemArray_it(it, model->items); !MenuItemArray_end_p(it); MenuItemArray_next(it)) {
                MenuItem* item = MenuItemArray_ref(it);
                if(item->id == item_id) {
                    model->position = position;
                    break;
                }
                position++;
            }
        },
        true);
}

size_t menu_get_selected_id(Menu* menu) {
    furi_check(menu);
    size_t id = 0;
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            MenuItem* selected = menu_selected(model);
            if(selected) id = selected->id;
        },
        false);
    return id;
}

void menu_set_callback(Menu* menu, MenuItemCallback callback, void* context) {
    furi_check(menu);
    menu->callback = callback;
    menu->context = context;
}

MenuItem* menu_add_item(Menu* menu, const char* label, size_t id, MenuItemSubType type) {
    furi_check(menu);
    furi_check(label);
    MenuItem* item = NULL;

    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            item = MenuItemArray_push_new(model->items);

            item->label = strdup(label);
            item->id = id;
            item->type = type;
            if(type == MenuItemSubTypeSelector) {
                item->selector.value_text = furi_string_alloc();
            }
        },
        true);
    return item;
}

void menu_item_sublabel_set(Menu* menu, MenuItem* item, const char* text) {
    furi_check(menu);
    furi_check(item);
    furi_check(item->type == MenuItemSubTypeLabel);
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            if(item->sub_label) free(item->sub_label);
            item->sub_label = text ? strdup(text) : NULL;
        },
        true);
}

void menu_item_selector_configure(Menu* menu, MenuItem* item, size_t max_count, MenuItemSelectorCallback callback) {
    furi_check(menu);
    furi_check(item);
    furi_check(item->type == MenuItemSubTypeSelector);
    furi_check(callback);
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            item->selector.max_index = max_count;
            item->selector.callback = callback;
        },
        false);
}

void menu_item_selector_set_value(Menu* menu, MenuItem* item, size_t index, const char* text) {
    furi_check(menu);
    furi_check(item);
    furi_check(item->type == MenuItemSubTypeSelector);
    furi_check(item->selector.max_index > 0);
    furi_check(index < item->selector.max_index);
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            item->selector.value_index = index;
            furi_string_set(item->selector.value_text, text);
        },
        true);
}

size_t menu_item_selector_get_value(Menu* menu, MenuItem* item) {
    furi_check(menu);
    furi_check(item);
    furi_check(item->type == MenuItemSubTypeSelector);
    size_t index = 0;
    with_view_model(menu->view, MenuViewModel * model, { index = item->selector.value_index; }, false);
    return index;
}

void menu_item_set_icon(Menu* menu, MenuItem* item, const Image* icon) {
    furi_check(menu);
    furi_check(item);
    with_view_model(menu->view, MenuViewModel * model, { item->icon = icon; }, true);
}

void menu_item_set_help(Menu* menu, MenuItem* item, const char* help) {
    furi_check(menu);
    furi_check(item);
    with_view_model(
        menu->view,
        MenuViewModel * model,
        {
            if(item->help) free(item->help);
            item->help = help ? strdup(help) : NULL;
            // Its window closes with it, or it would take the keys unseen
            if(!item->help && menu_selected(model) == item) model->help_open = false;
        },
        true);
}
