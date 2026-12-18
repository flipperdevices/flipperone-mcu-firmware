#include "ucsi_ppm_tc.h"

#include "ucsi_ppm_pe.h"
#include "ucsi_ppm_prl.h"

#include "drivers/fusb302/fusb302_reg.h"

#define TAG "UcsiTc"

// tCCDebounce (Type-C R2.5 Table 4-34, 100..200 ms), the lower bound.
#define UCSI_PPM_TC_CC_DEBOUNCE_MS 100u

// AttachWait.SNK gives up without VBUS after this; not a spec timer
// (docs/type-c.md §10).
#define UCSI_PPM_TC_ATTACH_WAIT_TIMEOUT_MS 500u

// tVBUSOFF (Type-C R2.5 Table 4-32, 650 ms maximum): how long AttachWait.SRC
// waits for VBUS to be at vSafe0V before the attach is given up
// (§4.5.2.2.8.2), polling the comparator meanwhile.
#define UCSI_PPM_TC_VBUS_OFF_MS  650u
#define UCSI_PPM_TC_VSAFE0V_MV   800u
#define UCSI_PPM_TC_VBUS_POLL_MS 10u

// tPDDebounce (Type-C R2.5 Table 4-34, 10..20 ms): how long an idle CC level
// has to hold before we believe it.
#define UCSI_PPM_TC_PD_DEBOUNCE_MS 15u

// tSrcRecover upper bound (PD R3.2 Table 4.6, 0.66..1.0 s): how long a source
// may keep VBUS down during a Hard Reset.
#define UCSI_PPM_TC_SRC_RECOVER_MS 1000u

// tErrorRecovery: Type-C R2.5 Table 4-34 gives a 25 ms minimum and no maximum.
// 100 ms is the Linux tcpm value (PD_T_ERROR_RECOVERY, "minimum 25 is
// insufficient").
#define UCSI_PPM_TC_ERROR_RECOVERY_MS 100u
#define UCSI_PPM_TC_PHY_CONFIG_RETRY_MS 10u

// STATUS0.BC_LVL as a source, Rp on the measured pin: 0b11 is above 1.23 V,
// no Rd (but see handle_bc_lvl_changed for Rp 3 A); 0b00 is the vRa range,
// Ra only (a Type-A-to-C adapter or a bare cable plug).
#define UCSI_PPM_TC_BC_LVL_NO_RD 0b11u
#define UCSI_PPM_TC_BC_LVL_RA    0b00u

// As a sink 0b00 means no source Rp is pulling CC up through our Rd.
#define UCSI_PPM_TC_BC_LVL_SNK_NO_RP 0b00u

// The source's Rp advertisement as a sink sees it (Type-C R2.5 Table 4-20).
// Default USB is 500 mA on USB 2.0 and 900 mA on USB 3.x; BC_LVL cannot tell
// them apart, so take the lower.
static uint16_t tc_rp_advertised_current_ma(uint8_t bc_lvl) {
    switch(bc_lvl) {
    case 0b01u:
        return 500u;
    case 0b10u:
        return 1500u;
    case 0b11u:
        return 3000u;
    default:
        return 0u;
    }
}

UcsiPpmRpCurrent ucsi_ppm_tc_type_c_current(const UcsiPpm* ppm) {
    if(ppm->tc_role_is_src) {
        return ppm->config.source_rp_current;
    }
    switch(ppm->tc_last_bc_lvl) {
    case UCSI_PPM_TC_BC_LVL_SINK_TX_NG:
        return UcsiPpmRpCurrent1A5;
    case UCSI_PPM_TC_BC_LVL_SINK_TX_OK:
        return UcsiPpmRpCurrent3A;
    default:
        return UcsiPpmRpCurrentUsbDefault;
    }
}

void ucsi_ppm_tc_update_sink_current_limit(UcsiPpm* ppm) {
    if(!ppm->config.sink_current_limit) return;

    uint16_t current_ma = 0u;
    UcsiPpmSinkLimitSource source = UcsiPpmSinkLimitNone;

    if(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk) {
        if(ppm->pe_explicit_contract) {
            current_ma = ppm->pe_negotiated_current_ma;
            source = UcsiPpmSinkLimitPdContract;
        } else {
            current_ma = tc_rp_advertised_current_ma(ppm->tc_last_bc_lvl);
            // TypeCOnly lets the product probe for more current, which a PD
            // partner still negotiating takes as a fault (docs/type-c.md §3).
            source = ppm->pe_typec_only ? UcsiPpmSinkLimitTypeCOnly : UcsiPpmSinkLimitTypeC;
        }
    }

    const bool unchanged = ppm->sink_current_limit_valid &&
                           ppm->sink_current_limit_ma == current_ma &&
                           ppm->sink_current_limit_source == source;
    if(unchanged) return;

    ppm->sink_current_limit_ma = current_ma;
    ppm->sink_current_limit_source = source;
    ppm->sink_current_limit_valid = true;

    static const char* const source_names[] = {"none", "type-c Rp", "type-c only", "pd contract"};
    UCSI_LOG_I(ppm, "sink limit: %u mA (%s)", (unsigned)current_ma, source_names[source]);
    ppm->config.sink_current_limit(ppm->config.hal_ctx, current_ma, source);
}

