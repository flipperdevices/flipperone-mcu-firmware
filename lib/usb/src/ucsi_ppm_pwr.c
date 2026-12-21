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
// How often an off the product refused, of the supply or of the discharge
// path, is asked again.
#define UCSI_PPM_PWR_OFF_RETRY_MS 10u

static uint32_t pwr_now_ms(const UcsiPpm* ppm) {
    return ppm->config.time_ms(ppm->config.hal_ctx);
}

// The comparator's thresholds are steps of its DAC. One VBUS must be above is
// rounded up and one it must be below rounded down: a step never widens what
// passes.
static UcsiPpmTcLook pwr_vbus_above(UcsiPpm* ppm, uint16_t voltage_mv, bool* above) {
    const uint16_t mv = ucsi_ppm_phy_vbus_threshold_mv(voltage_mv, true);
    return ucsi_ppm_tc_vbus_look(ppm, &mv, 1u, above);
}

static UcsiPpmTcLook pwr_vbus_below(UcsiPpm* ppm, uint16_t voltage_mv, bool* below) {
    const uint16_t mv = ucsi_ppm_phy_vbus_threshold_mv(voltage_mv, false);
    bool above = true;
    const UcsiPpmTcLook r = ucsi_ppm_tc_vbus_look(ppm, &mv, 1u, &above);
    *below = r == UcsiPpmTcLookDone && !above;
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

UcsiPpmTcLook ucsi_ppm_pwr_vbus_safe0v(UcsiPpm* ppm, bool* safe) {
    return pwr_vbus_below(ppm, UCSI_PPM_PWR_VSAFE0V_MV, safe);
}

UcsiPpmPwrResult ucsi_ppm_pwr_source_on(UcsiPpm* ppm) {
    // Looked at now, not at some earlier step: the bus may have been
    // driven since (Type-C R2.5 §4.5.2.2.8.2). An unread bus counts as live.
    bool safe = false;
    switch(pwr_vbus_below(ppm, UCSI_PPM_PWR_VSAFE0V_MV, &safe)) {
    case UcsiPpmTcLookDone:
        break;
    case UcsiPpmTcLookPending:
        return UcsiPpmPwrPending;
    case UcsiPpmTcLookFailed:
    default:
        UCSI_LOG_W(ppm, "supply on: vbus not readable");
        return UcsiPpmPwrFailed;
    }
    if(!safe) {
        return UcsiPpmPwrVbusPresent;
    }
    if(!ucsi_ppm_pwr_discharge(ppm, false)) {
        UCSI_LOG_W(ppm, "supply on: the discharge path did not go off");
        return UcsiPpmPwrFailed;
    }
    if(!ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, true)) {
        UCSI_LOG_W(ppm, "supply on: refused");
        // The refusal may have left it half on.
        (void)ucsi_ppm_pwr_source_off(ppm);
        return UcsiPpmPwrFailed;
    }
    ppm->pwr_source_on = true;
    ppm->pwr_source_mv = 5000u;
    ppm->pwr_vbus_up = false;
    ppm->pwr_on_at_ms = pwr_now_ms(ppm);
    return UcsiPpmPwrOk;
}

bool ucsi_ppm_pwr_source_off(UcsiPpm* ppm) {
    ppm->pwr_source_on = false;
    ppm->pwr_source_mv = 0u;
    ppm->pwr_vbus_up = false;
    if(!ppm->config.gpio_write_vbus_source(ppm->config.hal_ctx, false)) {
        if(!ppm->pwr_off_pending) {
            UCSI_LOG_W(ppm, "supply off: refused, asked again");
        }
        ppm->pwr_off_pending = true;
        return false;
    }
    ppm->pwr_off_pending = false;
    return true;
}

