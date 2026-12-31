#include "../unit_tests.h"
#include <furi.h>
#include <main/pocket_lists/pocket_lists_i.h>
#include <string.h>

static PocketList* pocket_lists_test_list;
static char* pocket_lists_test_hex;

static void pocket_lists_test_setup(void) {
    static const PocketList sample = {.version = 1, .count = 3, .done = 2, .title = "Market", .items = {"Bread", "Rice", "Milk"}};
    pocket_lists_test_list = malloc(sizeof(PocketList));
    *pocket_lists_test_list = sample;
    pocket_lists_test_hex = malloc(2 * sizeof(PocketList) + 1);
}

static void pocket_lists_test_teardown(void) {
    free(pocket_lists_test_hex);
    free(pocket_lists_test_list);
}

MU_TEST(pocket_lists_test_wire) {
    PocketList* list = pocket_lists_test_list;
    char* hex = pocket_lists_test_hex;
    pocket_lists_encode(list, hex);
    mu_assert_int_eq(816, strlen(hex));
    mu_check(strncmp(hex, "010302004d61726b657400", 22) == 0);
    memset(list, 0, sizeof(*list));
    mu_check(pocket_lists_decode(list, hex, strlen(hex)));
    mu_check(!strcmp(list->items[2], "Milk"));
    mu_check(!pocket_lists_decode(list, hex, 815));
    hex[42] = 'z';
    mu_check(!pocket_lists_decode(list, hex, 816));
}

MU_TEST(pocket_lists_test_reject_invalid) {
    PocketList* list = pocket_lists_test_list;
    list->count = 0;
    mu_check(!pocket_lists_valid(list));
    list->count = 255;
    mu_check(!pocket_lists_valid(list));
    list->count = 3;
    list->done = 8;
    mu_check(!pocket_lists_valid(list));
    list->done = 0;
    list->items[3][0] = 'a';
    mu_check(!pocket_lists_valid(list));
    list->items[3][0] = 0;
    list->title[3] = '\n';
    mu_check(!pocket_lists_valid(list));
    list->title[3] = 'k';
    memset(list->items[2], 'x', sizeof(list->items[2]));
    mu_check(!pocket_lists_valid(list));
}

MU_TEST(pocket_lists_test_open_only) {
    PocketList* list = pocket_lists_test_list;
    uint8_t rows[POCKET_LISTS_CAPACITY];
    char page[POCKET_LISTS_QR_BYTES + 1];
    mu_assert_int_eq(3, pocket_lists_visible(list, false, rows));
    mu_assert_int_eq(2, pocket_lists_visible(list, true, rows));
    mu_assert_int_eq(0, rows[0]);
    mu_assert_int_eq(2, rows[1]);
    mu_assert_int_eq(1, pocket_lists_page(list, 0, page));
    mu_check(!strcmp(page, "1/1\n- Bread\n- Milk"));
    list->done = 7;
    mu_assert_int_eq(0, pocket_lists_page(list, 0, page));
    mu_check(!page[0]);
}

MU_TEST(pocket_lists_test_pagination) {
    PocketList* list = pocket_lists_test_list;
    list->count = POCKET_LISTS_CAPACITY;
    list->done = 0;
    for(int i = 0; i < list->count; i++) {
        memset(list->items[i], 'a' + i, sizeof(list->items[i]) - 1);
    }
    char page[POCKET_LISTS_QR_BYTES + 1];
    for(int i = 0; i < 4; i++) {
        mu_assert_int_eq(4, pocket_lists_page(list, i, page));
        mu_assert_int_eq(105, strlen(page));
        mu_assert_int_eq('1' + i, page[0]);
        mu_assert_int_eq('a' + i * 3, page[6]);
        mu_assert_int_eq('c' + i * 3, page[104]);
    }
    mu_assert_int_eq(4, pocket_lists_page(list, 4, page));
    mu_check(!page[0]);
}

MU_TEST_SUITE(pocket_lists_suite) {
    MU_SUITE_CONFIGURE(&pocket_lists_test_setup, &pocket_lists_test_teardown);
    MU_RUN_TEST(pocket_lists_test_wire);
    MU_RUN_TEST(pocket_lists_test_reject_invalid);
    MU_RUN_TEST(pocket_lists_test_open_only);
    MU_RUN_TEST(pocket_lists_test_pagination);
}

int run_pocket_lists_test(void) {
    MU_RUN_SUITE(pocket_lists_suite);
    return MU_EXIT_CODE;
}
