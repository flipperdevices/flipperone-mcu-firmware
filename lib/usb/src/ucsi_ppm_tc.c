#include "ucsi_ppm_tc.h"

#include "ucsi_ppm_pe.h"
#include "ucsi_ppm_prl.h"
#include "ucsi_ppm_pwr.h"

#include "drivers/fusb302/fusb302_reg.h"

#define TAG "UcsiTc"

// tCCDebounce (Type-C R2.5 Table 4-34, 100..200 ms), the lower bound.
#define UCSI_PPM_TC_CC_DEBOUNCE_MS 100u

// AttachWait.SNK gives up without VBUS after this; not a spec timer
// (docs/type-c.md §11).
#define UCSI_PPM_TC_ATTACH_WAIT_TIMEOUT_MS 500u

// tVBUSOFF maximum (Type-C R2.5 Table 4-32): AttachWait.SRC gives up when VBUS
// is not at vSafe0V by then (§4.5.2.2.8.2).
#define UCSI_PPM_TC_VBUS_OFF_MS  650u
#define UCSI_PPM_TC_VBUS_POLL_MS 10u

// tPDDebounce (Type-C R2.5 Table 4-34, 10..20 ms).
#define UCSI_PPM_TC_PD_DEBOUNCE_MS 15u

// The longest a source may keep VBUS away in a Hard Reset (PD R3.2 §7.1.3):
// the fall, tSafe0V, then tSrcRecover, then the rise, tSrcTurnOn, each at
// its maximum (Tables 4.6, 4.8).
#define UCSI_PPM_TC_VBUS_RETURN_MS (650u + 1000u + 275u)

// tErrorRecovery: 25 ms minimum, no maximum (Type-C R2.5 Table 4-34). Why
// 100 ms: docs/type-c.md §11.
#define UCSI_PPM_TC_ERROR_RECOVERY_MS 100u
#define UCSI_PPM_TC_PHY_CONFIG_RETRY_MS 10u
// How long COMP takes to follow a write that moved the comparator (MEASURE,
// HOST_CUR, MEAS_CC): read earlier, it still answers for the setting before.
// On the f2 bench the read right after a MEASURE write was stale and the
// next, about 100 us later, was not; Chromium EC waits 350 us before it reads
// VBUS (docs/protocol.md §2). Two ticks of a millisecond clock are at least
// one millisecond.
#define UCSI_PPM_TC_COMP_SETTLE_MS 2u
// Failed reads of COMP on CC at a settle's end, a settle apart, before the
// port gives up on knowing whether the sink is still there.
#define UCSI_PPM_TC_COMP_READ_TRIES     5u
// From a look's end to the next one's start: a poller asking every pass
// looks this often, not at every settle's end, on a bus the chip shares.
#define UCSI_PPM_TC_LOOK_GAP_MS         8u

// STATUS0.BC_LVL as a source, Rp on the measured pin: 0b11 is above 1.23 V,
// no Rd (but see handle_bc_lvl_changed for Rp 3 A); 0b00 is the vRa range,
// Ra only (a Type-A-to-C adapter or a bare cable plug).
#define UCSI_PPM_TC_BC_LVL_NO_RD 0b11u
#define UCSI_PPM_TC_BC_LVL_RA    0b00u

// As a sink 0b00 means no source Rp is pulling CC up through our Rd.
#define UCSI_PPM_TC_BC_LVL_SNK_NO_RP 0b00u

// Type-C R2.5 Table 4-20. Default USB is 500 mA on USB 2.0 and 900 mA on
// USB 3.x; BC_LVL cannot tell them apart, so the lower.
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

void ucsi_ppm_tc_update_sink_limits(UcsiPpm* ppm) {
    if(!ppm->config.sink_limits) {
        return;
    }

    UcsiPpmSinkLimits next = {.current_ma = 0u, .voltage_mv = 0u, .source = UcsiPpmSinkLimitNone};
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk) {
        if(ucsi_ppm_pe_sink_limits(ppm, &next.current_ma, &next.voltage_mv)) {
            next.source = UcsiPpmSinkLimitPdContract;
        } else {
            next.current_ma = tc_rp_advertised_current_ma(ppm->tc_last_bc_lvl);
            // TypeCOnly lets the product probe for more current, which a PD
            // partner still negotiating takes as a fault (docs/type-c.md §3).
            next.source = ppm->pe_typec_only ? UcsiPpmSinkLimitTypeCOnly : UcsiPpmSinkLimitTypeC;
        }
    }

    const UcsiPpmSinkLimits* last = &ppm->sink_limits;
    if(ppm->sink_limits_valid && last->current_ma == next.current_ma && last->voltage_mv == next.voltage_mv && last->source == next.source) {
        return;
    }
    next.seq = last->seq + 1u;
    ppm->sink_limits = next;
    ppm->sink_limits_valid = true;

    static const char* const source_names[] = {"none", "type-c Rp", "type-c only", "pd contract"};
    UCSI_LOG_I(ppm, "sink limit: %u mA at %u mV (%s)", (unsigned)next.current_ma, (unsigned)next.voltage_mv, source_names[next.source]);
    ppm->config.sink_limits(ppm->config.hal_ctx, &ppm->sink_limits);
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

