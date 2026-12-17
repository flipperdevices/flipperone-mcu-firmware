#include "ucsi_ppm_tc.h"

#include "ucsi_ppm_pe.h"
#include "ucsi_ppm_prl.h"

#include "drivers/fusb302/fusb302_reg.h"

#define TAG "UcsiTc"

// Type-C CC debounce (Type-C R2.0 §5.3.3.5 — tCCDebounce, 100..200 ms).
// We use the spec's lower bound (docs/type-c.md §10).
#define UCSI_PPM_TC_CC_DEBOUNCE_MS 100u

// Upper bound on time spent in AttachWait without seeing VBUS. The chip's
// I_VBUSOK should fire within tVbusON (~275 ms source side) or shortly
// after sink attaches; if nothing happens for 5 × CCDebounce we treat
// the would-be attach as bogus and re-arm toggling.
#define UCSI_PPM_TC_ATTACH_WAIT_TIMEOUT_MS 500u

// tVBUSOFF (Type-C R2.5 Table 4-33, 650 ms maximum): how long AttachWait.SRC
// waits for VBUS to be at vSafe0V before the attach is given up
// (§4.5.2.2.8.2), polling the comparator meanwhile.
#define UCSI_PPM_TC_VBUS_OFF_MS  650u
#define UCSI_PPM_TC_VSAFE0V_MV   800u
#define UCSI_PPM_TC_VBUS_POLL_MS 10u

// tPDDebounce (Type-C R2.0 Table 4-30, 10..20 ms): how long a CC level has to
// hold before we believe it. Readings taken while the line carries BMC data
// are discarded outright, but even idle ones need to settle.
#define UCSI_PPM_TC_PD_DEBOUNCE_MS 15u

// tSrcRecover upper bound (PD R3.0 Table 7-24, 0.66..1.0 s): how long a
// source may keep VBUS down during a Hard Reset. Losing VBUS as a sink only
// counts as a detach once this expires without it coming back.
#define UCSI_PPM_TC_SRC_RECOVER_MS 1000u

// How long ErrorRecovery keeps both terminations open before detection
// restarts. Type-C R2.0 Table 4-30 gives tErrorRecovery a minimum of 25 ms
// and no maximum. Linux tcpm uses 100 ms (PD_T_ERROR_RECOVERY, "minimum 25
// is insufficient") and we follow it: how long the partner needs to notice
// an open CC is its own business, and the kernel's number has the mileage.
#define UCSI_PPM_TC_ERROR_RECOVERY_MS 100u
// Between attempts to put a configuration the chip refused back in place.
#define UCSI_PPM_TC_PHY_CONFIG_RETRY_MS 10u

// STATUS0.BC_LVL interpretation when measuring on the active CC pin with Rp
// enabled (source side, docs/type-c.md §2):
//   0b00 — < 200 mV   (no Rd, but rare; partner not present)
//   0b01 — Rd present, default-USB Rp current advertisement
//   0b10 — Rd present, 1.5 A capability
//   0b11 — > 1.23 V   (no Rd at all — partner detached, CC pulled by Rp)
#define UCSI_PPM_TC_BC_LVL_NO_RD 0b11u
// vRa range — partner has Ra termination only (Type-A→C adapter, cable plug),
// not a real Rd-presenting sink. We initially settle Attached.SRC on a brief
// CC glitch and then see BC_LVL drop here, which is our cue to bail.
#define UCSI_PPM_TC_BC_LVL_RA    0b00u

// Sink side the same encoding means the opposite thing: CC sits below 200 mV
// because no source Rp is pulling it up through our Rd. That is the real
// Type-C detach condition for a sink — VBUS alone is not (see
// handle_vbus_changed).
#define UCSI_PPM_TC_BC_LVL_SNK_NO_RP 0b00u

// Sink side, BC_LVL measured on the active CC pin tells us which Rp the
// source is advertising, i.e. how much we may draw before any PD contract
// (Type-C R2.0 Table 4-25). "Default USB" is 500 mA on USB 2.0 and 900 mA on
// USB 3.x; we cannot tell them apart here, so take the safe one.

