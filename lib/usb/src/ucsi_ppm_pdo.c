#include "ucsi_ppm_config.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_pwr.h"

// Fixed Supply PDO (PD R3.2 Tables 6.8 to 6.10). A value too large for its
// field is truncated without a warning; init does not check it.
#define PDO_FIXED_FIELD_MASK      0x3FFu
#define PDO_FIXED_VOLTAGE_SHIFT   10
#define PDO_FIXED_CURRENT_SHIFT   0
#define PDO_FIXED_VOLTAGE_UNIT_MV 50
#define PDO_FIXED_CURRENT_UNIT_MA 10
#define PDO_TYPE_SHIFT            30
#define PDO_TYPE_FIXED            0x0u

// Flags of the first, 5 V source PDO (PD R3.2 Table 6.8). USB Suspend
// Supported, Unchunked Extended Messages, EPR Capable and Peak Current are
// never set.
#define PDO_FIXED_SRC_DRP_BIT           (1u << 29)
#define PDO_FIXED_SRC_UNCONSTRAINED_BIT (1u << 27)
#define PDO_FIXED_SRC_USB_COMMS_BIT     (1u << 26)
#define PDO_FIXED_SRC_DR_DATA_BIT       (1u << 25)

// Flags of the first, 5 V sink PDO (PD R3.2 Table 6.9). Fast Role Swap
// required current is never set. Bit 28 is Higher Capability here, USB
// Suspend Supported in a source PDO.
#define PDO_FIXED_SNK_DRP_BIT           (1u << 29)
#define PDO_FIXED_SNK_HIGHER_CAP_BIT    (1u << 28)
#define PDO_FIXED_SNK_UNCONSTRAINED_BIT (1u << 27)
#define PDO_FIXED_SNK_USB_COMMS_BIT     (1u << 26)
#define PDO_FIXED_SNK_DR_DATA_BIT       (1u << 25)

UcsiPpmPdo
    ucsi_ppm_pdo_fixed_source(uint16_t voltage_mv, uint16_t max_current_ma, bool dual_role_power, bool unconstrained_power, bool usb_comms, bool dual_role_data) {
    UcsiPpmPdo pdo = 0;
    if(dual_role_power) pdo |= PDO_FIXED_SRC_DRP_BIT;
    if(unconstrained_power) pdo |= PDO_FIXED_SRC_UNCONSTRAINED_BIT;
    if(usb_comms) pdo |= PDO_FIXED_SRC_USB_COMMS_BIT;
    if(dual_role_data) pdo |= PDO_FIXED_SRC_DR_DATA_BIT;
    pdo |= ((UcsiPpmPdo)(voltage_mv / PDO_FIXED_VOLTAGE_UNIT_MV) & PDO_FIXED_FIELD_MASK) << PDO_FIXED_VOLTAGE_SHIFT;
    pdo |= ((UcsiPpmPdo)(max_current_ma / PDO_FIXED_CURRENT_UNIT_MA) & PDO_FIXED_FIELD_MASK) << PDO_FIXED_CURRENT_SHIFT;
    return pdo;
}

UcsiPpmPdo ucsi_ppm_pdo_fixed_sink(
    uint16_t voltage_mv,
    uint16_t max_current_ma,
    bool dual_role_power,
    bool higher_capability,
    bool unconstrained_power,
    bool usb_comms,
    bool dual_role_data) {
    UcsiPpmPdo pdo = 0;
    if(dual_role_power) pdo |= PDO_FIXED_SNK_DRP_BIT;
    if(higher_capability) pdo |= PDO_FIXED_SNK_HIGHER_CAP_BIT;
    if(unconstrained_power) pdo |= PDO_FIXED_SNK_UNCONSTRAINED_BIT;
    if(usb_comms) pdo |= PDO_FIXED_SNK_USB_COMMS_BIT;
    if(dual_role_data) pdo |= PDO_FIXED_SNK_DR_DATA_BIT;
    pdo |= ((UcsiPpmPdo)(voltage_mv / PDO_FIXED_VOLTAGE_UNIT_MV) & PDO_FIXED_FIELD_MASK) << PDO_FIXED_VOLTAGE_SHIFT;
    pdo |= ((UcsiPpmPdo)(max_current_ma / PDO_FIXED_CURRENT_UNIT_MA) & PDO_FIXED_FIELD_MASK) << PDO_FIXED_CURRENT_SHIFT;
    return pdo;
}

