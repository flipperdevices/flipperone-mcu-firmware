#include "../unit_tests.h"
#include <gui/gui_i.h>
#include <gui/view_i.h>
#include <string.h>

typedef struct {
    InputTouchEvent last;
    char sequence[8];
    size_t count;
    bool consume;
} TouchLog;

static bool record_touch(InputTouchEvent* event, void* context) {
    TouchLog* log = context;
    log->last = *event;
    if(log->count < sizeof(log->sequence) - 1) {
        log->sequence[log->count++] = input_touch_get_type_name(event->type)[0];
    }
    return log->consume;
}

MU_TEST(gui_touch_handoff) {
    TouchLog first = {0};
    TouchLog second = {0};
    GuiTouchTarget a = {.callback = record_touch, .context = &first};
    GuiTouchTarget b = {.callback = record_touch, .context = &second};
    InputTouchEvent event = {.type = InputTouchTypeStart, .pressure = 12};
    gui_touch_dispatch(&a, &event);
    event.type = InputTouchTypeMove;
    event.x = 42;
    gui_touch_dispatch(&b, &event);
    gui_touch_dispatch(&a, NULL);
    mu_assert_int_eq(InputTouchTypeEnd, first.last.type);
    mu_assert_int_eq(0, first.last.x);
    mu_assert_int_eq(0, first.last.pressure);
    mu_assert_int_eq(InputTouchTypeStart, second.last.type);
    mu_assert_int_eq(42, second.last.x);
    mu_assert_int_eq(12, second.last.pressure);

    gui_touch_dispatch(&b, &event);
    mu_assert_int_eq(InputTouchTypeMove, second.last.type);
    event.type = InputTouchTypeEnd;
    gui_touch_dispatch(&b, &event);
    mu_assert_int_eq(InputTouchTypeEnd, second.last.type);
    mu_check(!gui_touch_dispatch(&a, &event));
    mu_assert_string_eq("SE", first.sequence);
    mu_assert_string_eq("SME", second.sequence);
}

MU_TEST(gui_touch_explicit_restart) {
    TouchLog log = {0};
    GuiTouchTarget target = {.callback = record_touch, .context = &log};
    InputTouchEvent event = {.type = InputTouchTypeStart};
    gui_touch_dispatch(&target, &event);
    // Physical and RPC samples share a stream with no contact ID.
    event.x = 100;
    gui_touch_dispatch(&target, &event);
    mu_assert_int_eq(100, log.last.x);
    event.type = InputTouchTypeEnd;
    gui_touch_dispatch(&target, &event);
    gui_touch_dispatch(&target, &event);
    mu_assert_string_eq("SSE", log.sequence);
}

static void route_touch(View* top, View* bottom, GuiTouchTarget* fallback, InputTouchType type) {
    InputTouchEvent event = {.type = type};
    ViewTouchRoute route = {.event = &event};
    view_input_touch(top, &route);
    view_input_touch(bottom, &route);
    gui_touch_dispatch(fallback, route.consumed ? NULL : &event);
}

MU_TEST(gui_touch_transparent_view) {
    // Keep the test views out of the live display stack.
    Gui* gui = furi_record_open(RECORD_GUI);
    View* top = view_alloc();
    View* bottom = view_alloc();
    TouchLog overlay = {0};
    TouchLog base = {0};
    TouchLog unhandled = {0};
    GuiTouchTarget fallback = {.callback = record_touch, .context = &unhandled};
    view_gui_set(top, gui);
    view_gui_set(bottom, gui);
    view_set_transparent(top, true);
    view_set_input_touch_callback(top, record_touch, &overlay);
    view_set_input_touch_callback(bottom, record_touch, &base);

    route_touch(top, bottom, &fallback, InputTouchTypeStart);
    overlay.consume = true;
    route_touch(top, bottom, &fallback, InputTouchTypeMove);
    route_touch(top, bottom, &fallback, InputTouchTypeMove);
    overlay.consume = false;
    route_touch(top, bottom, &fallback, InputTouchTypeMove);

    view_set_enabled(top, false);
    view_set_enabled(top, true);
    view_gui_set(bottom, NULL);
    view_gui_set(bottom, gui);
    route_touch(top, bottom, &fallback, InputTouchTypeEnd);
    view_gui_set(top, NULL);
    view_gui_set(bottom, NULL);
    view_free(top);
    view_free(bottom);
    furi_record_close(RECORD_GUI);

    mu_assert_string_eq("SMMM", overlay.sequence);
    mu_assert_string_eq("SES", base.sequence);
    mu_assert_string_eq("SESE", unhandled.sequence);
}

MU_TEST_SUITE(gui_touch_suite) {
    MU_RUN_TEST(gui_touch_handoff);
    MU_RUN_TEST(gui_touch_explicit_restart);
    MU_RUN_TEST(gui_touch_transparent_view);
}

int run_minunit_gui_touch_test(void) {
    MU_RUN_SUITE(gui_touch_suite);
    return MU_EXIT_CODE;
}
