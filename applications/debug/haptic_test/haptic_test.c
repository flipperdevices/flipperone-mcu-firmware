#include <furi.h>
#include <gui/gui.h>
#include <gui/clay_helper.h>
#include <gui/modules/elements.h>
#include <haptic/haptic.h>
#include "haptic_effect_name.h"
#include <drivers/drv2605l/drv2605l_effect.h>

#define TAG "HapticTest"

#define HAPTIC_TEST_EFFECT_FIRST    Drv2605lEffectStrongClick_100
#define HAPTIC_TEST_EFFECT_LAST     (Drv2605lEffectCountMax - 1)
#define HAPTIC_TEST_CALIBRATE_KEY   InputKey5
#define HAPTIC_TEST_CALIBRATE_INDEX 4

// 0 plays the whole effect
static const uint32_t haptic_test_lengths_ms[] = {0, 10, 20, 30, 50, 100, 200, 500, 1000, 2000};

typedef enum {
    HapticTestStatusReady,
    HapticTestStatusPlayed,
    HapticTestStatusOff,
    HapticTestStatusNoDevice,
    HapticTestStatusCalibrating,
    HapticTestStatusCalibrated,
    HapticTestStatusCalibrationFailed,
} HapticTestStatus;

static const char* const haptic_test_status_text[] = {
    [HapticTestStatusReady] = "Ready",
    [HapticTestStatusPlayed] = "Played",
    [HapticTestStatusOff] = "Haptics are off in Settings",
    [HapticTestStatusNoDevice] = "No haptic driver found",
    [HapticTestStatusCalibrating] = "Calibrating...",
    [HapticTestStatusCalibrated] = "Calibrated and saved",
    [HapticTestStatusCalibrationFailed] = "Calibration failed",
};

typedef struct {
    uint32_t effect;
    size_t length_index;
    HapticTestStatus status;
    bool calibrate_pressed;
    char effect_number[12];
    char length[16];
} HapticTestModel;

typedef struct {
    Gui* gui;
    View* view;
    FuriEventLoop* event_loop;
    FuriThread* thread;
    FuriMessageQueue* calibrate_queue;
    Haptic* haptic;
    bool has_device;
    bool scrolled; // Effect changed by a held key: play it on release
} HapticTest;

static void haptic_test_label_value(Clay_ElementId id, Clay_String label, Clay_String value) {
    CLAY(id, {.layout = {.sizing = {.width = CLAY_SIZING_GROW(0)}, .childGap = 6, .childAlignment = {.y = CLAY_ALIGN_Y_CENTER}}}) {
        CLAY_TEXT(label, CLAY_TEXT_CONFIG({.fontId = FontButton, .textColor = COLOR_BLACK}));
        CLAY_TEXT(value, CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK}));
    }
}

static bool haptic_test_layout(void* _model) {
    furi_assert(_model);
    HapticTestModel* model = (HapticTestModel*)_model;

    CLAY(
        CLAY_APP_ID("Screen"),
        {
            .backgroundColor = COLOR_WHITE,
            .layout =
                {
                    .layoutDirection = CLAY_TOP_TO_BOTTOM,
                    .sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)},
                    // Bottom: room for the softkey
                    .padding = {4, 4, 2, 18},
                    .childGap = 3,
                },
        }) {
        CLAY(CLAY_APP_ID("Header"), {.layout = {.sizing = {.width = CLAY_SIZING_GROW(0)}, .childAlignment = {.x = CLAY_ALIGN_X_CENTER}}}) {
            CLAY_TEXT(CLAY_STRING("Haptic Test"), CLAY_TEXT_CONFIG({.fontId = FontButton, .textColor = COLOR_BLACK}));
        }

        CLAY(
            CLAY_APP_ID("Box"),
            {
                .border = {.color = COLOR_BLACK, .width = {.top = 1, .left = 1, .right = 1, .bottom = 1}},
                .cornerRadius = CLAY_CORNER_RADIUS(4),
                .clip = {.vertical = true},
                .layout =
                    {
                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                        .sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)},
                        .padding = {6, 6, 4, 4},
                        .childGap = 4,
                    },
            }) {
            haptic_test_label_value(CLAY_APP_ID("Effect"), CLAY_STRING("Effect"), clay_helper_string_from_chars(model->effect_number));
            CLAY_TEXT(clay_helper_string_from_chars(haptic_effect_names[model->effect]), CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK}));
            haptic_test_label_value(CLAY_APP_ID("Length"), CLAY_STRING("Length"), clay_helper_string_from_chars(model->length));
            CLAY(CLAY_APP_ID("Spacer"), {.layout = {.sizing = {.height = CLAY_SIZING_GROW(0)}}}) {
            }
            CLAY_TEXT(clay_helper_string_from_chars(haptic_test_status_text[model->status]), CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK}));
        }

        CLAY_TEXT(CLAY_STRING("Up/Down: effect   Left/Right: length   OK: play"), CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK}));
    }

    elements_softkey_button_element(HAPTIC_TEST_CALIBRATE_INDEX, "Calibrate", false, model->calibrate_pressed);
    return false;
}

