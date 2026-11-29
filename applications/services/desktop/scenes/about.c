#include "../desktop_i.h"
#include "../scene.h"
#include <assets.h>
#include <gui/clay_helper.h>
#include <furi_hal_version.h>

#define TAG "About"

/* The pages from the mock, which starts at the screen's x 1: the path, a page,
 * its number at the bottom, tabs on the edges to the pages before and after.
 * The first page tells this device; the others are pictures of the mock. */
#define ABOUT_X           1
#define ABOUT_PAGES       4
#define ABOUT_PATH_X      (ABOUT_X + 4)
#define ABOUT_PATH_Y      13
#define ABOUT_PAGE_X      (ABOUT_X + 10)
#define ABOUT_PAGE_Y      24
#define ABOUT_NUMBER_Y    129
#define ABOUT_TAB_LEFT_X  ABOUT_X
#define ABOUT_TAB_RIGHT_X (ABOUT_X + 246)
#define ABOUT_TAB_Y       53
#define ABOUT_TITLE_X     (ABOUT_X + 24)
#define ABOUT_TITLE_Y     30
#define ABOUT_HARDWARE_X  (ABOUT_X + 95)
#define ABOUT_HARDWARE_Y  33
#define ABOUT_LABEL_RIGHT (ABOUT_X + 49) // Right after the labels
#define ABOUT_VALUE_X     (ABOUT_X + 52)
#define ABOUT_NAME_Y      47
#define ABOUT_SERIAL_Y    59
#define ABOUT_TEXT_X      (ABOUT_X + 24)
#define ABOUT_TEXT_Y      82
#define ABOUT_LINE_HEIGHT 11
#define ABOUT_QR_X        (ABOUT_X + 165)
#define ABOUT_QR_Y        43

static const Clay_Color COLOR_LABEL = {0x69, 0x69, 0x69, 0xFF};

static const char* const about_compliance_lines[] = {
    "For all compliance",
    "certificates, please visit:",
    "www.flipp.dev/compliance",
};

static const Image* const about_pages[ABOUT_PAGES] = {
    NULL, // This device
    &about_page_2,
    &about_page_3,
    &about_page_4,
};

typedef struct {
    size_t page;
    FuriString* number;
    FuriString* hardware;
    FuriString* name;
    FuriString* serial;
} AboutModel;

typedef struct {
    Desktop* desktop;
} AboutData;

static void about_text(Clay_ElementId id, float x, float y, const char* text, uint16_t font, Clay_Color color) {
    CLAY(id, {.floating = {.offset = {x, y}, .attachTo = CLAY_ATTACH_TO_ROOT}}) {
        CLAY_TEXT(clay_helper_string_from_chars(text), CLAY_TEXT_CONFIG({.fontId = font, .textColor = color, .wrapMode = CLAY_TEXT_WRAP_NONE}));
    }
}

static void about_image(Clay_ElementId id, float x, float y, const Image* image) {
    CLAY(
        id,
        {
            .layout = {.sizing = {.width = CLAY_SIZING_FIXED(image->width), .height = CLAY_SIZING_FIXED(image->height)}},
            .floating = {.offset = {x, y}, .attachTo = CLAY_ATTACH_TO_ROOT},
            .image = {.imageData = (void*)image},
        }){};
}

// A gray label ending before its value
static void about_field(Clay_ElementId label_id, Clay_ElementId value_id, float y, const char* label, FuriString* value) {
    CLAY(
        label_id,
        {.floating = {
             .offset = {ABOUT_LABEL_RIGHT, y},
             .attachPoints = {.element = CLAY_ATTACH_POINT_RIGHT_TOP, .parent = CLAY_ATTACH_POINT_LEFT_TOP},
             .attachTo = CLAY_ATTACH_TO_ROOT}}) {
        CLAY_TEXT(clay_helper_string_from_chars(label), CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_LABEL, .wrapMode = CLAY_TEXT_WRAP_NONE}));
    }
    about_text(value_id, ABOUT_VALUE_X, y, furi_string_get_cstr(value), FontBody, COLOR_BLACK);
}

static void about_device_page(AboutModel* model) {
    about_text(CLAY_APP_ID("Title"), ABOUT_TITLE_X, ABOUT_TITLE_Y, "Flipper One", FontBig, COLOR_BLACK);
    about_text(CLAY_APP_ID("Hardware"), ABOUT_HARDWARE_X, ABOUT_HARDWARE_Y, furi_string_get_cstr(model->hardware), FontBody, COLOR_BLACK);
    about_field(CLAY_APP_ID("NameLabel"), CLAY_APP_ID("Name"), ABOUT_NAME_Y, "Name:", model->name);
    about_field(CLAY_APP_ID("SerialLabel"), CLAY_APP_ID("Serial"), ABOUT_SERIAL_Y, "Serial:", model->serial);
    for(size_t i = 0; i < COUNT_OF(about_compliance_lines); i++) {
        about_text(CLAY_IDI("AboutLine", i), ABOUT_TEXT_X, ABOUT_TEXT_Y + i * ABOUT_LINE_HEIGHT, about_compliance_lines[i], FontBody, COLOR_BLACK);
    }
    about_image(CLAY_APP_ID("Qr"), ABOUT_QR_X, ABOUT_QR_Y, &about_compliance_qr);
}

