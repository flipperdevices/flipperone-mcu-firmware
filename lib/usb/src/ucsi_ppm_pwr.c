#include "ucsi_ppm_pwr.h"

#include "ucsi_ppm_tc.h"

#define TAG "UcsiPwr"

// vSafe0V (PD R3.2 Table 7.24).
#define UCSI_PPM_PWR_VSAFE0V_MV   800u
// Below vSafe5V's minimum with a comparator step to spare: a supply told on
// that does not reach it has not started.
#define UCSI_PPM_PWR_VBUS_UP_MV   4000u
// The comparator steps 420 mV on VBUS (FUSB302 vMDACstepVBUS), coarser than
// the spec's ±5 %; a volt either side still separates voltages
// UCSI_PPM_SOURCE_SPACING_MV apart.
#define UCSI_PPM_PWR_VBUS_AT_MARGIN_MV 1000u
// tSrcTurnOn (PD R3.2 Table 7.24): the longest a source takes to bring VBUS
// up.
#define UCSI_PPM_PWR_VBUS_ON_MS   275u
// How often an off the product refused, of the supply or of the discharge
// path, is asked again.
#define UCSI_PPM_PWR_OFF_RETRY_MS 10u

static uint32_t pwr_now_ms(const UcsiPpm* ppm) {
    return ppm->config.time_ms(ppm->config.hal_ctx);
}

UcsiPpmPwrResult ucsi_ppm_pwr_source_on(UcsiPpm* ppm) {
    // Looked at now, not at some earlier step: the bus may have been
    // driven since (Type-C R2.5 §4.5.2.2.8.2). An unread bus counts as live.
    bool above = true;
    if(!ucsi_ppm_tc_src_vbus_look(ppm, UCSI_PPM_PWR_VSAFE0V_MV, &above)) {
        UCSI_LOG_W(ppm, "supply on: vbus not readable");
        return UcsiPpmPwrFailed;
    }
    if(above) {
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
    }
    return s;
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
    bool above_low = false;
    bool above_high = true;
    const uint16_t low = voltage_mv > UCSI_PPM_PWR_VBUS_AT_MARGIN_MV ? (uint16_t)(voltage_mv - UCSI_PPM_PWR_VBUS_AT_MARGIN_MV) : 0u;
    const uint16_t high = (uint16_t)(voltage_mv + UCSI_PPM_PWR_VBUS_AT_MARGIN_MV);
    const bool read_ok = ucsi_ppm_tc_src_vbus_look(ppm, low, &above_low) && ucsi_ppm_tc_src_vbus_look(ppm, high, &above_high);
    return read_ok && above_low && !above_high;
}

bool ucsi_ppm_pwr_can_confirm(const UcsiPpm* ppm, uint16_t voltage_mv) {
    const uint16_t now_mv = ppm->pwr_source_mv;
    const uint16_t apart = now_mv > voltage_mv ? (uint16_t)(now_mv - voltage_mv) : (uint16_t)(voltage_mv - now_mv);
    return apart == 0u || apart >= UCSI_PPM_SOURCE_SPACING_MV;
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
    if(ucsi_ppm_tc_src_vbus_look(ppm, UCSI_PPM_PWR_VBUS_UP_MV, &above) && above) {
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
    return since >= UCSI_PPM_PWR_VBUS_ON_MS ? 0u : UCSI_PPM_PWR_VBUS_ON_MS - since;
}