static const char* tc_state_str(int state) {
    switch((UcsiPpmTcState)state) {
    case UcsiPpmTcStateDisabled:
        return "Disabled";
    case UcsiPpmTcStateUnattached:
        return "Unattached";
    case UcsiPpmTcStateAttachWait:
        return "AttachWait";
    case UcsiPpmTcStateAttachedSrc:
        return "Attached.SRC";
    case UcsiPpmTcStateAttachedSnk:
        return "Attached.SNK";
    case UcsiPpmTcStateErrorRecovery:
        return "ErrorRecovery";
    }
    return "?";
}

// The load AttachWait.SRC puts on VBUS until it is at vSafe0V (Type-C R2.5
// §4.5.2.2.8.1): the product's discharge path, where it has one.
static void tc_attach_wait_discharge(UcsiPpm* ppm, bool on) {
    if(ppm->tc_attach_wait_discharging == on) {
        return;
    }
    ppm->tc_attach_wait_discharging = on;
    if(ppm->config.gpio_write_vbus_discharge) {
        ppm->config.gpio_write_vbus_discharge(ppm->config.hal_ctx, on);
    }
}

// Every Type-C state change goes through here, with a reason for the log.
static void tc_set_state(UcsiPpm* ppm, int new_state, const char* reason) {
    if(ppm->tc_state == new_state) return;
    UCSI_LOG_I(ppm, "%s -> %s (%s)", tc_state_str(ppm->tc_state), tc_state_str(new_state), reason);
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachWait) {
        tc_attach_wait_discharge(ppm, false);
    }
    ppm->tc_state = new_state;
}

// Every write that configures the chip for the current state goes through
// here. One failure marks the whole configuration as pending, and the tick
// re-applies it for the state TC is in by then (docs/type-c.md §9).
static UcsiPpmStatus tc_phy(UcsiPpm* ppm, UcsiPpmStatus s) {
    if(s == UcsiPpmStatusOk) return s;
    // attempts > 0: a retry failed, the episode already has its warning.
    if(!ppm->tc_phy_config_pending && ppm->tc_phy_config_attempts == 0u) {
        UCSI_LOG_W(ppm, "chip configuration failed (%d) in %s, will be re-applied", (int)s, tc_state_str(ppm->tc_state));
    }
    ppm->tc_phy_config_pending = true;
    return s;
}

static bool cc_mode_to_toggle(UcsiPpmCcOperationMode mode, UcsiPpmPhyToggleMode* out) {
    switch(mode) {
    case UcsiPpmCcModeRpOnly:
        *out = UcsiPpmPhyToggleModeSrc;
        return true;
    case UcsiPpmCcModeRdOnly:
        *out = UcsiPpmPhyToggleModeSnk;
        return true;
    case UcsiPpmCcModeDrp:
        *out = UcsiPpmPhyToggleModeDrp;
        return true;
    case UcsiPpmCcModeDisabled:
    default:
        return false;
    }
}

UcsiPpmStatus ucsi_ppm_tc_init(UcsiPpm* ppm) {
    ppm->tc_orientation = (int)UcsiPpmPhyCcNone;
    ppm->tc_role_is_src = false;

    UcsiPpmPhyToggleMode toggle_mode;
    if(!cc_mode_to_toggle(ppm->current_cc_operation_mode, &toggle_mode)) {
        // The terminations are opened explicitly: SW_RESET leaves Rd on both
        // pins, which is a sink, not a disabled connector.
        tc_set_state(ppm, (int)UcsiPpmTcStateDisabled, "init, cc mode disabled");
        return tc_phy(ppm, ucsi_ppm_phy_open_terminations(ppm));
    }

    tc_set_state(ppm, (int)UcsiPpmTcStateUnattached, "init");
    return tc_phy(ppm, ucsi_ppm_phy_start_toggle(ppm, toggle_mode));
}

UcsiPpmStatus ucsi_ppm_tc_deinit(UcsiPpm* ppm) {
    (void)ucsi_ppm_phy_stop_toggle(ppm);
    ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, false);
    tc_set_state(ppm, (int)UcsiPpmTcStateDisabled, "deinit");
    ppm->tc_orientation = (int)UcsiPpmPhyCcNone;
    ppm->tc_role_is_src = false;
    ppm->tc_vbus_seen = false;
    return UcsiPpmStatusOk;
}

static void tc_teardown_session(UcsiPpm* ppm);

UcsiPpmStatus ucsi_ppm_tc_reset(UcsiPpm* ppm) {
    // The teardown's chip re-init is the PHY reset (docs/ucsi-commands.md §7
    // PPM_RESET).
    tc_teardown_session(ppm);
    return ucsi_ppm_tc_init(ppm);
}

// False for anything but the four source/sink-on-CC1/CC2 results
// (docs/type-c.md §2).
static bool decode_togss(uint8_t togss, UcsiPpmPhyCc* out_cc, bool* out_is_src) {
    switch(togss) {
    case FUSB302_STATUS1A_TOGSS_SRCON_CC1:
        *out_cc = UcsiPpmPhyCc1;
        *out_is_src = true;
        return true;
    case FUSB302_STATUS1A_TOGSS_SRCON_CC2:
        *out_cc = UcsiPpmPhyCc2;
        *out_is_src = true;
        return true;
    case FUSB302_STATUS1A_TOGSS_SNKON_CC1:
        *out_cc = UcsiPpmPhyCc1;
        *out_is_src = false;
        return true;
    case FUSB302_STATUS1A_TOGSS_SNKON_CC2:
        *out_cc = UcsiPpmPhyCc2;
        *out_is_src = false;
        return true;
    default:
        return false;
    }
}