// --- SinkTx collision avoidance (PD R3.2 §7.2, Figures 9.8/9.9) -------------
//
// PD 3.0 dropped the "collide and retry" model: on a half-duplex bus with an
// always-listening Source, the Source instead licences the Sink through its Rp.
// Rp 3.0 A means SinkTxOk — the Sink May start an AMS; Rp 1.5 A means SinkTxNG
// — the Sink Shall Not start one and may only answer the Source. A Sink reads
// that off BC_LVL on the active CC pin, the same field it already uses to learn
// how much current it may draw before a contract.
//
// Two exemptions, both explicit in the spec: Soft_Reset goes out "irrespective
// of the value of Rp" (§7.1.1, and Figure 9.9 routes it around the Rp check),
// and Hard Reset Signaling may be sent at any time (§7.1.3). And one
// precondition: only inside an Explicit Contract does Rp mean this at all
// (§5.6 item 1) — before one it is still a Type-C Current advertisement.
#define UCSI_PPM_TC_BC_LVL_SINK_TX_NG 0b10u
#define UCSI_PPM_TC_BC_LVL_SINK_TX_OK 0b11u
static uint16_t tc_rp_advertised_current_ma(uint8_t bc_lvl) {
    switch(bc_lvl) {
    case 0b01u:
        return 500u;
    case 0b10u:
        return 1500u;
    case 0b11u:
        return 3000u;
    default:
        return 0u; // 0b00 — no Rp on CC at all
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
            // An explicit contract outranks the Rp advertisement, an AMS in
            // flight inside it or not (docs/type-c.md §3).
            current_ma = ppm->pe_negotiated_current_ma;
            source = UcsiPpmSinkLimitPdContract;
        } else {
            current_ma = tc_rp_advertised_current_ma(ppm->tc_last_bc_lvl);
            // Only once PE has given up on PD is the advertisement final.
            // Until then negotiation may still be in flight, and treating
            // the number as a licence to go looking for more wrecks it.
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

// Single funnel for every Type-C state change so no transition can happen
// without saying why. Silent when the state does not actually change.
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
// re-applies it for the state TC is in by then — see tc_apply_phy_config.
static UcsiPpmStatus tc_phy(UcsiPpm* ppm, UcsiPpmStatus s) {
    if(s == UcsiPpmStatusOk) return s;
    // One warning per episode: attempts > 0 means a retry is in progress
    // and this is just its failure.
    if(!ppm->tc_phy_config_pending && ppm->tc_phy_config_attempts == 0u) {
        UCSI_LOG_W(ppm, "chip configuration failed (%d) in %s, will be re-applied", (int)s, tc_state_str(ppm->tc_state));
    }
    ppm->tc_phy_config_pending = true;
    return s;
}

// Maps the configured CC operation mode to the TOGGLE mode the chip
// should run in. Disabled returns false → caller skips phy_start_toggle.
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
        // Disabled: no toggle, and the terminations have to be taken off
        // explicitly — SW_RESET leaves Rd on both pins, which is a sink, not
        // a disabled connector.
        tc_set_state(ppm, (int)UcsiPpmTcStateDisabled, "init, cc mode disabled");
        return tc_phy(ppm, ucsi_ppm_phy_open_terminations(ppm));
    }

    tc_set_state(ppm, (int)UcsiPpmTcStateUnattached, "init");
    return tc_phy(ppm, ucsi_ppm_phy_start_toggle(ppm, toggle_mode));
}

UcsiPpmStatus ucsi_ppm_tc_deinit(UcsiPpm* ppm) {
    // Stop the toggle so the chip doesn't keep cycling CC terminations
    // while we tear down. Best-effort.
    (void)ucsi_ppm_phy_stop_toggle(ppm);
    // Drop external VBUS source — if we were Attached.SRC we'd have raised
    // it. Idempotent on the caller side.
    ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, false);
    tc_set_state(ppm, (int)UcsiPpmTcStateDisabled, "deinit");
    ppm->tc_orientation = (int)UcsiPpmPhyCcNone;
    ppm->tc_role_is_src = false;
    ppm->tc_vbus_seen = false;
    return UcsiPpmStatusOk;
}

static void tc_teardown_session(UcsiPpm* ppm);

UcsiPpmStatus ucsi_ppm_tc_reset(UcsiPpm* ppm) {
    // The session ends as a detach would (docs/ucsi-commands.md §7
    // PPM_RESET): VBUS off if we sourced, the sink path back, the partner
    // reported gone; the teardown's chip re-init is the PHY reset. Then
    // detection starts over in the configured mode.
    tc_teardown_session(ppm);
    return ucsi_ppm_tc_init(ppm);
}

