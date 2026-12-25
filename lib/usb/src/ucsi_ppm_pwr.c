#include "ucsi_ppm_pwr.h"

#include "ucsi_ppm_phy.h"
#include "ucsi_ppm_tc.h"

#define TAG "UcsiPwr"

// vSafe0V (PD R3.2 Table 7.24).
#define UCSI_PPM_PWR_VSAFE0V_MV   800u
// Below vSafe5V's minimum with a comparator step to spare: a supply told on
// that does not reach it has not started.
#define UCSI_PPM_PWR_VBUS_UP_MV   4000u
// A Fixed supply's tolerance (PD R3.2 Table 7.20, vSrcNew): ±5 %.
#define UCSI_PPM_PWR_TOLERANCE_PCT    5u
// Added to the tolerance on both sides of a voltage's window, so that
// rounding the comparator's thresholds inward never cuts into it.
#define UCSI_PPM_PWR_WINDOW_MARGIN_MV 420u
// tSrcTurnOn (PD R3.2 Table 7.24): the longest a source takes to bring VBUS
// up.
#define UCSI_PPM_PWR_VBUS_ON_MS   275u
// Failed looks in a row at its end that count as VBUS not up.
#define UCSI_PPM_PWR_VBUS_LOOKS_MAX 5u
// How often a switch the product refused is asked again: a passing fault is
// over in milliseconds, a bus that is gone is not worth a hundred writes a
// second.
#define UCSI_PPM_PWR_RETRY_MS      10u
#define UCSI_PPM_PWR_FAST_RETRIES  10u
#define UCSI_PPM_PWR_SLOW_RETRY_MS 1000u
// The longest a vSafe0V reading stands for the switch-on while CC is read
// again after it: a VBUS-OK edge meanwhile restarts it anyway, and this
// bounds the rest for a late worker.
#define UCSI_PPM_PWR_VSAFE0V_AGE_MS   20u
// How often VBUS is measured against a new voltage's window once the supply
// has been reported ready and has settled.
#define UCSI_PPM_PWR_CONFIRM_POLL_MS  10u

// The discharge path as the product last confirmed it.
typedef enum {
    UcsiPpmPwrSwitchOff = 0,
    UcsiPpmPwrSwitchOn,
    // A write was refused: it may have taken or not.
    UcsiPpmPwrSwitchUnknown,
} UcsiPpmPwrSwitch;

static uint32_t pwr_now_ms(const UcsiPpm* ppm) {
    return ppm->config.time_ms(ppm->config.hal_ctx);
}

static void pwr_retry_failed(const UcsiPpm* ppm, UcsiPpmPwrRetry* retry) {
    if(retry->failures < UINT16_MAX) {
        retry->failures++;
    }
    retry->at_ms = pwr_now_ms(ppm);
}

static uint32_t pwr_retry_left_ms(const UcsiPpm* ppm, const UcsiPpmPwrRetry* retry) {
    if(retry->failures == 0u) {
        return 0u;
    }
    const uint32_t wait = retry->failures <= UCSI_PPM_PWR_FAST_RETRIES ? UCSI_PPM_PWR_RETRY_MS : UCSI_PPM_PWR_SLOW_RETRY_MS;
    const uint32_t since = (uint32_t)(pwr_now_ms(ppm) - retry->at_ms);
    return since >= wait ? 0u : wait - since;
}

// The comparator's thresholds are steps of its DAC. One VBUS must be above is
// rounded up and one it must be below rounded down: a step never widens what
// passes.
static UcsiPpmCmpResult pwr_vbus_above(UcsiPpm* ppm, UcsiPpmCmpOwner owner, uint16_t voltage_mv, bool* above) {
    const UcsiPpmCmpRequest req = {.mv = {ucsi_ppm_phy_vbus_threshold_mv(voltage_mv, true)}, .count = 1u};
    UcsiPpmCmpOutcome out = {0};
    const UcsiPpmCmpResult r = ucsi_ppm_cmp_measure(ppm, owner, &req, &out);
    *above = r == UcsiPpmCmpDone && out.above[0];
    return r;
}