static void tc_set_state(UcsiPpm* ppm, int new_state, const char* reason) {
    if(ppm->tc_state == new_state) return;
    UCSI_LOG_I(ppm, "%s -> %s (%s)", tc_state_str(ppm->tc_state), tc_state_str(new_state), reason);
    // The load AttachWait.SRC puts on a VBUS above vSafe0V (Type-C R2.5
    // §4.5.2.2.8.1) ends with it.
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachWait) {
        (void)ucsi_ppm_pwr_discharge(ppm, false);
    }
    ppm->tc_state = new_state;
}

// Wraps every chip write of the state's configuration (docs/type-c.md §10).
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
    ppm->tc_header_roles_pending = false;

    UcsiPpmPhyToggleMode toggle_mode;
    if(!cc_mode_to_toggle(ppm->current_cc_operation_mode, &toggle_mode)) {
        // SW_RESET leaves Rd on both pins: a sink, not a disabled connector.
        tc_set_state(ppm, (int)UcsiPpmTcStateDisabled, "init, cc mode disabled");
        return tc_phy(ppm, ucsi_ppm_phy_open_terminations(ppm));
    }

    tc_set_state(ppm, (int)UcsiPpmTcStateUnattached, "init");
    return tc_phy(ppm, ucsi_ppm_phy_start_toggle(ppm, toggle_mode));
}

UcsiPpmStatus ucsi_ppm_tc_deinit(UcsiPpm* ppm) {
    (void)ucsi_ppm_phy_stop_toggle(ppm);
    ucsi_ppm_pwr_teardown(ppm);
    tc_set_state(ppm, (int)UcsiPpmTcStateDisabled, "deinit");
    ppm->tc_orientation = (int)UcsiPpmPhyCcNone;
    ppm->tc_role_is_src = false;
    ppm->tc_vbus_seen = false;
    return UcsiPpmStatusOk;
}

static void tc_teardown_session(UcsiPpm* ppm);
static void tc_comparator_reset(UcsiPpm* ppm);
static void tc_comp_moved(UcsiPpm* ppm);
static void tc_enter_error_recovery(UcsiPpm* ppm, const char* reason);

UcsiPpmStatus ucsi_ppm_tc_reset(UcsiPpm* ppm) {
    // The teardown's chip re-init is the PHY reset (docs/ucsi-commands.md §7
    // PPM_RESET).
    tc_teardown_session(ppm);
    if(ucsi_ppm_pwr_off_pending(ppm)) {
        // No detection with our supply still on the pin; Error Recovery asks
        // it off again and starts detection after.
        tc_enter_error_recovery(ppm, "reset, supply still on");
        return UcsiPpmStatusOk;
    }
    return ucsi_ppm_tc_init(ppm);
}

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
    ppm->tc_attach_cc_ok = false;
    tc_apply_attach_wait_config(ppm);
}

// Also run when attached: the rebuild after a Hard Reset or a failed write.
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

static void tc_apply_attached_pd_config(UcsiPpm* ppm) {
    if(tc_phy(ppm, ucsi_ppm_phy_set_msg_header_bits(ppm, ppm->tc_role_is_src, ppm->pe_data_role_is_dfp)) != UcsiPpmStatusOk) return;
    ppm->tc_header_roles_pending = false;
    (void)tc_phy(ppm, ucsi_ppm_phy_enable_pd(ppm, ucsi_ppm_prl_retry_count(ppm)));
}

// AttachWait.SRC's CC: Rd on the pin the toggle found, on a settled
// comparator. False with the port sent back to Unattached.
static bool tc_src_attach_cc_ok(UcsiPpm* ppm) {
    // The toggle can settle on a glitch, Ra only or Rd on the other pin:
    // BC_LVL must read the Rd level for our Rp.
    uint8_t bc_lvl = 0u;
    bool comp_above = true;
    if(ucsi_ppm_phy_read_cc_level(ppm, &bc_lvl, &comp_above) != UcsiPpmStatusOk) {
        tc_enter_unattached(ppm, "src commit: cc level read failed");
        return false;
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
        return false;
    }
    // The comparator, on CC at the detach threshold for our Rp, is what
    // tells Rd from an open pin where BC_LVL cannot (3 A): a cable pulled
    // during the debounce gets no VBUS.
    if(comp_above) {
        tc_enter_unattached(ppm, "src commit: comp says no Rd");
        return false;
    }
    return true;
}

