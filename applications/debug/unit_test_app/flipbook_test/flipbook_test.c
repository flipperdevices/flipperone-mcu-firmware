#include "../unit_tests.h"
#include <furi.h>
#include <main/flipbook/flipbook_i.h>
#include <stdlib.h>

static Flipbook* flipbook_test_book;

static void flipbook_test_setup(void) {
    flipbook_test_book = malloc(sizeof(Flipbook));
    flipbook_init(flipbook_test_book);
}

static void flipbook_test_teardown(void) {
    free(flipbook_test_book);
}

MU_TEST(flipbook_test_stroke) {
    Flipbook* book = flipbook_test_book;
    flipbook_stroke(book, 55, 31, true);
    flipbook_stroke(book, 0, 31, false);
    flipbook_stroke(book, 0, 0, false);
    flipbook_lift(book);
    flipbook_stroke(book, 10, 10, false);
    const FlipbookFrame* frame = &flipbook_reel(book)->frames[0];
    for(int x = 0; x < FLIPBOOK_WIDTH; x++) {
        mu_check(flipbook_pixel(frame, x, 31));
    }
    mu_check(flipbook_pixel(frame, 0, 15));
    mu_check(flipbook_pixel(frame, 0, 0));
    mu_check(!flipbook_pixel(frame, 10, 10));
    flipbook_undo(book);
    mu_check(!flipbook_pixel(&flipbook_reel(book)->frames[0], 0, 0));
    mu_check(!flipbook_pixel(&flipbook_reel(book)->frames[0], 55, 31));
    flipbook_undo(book);
    mu_check(flipbook_pixel(&flipbook_reel(book)->frames[0], 55, 31));
}

MU_TEST(flipbook_test_brush) {
    Flipbook* book = flipbook_test_book;
    book->tool = FlipbookToolBrush;
    flipbook_stroke(book, 0, 0, true);
    flipbook_stroke(book, -1, 100, false);
    flipbook_stroke(book, 20, 20, false);
    const FlipbookFrame* frame = &flipbook_reel(book)->frames[0];
    mu_check(flipbook_pixel(frame, 1, 1));
    mu_check(!flipbook_pixel(frame, 2, 1));
    mu_check(!flipbook_pixel(frame, 20, 20));
    book->tool = FlipbookToolEraser;
    flipbook_stroke(book, 1, 1, true);
    mu_check(!flipbook_pixel(frame, 0, 0));
    flipbook_stroke(book, 40, 20, true);
    flipbook_undo(book);
    mu_check(flipbook_pixel(&flipbook_reel(book)->frames[0], 0, 0));
    flipbook_stroke(book, 0, 0, true);
    mu_check(!book->redo);
}

MU_TEST(flipbook_test_edit_order) {
    Flipbook* book = flipbook_test_book;
    flipbook_stroke(book, 4, 4, true);
    flipbook_insert(book, true);
    flipbook_stroke(book, 5, 4, true);
    flipbook_step(book, false);
    flipbook_insert(book, false);
    const FlipbookReel* reel = flipbook_reel(book);
    mu_assert_int_eq(3, reel->count);
    mu_assert_int_eq(1, reel->index);
    mu_check(!flipbook_pixel(&reel->frames[0], 5, 4));
    mu_check(!flipbook_pixel(&reel->frames[1], 4, 4));
    mu_check(flipbook_pixel(&reel->frames[2], 4, 4));
    mu_check(flipbook_pixel(&reel->frames[2], 5, 4));
    flipbook_delete(book);
    mu_check(flipbook_pixel(&reel->frames[1], 5, 4));
    flipbook_undo(book);
    mu_assert_int_eq(3, flipbook_reel(book)->count);
    mu_check(!flipbook_pixel(&flipbook_reel(book)->frames[1], 5, 4));
}

MU_TEST(flipbook_test_limits) {
    Flipbook* book = flipbook_test_book;
    flipbook_delete(book);
    mu_check(!book->can_undo);
    for(size_t i = 1; i < FLIPBOOK_LIMIT; i++) {
        flipbook_insert(book, false);
    }
    flipbook_insert(book, true);
    const FlipbookReel* reel = flipbook_reel(book);
    mu_assert_int_eq(FLIPBOOK_LIMIT, reel->count);
    flipbook_step(book, true);
    mu_assert_int_eq(0, reel->index);
    flipbook_step(book, false);
    mu_assert_int_eq(FLIPBOOK_LIMIT - 1, reel->index);
    for(size_t i = 0; i < FLIPBOOK_LIMIT; i++) {
        flipbook_delete(book);
    }
    mu_assert_int_eq(1, reel->count);
    mu_assert_int_eq(0, reel->index);
    flipbook_stroke(book, 2, 2, true);
    flipbook_delete(book);
    mu_check(!flipbook_pixel(&reel->frames[0], 2, 2));
    flipbook_delete(book);
    flipbook_undo(book);
    mu_check(flipbook_pixel(&flipbook_reel(book)->frames[0], 2, 2));
    flipbook_stroke(book, 0, 1, true);
    flipbook_undo(book);
    mu_check(!flipbook_pixel(&flipbook_reel(book)->frames[0], 0, 1));
}

MU_TEST_SUITE(flipbook_suite) {
    MU_SUITE_CONFIGURE(&flipbook_test_setup, &flipbook_test_teardown);
    MU_RUN_TEST(flipbook_test_stroke);
    MU_RUN_TEST(flipbook_test_brush);
    MU_RUN_TEST(flipbook_test_edit_order);
    MU_RUN_TEST(flipbook_test_limits);
}

int run_flipbook_test(void) {
    MU_RUN_SUITE(flipbook_suite);
    return MU_EXIT_CODE;
}