// Where VBUS may be for a supply at `voltage_mv`: its tolerance.
static void pwr_tolerance(uint16_t voltage_mv, uint32_t* lo_mv, uint32_t* hi_mv) {
    const uint32_t off = (uint32_t)voltage_mv * UCSI_PPM_PWR_TOLERANCE_PCT / 100u;
    *lo_mv = voltage_mv - off;
    *hi_mv = voltage_mv + off;
}

// What the comparator accepts as VBUS at `voltage_mv`: the tolerance with the
// margin, its edges rounded inward to thresholds it can be set to.
static void pwr_window(uint16_t voltage_mv, uint16_t* lo_mv, uint16_t* hi_mv) {
    uint32_t lo, hi;
    pwr_tolerance(voltage_mv, &lo, &hi);
    lo = lo > UCSI_PPM_PWR_WINDOW_MARGIN_MV ? lo - UCSI_PPM_PWR_WINDOW_MARGIN_MV : 0u;
    hi += UCSI_PPM_PWR_WINDOW_MARGIN_MV;
    *lo_mv = ucsi_ppm_phy_vbus_threshold_mv((uint16_t)lo, true);
    *hi_mv = ucsi_ppm_phy_vbus_threshold_mv((uint16_t)(hi > UINT16_MAX ? UINT16_MAX : hi), false);
}

// vSafe0V on the comparator. With the product's VBUS reading its step above
// 0.8 V (0.84 V): read now, it bounds a reading that may lag. Without, its
// step under (0.42 V).
static uint16_t pwr_safe0v_threshold_mv(const UcsiPpm* ppm) {
    return ucsi_ppm_phy_vbus_threshold_mv(UCSI_PPM_PWR_VSAFE0V_MV, ppm->config.vbus_read_mv != NULL);
}

// How long the product's reading still waits from `since_ms`, when the
// comparator first had VBUS under vSafe0V: a reading lags by up to its age,
// and one taken before that is not of this bus.
static uint32_t pwr_reading_wait_ms(const UcsiPpm* ppm, uint32_t since_ms) {
    if(ppm->config.vbus_read_mv == NULL) {
        return 0u;
    }
    const uint32_t age = ppm->config.vbus_read_age_ms;
    const uint32_t since = (uint32_t)(pwr_now_ms(ppm) - since_ms);
    return since >= age ? 0u : age - since;
}

// VBUS under the comparator's vSafe0V threshold is vSafe0V when the product's
// reading, if it has one, says 0.8 V at most. A reading that fails is not.
static bool pwr_safe0v_by_reading(UcsiPpm* ppm) {
    if(ppm->config.vbus_read_mv == NULL) {
        return true;
    }
    uint16_t mv = 0u;
    if(!ppm->config.vbus_read_mv(ppm->config.hal_ctx, &mv)) {
        UCSI_LOG_W(ppm, "vbus not readable for vSafe0V");
        return false;
    }
    return mv <= UCSI_PPM_PWR_VSAFE0V_MV;
}

UcsiPpmCmpResult ucsi_ppm_pwr_vbus_safe0v(UcsiPpm* ppm, bool* safe) {
    const UcsiPpmCmpRequest req = {.mv = {pwr_safe0v_threshold_mv(ppm)}, .count = 1u};
    UcsiPpmCmpOutcome out = {0};
    const UcsiPpmCmpResult r = ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerPeSafe0v, &req, &out);
    *safe = false;
    if(r == UcsiPpmCmpPending) {
        return r;
    }
    if(r != UcsiPpmCmpDone || out.above[0]) {
        ppm->pwr_drain_below = false;
        return r;
    }
    if(!ppm->pwr_drain_below) {
        ppm->pwr_drain_below = true;
        ppm->pwr_drain_below_since_ms = out.read_at_ms;
    }
    // Until the reading is of this bus the drain goes on: polled again.
    if(pwr_reading_wait_ms(ppm, ppm->pwr_drain_below_since_ms) == 0u && pwr_safe0v_by_reading(ppm)) {
        ppm->pwr_drain_below = false;
        *safe = true;
    }
    return r;
}