static void tc_try_commit_attached(UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachWait) return;
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    const uint32_t elapsed = (uint32_t)(now - ppm->tc_attach_wait_start_ms);
    if(elapsed < UCSI_PPM_TC_CC_DEBOUNCE_MS) return;

    if(ppm->tc_role_is_src) {
        // COMP below answers for CC only on a settled comparator, which the
        // look at VBUS further down then borrows: CC is checked once per
        // attempt, before it, and the look's outcome is acted on in the tick
        // it comes in. A detach after the check is the Attached.SRC
        // comparator watch's.
        if(!ppm->tc_attach_cc_ok) {
            if(ucsi_ppm_tc_comparator_busy(ppm)) {
                return;
            }
            if(!tc_src_attach_cc_ok(ppm)) {
                return;
            }
            ppm->tc_attach_cc_ok = true;
        }
        // Attached.SRC needs VBUS at vSafe0V first (Type-C R2.5
        // §4.5.2.2.8.2): the Power Path looks; above it, the tick polls with
        // the discharge path on.
        switch(ucsi_ppm_pwr_source_on(ppm)) {
        case UcsiPpmPwrOk:
            break;
        case UcsiPpmPwrPending:
            return;
        case UcsiPpmPwrVbusPresent:
            (void)ucsi_ppm_pwr_discharge(ppm, true);
            // The next try checks CC again: the partner may leave meanwhile.
            ppm->tc_attach_cc_ok = false;
            return;
        case UcsiPpmPwrFailed:
        default:
            ucsi_ppm_tc_connector_reset(ppm);
            return;
        }
        // Rp stays on the connected pin alone (§4.5.2.2.9.1).
        (void)tc_phy(ppm, ucsi_ppm_phy_set_source_termination(ppm, (UcsiPpmPhyCc)ppm->tc_orientation, false));
        // MEAS_CC moved with it.
        tc_comp_moved(ppm);
    } else {
        // VBUS that rose before AttachWait raises no I_VBUSOK edge: read the
        // status instead. A source may speak a millisecond after VBUS, so
        // the edge commits without another read; a fall takes the flag back.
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
        ppm->tc_vbus_fall_unheeded = false;
    }

    tc_set_state(
        ppm,
        ppm->tc_role_is_src ? (int)UcsiPpmTcStateAttachedSrc : (int)UcsiPpmTcStateAttachedSnk,
        "debounce expired, vbus ok");
    // The auto-GoodCRC header takes its roles from SWITCHES1: the data role
    // (source = DFP at attach, Type-C R2.5 §4.5.2.2.9) is set before PD is on.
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

// docs/type-c.md §4 Teardown. The caller starts detection.
static void tc_teardown_session(UcsiPpm* ppm) {
    const bool was_attached = ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc || ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk;

    ucsi_ppm_pwr_teardown(ppm);
    // A full re-init rather than undoing the session's writes: leftovers such
    // as PU_EN from a source attach, a sticky RXSOP1, a stale MDAC or a mask
    // would poison the next attach.
    (void)tc_phy(ppm, ucsi_ppm_phy_init(ppm));
    tc_comparator_reset(ppm);

    ppm->tc_orientation = (int)UcsiPpmPhyCcNone;
    ppm->tc_role_is_src = false;
    ppm->tc_header_roles_pending = false;
    ppm->tc_vbus_seen = false;
    ppm->tc_last_bc_lvl = 0u;
    ppm->tc_bc_lvl_pending_valid = false;
    ppm->tc_vbus_lost = false;
    ppm->tc_vbus_fall_unheeded = false;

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

static void tc_enter_error_recovery(UcsiPpm* ppm, const char* reason) {
    // The teardown's SW_RESET leaves Rd on both pins, and a source facing Rd
    // keeps its Rp and VBUS: the terminations are opened (docs/type-c.md §5).
    tc_set_state(ppm, (int)UcsiPpmTcStateErrorRecovery, reason);
    (void)tc_phy(ppm, ucsi_ppm_phy_open_terminations(ppm));
    ppm->tc_error_recovery_start_ms = ppm->config.time_ms(ppm->config.hal_ctx);
}

static void tc_enter_unattached(UcsiPpm* ppm, const char* reason) {
    tc_teardown_session(ppm);
    if(ucsi_ppm_pwr_off_pending(ppm)) {
        // No detection with our supply still on the pin.
        tc_enter_error_recovery(ppm, reason);
        return;
    }
    tc_start_detection(ppm, reason);
}

void ucsi_ppm_tc_cc_mode_changed(UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateUnattached && ppm->tc_state != (int)UcsiPpmTcStateDisabled) return;
    // No session to tear down.
    tc_start_detection(ppm, "cc mode changed");
}

void ucsi_ppm_tc_connector_reset(UcsiPpm* ppm) {
    tc_teardown_session(ppm);
    tc_enter_error_recovery(ppm, "connector reset");
}