// Decodes a TOGSS value into orientation + role. Returns false if the value
// is "still running" (0b000) or audio-accessory (0b111) — both unexpected
// here: 0 shouldn't appear with I_TOGDONE asserted, and we don't support
// audio mode (docs/type-c.md §2).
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
// Outside Unattached the result is of no interest, as the event would not be.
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
        // Stray TOGDONE outside Unattached — drop. We don't restart toggle:
        // the connector may already be in a deliberate non-toggling state
        // (e.g. Disabled, ErrorRecovery in flight).
        return;
    }

    UcsiPpmPhyCc cc;
    bool is_src;
    if(!decode_togss(event->u.togss, &cc, &is_src)) {
        // Audio accessory or undefined — re-arm toggle in the same mode and
        // try again. (docs/type-c.md §2: audio is out of scope; we
        // bounce out of it rather than entering an audio state.)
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
// then our termination. Written at the toggle result and re-applied from
// the tick if any of it failed.
static void tc_apply_attach_wait_config(UcsiPpm* ppm) {
    const UcsiPpmPhyCc cc = (UcsiPpmPhyCc)ppm->tc_orientation;
    if(tc_phy(ppm, ucsi_ppm_phy_lock_polarity(ppm, cc)) != UcsiPpmStatusOk) return;
    if(ppm->tc_role_is_src) {
        // Program Rp termination current so partner's Rd produces the right
        // voltage divider, then explicitly assert PU_EN — the chip's toggle
        // FSM doesn't keep PU_EN latched after I_TOGDONE, and without it CC
        // floats and BC_LVL reads vNoRd. AttachWait.SRC sources current on
        // both CC pins (Type-C R2.5 §4.5.2.2.8.1), Attached.SRC on the
        // connected one alone (§4.5.2.2.9.1); the rebuild after a Hard
        // Reset comes through here attached. Do NOT enable external VBUS
        // yet; driving 5 V into VBUS during the debounce window can bleed
        // into CC sense. VBUS comes up at commit (see tc_try_commit_attached).
        ucsi_ppm_tc_apply_source_rp(ppm);
        const bool rp_on_both = ppm->tc_state == (int)UcsiPpmTcStateAttachWait;
        (void)tc_phy(ppm, ucsi_ppm_phy_set_source_termination(ppm, cc, rp_on_both));
    } else {
        // Rd on both pins, written rather than inherited: SW_RESET happens to
        // leave PDWN1/PDWN2 set, but ErrorRecovery clears them on purpose and
        // the toggle FSM only drives its own internal copies while it runs.
        // Then the partner brings up VBUS and I_VBUSOK takes us to Attached
        // once the debounce expires.
        (void)tc_phy(ppm, ucsi_ppm_phy_set_sink_termination(ppm, cc));
    }
}

// Forward decl — tc_try_commit_attached can bail out to Unattached on
// invalid CC state, but tc_enter_unattached lives further down.
static void tc_enter_unattached(UcsiPpm* ppm, const char* reason);

// What an attached port needs from the chip on top of the CC routing: the
// roles its auto-GoodCRC headers carry, then AUTO_CRC itself. The data role
// is PE's: the default at attach and after a Hard Reset, swapped in between.
static void tc_apply_attached_pd_config(UcsiPpm* ppm) {
    if(tc_phy(ppm, ucsi_ppm_phy_set_msg_header_bits(ppm, ppm->tc_role_is_src, ppm->pe_data_role_is_dfp)) != UcsiPpmStatusOk) return;
    (void)tc_phy(ppm, ucsi_ppm_phy_enable_pd(ppm, ucsi_ppm_prl_retry_count(ppm)));
}

// Commits AttachWait → Attached.{Src,Snk} when both conditions hold:
//   (a) VBUS has been observed (either we drove it as SRC and the chip's
//       I_VBUSOK fired, or partner provided it on SNK side).
//   (b) tCCDebounce has elapsed since AttachWait entry.
// Enables PD auto-CRC on entry to Attached so subsequent PD frames are
// accepted by the chip without per-frame software intervention.
static void tc_try_commit_attached(UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachWait) return;
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    const uint32_t elapsed = (uint32_t)(now - ppm->tc_attach_wait_start_ms);
    if(elapsed < UCSI_PPM_TC_CC_DEBOUNCE_MS) return;

    if(ppm->tc_role_is_src) {
        // Validate steady-state BC_LVL before committing — the chip can
        // settle SRC on CC glitches (Ra-only adapters, partner with Rd on
        // the opposite CC, noise). Require BC_LVL inside the vRd window
        // expected for our configured Rp current:
        //   • Default Rp (80 μA)  → Rd ≈ 0.4 V  → BC_LVL = 0b01
        //   • 1.5A Rp   (180 μA) → Rd ≈ 0.92 V → BC_LVL = 0b10
        //   • 3A Rp     (330 μA) → Rd ≈ 1.68 V → BC_LVL = 0b11 (colliding
        //     with vNoRd; can't distinguish via BC_LVL alone — accept it
        //     and rely on COMP-based detach instead).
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
            // No safe BC_LVL discriminator — accept anything not clearly
            // vRa. COMP-based detach catches the bad cases later.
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
        // §4.5.2.2.8.2): a partner still driving it, or our own from the
        // session before, has not left yet. The discharge path helps the
        // latter along; the tick polls until it is there, or tVBUSOFF gives
        // the attach up.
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
        // We're the source so we generate VBUS ourselves — VBUSOK from
        // the chip's VBUS pin will fire shortly afterwards but we don't
        // gate the commit on it. Enable the external switch now so the
        // partner sees 5 V at the start of Attached.SRC.
        ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, true);
    } else {
        // Sink-side: partner must have provided VBUS by now. The event path
        // sets tc_vbus_seen on the I_VBUSOK edge, but if the partner was
        // already attached before phy_init() ran the chip starts up with
        // VBUSOK latched high and no edge ever fires. Fall back to a direct
        // STATUS0.VBUSOK poll here so we still commit.
        if(!ppm->tc_vbus_seen) {
            bool vbus_ok = false;
            if(ucsi_ppm_phy_read_vbusok(ppm, &vbus_ok) != UcsiPpmStatusOk || !vbus_ok) {
                return;
            }
            ppm->tc_vbus_seen = true;
        }
        // Seed the Rp advertisement. The chip only raises I_BC_LVL on a
        // change, so without this first read we would not know what the
        // source allows until it happens to change its mind. Taken as-is
        // rather than through the debouncer — there is no previous value to
        // debounce against, and a later I_BC_LVL corrects it if the line
        // happened to be busy just now.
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
    // The chip builds auto-GoodCRC headers from SWITCHES1, so its Power Role and
    // Data Role have to say what we say. Nothing wrote the role bits before,
    // which left a source acknowledging frames as "Sink". Done ahead of
    // enable_pd so no GoodCRC can go out with stale roles: at attach the data
    // role follows the power role by Type-C convention (source = DFP), and
    // only a later DR_Swap separates the two.
    ucsi_ppm_pe_data_role_to_default(ppm);
    tc_apply_attached_pd_config(ppm);
    ucsi_ppm_phy_log_config(ppm, "pd enabled");

    // Hand off to PE: source-side starts retransmitting Source_Capabilities,
    // sink-side arms SinkWaitCapTimer.
    if(ppm->tc_role_is_src) {
        ucsi_ppm_pe_on_attach_src(ppm);
    } else {
        ucsi_ppm_pe_on_attach_snk(ppm);
    }

    // Tell OPM the connector just lit up. Power Operation Mode change is
    // also raised because Connect Status flipped to 1 (the partner type is
    // now meaningful — see GET_CONNECTOR_STATUS).
    ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_CONNECT_CHANGE | UCSI_PPM_CSC_PARTNER_CHANGED | UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
}