static void tc_apply_attach_wait_config(UcsiPpm* ppm);
static void handle_toggle_done(UcsiPpm* ppm, const UcsiPpmPhyEvent* event);

// The toggle finished but the pump could not read where it settled. The chip
// holds the result; read it from here until it comes (docs/protocol.md §2).
static void tc_read_toggle_result_again(UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateUnattached) {
        ppm->phy_toggle_result_pending = false;
        return;
    }
    UcsiPpmPhyEvent ev = {.kind = UcsiPpmPhyEventToggleDone};
    if(ucsi_ppm_phy_read_toggle_result(ppm, &ev.u.togss) != UcsiPpmStatusOk) return;
    ppm->phy_toggle_result_pending = false;
    handle_toggle_done(ppm, &ev);
}

static void handle_toggle_done(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    if(ppm->tc_state != (int)UcsiPpmTcStateUnattached) {
        // No toggle restart: Disabled and ErrorRecovery must not toggle.
        return;
    }

    UcsiPpmPhyCc cc;
    bool is_src;
    if(!decode_togss(event->u.togss, &cc, &is_src)) {
        UcsiPpmPhyToggleMode toggle_mode;
        if(cc_mode_to_toggle(ppm->current_cc_operation_mode, &toggle_mode)) {
            (void)tc_phy(ppm, ucsi_ppm_phy_start_toggle(ppm, toggle_mode));
        }
        return;
    }

    ppm->tc_orientation = (int)cc;
    ppm->tc_role_is_src = is_src;
    UCSI_LOG_I(ppm, "togss settled: cc%d, role %s", (int)cc, is_src ? "SRC" : "SNK");
    tc_set_state(ppm, (int)UcsiPpmTcStateAttachWait, "toggle settled");
    ppm->tc_attach_wait_start_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    ppm->tc_vbus_seen = false;
    tc_apply_attach_wait_config(ppm);
}

// The CC routing for the pin the toggle settled on: measured/transmit pin,
// then our termination. Also the rebuild of an attached port after a Hard
// Reset or a failed write.
static void tc_apply_attach_wait_config(UcsiPpm* ppm) {
    const UcsiPpmPhyCc cc = (UcsiPpmPhyCc)ppm->tc_orientation;
    if(tc_phy(ppm, ucsi_ppm_phy_lock_polarity(ppm, cc)) != UcsiPpmStatusOk) return;
    if(ppm->tc_role_is_src) {
        // Rp on both pins in AttachWait.SRC (Type-C R2.5 §4.5.2.2.8.1), on the
        // connected one alone when attached (§4.5.2.2.9.1). No VBUS until the
        // commit: 5 V on VBUS during the debounce bleeds into the CC sense.
        ucsi_ppm_tc_apply_source_rp(ppm);
        const bool rp_on_both = ppm->tc_state == (int)UcsiPpmTcStateAttachWait;
        (void)tc_phy(ppm, ucsi_ppm_phy_set_source_termination(ppm, cc, rp_on_both));
    } else {
        // Rd written rather than inherited: SW_RESET leaves PDWN1/PDWN2 set,
        // but ErrorRecovery clears them and the toggle FSM drives only its own
        // internal copies.
        (void)tc_phy(ppm, ucsi_ppm_phy_set_sink_termination(ppm, cc));
    }
}

static void tc_enter_unattached(UcsiPpm* ppm, const char* reason);

// What an attached port needs from the chip on top of the CC routing: the
// roles its auto-GoodCRC headers carry, then AUTO_CRC itself. The data role
// is PE's: the default at attach and after a Hard Reset, swapped in between.
static void tc_apply_attached_pd_config(UcsiPpm* ppm) {
    if(tc_phy(ppm, ucsi_ppm_phy_set_msg_header_bits(ppm, ppm->tc_role_is_src, ppm->pe_data_role_is_dfp)) != UcsiPpmStatusOk) return;
    (void)tc_phy(ppm, ucsi_ppm_phy_enable_pd(ppm, ucsi_ppm_prl_retry_count(ppm)));
}