static void pwr_source_on_cancel(UcsiPpm* ppm) {
    ppm->pwr_on_phase = (uint8_t)UcsiPpmPwrOnIdle;
    ppm->pwr_on_disturbed = false;
    ppm->pwr_on_below = false;
    ucsi_ppm_cmp_cancel(ppm, UcsiPpmCmpOwnerSourceOn);
}

// A reading that does not count: looked at again, from VBUS, next pass.
static UcsiPpmPwrResult pwr_source_on_again(UcsiPpm* ppm) {
    pwr_source_on_cancel(ppm);
    ppm->pwr_on_phase = (uint8_t)UcsiPpmPwrOnAgain;
    return UcsiPpmPwrPending;
}

void ucsi_ppm_pwr_on_cc_event(UcsiPpm* ppm) {
    if(ppm->pwr_on_phase != (uint8_t)UcsiPpmPwrOnIdle && ppm->pwr_on_check_cc) {
        ppm->pwr_on_disturbed = true;
    }
}

// A CC sample of the switch-on, judged whole and by itself: no edge heard
// before speaks for or against it. Ok lets the switch-on go on; any other
// result has ended it.
static UcsiPpmPwrResult pwr_judge_cc(UcsiPpm* ppm, const UcsiPpmPhyCcSample* cc, const char** cc_reason) {
    UcsiPpmRpCurrent rp;
    if(cc->busy || !ucsi_ppm_cmp_rp_applied(ppm, &rp)) {
        // BC_LVL means nothing on a busy line, nor without our Rp known.
        return pwr_source_on_again(ppm);
    }
    const char* reason = ucsi_ppm_tc_src_cc_verdict(rp, cc->bc_lvl, cc->comp_above);
    if(reason != NULL) {
        pwr_source_on_cancel(ppm);
        if(cc_reason != NULL) {
            *cc_reason = reason;
        }
        return UcsiPpmPwrCcInvalid;
    }
    if(cc->vbus_ok) {
        // VBUS is up, whether its edge was heard or not.
        pwr_source_on_cancel(ppm);
        return UcsiPpmPwrVbusPresent;
    }
    return UcsiPpmPwrOk;
}

static UcsiPpmPwrResult pwr_source_on_confirm(UcsiPpm* ppm, const char** cc_reason);
static UcsiPpmPwrResult pwr_supply_on(UcsiPpm* ppm, const char** cc_reason);

static UcsiPpmPwrResult pwr_source_on_step(UcsiPpm* ppm, UcsiPpmPwrOnMode mode, UcsiPpmPwrPrepareFn prepare, const char** cc_reason);

static bool pwr_on_expired(const UcsiPpm* ppm) {
    return ppm->pwr_on_has_deadline && (int32_t)(pwr_now_ms(ppm) - ppm->pwr_on_deadline_ms) >= 0;
}

UcsiPpmPwrResult ucsi_ppm_pwr_source_on(UcsiPpm* ppm, UcsiPpmPwrOnMode mode, UcsiPpmPwrPrepareFn prepare, const uint32_t* deadline_ms, const char** cc_reason) {
    ppm->pwr_on_has_deadline = deadline_ms != NULL;
    ppm->pwr_on_deadline_ms = deadline_ms != NULL ? *deadline_ms : 0u;
    if(mode != UcsiPpmPwrOnPrSwap) {
        ppm->pwr_on_prepared = false;
    }
    UcsiPpmPwrResult r;
    if(pwr_on_expired(ppm)) {
        pwr_source_on_cancel(ppm);
        r = UcsiPpmPwrExpired;
    } else {
        r = pwr_source_on_step(ppm, mode, prepare, cc_reason);
    }
    // A PR_Swap's prepare step runs once: it stays done while the swap asks
    // again over VBUS still up, and goes with the switch-on's end.
    if(r != UcsiPpmPwrPending && r != UcsiPpmPwrVbusPresent) {
        ppm->pwr_on_prepared = false;
    }
    return r;
}