// Tears down the active session and returns to Unattached + re-armed toggle.
// Common detach / failed-attach path: drops AUTO_CRC, external VBUS source
// (source side only), CC routing, then restarts the chip's auto-toggle in
// the configured mode. If the connector is Disabled in config, falls back
// to Disabled instead.
// Ends the current session without starting the next one: VBUS source off if
// we drove it, chip re-initialised (terminations open, no toggle), per-session
// state cleared, PRL/PE reset, OPM told the partner is gone. Followed by
// tc_start_detection — right away for a detach, after tErrorRecovery for a
// connector reset.
static void tc_teardown_session(UcsiPpm* ppm) {
    const bool was_src = ppm->tc_role_is_src;
    const bool was_attached = ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc || ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk;

    if(was_src) {
        // Drop external VBUS source so we don't keep driving 5V into thin air.
        ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, false);
    }
    // Full chip re-init on detach. Cheaper to redo than to chase leftover
    // role bits (PU_EN from a source attach poisoning the next sink try,
    // sticky RXSOP1 in STATUS1, stale MDAC, masked-out interrupts, etc.).
    // phy_init covers SW_RESET → Power → masks → INT_MASK clear in one shot;
    // the subsequent start_toggle re-arms the FSM cleanly.
    (void)tc_phy(ppm, ucsi_ppm_phy_init(ppm));

    ppm->tc_orientation = (int)UcsiPpmPhyCcNone;
    ppm->tc_role_is_src = false;
    ppm->tc_vbus_seen = false;
    // Per-session CC state must not leak into the next attach.
    ppm->tc_last_bc_lvl = 0u;
    ppm->tc_bc_lvl_pending_valid = false;
    ppm->tc_vbus_lost = false;

    // PD session ended — clear MessageID counters so a fresh attach starts
    // from MsgID=0 on both directions (PD R3.0 §6.8.1), and forget how old the
    // departing partner was so the next one is met at R3.0.
    (void)ucsi_ppm_prl_reset(ppm);
    ucsi_ppm_prl_reset_spec_rev(ppm);
    ucsi_ppm_pe_on_detach(ppm);
    // A sink path the OPM switched off was about this partner.
    ucsi_ppm_cmd_sink_path_restore(ppm);

    // Tell OPM the partner is gone — but only on a genuine detach from
    // Attached.*. A failed-attach drop (AttachWait → Unattached without
    // ever committing) doesn't change OPM-visible Connect Status.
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
        // Disabled mode (or unreachable default): stay disabled, and present
        // nothing. The toggle goes first: left running from the previous
        // mode (a SET_CCOM while Unattached) it would put Rp or Rd back on
        // the pins. After a teardown it is already off, and the chip reset
        // in there left Rd on the pins, which the open takes away.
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
    // Nothing to tear down: no partner, no session. The toggle is stopped
    // by the restart (the enable bit is written to zero first) and for a
    // disabled port by tc_start_detection, which also opens the terminations.
    tc_start_detection(ppm, "cc mode changed");
}