UcsiPpmStatus ucsi_ppm_pwr_source_set(UcsiPpm* ppm, uint16_t voltage_mv, uint16_t current_ma) {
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

bool ucsi_ppm_pwr_discharge(UcsiPpm* ppm, bool on) {
    ppm->pwr_discharge_wanted = on;
    if(ppm->config.gpio_write_vbus_discharge == NULL || ppm->pwr_discharge_on == on) {
        return true;
    }
    // Refused or not, an on may have taken.
    if(on) {
        ppm->pwr_discharge_on = true;
    }
    if(!ppm->config.gpio_write_vbus_discharge(ppm->config.hal_ctx, on)) {
        UCSI_LOG_W(ppm, "discharge %s refused", on ? "on" : "off");
        return false;
    }
    ppm->pwr_discharge_on = on;
    return true;
}

static bool pwr_discharge_off_owed(const UcsiPpm* ppm) {
    return ppm->pwr_discharge_on && !ppm->pwr_discharge_wanted;
}

void ucsi_ppm_pwr_teardown(UcsiPpm* ppm) {
    if(ppm->pwr_source_on || ppm->pwr_off_pending) {
        (void)ucsi_ppm_pwr_source_off(ppm);
    }
    (void)ucsi_ppm_pwr_discharge(ppm, false);
}

bool ucsi_ppm_pwr_vbus_at(UcsiPpm* ppm, uint16_t voltage_mv) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc) {
        return false;
    }
    uint16_t edges[2];
    pwr_window(voltage_mv, &edges[0], &edges[1]);
    // The window's edges are thresholds already.
    bool above[2] = {false, true};
    return ucsi_ppm_tc_vbus_look(ppm, edges, 2u, above) == UcsiPpmTcLookDone && above[0] && !above[1];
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

bool ucsi_ppm_pwr_on_vbus(UcsiPpm* ppm, bool vbus_ok) {
    if(!ppm->pwr_source_on) {
        return true;
    }
    if(vbus_ok) {
        ppm->pwr_vbus_up = true;
        return true;
    }
    return !ppm->pwr_vbus_up;
}

void ucsi_ppm_pwr_tick(UcsiPpm* ppm) {
    if(ppm->pwr_off_pending) {
        (void)ucsi_ppm_pwr_source_off(ppm);
    }
    if(pwr_discharge_off_owed(ppm)) {
        (void)ucsi_ppm_pwr_discharge(ppm, false);
    }
    if(!ppm->pwr_source_on || ppm->pwr_vbus_up) {
        return;
    }
    if((uint32_t)(pwr_now_ms(ppm) - ppm->pwr_on_at_ms) < UCSI_PPM_PWR_VBUS_ON_MS) {
        return;
    }
    bool above = false;
    const UcsiPpmTcLook look = pwr_vbus_above(ppm, UCSI_PPM_PWR_VBUS_UP_MV, &above);
    if(look == UcsiPpmTcLookPending && ucsi_ppm_tc_look_grace_left_ms(ppm) != 0u) {
        return;
    }
    if(look == UcsiPpmTcLookDone && above) {
        ppm->pwr_vbus_up = true;
        return;
    }
    UCSI_LOG_W(ppm, "supply on, vbus not up within %u ms", (unsigned)UCSI_PPM_PWR_VBUS_ON_MS);
    ucsi_ppm_tc_connector_reset(ppm);
}

uint32_t ucsi_ppm_pwr_next_timeout_ms(const UcsiPpm* ppm) {
    if(ppm->pwr_off_pending || pwr_discharge_off_owed(ppm)) {
        return UCSI_PPM_PWR_OFF_RETRY_MS;
    }
    if(!ppm->pwr_source_on || ppm->pwr_vbus_up) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    const uint32_t since = (uint32_t)(pwr_now_ms(ppm) - ppm->pwr_on_at_ms);
    if(since < UCSI_PPM_PWR_VBUS_ON_MS) {
        return UCSI_PPM_PWR_VBUS_ON_MS - since;
    }
    // The look's own deadline wakes us, the grace's end at the latest.
    return ucsi_ppm_tc_look_waiting(ppm) ? ucsi_ppm_tc_look_grace_left_ms(ppm) : 0u;
}