// AttachWait to Attached once tCCDebounce has passed and the role's
// conditions hold (docs/type-c.md §2).
static void tc_try_commit_attached(UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachWait) return;
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    const uint32_t elapsed = (uint32_t)(now - ppm->tc_attach_wait_start_ms);
    if(elapsed < UCSI_PPM_TC_CC_DEBOUNCE_MS) return;

    if(ppm->tc_role_is_src) {
        // The toggle can settle on a glitch, Ra only or Rd on the other pin:
        // BC_LVL must read the Rd level for our Rp.
        uint8_t bc_lvl = 0u;
        if(ucsi_ppm_phy_read_bc_lvl(ppm, &bc_lvl) != UcsiPpmStatusOk) {
            tc_enter_unattached(ppm, "src commit: bc_lvl read failed");
            return;
        }
        bool bc_valid;
        switch(ppm->config.source_rp_current) {
        case UcsiPpmRpCurrentUsbDefault:
            bc_valid = (bc_lvl == 0b01u);
            break;
        case UcsiPpmRpCurrent1A5:
            bc_valid = (bc_lvl == 0b10u);
            break;
        case UcsiPpmRpCurrent3A:
            // A live Rd reads 0b11 like no Rd: only Ra fails here, and the
            // comparator detach catches the rest.
            bc_valid = (bc_lvl != UCSI_PPM_TC_BC_LVL_RA);
            break;
        default:
            bc_valid = false;
            break;
        }
        if(!bc_valid) {
            tc_enter_unattached(ppm, "src commit: bc_lvl not a valid Rd");
            return;
        }
        // Attached.SRC needs VBUS at vSafe0V first (Type-C R2.5
        // §4.5.2.2.8.2); the tick polls until it is, or tVBUSOFF gives the
        // attach up.
        bool above = true;
        if(!ucsi_ppm_tc_src_vbus_look(ppm, UCSI_PPM_TC_VSAFE0V_MV, &above)) {
            tc_enter_unattached(ppm, "src commit: vbus read failed");
            return;
        }
        if(above) {
            tc_attach_wait_discharge(ppm, true);
            return;
        }
        // Rp stays on the connected pin alone (§4.5.2.2.9.1).
        (void)tc_phy(ppm, ucsi_ppm_phy_set_source_termination(ppm, (UcsiPpmPhyCc)ppm->tc_orientation, false));
        ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, true);
    } else {
        // VBUS that rose before AttachWait raises no I_VBUSOK edge: read the
        // status instead.
        if(!ppm->tc_vbus_seen) {
            bool vbus_ok = false;
            if(ucsi_ppm_phy_read_vbusok(ppm, &vbus_ok) != UcsiPpmStatusOk || !vbus_ok) {
                return;
            }
            ppm->tc_vbus_seen = true;
        }
        // Seeds the Rp advertisement, raw: I_BC_LVL fires only on a change,
        // and there is no earlier value to debounce against
        // (docs/type-c.md §2).
        uint8_t bc_lvl = 0u;
        if(ucsi_ppm_phy_read_bc_lvl(ppm, &bc_lvl) == UcsiPpmStatusOk) {
            ppm->tc_last_bc_lvl = bc_lvl;
        }
        ppm->tc_bc_lvl_pending_valid = false;
        ppm->tc_vbus_lost = false;
    }

    tc_set_state(
        ppm,
        ppm->tc_role_is_src ? (int)UcsiPpmTcStateAttachedSrc : (int)UcsiPpmTcStateAttachedSnk,
        "debounce expired, vbus ok");
    // The chip's auto-GoodCRC header takes its roles from SWITCHES1, so the
    // data role (source = DFP at attach, Type-C R2.5 §4.5.2.2.9) is set
    // before PD is enabled.
    ucsi_ppm_pe_data_role_to_default(ppm);
    tc_apply_attached_pd_config(ppm);
    ucsi_ppm_phy_log_config(ppm, "pd enabled");

    if(ppm->tc_role_is_src) {
        ucsi_ppm_pe_on_attach_src(ppm);
    } else {
        ucsi_ppm_pe_on_attach_snk(ppm);
    }

    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_CONNECT_CHANGE | UCSI_PPM_CSC_PARTNER_CHANGED | UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
}

// Ends the current session without starting the next one (docs/type-c.md §4
// Teardown). Detection is started by the caller.
static void tc_teardown_session(UcsiPpm* ppm) {
    const bool was_src = ppm->tc_role_is_src;
    const bool was_attached = ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc || ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk;

    if(was_src) {
        ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, false);
    }
    // A full re-init rather than undoing the session's writes: leftovers such
    // as PU_EN from a source attach, a sticky RXSOP1, a stale MDAC or a mask
    // would poison the next attach.
    (void)tc_phy(ppm, ucsi_ppm_phy_init(ppm));

    ppm->tc_orientation = (int)UcsiPpmPhyCcNone;
    ppm->tc_role_is_src = false;
    ppm->tc_vbus_seen = false;
    ppm->tc_last_bc_lvl = 0u;
    ppm->tc_bc_lvl_pending_valid = false;
    ppm->tc_vbus_lost = false;

    // The revision holds only until a Detach (PD R3.2 §6.1.3); the next
    // partner is met at R3.0.
    (void)ucsi_ppm_prl_reset(ppm);
    ucsi_ppm_prl_reset_spec_rev(ppm);
    ucsi_ppm_pe_on_detach(ppm);
    // A sink path the OPM switched off was about this partner.
    ucsi_ppm_cmd_sink_path_restore(ppm);

    // A failed attach raises nothing: the OPM never saw a partner.
    if(was_attached) {
        ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_CONNECT_CHANGE | UCSI_PPM_CSC_PARTNER_CHANGED | UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    }
}

// Starts looking for the next partner in the configured CC mode, or parks
// the connector in Disabled when that mode is Disabled.
static void tc_start_detection(UcsiPpm* ppm, const char* reason) {
    UcsiPpmPhyToggleMode toggle_mode;
    if(cc_mode_to_toggle(ppm->current_cc_operation_mode, &toggle_mode)) {
        tc_set_state(ppm, (int)UcsiPpmTcStateUnattached, reason);
        ppm->tc_attach_wait_start_ms = ppm->config.time_ms(ppm->config.hal_ctx);
        (void)tc_phy(ppm, ucsi_ppm_phy_start_toggle(ppm, toggle_mode));
    } else {
        // The toggle, left running by a SET_CCOM while Unattached, is stopped
        // first or it would put Rp or Rd back. The open is needed after a
        // teardown too: its chip reset leaves Rd on both pins.
        tc_set_state(ppm, (int)UcsiPpmTcStateDisabled, reason);
        (void)tc_phy(ppm, ucsi_ppm_phy_stop_toggle(ppm));
        (void)tc_phy(ppm, ucsi_ppm_phy_open_terminations(ppm));
    }
}