static UcsiPpmPwrResult pwr_source_on_step(UcsiPpm* ppm, UcsiPpmPwrOnMode mode, UcsiPpmPwrPrepareFn prepare, const char** cc_reason) {
    // An event since the checks began, or a reading that did not count:
    // they are made again, from VBUS.
    if(ppm->pwr_on_disturbed || ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnAgain) {
        pwr_source_on_cancel(ppm);
    }
    // Our Rp on: at attach and after a Hard Reset all along, in a PR_Swap
    // once its prepare step has put it there.
    const bool check_cc = mode != UcsiPpmPwrOnPrSwap || ppm->pwr_on_prepared;
    ppm->pwr_on_check_cc = check_cc;
    if(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnConfirming) {
        return pwr_source_on_confirm(ppm, cc_reason);
    }
    // VBUS under vSafe0V on the comparator before: its reading is looked at
    // with the next measurement, once it is of this bus.
    if(ppm->pwr_on_below && pwr_reading_wait_ms(ppm, ppm->pwr_on_below_since_ms) != 0u) {
        return UcsiPpmPwrPending;
    }
    ppm->pwr_on_phase = (uint8_t)UcsiPpmPwrOnMeasuring;
    // VBUS looked at now, not at some earlier step: the bus may have been
    // driven since (Type-C R2.5 §4.5.2.2.8.2). An unread bus counts as live.
    const UcsiPpmCmpRequest req = {
        .mv = {pwr_safe0v_threshold_mv(ppm)},
        .count = 1u,
        .check_cc = check_cc,
    };
    UcsiPpmCmpOutcome out = {0};
    switch(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerSourceOn, &req, &out)) {
    case UcsiPpmCmpDone:
        break;
    case UcsiPpmCmpPending:
        return UcsiPpmPwrPending;
    case UcsiPpmCmpFailed:
    default:
        // The bus, not VBUS: measured again inside the caller's bound.
        UCSI_LOG_W(ppm, "supply on: vbus not readable, again");
        return pwr_source_on_again(ppm);
    }
    if(check_cc) {
        const UcsiPpmPwrResult cc = pwr_judge_cc(ppm, &out.cc, cc_reason);
        if(cc != UcsiPpmPwrOk) {
            return cc;
        }
    }
    if(out.above[0]) {
        pwr_source_on_cancel(ppm);
        return UcsiPpmPwrVbusPresent;
    }
    if(!ppm->pwr_on_below) {
        ppm->pwr_on_below = true;
        ppm->pwr_on_below_since_ms = out.read_at_ms;
    }
    if(pwr_reading_wait_ms(ppm, ppm->pwr_on_below_since_ms) != 0u) {
        // Measured again, with the reading, once it is of this bus.
        return UcsiPpmPwrPending;
    }
    if(!pwr_safe0v_by_reading(ppm)) {
        pwr_source_on_cancel(ppm);
        return UcsiPpmPwrVbusPresent;
    }
    if(!check_cc) {
        // A PR_Swap: Rd until now, our Rp goes on here, VBUS read at
        // vSafe0V. The bus may move while it does.
        if(prepare != NULL && !prepare(ppm)) {
            pwr_source_on_cancel(ppm);
            return UcsiPpmPwrAborted;
        }
        ppm->pwr_on_prepared = true;
        ppm->pwr_on_check_cc = true;
    }
    // Our Rp is on, and the comparator left CC for VBUS: a partner gone
    // meanwhile may raise no edge (at Rp 3 A BC_LVL reads an open pin as
    // Rd), nor may VBUS come up. CC is read on the watch again before the
    // supply goes on.
    ppm->pwr_on_phase = (uint8_t)UcsiPpmPwrOnConfirming;
    ppm->pwr_on_vbus_ok_at_ms = out.read_at_ms;
    return UcsiPpmPwrPending;
}