static void haptic_test_update_strings(HapticTestModel* model) {
    snprintf(model->effect_number, sizeof(model->effect_number), "%lu / %u", model->effect, (unsigned)HAPTIC_TEST_EFFECT_LAST);
    uint32_t length_ms = haptic_test_lengths_ms[model->length_index];
    if(length_ms == 0) {
        snprintf(model->length, sizeof(model->length), "Whole effect");
    } else {
        snprintf(model->length, sizeof(model->length), "%lu ms", length_ms);
    }
}

// Runs with the view model locked
static void haptic_test_play(HapticTest* instance, HapticTestModel* model) {
    if(model->status == HapticTestStatusCalibrating) {
        return;
    }
    if(!instance->has_device) {
        model->status = HapticTestStatusNoDevice;
    } else if(haptic_play_effect(instance->haptic, model->effect, haptic_test_lengths_ms[model->length_index])) {
        model->status = HapticTestStatusPlayed;
    } else {
        model->status = HapticTestStatusOff;
    }
}

static void haptic_test_step_effect(HapticTestModel* model, int32_t step) {
    const uint32_t count = HAPTIC_TEST_EFFECT_LAST - HAPTIC_TEST_EFFECT_FIRST + 1;
    model->effect = HAPTIC_TEST_EFFECT_FIRST + (model->effect - HAPTIC_TEST_EFFECT_FIRST + count + step) % count;
    haptic_test_update_strings(model);
}

static void haptic_test_step_length(HapticTestModel* model, int32_t step) {
    if(step < 0 && model->length_index > 0) {
        model->length_index--;
    } else if(step > 0 && model->length_index + 1 < COUNT_OF(haptic_test_lengths_ms)) {
        model->length_index++;
    }
    haptic_test_update_strings(model);
}