void ucsi_ppm_tc_connector_reset(UcsiPpm* ppm) {
    // A detach, except that detection does not restart until tErrorRecovery
    // has passed, and the terminations are opened for real. The teardown's
    // SW_RESET alone does not do that: SWITCHES0 comes back as 0x03, Rd on
    // both pins, and the partner keeps seeing a sink. That is how the first
    // bench run went — toggle "settled" 6 ms after the recovery window, the
    // charger had never let go of Rp or VBUS, and the reset only took effect
    // through the Hard Reset SinkWaitCapTimer fired afterwards.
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
        // Back on its feet — whatever pulled it down did not amount to a
        // detach after all.
        if(ppm->tc_vbus_lost) {
            ppm->tc_vbus_lost = false;
            UCSI_LOG_I(ppm, "vbus recovered");
            // The source finished its Hard Reset recovery; the sink's wait for
            // Source_Capabilities is measured from here, not from the reset.
            ucsi_ppm_pe_on_vbus_recovered(ppm);
        }
    } else {
        // VBUS lost while attached as Sink. Not a detach on its own: a Hard
        // Reset makes the source drop VBUS to vSafe0V and bring it back
        // within tSrcRecover (PD R3.0 §6.6.10), and a PR_Swap has the partner
        // drop it deliberately too (§6.6.x). Start the clock instead — tc_tick
        // declares the detach only if VBUS fails to return.
        if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) return;
        if(ucsi_ppm_pe_pr_swap_in_progress(ppm)) return;
        if(ppm->tc_vbus_lost) return;

        ppm->tc_vbus_lost = true;
        ppm->tc_vbus_lost_at_ms = ppm->config.time_ms(ppm->config.hal_ctx);
        UCSI_LOG_I(ppm, "vbus lost, waiting %u ms for it to return", (unsigned)UCSI_PPM_TC_SRC_RECOVER_MS);
    }
}

// Feeds a raw CC reading into the debouncer. Nothing acts on it here — the
// value only becomes visible as tc_last_bc_lvl once tc_tick has seen it hold
// still, which is also where any consequence (detach, sink current limit) is
// drawn from.
static void tc_bc_lvl_observe(UcsiPpm* ppm, UcsiPpmPhyBcLvl bc_lvl) {
    if(bc_lvl.cc_busy) {
        // Mid-frame sample: tells us nothing about the termination. Drop it
        // and let whatever candidate was already running keep its timestamp.
        return;
    }
    if(bc_lvl.level == ppm->tc_last_bc_lvl) {
        ppm->tc_bc_lvl_pending_valid = false;
        return;
    }
    if(ppm->tc_bc_lvl_pending_valid && ppm->tc_bc_lvl_pending == bc_lvl.level) {
        return; // same candidate still maturing, keep the original timestamp
    }
    ppm->tc_bc_lvl_pending = bc_lvl.level;
    ppm->tc_bc_lvl_pending_ms = ppm->config.time_ms(ppm->config.hal_ctx);
    ppm->tc_bc_lvl_pending_valid = true;
}