static void tc_snk_vbus_lost(UcsiPpm* ppm) {
    if(ppm->tc_vbus_lost) {
        return;
    }

    ppm->tc_vbus_lost = true;
    ppm->tc_vbus_lost_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    ucsi_ppm_pe_on_vbus_lost(ppm);
    UCSI_LOG_I(ppm, "vbus lost, waiting %u ms for it to return", (unsigned)UCSI_PPM_TC_VBUS_RETURN_MS);
}

static void handle_vbus_changed(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    // A look's outcome is the bus before this edge.
    ppm->tc_look_done_count = 0u;
    if(!ucsi_ppm_pwr_on_vbus(ppm, event->u.vbus_ok)) {
        // Our supply had VBUS up and lost it: failed, or the bus is shorted.
        UCSI_LOG_W(ppm, "our vbus lost");
        ucsi_ppm_tc_connector_reset(ppm);
        return;
    }
    if(event->u.vbus_ok) {
        if(ppm->tc_state == (int)UcsiPpmTcStateAttachWait) {
            ppm->tc_vbus_seen = true;
            tc_try_commit_attached(ppm);
        }
        ppm->tc_vbus_fall_unheeded = false;
        if(ppm->tc_vbus_lost) {
            ppm->tc_vbus_lost = false;
            UCSI_LOG_I(ppm, "vbus recovered");
            // The sink's wait for Source_Capabilities is measured from here,
            // not from the Hard Reset.
            ucsi_ppm_pe_on_vbus_recovered(ppm);
        }
    } else {
        if(ppm->tc_state == (int)UcsiPpmTcStateAttachWait) {
            ppm->tc_vbus_seen = false;
        }
        // Not a detach on its own: a Hard Reset has the source drop VBUS and
        // bring it back (PD R3.2 §4.4, §7.1.3), and a PR_Swap drops it on
        // purpose once it is accepted. ucsi_ppm_tc_tick decides
        // (docs/type-c.md §4).
        if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) return;
        if(ucsi_ppm_pe_pr_swap_vbus_off_expected(ppm)) {
            // The edge will not come again: the tick looks once the swap is
            // over, however it ends.
            ppm->tc_vbus_fall_unheeded = true;
            ppm->tc_vbus_fall_read_failed = false;
            return;
        }
        tc_snk_vbus_lost(ppm);
    }
}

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
    // An edge while the comparator settles, or answers for VBUS, says
    // nothing about CC: the read at the settle's end decides
    // (tc_comparator_settle_end).
    if(ucsi_ppm_tc_comparator_busy(ppm)) {
        return;
    }
    if(event->u.comp_above) {
        tc_enter_unattached(ppm, "src detach: comp above mdac");
    }
}

// From a SW_RESET: after a Hard Reset the FUSB302 BMC receiver can keep
// reporting activity for a frame that never completes until one runs
// (docs/type-c.md §6); the PHY is reset at a Hard Reset anyway (PD R3.2
// §5.3.1.2.1).
static void tc_rebuild_phy_attached(UcsiPpm* ppm) {
    // A look under way loses its threshold to the reset; its requester asks
    // again.
    tc_comparator_reset(ppm);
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

// After a failed write the chip's state is unknown (a reset may or may not
// have taken), so states that start from a chip init get it again.
static uint32_t tc_phy_config_retry_ms(const UcsiPpm* ppm) {
    return ppm->tc_phy_config_attempts < UCSI_PPM_TC_PHY_CONFIG_FAST_RETRIES ? UCSI_PPM_TC_PHY_CONFIG_RETRY_MS : UCSI_PPM_TC_PHY_CONFIG_SLOW_RETRY_MS;
}

static void tc_apply_phy_config(UcsiPpm* ppm) {
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    if(ppm->tc_phy_config_attempts > 0u && (uint32_t)(now - ppm->tc_phy_config_at_ms) < tc_phy_config_retry_ms(ppm)) {
        return;
    }
    ppm->tc_phy_config_at_ms = now;
    if(ppm->tc_phy_config_attempts < UINT16_MAX) {
        ppm->tc_phy_config_attempts++;
    }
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
        // The rebuild programs nRetryCount from the revision, and a Hard
        // Reset starts the revision over (PD R3.2 §6.1.3.1): the reset comes
        // first, or the chip keeps the departing revision's count.
        ucsi_ppm_prl_reset_spec_rev(ppm);
        tc_rearm_phy_after_hard_reset(ppm);
        break;
    default:
        break;
    }
}

static uint32_t tc_remaining_ms(const UcsiPpm* ppm, uint32_t started_ms, uint32_t window_ms) {
    const uint32_t elapsed = (uint32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - started_ms);
    return elapsed >= window_ms ? 0u : window_ms - elapsed;
}

static uint32_t tc_comparator_timeout_ms(const UcsiPpm* ppm);

