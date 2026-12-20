#include "../unit_tests.h"
#include <gui/gui_i.h>

typedef struct {
    InputTouchEvent last;
    unsigned count;
} TouchLog;

static bool record_touch(InputTouchEvent* event, void* context) {
    TouchLog* log = context;
    log->last = *event;
    log->count++;
    return true;
}

MU_TEST(gui_touch_handoff) {
    TouchLog first = {0};
    TouchLog second = {0};
    GuiTouchTarget a = {.callback = record_touch, .context = &first};
    GuiTouchTarget b = {.callback = record_touch, .context = &second};
    InputTouchEvent event = {.type = InputTouchTypeStart};
    gui_touch_dispatch(&a, &event);
    event.type = InputTouchTypeMove;
    event.x = 42;
    gui_touch_dispatch(&b, &event);
    gui_touch_dispatch(&a, NULL);
    mu_assert_int_eq(InputTouchTypeEnd, first.last.type);
    mu_assert_int_eq(InputTouchTypeStart, second.last.type);
    mu_assert_int_eq(42, second.last.x);

    gui_touch_dispatch(&b, &event);
    mu_assert_int_eq(InputTouchTypeMove, second.last.type);
    event.type = InputTouchTypeEnd;
    gui_touch_dispatch(&b, &event);
    mu_assert_int_eq(InputTouchTypeEnd, second.last.type);
    mu_assert_int_eq(3, second.count);
    mu_check(!gui_touch_dispatch(&a, &event));
    mu_assert_int_eq(2, first.count);
}

MU_TEST_SUITE(gui_touch_suite) {
    MU_RUN_TEST(gui_touch_handoff);
}

int run_minunit_gui_touch_test(void) {
    MU_RUN_SUITE(gui_touch_suite);
    return MU_EXIT_CODE;
}
