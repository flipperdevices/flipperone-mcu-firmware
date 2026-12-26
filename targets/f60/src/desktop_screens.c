#include <desktop/desktop_screens.h>
#include <gui/gui.h>
#include <gui/clay_helper.h>
#include <version.h>

#define TAG "DesktopScreens"

struct DesktopScreens {
    View* view;
};

static void desktop_screens_text(Clay_String text, uint16_t font) {
    CLAY_TEXT(text, CLAY_TEXT_CONFIG({.fontId = font, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
}

static bool desktop_screens_layout(void* model) {
    UNUSED(model);
    CLAY(
        CLAY_APP_ID("Root"),
        {
            .backgroundColor = COLOR_WHITE,
            .layout =
                {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)},
                    .childAlignment = {.x = CLAY_ALIGN_X_CENTER, .y = CLAY_ALIGN_Y_CENTER},
                    .childGap = 8,
                },
        }) {
        desktop_screens_text(CLAY_STRING("FlipCTL"), FontBig2x);
        desktop_screens_text(CLAY_STRING("Control Board"), FontBig2x);
        desktop_screens_text(clay_helper_string_from_chars(version_get_version(NULL)), FontBody);
        desktop_screens_text(CLAY_STRING("Waiting for host"), FontBody);
    }
    return false;
}

DesktopScreens* desktop_screens_alloc(Desktop* desktop) {
    UNUSED(desktop);
    DesktopScreens* screens = malloc(sizeof(DesktopScreens));
    screens->view = view_alloc();
    view_set_layout_callback(screens->view, desktop_screens_layout);

    Gui* gui = furi_record_open(RECORD_GUI);
    gui_add_view(gui, screens->view, GuiViewPriorityDesktop);
    furi_record_close(RECORD_GUI);
    return screens;
}

void desktop_screens_event(DesktopScreens* screens, uint32_t event, void* data) {
    UNUSED(screens);
    UNUSED(event);
    UNUSED(data);
}

void desktop_screens_app_closed(DesktopScreens* screens) {
    UNUSED(screens);
}