static uint32_t tc_state_timeout_ms(const UcsiPpm* ppm) {
    if(ppm->tc_phy_config_pending) {
        // Whatever else is due, the chip has to be configured first.
        if(ppm->tc_phy_config_attempts == 0u) {
            return UCSI_PPM_TC_PHY_CONFIG_RETRY_MS;
        }
        return tc_remaining_ms(ppm, ppm->tc_phy_config_at_ms, tc_phy_config_retry_ms(ppm));
    }
    if(ppm->phy_toggle_result_pending && ppm->tc_state == (int)UcsiPpmTcStateUnattached) {
        return UCSI_PPM_TC_PHY_CONFIG_RETRY_MS;
    }
    if(ppm->tc_header_roles_pending) {
        return UCSI_PPM_TC_PHY_CONFIG_RETRY_MS;
    }
    if(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) {
        if(ucsi_ppm_pwr_off_pending(ppm)) {
            // The Power Path's retry wakes us.
            return UCSI_PPM_NO_TIMEOUT;
        }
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
    // ucsi_ppm_tc_tick serves neither deadline while a swap has VBUS off.
    if(ucsi_ppm_pe_pr_swap_vbus_off_expected(ppm)) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    if(ppm->tc_vbus_fall_unheeded) {
        return ppm->tc_vbus_fall_read_failed ? tc_remaining_ms(ppm, ppm->tc_vbus_fall_read_at_ms, UCSI_PPM_TC_VBUS_POLL_MS) : 0u;
    }

    uint32_t next = UCSI_PPM_NO_TIMEOUT;
    if(ppm->tc_bc_lvl_pending_valid) {
        next = tc_remaining_ms(ppm, ppm->tc_bc_lvl_pending_ms, UCSI_PPM_TC_PD_DEBOUNCE_MS);
    }
    if(ppm->tc_vbus_lost) {
        const uint32_t vbus = tc_remaining_ms(ppm, ppm->tc_vbus_lost_at_ms, UCSI_PPM_TC_VBUS_RETURN_MS);
        if(vbus < next) next = vbus;
    }
    return next;
}

// True when a reading held for tPDDebounce and replaced tc_last_bc_lvl.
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
    if(ppm->pe_contract.voltage_mv == 0u) {
        return true;
    }

    // The undebounced reading: a Sink has tSinkDelay (5 ms) to fall silent
    // after SinkTxNG (§7.2), shorter than tPDDebounce.
    const uint8_t level =
        ppm->tc_bc_lvl_pending_valid ? ppm->tc_bc_lvl_pending : ppm->tc_last_bc_lvl;

    // §7.31.13.1 asks for SinkTxOk instead. For a compliant Source it is the
    // same (§5.2.2 item 3); for one that leaves Rp at USB default inside a
    // contract, requiring SinkTxOk would lock us out of renegotiating.
    return level != UCSI_PPM_TC_BC_LVL_SINK_TX_NG;
}

// The Source's half (PD R3.2 Figure 9.8, docs/type-c.md §8). "Contract"
// starts at the Accept of the first Request rather than at PS_RDY: the few ms of
// SinkTxOk before PS_RDY reach a PD Sink mid-AMS, not a Type-C-only device
// that would take 3 A literally.
static UcsiPpmRpCurrent tc_desired_source_rp(const UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return ppm->config.source_rp_current;
    if(ppm->prl_our_spec_rev < UCSI_PPM_SPEC_REV_3_0) return ppm->config.source_rp_current;
    if(ppm->pe_contract.voltage_mv == 0u && ppm->pe_state != (int)UcsiPpmPeSrcTransitionSupply) {
        return ppm->config.source_rp_current;
    }
    if(ucsi_ppm_pe_src_ams_in_progress(ppm)) return UcsiPpmRpCurrent1A5;
    return UcsiPpmRpCurrent3A;
}

static void tc_comp_moved(UcsiPpm* ppm) {
    ppm->tc_comp_settling = true;
    ppm->tc_comp_moved_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
}

static bool tc_comp_settled(const UcsiPpm* ppm) {
    return tc_remaining_ms(ppm, ppm->tc_comp_moved_at_ms, UCSI_PPM_TC_COMP_SETTLE_MS) == 0u;
}

static void tc_write_source_rp(UcsiPpm* ppm, UcsiPpmRpCurrent want) {
    const bool was_ng = ppm->tc_source_rp_applied_valid && ppm->tc_source_rp_applied == (uint8_t)UcsiPpmRpCurrent1A5;
    const UcsiPpmStatus s = ucsi_ppm_phy_set_rp_current(ppm, want);
    // HOST_CUR and the threshold move COMP; a failed write may have taken.
    tc_comp_moved(ppm);
    ppm->tc_source_rp_write_failed = s != UcsiPpmStatusOk;
    if(s != UcsiPpmStatusOk) {
        // An invalid cache makes a later pass retry.
        ppm->tc_source_rp_applied_valid = false;
        return;
    }
    if(want == UcsiPpmRpCurrent1A5 && !was_ng) {
        ppm->tc_source_rp_ng_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    }
    ppm->tc_source_rp_applied = (uint8_t)want;
    ppm->tc_source_rp_applied_valid = true;
}