static bool about_layout(void* _model) {
    AboutModel* model = _model;
    furi_assert(model);

    CLAY(
        CLAY_APP_ID("Root"),
        {
            .backgroundColor = COLOR_WHITE,
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
        }) {
        about_text(CLAY_APP_ID("Path"), ABOUT_PATH_X, ABOUT_PATH_Y, "> Settings > About", FontBody, COLOR_LABEL);
        if(about_pages[model->page]) {
            about_image(CLAY_APP_ID("Page"), ABOUT_PAGE_X, ABOUT_PAGE_Y, about_pages[model->page]);
        } else {
            about_device_page(model);
        }
        if(model->page > 0) about_image(CLAY_APP_ID("TabLeft"), ABOUT_TAB_LEFT_X, ABOUT_TAB_Y, &about_page_left);
        if(model->page + 1 < ABOUT_PAGES) about_image(CLAY_APP_ID("TabRight"), ABOUT_TAB_RIGHT_X, ABOUT_TAB_Y, &about_page_right);

        // The number centered at the bottom: the mock's middle is the screen's
        CLAY(
            CLAY_APP_ID("Number"),
            {.floating = {
                 .offset = {0, ABOUT_NUMBER_Y},
                 .attachPoints = {.element = CLAY_ATTACH_POINT_CENTER_TOP, .parent = CLAY_ATTACH_POINT_CENTER_TOP},
                 .attachTo = CLAY_ATTACH_TO_ROOT}}) {
            CLAY_TEXT(
                clay_helper_string_from(model->number), CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_LABEL, .wrapMode = CLAY_TEXT_WRAP_NONE}));
        }
    }
    return false;
}

static void about_turn(View* view, int8_t delta) {
    with_view_model(
        view,
        AboutModel * model,
        {
            const int32_t page = (int32_t)model->page + delta;
            if(page >= 0 && page < ABOUT_PAGES) {
                model->page = page;
                furi_string_printf(model->number, "Page %d/%d", (int)page + 1, ABOUT_PAGES);
            }
        },
        true);
}

static bool about_input(InputEvent* event, void* context) {
    Scene* scene = context;
    AboutData* data = scene_get_data(scene);
    if(event->type != InputTypePress && event->type != InputTypeRepeat) return false;
    if(event->key == InputKeyLeft || event->key == InputKeyRight) {
        about_turn(scene_get_view(scene), event->key == InputKeyLeft ? -1 : 1);
        return true;
    }
    if(event->key == InputKeyBack && event->type == InputTypePress) {
        desktop_send_scene_event(data->desktop, DesktopSceneEventTypeEnterSettingsMenu, scene);
        return true;
    }
    return false;
}

static void about_on_alloc(Scene* scene, void* context) {
    AboutData* data = malloc(sizeof(AboutData));
    data->desktop = context;
    scene_set_data(scene, data);

    View* view = scene_get_view(scene);
    view_allocate_model(view, ViewModelTypeLocking, sizeof(AboutModel));
    with_view_model(
        view,
        AboutModel * model,
        {
            model->number = furi_string_alloc();
            model->name = furi_string_alloc_set(furi_hal_version_get_name_ptr() ? furi_hal_version_get_name_ptr() : "Unknown");
            model->serial = furi_string_alloc();
            furi_hal_version_get_uid_str(model->serial);
            if(furi_hal_version_is_otp_valid(FuriHalOtpBlock1)) {
                model->hardware =
                    furi_string_alloc_printf("F%uB%uC%u", furi_hal_version_get_hw_target(), furi_hal_version_get_hw_body(), furi_hal_version_get_hw_connect());
            } else {
                model->hardware = furi_string_alloc_set("Unknown");
            }
        },
        false);
    view_set_layout_callback(view, about_layout);
    view_set_input_callback(view, about_input, scene);
}

static void about_on_enter(Scene* scene, void* app) {
    UNUSED(app);
    // From the first page each time
    with_view_model(
        scene_get_view(scene),
        AboutModel * model,
        {
            model->page = 0;
            furi_string_printf(model->number, "Page 1/%d", ABOUT_PAGES);
        },
        true);
}

const SceneCallbacks scene_about_callbacks = {
    .on_alloc = about_on_alloc,
    .on_enter = about_on_enter,
    .on_exit = NULL,
    .on_event = NULL,
};
