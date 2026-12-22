/**
 * @file cli_test.c
 * @brief CLI tests
 */

#include "../unit_tests.h"
#include <cli_ansi.h>

// =================
// ANSI parser tests
// =================

typedef struct {
    const char* sequence;
    CliKeyCombo expected_decoding;
    bool expected_nothing;
} AnsiTestCase;

static void ansi_test_single_case(const AnsiTestCase* kase) {
    CliAnsiParser* parser = cli_ansi_parser_alloc();

    const char* sequence = kase->sequence;

    if(kase->expected_nothing) {
        printf("  expecting nothing\r\n");
    } else {
        FuriString* human_readable_expectation = furi_string_alloc();
        cli_ansi_parser_format_combo(human_readable_expectation, kase->expected_decoding);
        printf("  expecting %s\r\n", furi_string_get_cstr(human_readable_expectation));
        furi_string_free(human_readable_expectation);
    }

    CliKeyCombo combo;
    size_t parser_returns = 0;
    size_t characters_read = 0;
    for(; characters_read < strlen(sequence); characters_read++) {
        char c = sequence[characters_read];
        cli_ansi_parser_feed_character(parser, c);
        parser_returns += cli_ansi_parser_query(parser, &combo);
    }

    bool entire_string_read = characters_read == strlen(sequence);

    if(!entire_string_read) {
        mu_fail("parser returned before sequence ended");
    }
    if(kase->expected_nothing) {
        if(parser_returns > 0) {
            mu_fail("parser returned something when it wasn't expected to");
        }
    } else {
        if(parser_returns == 0) {
            mu_fail("parser didn't return anything after sequence ended");
        }
        if(parser_returns > 1) {
            mu_fail("parser returned multiple times");
        }
        mu_assert_int_eq(kase->expected_decoding.key, combo.key);
        mu_assert_int_eq(kase->expected_decoding.modifiers, combo.modifiers);
    }

    cli_ansi_parser_free(parser);
}

static void ansi_test_multiple_cases(const AnsiTestCase* cases, size_t count) {
    for(size_t i = 0; i < count; i++) {
        ansi_test_single_case(&cases[i]);
        if(minunit_status) return;
    }
}

MU_TEST(ansi_test_no_escape) {
    static const AnsiTestCase cases[] = {
        { "a", { CliModKeyNo, 'a' } },
        { "A", { CliModKeyNo, 'A' } },
    };
    ansi_test_multiple_cases(cases, COUNT_OF(cases));
}

MU_TEST(ansi_test_vt) {
    static const AnsiTestCase cases[] = {
        { "\e[1~", { CliModKeyNo, CliKeyHome } },
        { "\e[2~", { CliModKeyNo, CliKeyInsert } },
        { "\e[3~", { CliModKeyNo, CliKeyDelete } },
        { "\e[3;5~", { CliModKeyCtrl, CliKeyDelete } },
        { "\e[8~", { CliModKeyNo, CliKeyEnd } },
        { "\e[27~", .expected_nothing = true },
        { "\e[35~", .expected_nothing = true },
    };
    ansi_test_multiple_cases(cases, COUNT_OF(cases));
}

MU_TEST(ansi_test_xterm) {
    static const AnsiTestCase cases[] = {
        { "\e[A", { CliModKeyNo, CliKeyUp } },
        { "\e\e[A", { CliModKeyAlt, CliKeyUp } },
        { "\eOP", { CliModKeyNo, CliKeyF1 } },
        { "\e\eOP", { CliModKeyAlt, CliKeyF1 } },
        { "\e[X", .expected_nothing = true },
        { "\e[Y", .expected_nothing = true },
        { "\e[9A", { CliModKeyMeta, CliKeyUp } },
        { "\e[13A", { CliModKeyCtrl | CliModKeyMeta, CliKeyUp } },
        { "\e[1;9A", { CliModKeyMeta, CliKeyUp } },
        { "\e[1;13A", { CliModKeyCtrl | CliModKeyMeta, CliKeyUp } },
    };
    ansi_test_multiple_cases(cases, COUNT_OF(cases));
}

MU_TEST_SUITE(ansi_test_suite) {
    MU_RUN_TEST(ansi_test_no_escape);
    MU_RUN_TEST(ansi_test_vt);
    MU_RUN_TEST(ansi_test_xterm);
}

int run_minunit_cli_test(void) {
    MU_RUN_SUITE(ansi_test_suite);
    return MU_EXIT_CODE;
}