void ucsi_ppm_tc_update_source_rp(UcsiPpm* ppm) {
    // A sink has no PU_EN, so HOST_CUR does nothing; the paths that set up a
    // source call ucsi_ppm_tc_apply_source_rp.
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return;
    // The threshold is a look's now; its end puts the CC one back, and the
    // next pass the Rp wanted.
    if(ppm->tc_look_count != 0u) {
        return;
    }
    // A retry after a failed write waits for the settle that write started:
    // retried every pass, it would hold the comparator from the looks.
    if(ppm->tc_source_rp_write_failed && ppm->tc_comp_settling) {
        return;
    }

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

static void tc_comparator_reset(UcsiPpm* ppm) {
    ppm->tc_comp_settling = false;
    ppm->tc_look_waiting = false;
    ppm->tc_look_finished = false;
    ppm->tc_comp_read_failures = 0u;
    ppm->tc_look_count = 0u;
    ppm->tc_look_done_count = 0u;
}

static void tc_look_finish(UcsiPpm* ppm, bool ok) {
    ppm->tc_look_done_count = ppm->tc_look_count;
    ppm->tc_look_done_ok = ok;
    for(uint8_t i = 0u; i < ppm->tc_look_count; i++) {
        ppm->tc_look_done_mv[i] = ppm->tc_look_mv[i];
        ppm->tc_look_done_above[i] = ppm->tc_look_above[i];
    }
    ppm->tc_look_count = 0u;
    ppm->tc_look_finished = true;
    ppm->tc_look_finished_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    // Whether or not the reads succeeded. The write starts a settle of its
    // own, ended by the detach read in ucsi_ppm_tc_tick.
    tc_restore_cc_threshold(ppm);
}

// Puts the look's next threshold on the comparator.
static bool tc_look_arm(UcsiPpm* ppm) {
    const UcsiPpmStatus s = ucsi_ppm_phy_arm_vbus_compare(ppm, ppm->tc_look_mv[ppm->tc_look_next]);
    // A failed write may have taken.
    tc_comp_moved(ppm);
    if(s != UcsiPpmStatusOk) {
        tc_look_finish(ppm, false);
        return false;
    }
    return true;
}

// Reads the threshold that has settled and moves on to the next one.
static void tc_look_step(UcsiPpm* ppm) {
    if(ppm->tc_look_count == 0u || !tc_comp_settled(ppm)) {
        return;
    }
    bool above = false;
    if(ucsi_ppm_phy_read_comp(ppm, &above) != UcsiPpmStatusOk) {
        tc_look_finish(ppm, false);
        return;
    }
    ppm->tc_look_above[ppm->tc_look_next] = above;
    ppm->tc_look_next++;
    if(ppm->tc_look_next < ppm->tc_look_count) {
        (void)tc_look_arm(ppm);
        return;
    }
    tc_look_finish(ppm, true);
}

// The read that ends a settle: an edge of COMP while it settled was not
// taken as a detach (handle_comp_changed), so one that happened meanwhile is
// seen here.
static void tc_comparator_settle_end(UcsiPpm* ppm) {
    if(!ppm->tc_comp_settling || ppm->tc_look_count != 0u || !tc_comp_settled(ppm)) {
        return;
    }
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc || ucsi_ppm_pe_pr_swap_in_progress(ppm)) {
        ppm->tc_comp_settling = false;
        ppm->tc_comp_read_failures = 0u;
        return;
    }
    bool above = false;
    if(ucsi_ppm_phy_read_comp(ppm, &above) != UcsiPpmStatusOk) {
        // A detach in the settle raised no edge that counted, and an open
        // pin raises none after it: read again, a settle later.
        ppm->tc_comp_read_failures++;
        if(ppm->tc_comp_read_failures >= UCSI_PPM_TC_COMP_READ_TRIES) {
            UCSI_LOG_W(ppm, "src: comp unreadable, the sink may be gone");
            ucsi_ppm_tc_connector_reset(ppm);
            return;
        }
        tc_comp_moved(ppm);
        return;
    }
    ppm->tc_comp_settling = false;
    ppm->tc_comp_read_failures = 0u;
    if(above) {
        tc_enter_unattached(ppm, "src detach: comp above mdac");
    }
}

static uint32_t tc_look_gap_remaining_ms(const UcsiPpm* ppm) {
    if(!ppm->tc_look_finished) {
        return 0u;
    }
    return tc_remaining_ms(ppm, ppm->tc_look_finished_at_ms, UCSI_PPM_TC_LOOK_GAP_MS);
}

static bool tc_look_matches(const uint16_t* a, const uint16_t* b, uint8_t count) {
    for(uint8_t i = 0u; i < count; i++) {
        if(a[i] != b[i]) {
            return false;
        }
    }
    return true;
}