// The switch-on's last step: CC read on the watch since VBUS was, while
// that reading still stands, and judged whole: then the supply.
static UcsiPpmPwrResult pwr_source_on_confirm(UcsiPpm* ppm, const char** cc_reason) {
    if((uint32_t)(pwr_now_ms(ppm) - ppm->pwr_on_vbus_ok_at_ms) > UCSI_PPM_PWR_VSAFE0V_AGE_MS) {
        // VBUS read too long ago to stand for now.
        return pwr_source_on_again(ppm);
    }
    UcsiPpmPhyCcSample cc;
    if(!ucsi_ppm_cmp_cc_read_since(ppm, ppm->pwr_on_vbus_ok_at_ms, &cc)) {
        return UcsiPpmPwrPending;
    }
    const UcsiPpmPwrResult r = pwr_judge_cc(ppm, &cc, cc_reason);
    if(r != UcsiPpmPwrOk) {
        return r;
    }
    return pwr_supply_on(ppm, cc_reason);
}

uint32_t ucsi_ppm_pwr_source_on_timeout_ms(const UcsiPpm* ppm) {
    if(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnIdle) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    if(ppm->pwr_on_disturbed || ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnAgain) {
        return 0u;
    }
    if(ppm->pwr_on_phase == (uint8_t)UcsiPpmPwrOnMeasuring) {
        // Waiting for the reading to be of this bus; else the comparator's
        // deadlines wake us for the look, its grace's end at the latest.
        if(ppm->pwr_on_below && !ucsi_ppm_cmp_waiting(ppm, UcsiPpmCmpOwnerSourceOn)) {
            return pwr_reading_wait_ms(ppm, ppm->pwr_on_below_since_ms);
        }
        return ucsi_ppm_cmp_grace_left_ms(ppm, UcsiPpmCmpOwnerSourceOn);
    }
    // Confirming: the comparator's deadline wakes us for the read, this one
    // if it never comes.
    // The reading still stands at its last millisecond.
    const uint32_t age = (uint32_t)(pwr_now_ms(ppm) - ppm->pwr_on_vbus_ok_at_ms);
    return age > UCSI_PPM_PWR_VSAFE0V_AGE_MS ? 0u : UCSI_PPM_PWR_VSAFE0V_AGE_MS + 1u - age;
}

// STATUS0 as it is after everything that blocks: the vSafe0V reading must
// still stand, the caller's deadline be ahead, and VBUS and CC are judged
// anew. Not vSafe0V again: with the
// discharge off a sink's leak may hold VBUS above it (docs/type-c.md §9).
static UcsiPpmPwrResult pwr_last_look(UcsiPpm* ppm, const char** cc_reason) {
    UcsiPpmPhyCcSample cc;
    if(ucsi_ppm_phy_read_cc_sample(ppm, &cc) != UcsiPpmStatusOk) {
        return pwr_source_on_again(ppm);
    }
    const UcsiPpmPwrResult r = pwr_judge_cc(ppm, &cc, cc_reason);
    if(r == UcsiPpmPwrOk && (uint32_t)(pwr_now_ms(ppm) - ppm->pwr_on_vbus_ok_at_ms) > UCSI_PPM_PWR_VSAFE0V_AGE_MS) {
        return pwr_source_on_again(ppm);
    }
    if(r == UcsiPpmPwrOk && pwr_on_expired(ppm)) {
        pwr_source_on_cancel(ppm);
        return UcsiPpmPwrExpired;
    }
    return r;
}