static void tc_enter_unattached(UcsiPpm* ppm, const char* reason) {
    tc_teardown_session(ppm);
    tc_start_detection(ppm, reason);
}

void ucsi_ppm_tc_cc_mode_changed(UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateUnattached && ppm->tc_state != (int)UcsiPpmTcStateDisabled) return;
    // No session to tear down. A running toggle is restarted in the new mode
    // (the enable bit is written to zero first) or stopped for Disabled.
    tc_start_detection(ppm, "cc mode changed");
}

void ucsi_ppm_tc_connector_reset(UcsiPpm* ppm) {
    // The teardown's SW_RESET leaves SWITCHES0 at 0x03, Rd on both pins, and
    // a source facing Rd keeps its Rp and VBUS: the terminations are opened
    // explicitly (docs/type-c.md §5).
    tc_teardown_session(ppm);
    tc_set_state(ppm, (int)UcsiPpmTcStateErrorRecovery, "connector reset");
    (void)tc_phy(ppm, ucsi_ppm_phy_open_terminations(ppm));
    ppm->tc_error_recovery_start_ms = ppm->config.time_ms(ppm->config.hal_ctx);
}

static void handle_vbus_changed(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    if(event->u.vbus_ok) {
        if(ppm->tc_state == (int)UcsiPpmTcStateAttachWait) {
            ppm->tc_vbus_seen = true;
            tc_try_commit_attached(ppm);
        }
        if(ppm->tc_vbus_lost) {
            ppm->tc_vbus_lost = false;
            UCSI_LOG_I(ppm, "vbus recovered");
            // The sink's wait for Source_Capabilities is measured from here,
            // not from the Hard Reset.
            ucsi_ppm_pe_on_vbus_recovered(ppm);
        }
    } else {
        // Not a detach on its own: a Hard Reset has the source drop VBUS and
        // bring it back within tSrcRecover (PD R3.2 §4.4, §7.1.3), and a
        // PR_Swap drops it on purpose. ucsi_ppm_tc_tick decides
        // (docs/type-c.md §4).
        if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) return;
        if(ucsi_ppm_pe_pr_swap_in_progress(ppm)) return;
        if(ppm->tc_vbus_lost) return;

        ppm->tc_vbus_lost = true;
        ppm->tc_vbus_lost_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
        UCSI_LOG_I(ppm, "vbus lost, waiting %u ms for it to return", (unsigned)UCSI_PPM_TC_SRC_RECOVER_MS);
    }
}

// Feeds a raw CC reading into the debouncer; it reaches tc_last_bc_lvl only
// once ucsi_ppm_tc_tick has seen it hold for tPDDebounce.
static void tc_bc_lvl_observe(UcsiPpm* ppm, UcsiPpmPhyBcLvl bc_lvl) {
    if(bc_lvl.cc_busy) {
        // A mid-frame sample says nothing about the termination; a running
        // candidate keeps its timestamp.
        return;
    }
    if(bc_lvl.level == ppm->tc_last_bc_lvl) {
        ppm->tc_bc_lvl_pending_valid = false;
        return;
    }
    if(ppm->tc_bc_lvl_pending_valid && ppm->tc_bc_lvl_pending == bc_lvl.level) {
        return;
    }
    ppm->tc_bc_lvl_pending = bc_lvl.level;
    ppm->tc_bc_lvl_pending_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    ppm->tc_bc_lvl_pending_valid = true;
}

static void handle_bc_lvl_changed(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    tc_bc_lvl_observe(ppm, event->u.bc_lvl);

    // A source acts on the raw idle reading; the sink side waits for the
    // debouncer above (docs/type-c.md §4).
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return;
    if(event->u.bc_lvl.cc_busy) return;
    const uint8_t bc_lvl = event->u.bc_lvl.level;
    // At Rp 3 A a live Rd reads 0b11 too (docs/type-c.md §2): there only Ra
    // counts, and handle_comp_changed catches a real open.
    const bool rp_3a = ppm->tc_source_rp_applied_valid && ppm->tc_source_rp_applied == (uint8_t)UcsiPpmRpCurrent3A;
    const bool no_rd = bc_lvl == UCSI_PPM_TC_BC_LVL_NO_RD && !rp_3a;
    if(no_rd || bc_lvl == UCSI_PPM_TC_BC_LVL_RA) {
        tc_enter_unattached(ppm, "src detach: bc_lvl says no Rd");
    }
}

static void handle_comp_changed(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    // COMP above the Rp's threshold is the datasheet's source detach signal
    // (FUSB302 Table 6).
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return;
    // During a PR_Swap the PE borrows the comparator to watch VBUS drain, so
    // COMP says nothing about CC; the PR_Swap timers and BC_LVL catch a
    // departing partner.
    if(ucsi_ppm_pe_pr_swap_in_progress(ppm)) return;
    if(event->u.comp_above) {
        tc_enter_unattached(ppm, "src detach: comp above mdac");
    }
}