static bool haptic_test_input(InputEvent* event, void* context) {
    furi_check(context);
    HapticTest* instance = context;
    bool consumed = true;

    if(event->key == InputKeyBack) {
        if(event->type == InputTypePress) {
            furi_thread_signal(instance->thread, FuriSignalExit, NULL);
        }
    } else if(event->key == InputKeyUp || event->key == InputKeyDown) {
        const int32_t step = event->key == InputKeyUp ? 1 : -1;
        with_view_model(
            instance->view,
            HapticTestModel * model,
            {
                if(event->type == InputTypePress) {
                    instance->scrolled = false;
                    haptic_test_step_effect(model, step);
                    haptic_test_play(instance, model);
                } else if(event->type == InputTypeRepeat) {
                    instance->scrolled = true;
                    haptic_test_step_effect(model, step);
                } else if(event->type == InputTypeRelease && instance->scrolled) {
                    instance->scrolled = false;
                    haptic_test_play(instance, model);
                }
            },
            true);
    } else if(event->key == InputKeyLeft || event->key == InputKeyRight) {
        if(event->type == InputTypePress || event->type == InputTypeRepeat) {
            const int32_t step = event->key == InputKeyRight ? 1 : -1;
            with_view_model(instance->view, HapticTestModel * model, { haptic_test_step_length(model, step); }, true);
        }
    } else if(event->key == InputKeyOk) {
        if(event->type == InputTypePress) {
            with_view_model(instance->view, HapticTestModel * model, { haptic_test_play(instance, model); }, true);
        }
    } else if(event->key == HAPTIC_TEST_CALIBRATE_KEY) {
        if(event->type == InputTypePress) {
            bool start = false;
            with_view_model(
                instance->view,
                HapticTestModel * model,
                {
                    model->calibrate_pressed = true;
                    if(!instance->has_device) {
                        model->status = HapticTestStatusNoDevice;
                    } else if(model->status != HapticTestStatusCalibrating) {
                        model->status = HapticTestStatusCalibrating;
                        start = true;
                    }
                },
                true);
            if(start) {
                // Calibration blocks for about a second: keep it off the GUI thread
                const uint8_t request = 0;
                furi_check(furi_message_queue_put(instance->calibrate_queue, &request, 0) == FuriStatusOk);
            }
        } else if(event->type == InputTypeRelease) {
            with_view_model(instance->view, HapticTestModel * model, { model->calibrate_pressed = false; }, true);
        }
    } else {
        consumed = false;
    }

    return consumed;
}

static void haptic_test_calibrate_callback(FuriEventLoopObject* object, void* context) {
    HapticTest* instance = context;
    furi_assert(object == instance->calibrate_queue);
    uint8_t request;
    furi_check(furi_message_queue_get(instance->calibrate_queue, &request, 0) == FuriStatusOk);

    const bool ok = haptic_force_auto_calibrate(instance->haptic);
    with_view_model(instance->view, HapticTestModel * model, { model->status = ok ? HapticTestStatusCalibrated : HapticTestStatusCalibrationFailed; }, true);
}

static HapticTest* haptic_test_alloc(void) {
    HapticTest* instance = malloc(sizeof(HapticTest));
    instance->gui = furi_record_open(RECORD_GUI);
    instance->event_loop = furi_event_loop_alloc();
    instance->thread = furi_thread_get_current();
    instance->haptic = furi_record_open(RECORD_HAPTIC);
    instance->has_device = haptic_is_device_initialized(instance->haptic, NULL);

    instance->calibrate_queue = furi_message_queue_alloc(1, sizeof(uint8_t));
    furi_event_loop_subscribe_message_queue(instance->event_loop, instance->calibrate_queue, FuriEventLoopEventIn, haptic_test_calibrate_callback, instance);

    instance->view = view_alloc();
    view_allocate_model(instance->view, ViewModelTypeLockFree, sizeof(HapticTestModel));
    with_view_model(
        instance->view,
        HapticTestModel * model,
        {
            model->effect = HAPTIC_TEST_EFFECT_FIRST;
            model->status = instance->has_device ? HapticTestStatusReady : HapticTestStatusNoDevice;
            haptic_test_update_strings(model);
        },
        false);

    view_set_layout_callback(instance->view, haptic_test_layout);
    view_set_input_callback(instance->view, haptic_test_input, instance);
    gui_add_view(instance->gui, instance->view, GuiViewPriorityApplication);
    return instance;
}

static void haptic_test_free(HapticTest* instance) {
    gui_remove_view(instance->gui, instance->view);
    furi_record_close(RECORD_GUI);
    furi_event_loop_unsubscribe(instance->event_loop, instance->calibrate_queue);
    furi_message_queue_free(instance->calibrate_queue);
    furi_record_close(RECORD_HAPTIC);
    view_free(instance->view);
    furi_event_loop_free(instance->event_loop);
    free(instance);
}

int32_t haptic_test_app(void* p) {
    UNUSED(p);
    HapticTest* instance = haptic_test_alloc();
    furi_event_loop_run(instance->event_loop);
    haptic_test_free(instance);
    return 0;
}