static void handle_bc_lvl_changed(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    tc_bc_lvl_observe(ppm, event->u.bc_lvl);

    // Source-side detach still reacts to the raw reading: as a source we are
    // driving Rp and not receiving, so the line is quiet and the sample is
    // good. The sink path goes through the debouncer above instead.
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return;
    if(event->u.bc_lvl.cc_busy) return;
    const uint8_t bc_lvl = event->u.bc_lvl.level;
    // Source-side detach detection. Two valid "partner gone" signatures:
    //   • BC_LVL = 0b11 — Rd removed, CC pulls up to the Rp source rail
    //   • BC_LVL = 0b00 — CC sits in vRa range (Type-A→C adapter / cable
    //     plug only — no real Rd-presenting sink). Common with USB-A
    //     accessories plugged via passive adapters; the chip momentarily
    //     settles SRC during DRP toggle on a CC glitch and then steady-
    //     state BC_LVL exposes the missing Rd.
    //
    // The first one only means that below 3.0 A. At Rp 3.0 A a connected Rd
    // sits at ~1.68 V, above the 1.23 V the top BC_LVL code starts at, so
    // 0b11 is what a live partner reads like — SinkTxOk in PE_SRC_Ready tore
    // down every contract within milliseconds on the bench. At that Rp the
    // detach is the comparator's job: MDAC moves with Rp (2.31 V, see
    // rp_current_to_mdac) and handle_comp_changed fires on a real open.
    const bool rp_3a = ppm->tc_source_rp_applied_valid && ppm->tc_source_rp_applied == (uint8_t)UcsiPpmRpCurrent3A;
    const bool no_rd = bc_lvl == UCSI_PPM_TC_BC_LVL_NO_RD && !rp_3a;
    if(no_rd || bc_lvl == UCSI_PPM_TC_BC_LVL_RA) {
        tc_enter_unattached(ppm, "src detach: bc_lvl says no Rd");
    }
}

static void handle_comp_changed(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    // Source-side detach via the MDAC comparator. When partner Rd is present,
    // CC sits well below MDAC and COMP=0; once Rd is removed, CC pulls up to
    // ~Rp pull-up rail and COMP latches above MDAC. BC_LVL also rises but is
    // sometimes noisy in source mode — COMP is the more reliable trigger per
    // FUSB302 datasheet §4.5.
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return;
    // During a source→sink PR_Swap the PE borrows the comparator to watch
    // VBUS drain to vSafe0V (MEASURE.MEAS_VBUS=1), so COMP says nothing about
    // CC. The first poll after the supply went off read "5 V, above 0.84 V"
    // and this handler tore the connection down 6 ms into the swap. Rd is
    // not going anywhere mid-swap, and the partner's departure is caught by
    // the PR_Swap timers and BC_LVL instead.
    if(ucsi_ppm_pe_pr_swap_in_progress(ppm)) return;
    if(event->u.comp_above) {
        tc_enter_unattached(ppm, "src detach: comp above mdac");
    }
}

// Rebuilds the whole chip configuration for the role we are already in,
// without touching the connector state machine.
//
// A Hard Reset leaves the FUSB302 BMC receiver in a state it does not come
// out of on its own: bring-up traces show the chip reporting I_ACTIVITY for
// an incoming frame that then never completes, for as long as we keep
// retrying — and recovering instantly the moment a SW_RESET happens to run.
// PD R3.0 §6.8.2 lets us treat the PHY as reset here, so do it deliberately
// rather than waiting for a detach to do it by accident.
// Rebuilds the chip for an attached port from a reset: SW_RESET + POWER +
// masks (which also leaves CONTROL2.TOGGLE clear, so the toggle FSM stays
// off — we are still attached and must not re-toggle), then the CC routing
// and PD enable an attach wrote one by one.
static void tc_rebuild_phy_attached(UcsiPpm* ppm) {
    if(tc_phy(ppm, ucsi_ppm_phy_init(ppm)) != UcsiPpmStatusOk) return;
    // SWITCHES0 comes back as PDWN1|PDWN2, which is already what a sink
    // needs; both roles still need the measured/transmit CC pin selected.
    tc_apply_attach_wait_config(ppm);
    if(ppm->tc_phy_config_pending) return;
    tc_apply_attached_pd_config(ppm);
}

static void tc_rearm_phy_after_hard_reset(UcsiPpm* ppm) {
    const bool attached = ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc ||
                          ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk;
    if(!attached) return;

    UCSI_LOG_I(ppm, "hard reset: re-arming phy for %s", tc_state_str(ppm->tc_state));
    // A Hard Reset puts the data role back at the default (PD R3.0 §6.8.2);
    // the rebuild writes it into the GoodCRC header, so it is set first.
    ucsi_ppm_pe_data_role_to_default(ppm);
    tc_rebuild_phy_attached(ppm);
    ucsi_ppm_phy_log_config(ppm, "pd re-armed");
}

// Puts the configuration for the current state back on the chip after a
// write of it failed. The chip's state is unknown by then — a reset may or
// may not have taken, a mask may hold its reset value — so an attached port
// is rebuilt from SW_RESET rather than patched, and an unattached one gets
// its init and toggle again. Clears tc_phy_config_pending on success.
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
    if(ppm->tc_phy_config_pending) return; // still refused, the tick comes back
    UCSI_LOG_I(
        ppm,
        "chip configuration for %s applied, attempt %u",
        tc_state_str(ppm->tc_state),
        (unsigned)ppm->tc_phy_config_attempts);
    ppm->tc_phy_config_attempts = 0u;
    ucsi_ppm_phy_log_config(ppm, "re-applied");
}