// Rebuilds the chip for the attached role from a SW_RESET, which leaves the
// toggle off. After a Hard Reset the FUSB302 BMC receiver can keep reporting
// activity for a frame that never completes until a SW_RESET runs
// (docs/type-c.md §6); the PHY is reset at a Hard Reset anyway (PD R3.2
// §5.3.1.2.1).
static void tc_rebuild_phy_attached(UcsiPpm* ppm) {
    if(tc_phy(ppm, ucsi_ppm_phy_init(ppm)) != UcsiPpmStatusOk) return;
    tc_apply_attach_wait_config(ppm);
    if(ppm->tc_phy_config_pending) return;
    tc_apply_attached_pd_config(ppm);
}

static void tc_rearm_phy_after_hard_reset(UcsiPpm* ppm) {
    const bool attached = ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc ||
                          ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk;
    if(!attached) return;

    UCSI_LOG_I(ppm, "hard reset: re-arming phy for %s", tc_state_str(ppm->tc_state));
    // A Hard Reset puts the data role back at the default (PD R3.2 §7.1.3);
    // the rebuild writes it into the GoodCRC header, so it is set first.
    ucsi_ppm_pe_data_role_to_default(ppm);
    tc_rebuild_phy_attached(ppm);
    ucsi_ppm_phy_log_config(ppm, "pd re-armed");
}

// Puts the configuration for the current state back on the chip after a
// write of it failed. The chip's state is unknown by then (a reset may or may
// not have taken), so states that start from a chip init get it again.
static void tc_apply_phy_config(UcsiPpm* ppm) {
    ppm->tc_phy_config_attempts++;
    ppm->tc_phy_config_pending = false;
    UcsiPpmPhyToggleMode toggle_mode;
    switch(ppm->tc_state) {
    case(int)UcsiPpmTcStateAttachedSrc:
    case(int)UcsiPpmTcStateAttachedSnk:
        tc_rebuild_phy_attached(ppm);
        break;
    case(int)UcsiPpmTcStateAttachWait:
        tc_apply_attach_wait_config(ppm);
        break;
    case(int)UcsiPpmTcStateUnattached:
        if(tc_phy(ppm, ucsi_ppm_phy_init(ppm)) != UcsiPpmStatusOk) break;
        if(cc_mode_to_toggle(ppm->current_cc_operation_mode, &toggle_mode)) {
            (void)tc_phy(ppm, ucsi_ppm_phy_start_toggle(ppm, toggle_mode));
        }
        break;
    case(int)UcsiPpmTcStateErrorRecovery:
    case(int)UcsiPpmTcStateDisabled:
        if(tc_phy(ppm, ucsi_ppm_phy_init(ppm)) != UcsiPpmStatusOk) break;
        (void)tc_phy(ppm, ucsi_ppm_phy_open_terminations(ppm));
        break;
    default:
        break;
    }
    if(ppm->tc_phy_config_pending) {
        return;
    }
    UCSI_LOG_I(
        ppm,
        "chip configuration for %s applied, attempt %u",
        tc_state_str(ppm->tc_state),
        (unsigned)ppm->tc_phy_config_attempts);
    ppm->tc_phy_config_attempts = 0u;
    ucsi_ppm_phy_log_config(ppm, "re-applied");
}

void ucsi_ppm_tc_handle_phy_event(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    UCSI_LOG_D(ppm, "phy event %d in %s", (int)event->kind, tc_state_str(ppm->tc_state));

    switch(event->kind) {
    case UcsiPpmPhyEventToggleDone:
        handle_toggle_done(ppm, event);
        break;
    case UcsiPpmPhyEventVbusChanged:
        handle_vbus_changed(ppm, event);
        break;
    case UcsiPpmPhyEventBcLvlChanged:
        handle_bc_lvl_changed(ppm, event);
        break;
    case UcsiPpmPhyEventCompChanged:
        handle_comp_changed(ppm, event);
        break;
    case UcsiPpmPhyEventHardResetRx:
    case UcsiPpmPhyEventHardResetSent:
        // PRL and PE handle the same event after us. The rebuild programs
        // nRetryCount from the revision, and a Hard Reset starts the revision
        // over (PD R3.2 §6.1.3.1): the reset comes first, or the chip keeps
        // the departing revision's count.
        ucsi_ppm_prl_reset_spec_rev(ppm);
        tc_rearm_phy_after_hard_reset(ppm);
        break;
    default:
        break;
    }
}

// Milliseconds left of `window_ms` since `started_ms`, 0 once it has passed.
static uint32_t tc_remaining_ms(const UcsiPpm* ppm, uint32_t started_ms, uint32_t window_ms) {
    const uint32_t elapsed = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - started_ms);
    return elapsed >= window_ms ? 0u : window_ms - elapsed;
}

