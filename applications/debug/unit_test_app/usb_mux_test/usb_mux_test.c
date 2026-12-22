/**
 * @file usb_mux_test.c
 * @brief Tests for the HD3SS3220 connection decode and the mux power poll.
 */

#include "../unit_tests.h"
#include <drivers/hd3ss3220/hd3ss3220.h>
#include <usb_mux/usb_mux_poll.h>

MU_TEST(usb_mux_connection_not_attached) {
    Hd3ss3220Connection connection = {0};

    mu_assert(!hd3ss3220_connection_is_attached(&connection), "an empty connection reads as attached");
}

MU_TEST(usb_mux_connection_attached_state) {
    Hd3ss3220Connection connection = {0};
    connection.control = 0x40; // ATTACHED_STATE = Attached.SRC
    mu_assert(hd3ss3220_connection_is_attached(&connection), "Attached.SRC reads as detached");

    connection.control = 0x80; // ATTACHED_STATE = Attached.SNK
    mu_assert(hd3ss3220_connection_is_attached(&connection), "Attached.SNK reads as detached");

    connection.control = 0xC0; // ATTACHED_STATE = Attached.Accessory
    mu_assert(hd3ss3220_connection_is_attached(&connection), "an attached accessory reads as detached");
}

MU_TEST(usb_mux_connection_active_cable_and_accessory) {
    Hd3ss3220Connection connection = {0};
    connection.connect_status = 0x01; // ACTIVE_CABLE_DETECTION
    mu_assert(hd3ss3220_connection_is_attached(&connection), "an active cable reads as detached");

    connection.connect_status = 0x08; // ACCESSORY_CONNECTED = Audio Accessory
    mu_assert(hd3ss3220_connection_is_attached(&connection), "an audio accessory reads as detached");
}

MU_TEST(usb_mux_connection_unattached_flags) {
    Hd3ss3220Connection connection = {0};
    connection.connect_status = 0x30; // CURRENT_MODE_DETECT = High
    connection.control = 0x19; // VCONN_FAULT, INTERRUPT_STATUS, CABLE_DIR

    mu_assert(!hd3ss3220_connection_is_attached(&connection), "unrelated status flags read as attached");
}

MU_TEST(usb_mux_poll_off_waits_for_output) {
    UsbMuxPoll poll = {0};

    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_tick(&poll, false, false, false));
    mu_assert_int_eq(UsbMuxPollStateOff, poll.state);
}

MU_TEST(usb_mux_poll_probe_without_device) {
    UsbMuxPoll poll = {0};

    mu_assert_int_eq(UsbMuxPollActionEnable, usb_mux_poll_on_tick(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollStateProbe, poll.state);
    mu_assert_int_eq(UsbMuxPollActionDisable, usb_mux_poll_on_probe(&poll, true, true, false));
    mu_assert_int_eq(UsbMuxPollStateOff, poll.state);
}

MU_TEST(usb_mux_poll_probe_keeps_attached_device) {
    UsbMuxPoll poll = {0};

    mu_assert_int_eq(UsbMuxPollActionEnable, usb_mux_poll_on_tick(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_probe(&poll, true, true, true));
    mu_assert_int_eq(UsbMuxPollStateOn, poll.state);
    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_tick(&poll, true, true, true));
    mu_assert_int_eq(UsbMuxPollStateOn, poll.state);
}

MU_TEST(usb_mux_poll_disables_after_detach) {
    UsbMuxPoll poll = {0};

    mu_assert_int_eq(UsbMuxPollActionEnable, usb_mux_poll_on_tick(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_probe(&poll, true, true, true));
    mu_assert_int_eq(UsbMuxPollActionDisable, usb_mux_poll_on_tick(&poll, true, true, false));
    mu_assert_int_eq(UsbMuxPollStateOff, poll.state);
    mu_assert_int_eq(UsbMuxPollActionEnable, usb_mux_poll_on_tick(&poll, true, false, false));
}

MU_TEST(usb_mux_poll_failed_read_keeps_mux_on) {
    UsbMuxPoll poll = {0};

    mu_assert_int_eq(UsbMuxPollActionEnable, usb_mux_poll_on_tick(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_probe(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollStateOn, poll.state);
    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_tick(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollActionDisable, usb_mux_poll_on_tick(&poll, true, true, false));
}

MU_TEST(usb_mux_poll_host_takeover_disables) {
    UsbMuxPoll poll = {0};

    mu_assert_int_eq(UsbMuxPollActionEnable, usb_mux_poll_on_tick(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollActionDisable, usb_mux_poll_on_probe(&poll, false, false, false));
    mu_assert_int_eq(UsbMuxPollStateOff, poll.state);

    mu_assert_int_eq(UsbMuxPollActionEnable, usb_mux_poll_on_tick(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_tick(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollStateProbe, poll.state);

    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_tick(&poll, true, false, false));
    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_probe(&poll, true, true, true));
    mu_assert_int_eq(UsbMuxPollActionDisable, usb_mux_poll_on_tick(&poll, false, false, false));
    mu_assert_int_eq(UsbMuxPollStateOff, poll.state);
}

MU_TEST(usb_mux_poll_probe_event_without_probe) {
    UsbMuxPoll poll = {0};

    mu_assert_int_eq(UsbMuxPollActionNone, usb_mux_poll_on_probe(&poll, true, true, true));
    mu_assert_int_eq(UsbMuxPollStateOff, poll.state);
}

MU_TEST_SUITE(usb_mux_suite) {
    MU_RUN_TEST(usb_mux_connection_not_attached);
    MU_RUN_TEST(usb_mux_connection_attached_state);
    MU_RUN_TEST(usb_mux_connection_active_cable_and_accessory);
    MU_RUN_TEST(usb_mux_connection_unattached_flags);
    MU_RUN_TEST(usb_mux_poll_off_waits_for_output);
    MU_RUN_TEST(usb_mux_poll_probe_without_device);
    MU_RUN_TEST(usb_mux_poll_probe_keeps_attached_device);
    MU_RUN_TEST(usb_mux_poll_disables_after_detach);
    MU_RUN_TEST(usb_mux_poll_failed_read_keeps_mux_on);
    MU_RUN_TEST(usb_mux_poll_host_takeover_disables);
    MU_RUN_TEST(usb_mux_poll_probe_event_without_probe);
}

int run_usb_mux_test(void) {
    MU_RUN_SUITE(usb_mux_suite);
    return MU_EXIT_CODE;
}