static UcsiPpmTcLook tc_vbus_look(UcsiPpm* ppm, const uint16_t* mv, uint8_t count, bool* above) {
    if(count == 0u || count > 2u) {
        return UcsiPpmTcLookFailed;
    }
    if(ppm->tc_look_done_count == count && tc_look_matches(ppm->tc_look_done_mv, mv, count)) {
        if(!ppm->tc_look_done_ok) {
            return UcsiPpmTcLookFailed;
        }
        for(uint8_t i = 0u; i < count; i++) {
            above[i] = ppm->tc_look_done_above[i];
        }
        return UcsiPpmTcLookDone;
    }
    if(ppm->tc_look_count != 0u || ppm->tc_comp_settling || tc_look_gap_remaining_ms(ppm) != 0u) {
        return UcsiPpmTcLookPending;
    }
    ppm->tc_look_count = count;
    ppm->tc_look_next = 0u;
    for(uint8_t i = 0u; i < count; i++) {
        ppm->tc_look_mv[i] = mv[i];
    }
    if(!tc_look_arm(ppm)) {
        return UcsiPpmTcLookFailed;
    }
    return UcsiPpmTcLookPending;
}

UcsiPpmTcLook ucsi_ppm_tc_vbus_look(UcsiPpm* ppm, const uint16_t* mv, uint8_t count, bool* above) {
    const UcsiPpmTcLook r = tc_vbus_look(ppm, mv, count, above);
    ppm->tc_look_asked = true;
    if(r != UcsiPpmTcLookPending) {
        ppm->tc_look_waiting = false;
    } else if(!ppm->tc_look_waiting) {
        ppm->tc_look_waiting = true;
        ppm->tc_look_wait_since_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    }
    return r;
}

bool ucsi_ppm_tc_look_waiting(const UcsiPpm* ppm) {
    return ppm->tc_look_waiting;
}

uint32_t ucsi_ppm_tc_look_grace_left_ms(const UcsiPpm* ppm) {
    if(!ppm->tc_look_waiting) {
        return UCSI_PPM_TC_LOOK_GRACE_MS;
    }
    return tc_remaining_ms(ppm, ppm->tc_look_wait_since_ms, UCSI_PPM_TC_LOOK_GRACE_MS);
}

void ucsi_ppm_tc_pass_end(UcsiPpm* ppm) {
    // Given until now to the requesters this pass ran: by the next one the
    // bus may have moved without an edge to tell.
    ppm->tc_look_done_count = 0u;
    // A requester that stopped asking left: the next one waits from its own
    // first ask.
    if(!ppm->tc_look_asked) {
        ppm->tc_look_waiting = false;
    }
    ppm->tc_look_asked = false;
}

bool ucsi_ppm_tc_comparator_busy(const UcsiPpm* ppm) {
    return ppm->tc_look_count != 0u || ppm->tc_comp_settling;
}

static uint32_t tc_comparator_timeout_ms(const UcsiPpm* ppm) {
    if(!ucsi_ppm_tc_comparator_busy(ppm)) {
        // A request waiting out the gap starts its look at the gap's end.
        return ppm->tc_look_waiting ? tc_look_gap_remaining_ms(ppm) : UCSI_PPM_NO_TIMEOUT;
    }
    return tc_remaining_ms(ppm, ppm->tc_comp_moved_at_ms, UCSI_PPM_TC_COMP_SETTLE_MS);
}

uint32_t ucsi_ppm_tc_next_timeout_ms(const UcsiPpm* ppm) {
    const uint32_t state = tc_state_timeout_ms(ppm);
    const uint32_t comparator = tc_comparator_timeout_ms(ppm);
    return comparator < state ? comparator : state;
}

bool ucsi_ppm_tc_source_sink_tx_ng_since(const UcsiPpm* ppm, uint32_t* at_ms) {
    if(!ppm->tc_source_rp_applied_valid || ppm->tc_source_rp_applied != (uint8_t)UcsiPpmRpCurrent1A5) {
        return false;
    }
    *at_ms = ppm->tc_source_rp_ng_at_ms;
    return true;
}

void ucsi_ppm_tc_apply_source_rp(UcsiPpm* ppm) {
    tc_write_source_rp(ppm, tc_desired_source_rp(ppm));
}

bool ucsi_ppm_tc_apply_header_roles(UcsiPpm* ppm) {
    // Read back: a write the bus garbled would sign GoodCRCs wrong unnoticed.
    if(ucsi_ppm_phy_set_msg_header_bits(ppm, ppm->tc_role_is_src, ppm->pe_data_role_is_dfp) != UcsiPpmStatusOk ||
       ucsi_ppm_phy_check_msg_header_bits(ppm, ppm->tc_role_is_src, ppm->pe_data_role_is_dfp) != UcsiPpmStatusOk) {
        if(!ppm->tc_header_roles_pending) {
            UCSI_LOG_W(ppm, "roles not written to the chip, will be retried");
        }
        ppm->tc_header_roles_pending = true;
        return false;
    }
    ppm->tc_header_roles_pending = false;
    return true;
}