uint32_t ucsi_ppm_tc_next_timeout_ms(const UcsiPpm* ppm) {
    if(ppm->tc_phy_config_pending) {
        // Whatever else is due, the chip has to be configured first.
        return UCSI_PPM_TC_PHY_CONFIG_RETRY_MS;
    }
    if(ppm->phy_toggle_result_pending && ppm->tc_state == (int)UcsiPpmTcStateUnattached) {
        return UCSI_PPM_TC_PHY_CONFIG_RETRY_MS;
    }
    if(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) {
        return tc_remaining_ms(ppm, ppm->tc_error_recovery_start_ms, UCSI_PPM_TC_ERROR_RECOVERY_MS);
    }
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachWait) {
        const uint32_t debounce =
            tc_remaining_ms(ppm, ppm->tc_attach_wait_start_ms, UCSI_PPM_TC_CC_DEBOUNCE_MS);
        if(debounce) return debounce;
        // Past the debounce a source polls VBUS for vSafe0V; a sink's VBUS
        // arrives as I_VBUSOK, so only the give-up is left.
        if(ppm->tc_role_is_src) {
            const uint32_t give_up = tc_remaining_ms(ppm, ppm->tc_attach_wait_start_ms, UCSI_PPM_TC_VBUS_OFF_MS);
            return give_up < UCSI_PPM_TC_VBUS_POLL_MS ? give_up : UCSI_PPM_TC_VBUS_POLL_MS;
        }
        return tc_remaining_ms(ppm, ppm->tc_attach_wait_start_ms, UCSI_PPM_TC_ATTACH_WAIT_TIMEOUT_MS);
    }

    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) return UCSI_PPM_NO_TIMEOUT;

    uint32_t next = UCSI_PPM_NO_TIMEOUT;
    if(ppm->tc_bc_lvl_pending_valid) {
        next = tc_remaining_ms(ppm, ppm->tc_bc_lvl_pending_ms, UCSI_PPM_TC_PD_DEBOUNCE_MS);
    }
    if(ppm->tc_vbus_lost) {
        const uint32_t vbus =
            tc_remaining_ms(ppm, ppm->tc_vbus_lost_at_ms, UCSI_PPM_TC_SRC_RECOVER_MS);
        if(vbus < next) next = vbus;
    }
    return next;
}

// Promotes a CC reading that has held still for tPDDebounce into
// tc_last_bc_lvl. Returns true if the debounced value changed.
static bool tc_bc_lvl_settle(UcsiPpm* ppm) {
    if(!ppm->tc_bc_lvl_pending_valid) return false;

    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    if((uint32_t)(now - ppm->tc_bc_lvl_pending_ms) < UCSI_PPM_TC_PD_DEBOUNCE_MS) return false;

    ppm->tc_last_bc_lvl = ppm->tc_bc_lvl_pending;
    ppm->tc_bc_lvl_pending_valid = false;
    UCSI_LOG_D(ppm, "cc level settled at %u", (unsigned)ppm->tc_last_bc_lvl);
    return true;
}

bool ucsi_ppm_tc_sink_tx_allowed(const UcsiPpm* ppm) {
    if(ppm->tc_role_is_src) return true;
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) return true;
    // An R2.0 partner never moves its Rp for us.
    if(ppm->prl_our_spec_rev < UCSI_PPM_SPEC_REV_3_0) return true;
    // Outside a contract Rp is Type-C Current and "Shall Not be used for
    // Collision Avoidance" (PD R3.2 §5.2.2 item 1).
    if(ppm->pe_negotiated_voltage_mv == 0u) return true;

    // The undebounced reading: a Sink has tSinkDelay (5 ms) to fall silent
    // after SinkTxNG (§7.2), shorter than tPDDebounce.
    const uint8_t level =
        ppm->tc_bc_lvl_pending_valid ? ppm->tc_bc_lvl_pending : ppm->tc_last_bc_lvl;

    // §7.31.13.1 asks for SinkTxOk instead. For a compliant Source it is the
    // same (§5.2.2 item 3); for one that leaves Rp at USB default inside a
    // contract, requiring SinkTxOk would lock us out of renegotiating.
    return level != UCSI_PPM_TC_BC_LVL_SINK_TX_NG;
}

// The Source's half (PD R3.2 Figure 9.8, docs/type-c.md §8). "Contract" is
// the negotiated voltage, latched at Accept rather than PS_RDY: the few ms of
// SinkTxOk before PS_RDY reach a PD Sink mid-AMS, not a Type-C-only device
// that would take 3 A literally.
static UcsiPpmRpCurrent tc_desired_source_rp(const UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return ppm->config.source_rp_current;
    if(ppm->prl_our_spec_rev < UCSI_PPM_SPEC_REV_3_0) return ppm->config.source_rp_current;
    if(ppm->pe_negotiated_voltage_mv == 0u) return ppm->config.source_rp_current;
    if(ucsi_ppm_pe_src_ams_in_progress(ppm)) return UcsiPpmRpCurrent1A5;
    return UcsiPpmRpCurrent3A;
}

static void tc_write_source_rp(UcsiPpm* ppm, UcsiPpmRpCurrent want) {
    if(ucsi_ppm_phy_set_rp_current(ppm, want) != UcsiPpmStatusOk) {
        // An invalid cache makes the next pass retry.
        ppm->tc_source_rp_applied_valid = false;
        return;
    }
    ppm->tc_source_rp_applied = (uint8_t)want;
    ppm->tc_source_rp_applied_valid = true;
}