// Prepare, take the discharge off, look, switch: each of the first two may
// block for as long as the product's bus takes, and nothing that does comes
// after the look.
static UcsiPpmPwrResult pwr_supply_on(UcsiPpm* ppm, const char** cc_reason) {
    const bool discharge_on = ppm->config.gpio_write_vbus_discharge != NULL && ppm->pwr_discharge_is != (uint8_t)UcsiPpmPwrSwitchOff;
    if(discharge_on && pwr_retry_left_ms(ppm, &ppm->pwr_discharge_retry[0]) != 0u) {
        // Its off, refused before, is not due yet: nothing to prepare for.
        return pwr_source_on_again(ppm);
    }
    if(ppm->config.vbus_source_prepare != NULL && !ppm->config.vbus_source_prepare(ppm->config.hal_ctx)) {
        UCSI_LOG_W(ppm, "supply on: not prepared");
        pwr_source_on_cancel(ppm);
        return UcsiPpmPwrFailed;
    }
    const bool discharging = ppm->pwr_discharge_wanted;
    UcsiPpmPwrResult r;
    if(ucsi_ppm_pwr_discharge(ppm, false)) {
        r = pwr_last_look(ppm, cc_reason);
    } else {
        r = pwr_source_on_again(ppm);
    }
    if(r != UcsiPpmPwrOk) {
        // Made again from VBUS inside its caller's bound, with the discharge
        // back on under a bus a leak would lift.
        if(r == UcsiPpmPwrPending && discharging) {
            (void)ucsi_ppm_pwr_discharge(ppm, true);
        }
        return r;
    }
    pwr_source_on_cancel(ppm);
    if(!ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, true)) {
        UCSI_LOG_W(ppm, "supply on: refused");
        // The refusal may have left it half on.
        (void)ucsi_ppm_pwr_source_off(ppm);
        return UcsiPpmPwrFailed;
    }
    ppm->pwr_source_on = true;
    ppm->pwr_source_mv = 5000u;
    ppm->pwr_vbus_up = false;
    ppm->pwr_vbus_look_failures = 0u;
    ppm->pwr_on_at_ms = pwr_now_ms(ppm);
    return UcsiPpmPwrOk;
}

// A new power cycle: a switch-on under way and a drain's measurement belong
// to the one before, and start over.
bool ucsi_ppm_pwr_source_off(UcsiPpm* ppm) {
    pwr_source_on_cancel(ppm);
    ppm->pwr_drain_below = false;
    ppm->pwr_source_on = false;
    ppm->pwr_supply_ready = false;
    ppm->pwr_source_mv = 0u;
    ppm->pwr_vbus_up = false;
    if(!ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, false)) {
        if(!ppm->pwr_off_pending) {
            UCSI_LOG_W(ppm, "supply off: refused, asked again");
        }
        ppm->pwr_off_pending = true;
        pwr_retry_failed(ppm, &ppm->pwr_off_retry);
        return false;
    }
    if(ppm->pwr_off_pending) {
        UCSI_LOG_W(ppm, "supply off: taken after %u refusals", (unsigned)ppm->pwr_off_retry.failures);
    }
    ppm->pwr_off_pending = false;
    ppm->pwr_off_retry.failures = 0u;
    return true;
}

UcsiPpmStatus ucsi_ppm_pwr_source_set(UcsiPpm* ppm, uint16_t voltage_mv, uint16_t current_ma) {
    // A ready report, or a window measured, speaks for the setting before.
    ppm->pwr_supply_ready = false;
    ucsi_ppm_cmp_cancel(ppm, UcsiPpmCmpOwnerWindow);
    const UcsiPpmStatus s = ppm->config.power_supply_set(ppm->config.hal_ctx, voltage_mv, current_ma);
    if(s == UcsiPpmStatusOk) {
        ppm->pwr_source_mv = voltage_mv;
        ppm->pwr_source_set_at_ms = pwr_now_ms(ppm);
    }
    return s;
}

uint32_t ucsi_ppm_pwr_settle_remaining_ms(const UcsiPpm* ppm) {
    const uint32_t settle = ppm->config.source_supply_settle_ms;
    const uint32_t since = (uint32_t)(pwr_now_ms(ppm) - ppm->pwr_source_set_at_ms);
    return since >= settle ? 0u : settle - since;
}

static bool pwr_discharge_owed(const UcsiPpm* ppm) {
    return ppm->config.gpio_write_vbus_discharge != NULL &&
           ppm->pwr_discharge_is != (uint8_t)(ppm->pwr_discharge_wanted ? UcsiPpmPwrSwitchOn : UcsiPpmPwrSwitchOff);
}