bool ucsi_ppm_pdo_is_fixed(UcsiPpmPdo pdo) {
    return ((pdo >> PDO_TYPE_SHIFT) & 0x3u) == PDO_TYPE_FIXED;
}

uint16_t ucsi_ppm_pdo_fixed_voltage_mv(UcsiPpmPdo pdo) {
    return (uint16_t)(((pdo >> PDO_FIXED_VOLTAGE_SHIFT) & PDO_FIXED_FIELD_MASK) * PDO_FIXED_VOLTAGE_UNIT_MV);
}

uint16_t ucsi_ppm_pdo_fixed_current_ma(UcsiPpmPdo pdo) {
    return (uint16_t)(((pdo >> PDO_FIXED_CURRENT_SHIFT) & PDO_FIXED_FIELD_MASK) * PDO_FIXED_CURRENT_UNIT_MA);
}

const char* ucsi_ppm_pdo_list_fault(const UcsiPpmPdoList* list, uint8_t* index) {
    for(uint8_t i = 0; i < list->count; ++i) {
        *index = i;
        if(!ucsi_ppm_pdo_is_fixed(list->pdos[i])) {
            return "not a fixed supply";
        }
        // A PDO with no current offers or asks nothing, and a sink list of
        // them leaves PDO selection nothing to bound a Request by.
        if(ucsi_ppm_pdo_fixed_current_ma(list->pdos[i]) == 0u) {
            return "no current";
        }
        if(i == 0u && ucsi_ppm_pdo_fixed_voltage_mv(list->pdos[0]) != 5000u) {
            return "the first must be 5 V";
        }
    }
    return NULL;
}

bool ucsi_ppm_pdo_currents_at_least(const UcsiPpmPdoList* list, uint16_t min_ma) {
    for(uint8_t i = 0; i < list->count; ++i) {
        if(ucsi_ppm_pdo_is_fixed(list->pdos[i]) && ucsi_ppm_pdo_fixed_current_ma(list->pdos[i]) < min_ma) {
            return false;
        }
    }
    return true;
}

bool ucsi_ppm_pdo_fixed_voltages_ascending(const UcsiPpmPdoList* list) {
    uint16_t last_mv = 0u;
    for(uint8_t i = 0; i < list->count; ++i) {
        if(!ucsi_ppm_pdo_is_fixed(list->pdos[i])) {
            continue;
        }
        const uint16_t mv = ucsi_ppm_pdo_fixed_voltage_mv(list->pdos[i]);
        if(mv <= last_mv) {
            return false;
        }
        last_mv = mv;
    }
    return true;
}

bool ucsi_ppm_pdo_source_currents_on_step(const UcsiPpmPdoList* list, uint16_t step_ma) {
    if(step_ma % PDO_FIXED_CURRENT_UNIT_MA != 0u) {
        return false;
    }
    for(uint8_t i = 0; step_ma && i < list->count; ++i) {
        if(ucsi_ppm_pdo_is_fixed(list->pdos[i]) && ucsi_ppm_pdo_fixed_current_ma(list->pdos[i]) % step_ma != 0u) {
            return false;
        }
    }
    return true;
}

bool ucsi_ppm_pdo_source_voltages_separable(const UcsiPpmPdoList* list) {
    for(uint8_t i = 0; i < list->count; ++i) {
        for(uint8_t j = (uint8_t)(i + 1u); j < list->count; ++j) {
            const uint16_t a = ucsi_ppm_pdo_fixed_voltage_mv(list->pdos[i]);
            const uint16_t b = ucsi_ppm_pdo_fixed_voltage_mv(list->pdos[j]);
            if(!ucsi_ppm_pwr_voltages_distinguishable(a, b) || !ucsi_ppm_pwr_voltages_distinguishable(b, a)) {
                return false;
            }
        }
    }
    return true;
}