void ucsi_ppm_tc_handle_phy_event(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    // Cheap and decisive when chasing a spurious detach: the raw chip event
    // next to the state it lands in.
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
        // TC owns the chip's role configuration, so the PHY rebuild belongs
        // here. PRL flushes the FIFOs and PE restarts its state machine off
        // the same event — they run after us in the dispatch order. The
        // rebuild programs nRetryCount from the revision, and a Hard Reset
        // starts the revision over (PD R3.2 §6.1.3.1): the reset comes
        // first, or the chip keeps the departing revision's count.
        ucsi_ppm_prl_reset_spec_rev(ppm);
        tc_rearm_phy_after_hard_reset(ppm);
        break;
    // PRL/PE events (MessageRx / TxSuccess / TxRetryFail / Collision) are
    // dispatched elsewhere.
    default:
        break;
    }
}

// Milliseconds left of `window` since `started_ms`, 0 once it has passed.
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
        // A toggle result waits to be read; Unattached has no clock of its own.
        return UCSI_PPM_TC_PHY_CONFIG_RETRY_MS;
    }
    if(ppm->tc_state == (int)UcsiPpmTcStateErrorRecovery) {
        return tc_remaining_ms(ppm, ppm->tc_error_recovery_start_ms, UCSI_PPM_TC_ERROR_RECOVERY_MS);
    }
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachWait) {
        const uint32_t debounce =
            tc_remaining_ms(ppm, ppm->tc_attach_wait_start_ms, UCSI_PPM_TC_CC_DEBOUNCE_MS);
        if(debounce) return debounce;
        // Past debounce a source polls VBUS for vSafe0V until tVBUSOFF; a
        // sink's commit waits for VBUS, which arrives via the I_VBUSOK
        // interrupt, so the only remaining deadline is the give-up.
        if(ppm->tc_role_is_src) {
            const uint32_t give_up = tc_remaining_ms(ppm, ppm->tc_attach_wait_start_ms, UCSI_PPM_TC_VBUS_OFF_MS);
            return give_up < UCSI_PPM_TC_VBUS_POLL_MS ? give_up : UCSI_PPM_TC_VBUS_POLL_MS;
        }
        return tc_remaining_ms(ppm, ppm->tc_attach_wait_start_ms, UCSI_PPM_TC_ATTACH_WAIT_TIMEOUT_MS);
    }

    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) return UCSI_PPM_NO_TIMEOUT;

    // Both sink-detach paths need a wakeup of their own; whichever is closer
    // wins, and tc_tick re-evaluates both.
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
    // Only a Sink obeys this; a Source is the one doing the signalling.
    if(ppm->tc_role_is_src) return true;
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) return true;
    // The mechanism arrived with PD 3.0. A partner we have stepped down to R2.0
    // for never moves its Rp for us and expects collide-and-retry instead.
    if(ppm->prl_our_spec_rev < UCSI_PPM_SPEC_REV_3_0) return true;
    // §5.6 item 1, and this one is easy to get wrong: outside an Explicit
    // Contract Rp still means Type-C Current and "Shall Not be used for
    // Collision Avoidance". A 1.5 A charger we have not negotiated with yet is
    // telling us how much we may draw, not telling us to be quiet.
    if(ppm->pe_negotiated_voltage_mv == 0u) return true;

    // Deliberately the *undebounced* reading. tPDDebounce is 10-20 ms, but
    // §7.2 gives a Sink only tSinkDelay (5 ms max) to fall silent after the
    // Source asserts SinkTxNG, so a debounced view would react far too late
    // and we would open an AMS into a Source that has already started one.
    // The debounced tc_last_bc_lvl stays the input to detach detection, which
    // is what the debounce is actually for.
    const uint8_t level =
        ppm->tc_bc_lvl_pending_valid ? ppm->tc_bc_lvl_pending : ppm->tc_last_bc_lvl;

    // §7.31.13.1 phrases the rule the other way round — a Sink "Shall only
    // initiate an AMS when it has determined that Rp is set to SinkTxOK". For a
    // compliant Source the two forms are the same thing: inside an Explicit
    // Contract §5.6 item 3 permits Rp to be nothing but SinkTxNG or SinkTxOk.
    // They differ only for a Source that leaves Rp at Type-C default, and there
    // the permissive form is the one that does not lock us out of renegotiation
    // for the whole connection.
    return level != UCSI_PPM_TC_BC_LVL_SINK_TX_NG;
}