bool ucsi_ppm_pwr_discharge(UcsiPpm* ppm, bool on) {
    UcsiPpmPwrRetry* retry = &ppm->pwr_discharge_retry[on ? 1u : 0u];
    ppm->pwr_discharge_wanted = on;
    if(!pwr_discharge_owed(ppm)) {
        return true;
    }
    if(pwr_retry_left_ms(ppm, retry) != 0u) {
        return false;
    }
    if(!ppm->config.gpio_write_vbus_discharge(ppm->config.hal_ctx, on)) {
        if(retry->failures == 0u) {
            UCSI_LOG_W(ppm, "discharge %s refused, asked again", on ? "on" : "off");
        }
        ppm->pwr_discharge_is = (uint8_t)UcsiPpmPwrSwitchUnknown;
        pwr_retry_failed(ppm, retry);
        return false;
    }
    ppm->pwr_discharge_is = (uint8_t)(on ? UcsiPpmPwrSwitchOn : UcsiPpmPwrSwitchOff);
    retry->failures = 0u;
    return true;
}

void ucsi_ppm_pwr_teardown(UcsiPpm* ppm) {
    pwr_source_on_cancel(ppm);
    ppm->pwr_drain_below = false;
    ppm->pwr_on_prepared = false;
    if(ppm->pwr_source_on || ppm->pwr_off_pending) {
        (void)ucsi_ppm_pwr_source_off(ppm);
    }
    // The port is let go: asked at once, however often refused before.
    ppm->pwr_discharge_retry[0].failures = 0u;
    (void)ucsi_ppm_pwr_discharge(ppm, false);
}

bool ucsi_ppm_pwr_vbus_at(UcsiPpm* ppm, uint16_t voltage_mv, uint32_t* read_at_ms) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) {
        return false;
    }
    // The window's edges are thresholds already; the upper is read last.
    UcsiPpmCmpRequest req = {.count = 2u};
    pwr_window(voltage_mv, &req.mv[0], &req.mv[1]);
    UcsiPpmCmpOutcome out = {0};
    if(ucsi_ppm_cmp_measure(ppm, UcsiPpmCmpOwnerWindow, &req, &out) != UcsiPpmCmpDone) {
        return false;
    }
    *read_at_ms = out.read_at_ms;
    return out.above[0] && !out.above[1];
}

void ucsi_ppm_pwr_on_supply_ready(UcsiPpm* ppm) {
    ppm->pwr_supply_ready = true;
}

bool ucsi_ppm_pwr_supply_confirmed(UcsiPpm* ppm, uint16_t voltage_mv, uint32_t* read_at_ms) {
    return ppm->pwr_supply_ready && ucsi_ppm_pwr_settle_remaining_ms(ppm) == 0u && ucsi_ppm_pwr_vbus_at(ppm, voltage_mv, read_at_ms);
}

uint32_t ucsi_ppm_pwr_supply_confirm_timeout_ms(const UcsiPpm* ppm) {
    if(!ppm->pwr_supply_ready) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    const uint32_t settle = ucsi_ppm_pwr_settle_remaining_ms(ppm);
    return settle != 0u ? settle : UCSI_PPM_PWR_CONFIRM_POLL_MS;
}

uint32_t ucsi_ppm_pwr_supply_confirm_min_ms(const UcsiPpm* ppm) {
    return (uint32_t)ppm->config.source_supply_settle_ms + UCSI_PPM_CMP_WINDOW_MIN_MS;
}

bool ucsi_ppm_pwr_voltages_distinguishable(uint16_t from_mv, uint16_t to_mv) {
    uint32_t from_lo, from_hi;
    uint16_t lo, hi;
    pwr_tolerance(from_mv, &from_lo, &from_hi);
    pwr_window(to_mv, &lo, &hi);
    return from_hi < lo || from_lo > hi;
}

bool ucsi_ppm_pwr_can_confirm(const UcsiPpm* ppm, uint16_t voltage_mv) {
    const uint16_t now_mv = ppm->pwr_source_mv;
    return now_mv == voltage_mv || ucsi_ppm_pwr_voltages_distinguishable(now_mv, voltage_mv);
}

bool ucsi_ppm_pwr_off_pending(const UcsiPpm* ppm) {
    return ppm->pwr_off_pending;
}

uint16_t ucsi_ppm_pwr_source_mv(const UcsiPpm* ppm) {
    return ppm->pwr_source_mv;
}

// VBUS seen up, by a VBUS-OK read or edge or by the tick's look alike; the
// first time since the supply went on is the one kept.
static void pwr_vbus_seen_up(UcsiPpm* ppm) {
    if(!ppm->pwr_vbus_up) {
        ppm->pwr_vbus_up_at_ms = pwr_now_ms(ppm);
        ppm->pwr_vbus_up = true;
    }
}