void ucsi_ppm_tc_update_source_rp(UcsiPpm* ppm) {
    // A sink has no PU_EN, so HOST_CUR does nothing; the paths that set up a
    // source call ucsi_ppm_tc_apply_source_rp.
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return;

    const UcsiPpmRpCurrent want = tc_desired_source_rp(ppm);
    if(ppm->tc_source_rp_applied_valid && ppm->tc_source_rp_applied == (uint8_t)want) return;
    UCSI_LOG_I(
        ppm,
        "source rp -> %s",
        want == UcsiPpmRpCurrent3A    ? "3.0A (SinkTxOk)" :
        want == UcsiPpmRpCurrent1A5   ? "1.5A (SinkTxNG)" :
                                        "default");
    tc_write_source_rp(ppm, want);
}

// The comparator steps 420 mV on VBUS, coarser than the spec's ±5 %; a volt
// either side still separates the Fixed PDO voltages (5, 9, 12, 15, 20 V).
#define UCSI_PPM_TC_VBUS_AT_MARGIN_MV 1000u

// The comparator back on CC at the detach threshold for the Rp in force,
// after a look at VBUS borrowed it.
static void tc_restore_cc_threshold(UcsiPpm* ppm) {
    if(!ppm->tc_role_is_src) {
        return;
    }
    if(ppm->tc_source_rp_applied_valid) {
        tc_write_source_rp(ppm, (UcsiPpmRpCurrent)ppm->tc_source_rp_applied);
    } else {
        ucsi_ppm_tc_apply_source_rp(ppm);
    }
}

bool ucsi_ppm_tc_src_vbus_look(UcsiPpm* ppm, uint16_t voltage_mv, bool* above) {
    const bool ok = ucsi_ppm_phy_measure_vbus_threshold(ppm, voltage_mv, above) == UcsiPpmStatusOk;
    // Whether or not the read succeeded.
    tc_restore_cc_threshold(ppm);
    return ok;
}

bool ucsi_ppm_tc_src_vbus_at(UcsiPpm* ppm, uint16_t voltage_mv) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return false;
    bool above_low = false;
    bool above_high = true;
    const uint16_t low = voltage_mv > UCSI_PPM_TC_VBUS_AT_MARGIN_MV ? (uint16_t)(voltage_mv - UCSI_PPM_TC_VBUS_AT_MARGIN_MV) : 0u;
    const uint16_t high = (uint16_t)(voltage_mv + UCSI_PPM_TC_VBUS_AT_MARGIN_MV);
    const bool read_ok = ucsi_ppm_tc_src_vbus_look(ppm, low, &above_low) && ucsi_ppm_tc_src_vbus_look(ppm, high, &above_high);
    return read_ok && above_low && !above_high;
}

void ucsi_ppm_tc_apply_source_rp(UcsiPpm* ppm) {
    tc_write_source_rp(ppm, tc_desired_source_rp(ppm));
}

void ucsi_ppm_tc_tick(UcsiPpm* ppm) {
    if(ppm->tc_phy_config_pending) {
        tc_apply_phy_config(ppm);
    }
    if(ppm->phy_toggle_result_pending) {
        tc_read_toggle_result_again(ppm);
    }
    if(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) {
        if(tc_remaining_ms(ppm, ppm->tc_error_recovery_start_ms, UCSI_PPM_TC_ERROR_RECOVERY_MS) == 0u) {
            tc_start_detection(ppm, "error recovery done");
        }
        return;
    }
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachWait) {
        tc_try_commit_attached(ppm);
        // A source whose VBUS never reached vSafe0V goes through
        // ErrorRecovery (Type-C R2.5 §4.5.2.2.8.2).
        if(ppm->tc_state == (int)UcsiPpmTcStateAttachWait) {
            const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
            const uint32_t elapsed = (uint32_t)(now - ppm->tc_attach_wait_start_ms);
            if(ppm->tc_role_is_src) {
                if(elapsed >= UCSI_PPM_TC_VBUS_OFF_MS) {
                    UCSI_LOG_W(ppm, "attachwait: vbus not at vsafe0v within tVBUSOFF");
                    ucsi_ppm_tc_connector_reset(ppm);
                }
            } else if(elapsed >= UCSI_PPM_TC_ATTACH_WAIT_TIMEOUT_MS) {
                tc_enter_unattached(ppm, "attachwait timeout, no vbus");
            }
        }
        return;
    }

    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) return;
    if(ucsi_ppm_pe_pr_swap_in_progress(ppm)) return;

    // Outside a contract the debounced level is also the Power Operation Mode
    // the OPM sees (docs/ucsi-commands.md §7).
    const UcsiPpmRpCurrent before = ucsi_ppm_tc_type_c_current(ppm);
    if(tc_bc_lvl_settle(ppm) && !ppm->pe_explicit_contract && ucsi_ppm_tc_type_c_current(ppm) != before) {
        ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    }

    // Sink detach (docs/type-c.md §4): VBUS lost and either the debounced Rp
    // gone too, or tSrcRecover passed.
    if(!ppm->tc_vbus_lost) return;

    if(ppm->tc_last_bc_lvl == UCSI_PPM_TC_BC_LVL_SNK_NO_RP) {
        tc_enter_unattached(ppm, "snk detach: vbus and Rp both gone");
        return;
    }

    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    if((uint32_t)(now - ppm->tc_vbus_lost_at_ms) >= UCSI_PPM_TC_SRC_RECOVER_MS) {
        tc_enter_unattached(ppm, "snk detach: vbus never came back");
    }
}