// The Source's half of the same mechanism (Figure 9.8). Inside an Explicit
// Contract Rp is a signal and nothing else: SinkTxNG while an AMS of ours is
// pending or in flight, SinkTxOk the rest of the time — including while we
// answer the Sink inside *its* AMS, where the spec has the Source leave Rp
// alone (and §5.6 item 3 allows no third value). Everything before the first
// contract keeps the honest Type-C Current, because until then that is still
// what Rp means (§5.6 item 1, mirrored from the Sink side).
//
// "Contract" is read off the negotiated voltage, which the source path latches
// at Accept rather than at PS_RDY. The few milliseconds of SinkTxOk this shows
// before the first PS_RDY are harmless: the partner is a PD Sink mid-AMS, not a
// Type-C-only device that would take 3.0 A literally.
static UcsiPpmRpCurrent tc_desired_source_rp(const UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) return ppm->config.source_rp_current;
    // An R2.0 partner reads Rp as current, full stop.
    if(ppm->prl_our_spec_rev < UCSI_PPM_SPEC_REV_3_0) return ppm->config.source_rp_current;
    if(ppm->pe_negotiated_voltage_mv == 0u) return ppm->config.source_rp_current;
    // A deferred AMS of ours is still parked in PE_SRC_Ready, and it is exactly
    // then that Rp must read NG.
    if(ucsi_ppm_pe_src_ams_in_progress(ppm)) return UcsiPpmRpCurrent1A5;
    return UcsiPpmRpCurrent3A;
}

static void tc_write_source_rp(UcsiPpm* ppm, UcsiPpmRpCurrent want) {
    if(ucsi_ppm_phy_set_rp_current(ppm, want) != UcsiPpmStatusOk) {
        // Leave the cache invalid so the next pass retries rather than believing
        // a value the chip never took.
        ppm->tc_source_rp_applied_valid = false;
        return;
    }
    ppm->tc_source_rp_applied = (uint8_t)want;
    ppm->tc_source_rp_applied_valid = true;
}

void ucsi_ppm_tc_update_source_rp(UcsiPpm* ppm) {
    // Sink side we have no Rp to signal with — CONTROL0.HOST_CUR does nothing
    // until PU_EN is on — so leave the register alone rather than spend an I2C
    // write per tick on a value nobody reads. The explicitly-source paths go
    // through ucsi_ppm_tc_apply_source_rp instead.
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

// How far from the requested voltage VBUS may read and still count as there.
// The comparator steps 420 mV, so the spec's ±5 % (250 mV at 5 V) is below
// its resolution; a volt either side still separates the Fixed PDO voltages
// a source advertises (5, 9, 12, 15, 20 V).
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
    // The chip was just re-initialised, so CONTROL0.HOST_CUR is back at its
    // reset value whatever our cache says. Write unconditionally.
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
        // First try the normal commit path — debounce expired + VBUS seen.
        tc_try_commit_attached(ppm);
        // Still in AttachWait? Check for the give-up timeout: bogus attach
        // where partner left or never raised VBUS, or, as a source, VBUS
        // that never reached vSafe0V (Type-C R2.5 §4.5.2.2.8.2: Error
        // Recovery, the terminations open before detection starts over).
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

    // Keep the debounced CC level current whatever else happens — the sink
    // current limit is derived from it too, and outside a contract so is the
    // Power Operation Mode the OPM sees (docs/ucsi-commands.md §4).
    const UcsiPpmRpCurrent before = ucsi_ppm_tc_type_c_current(ppm);
    if(tc_bc_lvl_settle(ppm) && !ppm->pe_explicit_contract && ucsi_ppm_tc_type_c_current(ppm) != before) {
        ucsi_ppm_notify_connector_change(ppm, UCSI_PPM_CSC_POWER_OP_MODE_CHANGE);
    }

    // VBUS is the detach signal, but it drops legitimately for the length of
    // a Hard Reset, so on its own it decides nothing.
    if(!ppm->tc_vbus_lost) return;

    // The source's Rp went with it: the cable is out, nothing to wait for.
    // Only the debounced level is trusted here — a raw sample taken while the
    // line carries PD traffic reads as "no Rp" and would tear down a healthy
    // connection mid-negotiation.
    if(ppm->tc_last_bc_lvl == UCSI_PPM_TC_BC_LVL_SNK_NO_RP) {
        tc_enter_unattached(ppm, "snk detach: vbus and Rp both gone");
        return;
    }

    // Rp still present, so the partner is mid-Hard-Reset. Give it tSrcRecover
    // to bring VBUS back before giving up on it.
    const uint32_t now = ppm->config.time_ms(ppm->config.hal_ctx);
    if((uint32_t)(now - ppm->tc_vbus_lost_at_ms) >= UCSI_PPM_TC_SRC_RECOVER_MS) {
        tc_enter_unattached(ppm, "snk detach: vbus never came back");
    }
}