bool ucsi_ppm_tc_pr_swap_to_sink(UcsiPpm* ppm) {
    // The role flips before any register write: the COMP-based source detach
    // and the source Rp policy key off it, and neither applies once Rd is on
    // the pin.
    ppm->tc_role_is_src = false;
    tc_set_state(ppm, (int)UcsiPpmTcStateAttachedSnk, "pr_swap");
    ppm->tc_source_rp_applied_valid = false;
    // The source side's cached CC level means nothing to a sink; PE re-reads
    // it once the line has settled.
    ppm->tc_last_bc_lvl = 0u;
    ppm->tc_bc_lvl_pending_valid = false;
    // A sink without VBUS until the partner powers us: if its PS_RDY never
    // comes, tSrcRecover declares the detach; I_VBUSOK clears it as usual.
    ppm->tc_vbus_lost = true;
    ppm->tc_vbus_lost_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    if(ucsi_ppm_phy_set_sink_termination(ppm, (UcsiPpmPhyCc)ppm->tc_orientation) != UcsiPpmStatusOk) {
        return false;
    }
    return ucsi_ppm_tc_apply_header_roles(ppm);
}

bool ucsi_ppm_tc_pr_swap_to_source(UcsiPpm* ppm) {
    // Before handle_vbus_changed sees the partner's VBUS gone, or the
    // Attached.SNK detach tears us down.
    ppm->tc_role_is_src = true;
    tc_set_state(ppm, (int)UcsiPpmTcStateAttachedSrc, "pr_swap");
    ucsi_ppm_tc_apply_source_rp(ppm);
    const bool ok = ucsi_ppm_phy_set_source_termination(ppm, (UcsiPpmPhyCc)ppm->tc_orientation, false) == UcsiPpmStatusOk;
    // MEAS_CC moved with it.
    tc_comp_moved(ppm);
    return ok;
}

void ucsi_ppm_tc_tick(UcsiPpm* ppm) {
    // First, so the requesters further down this tick see the outcome.
    tc_look_step(ppm);
    tc_comparator_settle_end(ppm);
    if(ppm->tc_phy_config_pending) {
        tc_apply_phy_config(ppm);
    }
    if(ppm->tc_header_roles_pending && !ppm->tc_phy_config_pending) {
        (void)ucsi_ppm_tc_apply_header_roles(ppm);
    }
    if(ppm->phy_toggle_result_pending) {
        tc_read_toggle_result_again(ppm);
    }
    if(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) {
        if(ucsi_ppm_pwr_off_pending(ppm)) {
            // tErrorRecovery is owed with VBUS off: it runs from when the
            // Power Path's retry lands.
            ppm->tc_error_recovery_start_ms = ppm->config.time_ms(ppm->config.hal_ctx);
            return;
        }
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
    if(ucsi_ppm_pe_pr_swap_vbus_off_expected(ppm)) {
        return;
    }

    // A swap that ended some other way than with the partner's VBUS back:
    // the fall it explained is a fall after all.
    // A failed read keeps the fall pending, read again a poll period later.
    if(ppm->tc_vbus_fall_unheeded && (!ppm->tc_vbus_fall_read_failed || tc_remaining_ms(ppm, ppm->tc_vbus_fall_read_at_ms, UCSI_PPM_TC_VBUS_POLL_MS) == 0u)) {
        bool vbus_ok = false;
        if(ucsi_ppm_phy_read_vbusok(ppm, &vbus_ok) == UcsiPpmStatusOk) {
            ppm->tc_vbus_fall_unheeded = false;
            if(!vbus_ok) {
                tc_snk_vbus_lost(ppm);
            }
        } else {
            ppm->tc_vbus_fall_read_failed = true;
            ppm->tc_vbus_fall_read_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
        }
    }

    // Outside a contract the debounced level is also the Power Operation Mode
    // the OPM sees (docs/ucsi-commands.md §7).
    const UcsiPpmRpCurrent before = ucsi_ppm_tc_type_c_current(ppm);
    if(tc_bc_lvl_settle(ppm) && !ppm->pe_contract.in_place && ucsi_ppm_tc_type_c_current(ppm) != before) {
        ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    }

    // Sink detach (docs/type-c.md §4): VBUS lost and either the debounced Rp
    // gone too, or the wait for VBUS is over.
    if(!ppm->tc_vbus_lost) return;

    if(ppm->tc_last_bc_lvl == UCSI_PPM_TC_BC_LVL_SNK_NO_RP) {
        tc_enter_unattached(ppm, "snk detach: vbus and Rp both gone");
        return;
    }

    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    if((uint32_t)(now - ppm->tc_vbus_lost_at_ms) >= UCSI_PPM_TC_VBUS_RETURN_MS) {
        tc_enter_unattached(ppm, "snk detach: vbus never came back");
    }
}