bool ucsi_ppm_pwr_vbus_up_at(const UcsiPpm* ppm, uint32_t* at_ms) {
    *at_ms = ppm->pwr_vbus_up_at_ms;
    return ppm->pwr_vbus_up;
}

bool ucsi_ppm_pwr_on_vbus(UcsiPpm* ppm, bool vbus_ok) {
    // A switch-on under way looked at the bus before this edge.
    if(ppm->pwr_on_phase != (uint8_t)UcsiPpmPwrOnIdle) {
        ppm->pwr_on_disturbed = true;
    }
    if(!ppm->pwr_source_on) {
        return true;
    }
    if(vbus_ok) {
        pwr_vbus_seen_up(ppm);
        return true;
    }
    return !ppm->pwr_vbus_up;
}

void ucsi_ppm_pwr_tick(UcsiPpm* ppm) {
    if(ppm->pwr_off_pending && pwr_retry_left_ms(ppm, &ppm->pwr_off_retry) == 0u) {
        (void)ucsi_ppm_pwr_source_off(ppm);
    }
    (void)ucsi_ppm_pwr_discharge(ppm, ppm->pwr_discharge_wanted);
    if(!ppm->pwr_source_on || ppm->pwr_vbus_up) {
        return;
    }
    if((uint32_t)(pwr_now_ms(ppm) - ppm->pwr_on_at_ms) < UCSI_PPM_PWR_VBUS_ON_MS) {
        return;
    }
    bool above = false;
    const UcsiPpmCmpResult look = pwr_vbus_above(ppm, UcsiPpmCmpOwnerVbusUp, UCSI_PPM_PWR_VBUS_UP_MV, &above);
    if(look == UcsiPpmCmpPending && ucsi_ppm_cmp_grace_left_ms(ppm, UcsiPpmCmpOwnerVbusUp) != 0u) {
        return;
    }
    ucsi_ppm_cmp_cancel(ppm, UcsiPpmCmpOwnerVbusUp);
    if(look == UcsiPpmCmpDone && above) {
        pwr_vbus_seen_up(ppm);
        return;
    }
    // A look that failed says nothing of VBUS: looked again at once.
    if(look == UcsiPpmCmpFailed && ++ppm->pwr_vbus_look_failures < UCSI_PPM_PWR_VBUS_LOOKS_MAX) {
        return;
    }
    UCSI_LOG_W(ppm, "supply on, vbus not up within %u ms", (unsigned)UCSI_PPM_PWR_VBUS_ON_MS);
    ucsi_ppm_tc_connector_reset(ppm);
}

uint32_t ucsi_ppm_pwr_next_timeout_ms(const UcsiPpm* ppm) {
    uint32_t next = UCSI_PPM_NO_TIMEOUT;
    if(ppm->pwr_off_pending) {
        next = pwr_retry_left_ms(ppm, &ppm->pwr_off_retry);
    }
    if(pwr_discharge_owed(ppm)) {
        const uint32_t discharge = pwr_retry_left_ms(ppm, &ppm->pwr_discharge_retry[ppm->pwr_discharge_wanted ? 1u : 0u]);
        next = discharge < next ? discharge : next;
    }
    if(!ppm->pwr_source_on || ppm->pwr_vbus_up) {
        return next;
    }
    const uint32_t since = (uint32_t)(pwr_now_ms(ppm) - ppm->pwr_on_at_ms);
    uint32_t up;
    if(since < UCSI_PPM_PWR_VBUS_ON_MS) {
        up = UCSI_PPM_PWR_VBUS_ON_MS - since;
    } else {
        // The look's own deadline wakes us, the grace's end at the latest.
        up = ucsi_ppm_cmp_waiting(ppm, UcsiPpmCmpOwnerVbusUp) ? ucsi_ppm_cmp_grace_left_ms(ppm, UcsiPpmCmpOwnerVbusUp) : 0u;
    }
    return up < next ? up : next;
}
