#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_pe.h"
#include "ucsi_ppm_tc.h"

#include <string.h>

#define TAG "UcsiCmd"

// MESSAGE_IN response sizes per command (UCSI 3.0 data tables of §6.5).
#define DATA_LEN_GET_CAPABILITY           16u
#define DATA_LEN_GET_CONNECTOR_CAPABILITY 4u
#define DATA_LEN_GET_CONNECTOR_STATUS     19u
#define DATA_LEN_GET_CABLE_PROPERTY       5u
#define DATA_LEN_GET_ERROR_STATUS         16u

// A Data Message carries at most seven Data Objects (PD R3.2 §6.4).
#define PDO_BYTES         4u
#define SPR_MAX_PDO_COUNT 7u

// GET_ERROR_STATUS Data (UCSI 3.0 Table 6-48).
#define ERROR_STATUS_OFFSET_INFO           0u
#define ERROR_STATUS_OFFSET_VENDOR         2u
#define ERROR_STATUS_VENDOR_RESERVED_BYTES 14u

// GET_CAPABILITY Data byte offsets (UCSI 3.0 Table 6-13).
#define GET_CAP_OFF_BM_ATTRIBUTES   0u
#define GET_CAP_OFF_NUM_CONNECTORS  4u
#define GET_CAP_OFF_BM_OPTIONAL     5u
#define GET_CAP_OFF_NUM_ALT_MODES   8u
#define GET_CAP_OFF_RESERVED        9u
#define GET_CAP_OFF_BCD_BC          10u
#define GET_CAP_OFF_BCD_PD          12u
#define GET_CAP_OFF_BCD_TYPEC       14u
#define GET_CAP_NUM_CONNECTORS_MASK 0x7Fu

// GET_CONNECTOR_CAPABILITY Data (UCSI 3.0 Table 6-17).
#define CONN_CAP_OP_MODE_RP_ONLY (1u << 0)
#define CONN_CAP_OP_MODE_RD_ONLY (1u << 1)
#define CONN_CAP_OP_MODE_DRP     (1u << 2)
#define CONN_CAP_OP_MODE_USB2    (1u << 5)
#define CONN_CAP_OP_MODE_USB3    (1u << 6)
#define CONN_CAP_PARTNER_PD_REV_SHIFT 27u
#define CONN_CAP_PROVIDER        (1u << 8)
#define CONN_CAP_CONSUMER        (1u << 9)
#define CONN_CAP_SWAP_TO_DFP     (1u << 10)
#define CONN_CAP_SWAP_TO_UFP     (1u << 11)
#define CONN_CAP_SWAP_TO_SRC     (1u << 12)
#define CONN_CAP_SWAP_TO_SNK     (1u << 13)

// SET_CCOM CC Operation Mode bits (UCSI 3.0 Table 6-18).
#define SET_CCOM_RP_ONLY  (1u << 0)
#define SET_CCOM_RD_ONLY  (1u << 1)
#define SET_CCOM_DRP      (1u << 2)
#define SET_CCOM_DISABLED (1u << 3)

// SET_UOR and SET_PDR share one role field layout (UCSI 3.0 Tables 6-20, 6-22).
#define ROLE_INITIATE_PRIMARY   (1u << 0) // DFP for SET_UOR, Source for SET_PDR
#define ROLE_INITIATE_SECONDARY (1u << 1) // UFP / Sink
#define ROLE_ACCEPT_SWAPS       (1u << 2)
#define ROLE_INITIATE_MASK      (ROLE_INITIATE_PRIMARY | ROLE_INITIATE_SECONDARY)

// Command parameters: bit offsets within the 64-bit CONTROL register.
#define BIT_SET_CCOM_CC_MODE   23u
#define WIDTH_SET_CCOM_CC_MODE 4u

#define BIT_CONNECTOR_NUMBER   16u
#define WIDTH_CONNECTOR_NUMBER 7u

// CONNECTOR_RESET (UCSI 3.0 Table 6-5).
#define BIT_CONNECTOR_RESET_TYPE 23u

#define BIT_ROLE   23u
#define WIDTH_ROLE 3u

#define BIT_NOTIFICATION_MASK   16u
#define WIDTH_NOTIFICATION_MASK 17u

#define BIT_GET_PDOS_PARTNER         23u
#define WIDTH_GET_PDOS_PARTNER       1u
#define BIT_GET_PDOS_OFFSET          24u
#define WIDTH_GET_PDOS_OFFSET        8u
#define BIT_GET_PDOS_NUM_MINUS_ONE   32u
#define WIDTH_GET_PDOS_NUM_MINUS_ONE 2u
#define BIT_GET_PDOS_SOURCE          34u
#define WIDTH_GET_PDOS_SOURCE        1u

// SET_POWER_LEVEL (UCSI 3.0 Table 6-49).
#define BIT_SET_POWER_LEVEL_SRC_OR_SINK     23u
#define BIT_SET_POWER_LEVEL_MAX_POWER       24u
#define WIDTH_SET_POWER_LEVEL_MAX_POWER     8u
#define BIT_SET_POWER_LEVEL_TYPEC_CURRENT   32u
#define WIDTH_SET_POWER_LEVEL_TYPEC_CURRENT 3u
#define BIT_SET_POWER_LEVEL_LSB_CONTROL     35u
#define BIT_SET_POWER_LEVEL_OP_CURRENT      36u
#define WIDTH_SET_POWER_LEVEL_OP_CURRENT   7u

// SET_SINK_PATH (UCSI 3.0 Table 6-70).
#define BIT_SET_SINK_PATH_ENABLE 23u

// SET_PDOS (UCSI 3.0 Table 6-75).
#define BIT_SET_PDOS_SOURCE                26u
#define BIT_SET_PDOS_NUM_PDOS              27u
#define WIDTH_SET_PDOS_NUM_PDOS            4u
#define BIT_SET_PDOS_DATA_INDEX            31u
#define WIDTH_SET_PDOS_DATA_INDEX          7u
#define BIT_SET_PDOS_END_OF_MESSAGE        38u
#define SET_POWER_LEVEL_OP_CURRENT_STEP_MA 50u

static void write_le16(uint8_t* dst, uint16_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void write_le32(uint8_t* dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t read_le32(const uint8_t* src) {
    return ((uint32_t)src[0]) | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

// Command parameters straddle byte boundaries of CONTROL.
static uint32_t control_get_field(const UcsiPpm* ppm, uint8_t bit_offset, uint8_t width) {
    const uint8_t* ctrl = &ppm->regfile[UCSI_PPM_OFFSET_CONTROL];
    uint32_t v = 0;
    for(uint8_t i = 0; i < width; ++i) {
        const uint8_t bit = (uint8_t)(bit_offset + i);
        v |= (uint32_t)((ctrl[bit / 8u] >> (bit % 8u)) & 1u) << i;
    }
    return v;
}

static void cci_store(UcsiPpm* ppm, uint32_t cci) {
    write_le32(&ppm->regfile[UCSI_PPM_OFFSET_CCI], cci);
}

static uint32_t cci_load(const UcsiPpm* ppm) {
    return read_le32(&ppm->regfile[UCSI_PPM_OFFSET_CCI]);
}

static uint32_t cci_with_data_length(uint32_t flags, uint8_t data_length) {
    return flags | ((uint32_t)data_length << UCSI_PPM_CCI_DATA_LENGTH_SHIFT);
}

// UCSI 3.0 Table 6-14 (bmAttributes), Table 6-88 (bmOptionalFeatures).

#define BMATTR_DISABLED_STATE   (1u << 0)
#define BMATTR_BATTERY_CHARGING (1u << 1)
#define BMATTR_USB_PD           (1u << 2)
#define BMATTR_TYPEC_CURRENT    (1u << 6)
#define BMATTR_POWER_AC         (1u << 8)
#define BMATTR_POWER_OTHER      (1u << 10)
#define BMATTR_POWER_VBUS       (1u << 14)

#define BMOPT_SET_CCOM              (1u << 0)
#define BMOPT_SET_POWER_LEVEL       (1u << 1) // the spec requires it set
#define BMOPT_ALT_MODE_DETAILS      (1u << 2)
#define BMOPT_ALT_MODE_OVERRIDE     (1u << 3)
#define BMOPT_PDO_DETAILS           (1u << 4)
#define BMOPT_CABLE_DETAILS         (1u << 5)
#define BMOPT_EXTERNAL_SUPPLY_NOTIF (1u << 6)
#define BMOPT_PD_RESET_NOTIF        (1u << 7)
#define BMOPT_GET_PD_MESSAGE        (1u << 8)
#define BMOPT_GET_ATTENTION_VDO     (1u << 9)
#define BMOPT_FW_UPDATE_REQUEST     (1u << 10)
#define BMOPT_NEGOTIATED_PL_NOTIF   (1u << 11)
#define BMOPT_SECURITY_REQUEST      (1u << 12)
#define BMOPT_SET_RETIMER_MODE      (1u << 13)
#define BMOPT_CHUNKING              (1u << 14)

static uint32_t pack_bm_attributes(const UcsiPpmConfig* c) {
    uint32_t v = 0;
    if(c->supports_disabled_state) v |= BMATTR_DISABLED_STATE;
    if(c->supports_battery_charging) v |= BMATTR_BATTERY_CHARGING;
    if(c->supports_usb_pd) v |= BMATTR_USB_PD;
    if(c->supports_typec_current) v |= BMATTR_TYPEC_CURRENT;
    if(c->power_source_ac) v |= BMATTR_POWER_AC;
    if(c->power_source_other) v |= BMATTR_POWER_OTHER;
    if(c->power_source_vbus) v |= BMATTR_POWER_VBUS;
    return v;
}

static uint32_t pack_bm_optional_features(const UcsiPpmConfig* c) {
    uint32_t v = BMOPT_SET_POWER_LEVEL;
    if(c->supports_set_ccom) v |= BMOPT_SET_CCOM;
    if(c->supports_alt_mode_details) v |= BMOPT_ALT_MODE_DETAILS;
    if(c->supports_alt_mode_override) v |= BMOPT_ALT_MODE_OVERRIDE;
    if(c->supports_pdo_details) v |= BMOPT_PDO_DETAILS;
    if(c->supports_cable_details) v |= BMOPT_CABLE_DETAILS;
    if(c->supports_external_supply_notif) v |= BMOPT_EXTERNAL_SUPPLY_NOTIF;
    if(c->supports_pd_reset_notif) v |= BMOPT_PD_RESET_NOTIF;
    if(c->supports_get_pd_message) v |= BMOPT_GET_PD_MESSAGE;
    if(c->supports_get_attention_vdo) v |= BMOPT_GET_ATTENTION_VDO;
    if(c->supports_fw_update_request) v |= BMOPT_FW_UPDATE_REQUEST;
    if(c->supports_negotiated_pl_notif) v |= BMOPT_NEGOTIATED_PL_NOTIF;
    if(c->supports_security_request) v |= BMOPT_SECURITY_REQUEST;
    if(c->supports_set_retimer_mode) v |= BMOPT_SET_RETIMER_MODE;
    if(c->supports_chunking) v |= BMOPT_CHUNKING;
    return v;
}

// Each handler returns the CCI the dispatcher writes back.

static uint32_t fail_with_error(UcsiPpm* ppm, uint16_t error_bits);

static bool pdo_lists_equal(const UcsiPpmPdoList* a, const UcsiPpmPdoList* b) {
    return a->count == b->count && memcmp(a->pdos, b->pdos, a->count * sizeof(a->pdos[0])) == 0;
}

static uint32_t handle_ppm_reset(UcsiPpm* ppm) {
    const UcsiPpmCcOperationMode mode_before = ppm->current_cc_operation_mode;
    // What the partner was offered, SET_POWER_LEVEL's cut included.
    UcsiPpmPdoList source_before;
    (void)ucsi_ppm_pe_src_advertised(ppm, &source_before);
    const UcsiPpmPdoList sink_before = ppm->config.sink_caps;
    ucsi_ppm_cmd_reset_state(ppm);
    ucsi_ppm_pe_opm_reset(ppm);
    UcsiPpmPdoList source_after;
    (void)ucsi_ppm_pe_src_advertised(ppm, &source_after);
    if(ppm->current_cc_operation_mode != mode_before) {
        ucsi_ppm_tc_cc_mode_changed(ppm);
    }
    // A partner in a contract made on a SET_PDOS list, or under a
    // SET_POWER_LEVEL cut, is told the product's list is back: its next Request would otherwise
    // name a position of a list it never saw. A failure to tell leaves the
    // list for the next negotiation.
    if(!pdo_lists_equal(&source_before, &source_after)) {
        (void)ucsi_ppm_pe_src_caps_changed(ppm);
    }
    if(!pdo_lists_equal(&sink_before, &ppm->config.sink_caps)) {
        (void)ucsi_ppm_pe_snk_caps_changed(ppm);
    }
    memset(&ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN], 0, UCSI_PPM_SIZE_MESSAGE_IN);
    memset(&ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_OUT], 0, UCSI_PPM_SIZE_MESSAGE_OUT);
    return UCSI_PPM_CCI_RESET_COMPLETED;
}

static uint32_t handle_get_capability(UcsiPpm* ppm) {
    const UcsiPpmConfig* c = &ppm->config;
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];

    write_le32(&msg[GET_CAP_OFF_BM_ATTRIBUTES], pack_bm_attributes(c));
    msg[GET_CAP_OFF_NUM_CONNECTORS] = (uint8_t)(UCSI_PPM_NUM_CONNECTORS & GET_CAP_NUM_CONNECTORS_MASK);

    // bmOptionalFeatures is 24 bits wide.
    const uint32_t bm_opt = pack_bm_optional_features(c);
    write_le16(&msg[GET_CAP_OFF_BM_OPTIONAL], (uint16_t)(bm_opt & 0xFFFFu));
    msg[GET_CAP_OFF_BM_OPTIONAL + 2u] = (uint8_t)((bm_opt >> 16) & 0xFFu);

    msg[GET_CAP_OFF_NUM_ALT_MODES] = (uint8_t)UCSI_PPM_NUM_ALT_MODES;
    msg[GET_CAP_OFF_RESERVED] = 0u;

    write_le16(&msg[GET_CAP_OFF_BCD_BC], UCSI_PPM_VERSION_BC);
    write_le16(&msg[GET_CAP_OFF_BCD_PD], UCSI_PPM_VERSION_PD);
    write_le16(&msg[GET_CAP_OFF_BCD_TYPEC], UCSI_PPM_VERSION_TYPEC);

    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_CAPABILITY);
}

static uint32_t handle_get_connector_capability(UcsiPpm* ppm) {
    if(control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER) != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    // From the configured CC mode, not the one SET_CCOM set (docs/ucsi-commands.md §7).
    const UcsiPpmConfig* c = &ppm->config;
    uint32_t cap = 0;

    switch(c->initial_cc_operation_mode) {
    case UcsiPpmCcModeRpOnly:
        cap |= CONN_CAP_OP_MODE_RP_ONLY;
        break;
    case UcsiPpmCcModeRdOnly:
        cap |= CONN_CAP_OP_MODE_RD_ONLY;
        break;
    case UcsiPpmCcModeDrp:
        cap |= CONN_CAP_OP_MODE_DRP;
        break;
    case UcsiPpmCcModeDisabled:
        break;
    }
    if(c->connector_usb2_capable) cap |= CONN_CAP_OP_MODE_USB2;
    if(c->connector_usb3_capable) cap |= CONN_CAP_OP_MODE_USB3;

    const bool drp = (c->initial_cc_operation_mode == UcsiPpmCcModeDrp);
    const bool rp = drp || (c->initial_cc_operation_mode == UcsiPpmCcModeRpOnly);
    const bool rd = drp || (c->initial_cc_operation_mode == UcsiPpmCcModeRdOnly);
    if(rp) cap |= CONN_CAP_PROVIDER;
    if(rd) cap |= CONN_CAP_CONSUMER;
    if(drp) cap |= CONN_CAP_SWAP_TO_DFP | CONN_CAP_SWAP_TO_UFP | CONN_CAP_SWAP_TO_SRC | CONN_CAP_SWAP_TO_SNK;

    // Partner PD Revision: the contract's revision coded as in the PD header,
    // 0 without a contract. The Linux ucsi driver re-reads this command after
    // a connector change for this field alone.
    if(ucsi_ppm_pe_has_contract(ppm)) {
        cap |= ((uint32_t)ppm->prl_our_spec_rev & 0x3u) << CONN_CAP_PARTNER_PD_REV_SHIFT;
    }

    write_le32(&ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN], cap);
    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_CONNECTOR_CAPABILITY);
}

static uint32_t handle_set_notification_enable(UcsiPpm* ppm) {
    ppm->notification_mask = control_get_field(ppm, BIT_NOTIFICATION_MASK, WIDTH_NOTIFICATION_MASK);
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

static uint32_t handle_ack_cc_ci(UcsiPpm* ppm) {
    const uint8_t ack = ppm->regfile[UCSI_PPM_OFFSET_CONTROL + UCSI_PPM_ACK_CC_CI_BYTE];
    uint32_t cci = cci_load(ppm);

    if(ack & UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK) {
        // Error Information stays: the Linux ucsi driver reads it after this
        // ACK (docs/ucsi-commands.md §3).
        cci &=
            ~(UCSI_PPM_CCI_COMMAND_COMPLETED | UCSI_PPM_CCI_DATA_LENGTH_MASK | UCSI_PPM_CCI_NOT_SUPPORTED | UCSI_PPM_CCI_ERROR | UCSI_PPM_CCI_CANCEL_COMPLETED |
              UCSI_PPM_CCI_BUSY);
    }
    if(ack & UCSI_PPM_ACK_CC_CI_CONNECTOR_CHANGE_ACK) {
        cci &= ~UCSI_PPM_CCI_CONNECTOR_CHANGE_MASK;
        // One notification at a time (UCSI 3.0 §5): a change raised since
        // the OPM read the status has waited for this acknowledge, and the
        // commands in between wiped its indicator.
        if((uint32_t)ppm->connector_status_change & ppm->notification_mask) {
            cci |= ((uint32_t)UCSI_PPM_NUM_CONNECTORS & 0x7Fu) << UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT;
        }
    }
    return cci;
}

static uint32_t handle_cancel(UcsiPpm* ppm) {
    // Nothing runs long enough to cancel, but the Linux ucsi driver blocks on
    // the completion of the CANCEL itself (docs/ucsi-commands.md §7).
    (void)ppm;
    return UCSI_PPM_CCI_COMMAND_COMPLETED | UCSI_PPM_CCI_CANCEL_COMPLETED;
}

static uint32_t handle_not_supported(UcsiPpm* ppm) {
    (void)ppm;
    return UCSI_PPM_CCI_COMMAND_COMPLETED | UCSI_PPM_CCI_NOT_SUPPORTED;
}

// Replaces Error Information an OPM never read (docs/ucsi-commands.md §3).
static uint32_t fail_with_error(UcsiPpm* ppm, uint16_t error_bits) {
    ppm->error_info = error_bits;
    return UCSI_PPM_CCI_COMMAND_COMPLETED | UCSI_PPM_CCI_ERROR;
}

static uint32_t handle_connector_reset(UcsiPpm* ppm) {
    const uint8_t connector = (uint8_t)control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER);
    if(connector != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }

    // Data Reset is mandatory for USB4 ports only; the spec answers Not
    // Supported for the others.
    if(control_get_field(ppm, BIT_CONNECTOR_RESET_TYPE, 1u) == UCSI_PPM_CONNECTOR_RESET_DATA) {
        return handle_not_supported(ppm);
    }

    // Hard Reset means "a disconnect-connect sequence": Type-C ErrorRecovery,
    // not a PD Hard Reset.
    const bool attached = ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc ||
                          ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk;
    if(!attached) {
        UCSI_LOG_I(ppm, "connector reset with nothing attached, no-op");
        return UCSI_PPM_CCI_COMMAND_COMPLETED;
    }

    // Dead Battery (UCSI 3.0 §6.5.3): opening CC takes away the partner's
    // VBUS, which may be all that powers us.
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk && !ppm->config.has_alt_power(ppm->config.hal_ctx)) {
        UCSI_LOG_W(ppm, "connector reset refused: sink on partner VBUS with no other power");
        return fail_with_error(ppm, UCSI_PPM_ERR_DEAD_BATTERY);
    }

    ucsi_ppm_tc_connector_reset(ppm);
    // Completed means started (UCSI 3.0 §6.5.3): the detach notification is
    // already raised, the re-attach raises a second Connect Change.
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

// GET_CURRENT_CAM Data (UCSI 3.0 Table 6-32): 0xFF means in no Alternate Mode.
#define GET_CURRENT_CAM_NONE     0xFFu
#define DATA_LEN_GET_CURRENT_CAM 1u

static uint32_t handle_get_current_cam(UcsiPpm* ppm) {
    // Answered rather than Not Supported: the Linux ucsi driver logs an error
    // on refusal (docs/ucsi-commands.md §7).
    // TODO(v2): the active mode indices once Alternate Modes exist
    // (docs/policy-engine.md §9).
    const uint8_t connector = (uint8_t)control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER);
    if(connector != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN] = GET_CURRENT_CAM_NONE;
    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_CURRENT_CAM);
}

static uint32_t handle_set_ccom(UcsiPpm* ppm) {
    if(control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER) != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    const uint8_t cc_mode_bits = (uint8_t)control_get_field(ppm, BIT_SET_CCOM_CC_MODE, WIDTH_SET_CCOM_CC_MODE);

    if(cc_mode_bits == 0) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }

    // The OPM offers a set of acceptable modes; the most capable wins.
    UcsiPpmCcOperationMode chosen;
    if(cc_mode_bits & SET_CCOM_DRP) {
        chosen = UcsiPpmCcModeDrp;
    } else if(cc_mode_bits & SET_CCOM_RP_ONLY) {
        chosen = UcsiPpmCcModeRpOnly;
    } else if(cc_mode_bits & SET_CCOM_RD_ONLY) {
        chosen = UcsiPpmCcModeRdOnly;
    } else {
        if(!ppm->config.supports_disabled_state) {
            return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
        }
        chosen = UcsiPpmCcModeDisabled;
    }
    const bool changed = chosen != ppm->current_cc_operation_mode;
    ppm->current_cc_operation_mode = chosen;
    if(changed) ucsi_ppm_tc_cc_mode_changed(ppm);
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

static uint32_t handle_set_uor(UcsiPpm* ppm) {
    if(control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER) != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    const uint8_t role = (uint8_t)control_get_field(ppm, BIT_ROLE, WIDTH_ROLE);

    if((role & ROLE_INITIATE_MASK) == ROLE_INITIATE_MASK) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }

    ppm->accept_dr_swap = (role & ROLE_ACCEPT_SWAPS) != 0u;

    if((role & ROLE_INITIATE_MASK) != 0u) {
        const bool to_dfp = (role & ROLE_INITIATE_PRIMARY) != 0u;
        ucsi_ppm_pe_opm_supersede(ppm, UcsiPpmPeOpmRequestDataRole);
        const UcsiPpmStatus s = ucsi_ppm_pe_request_dr_swap(ppm, to_dfp);
        if(s == UcsiPpmStatusInvalidArg) {
            // No contract to swap in (docs/ucsi-commands.md §3).
            return fail_with_error(ppm, UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
        }
        if(s != UcsiPpmStatusOk) {
            return fail_with_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
        }
    }
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

static uint32_t handle_set_pdr(UcsiPpm* ppm) {
    if(control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER) != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    const uint8_t role = (uint8_t)control_get_field(ppm, BIT_ROLE, WIDTH_ROLE);

    if(role == 0u) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }

    if((role & ROLE_INITIATE_MASK) == ROLE_INITIATE_MASK) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }

    ppm->accept_pr_swap = (role & ROLE_ACCEPT_SWAPS) != 0u;

    // Becoming the source takes away the partner's VBUS, which may be all that
    // powers us: refused as CONNECTOR_RESET refuses, before the contract is looked at.
    if((role & ROLE_INITIATE_PRIMARY) != 0u && ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk &&
       !ppm->config.has_alt_power(ppm->config.hal_ctx)) {
        UCSI_LOG_W(ppm, "set_pdr to source refused: sink on partner VBUS with no other power");
        return fail_with_error(ppm, UCSI_PPM_ERR_DEAD_BATTERY);
    }

    if((role & ROLE_INITIATE_MASK) != 0u) {
        ucsi_ppm_pe_opm_supersede(ppm, UcsiPpmPeOpmRequestPowerRole);
        const UcsiPpmStatus s = (role & ROLE_INITIATE_PRIMARY) != 0u ?
                                    ucsi_ppm_pe_request_pr_swap_to_source(ppm) :
                                    ucsi_ppm_pe_request_pr_swap_to_sink(ppm);
        if(s == UcsiPpmStatusInvalidArg) {
            // No contract in the role the swap starts from (docs/ucsi-commands.md §3).
            return fail_with_error(ppm, UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
        }
        if(s != UcsiPpmStatusOk) {
            return fail_with_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
        }
    }
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

static uint32_t handle_get_pdos(UcsiPpm* ppm) {
    if(control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER) != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    const bool partner_pdo = control_get_field(ppm, BIT_GET_PDOS_PARTNER, WIDTH_GET_PDOS_PARTNER) != 0u;
    const uint8_t pdo_offset = (uint8_t)control_get_field(ppm, BIT_GET_PDOS_OFFSET, WIDTH_GET_PDOS_OFFSET);
    const uint8_t num_pdos = (uint8_t)(control_get_field(ppm, BIT_GET_PDOS_NUM_MINUS_ONE, WIDTH_GET_PDOS_NUM_MINUS_ONE) + 1u);
    const bool want_source = control_get_field(ppm, BIT_GET_PDOS_SOURCE, WIDTH_GET_PDOS_SOURCE) != 0u;
    // Source Capabilities Type and Range are ignored.

    // Where each partner list comes from, and when it is empty: docs/ucsi-commands.md §7.
    UcsiPpmPdoList partner_list = {0};
    const UcsiPpmPdoList* list;
    if(partner_pdo) {
        if(!ppm->pe_contract.in_place && ppm->pe_received_pdo_count == 0u) {
            return fail_with_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
        }
        const uint32_t* pdos;
        if(!want_source) {
            pdos = ppm->pe_partner_snk_pdos;
            partner_list.count = ppm->pe_partner_snk_pdo_count;
        } else if(ppm->tc_role_is_src) {
            pdos = ppm->pe_partner_src_pdos;
            partner_list.count = ppm->pe_partner_src_pdo_count;
        } else {
            pdos = ppm->pe_received_pdos;
            partner_list.count = ppm->pe_received_pdo_count;
        }
        for(uint8_t i = 0; i < partner_list.count; ++i) {
            partner_list.pdos[i] = pdos[i];
        }
        list = &partner_list;
    } else {
        list = want_source ? &ppm->config.source_caps : &ppm->config.sink_caps;
    }
    if((uint32_t)pdo_offset + (uint32_t)num_pdos > SPR_MAX_PDO_COUNT) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }

    // No zero padding: the OPM counts PDOs by Data Length, and the Linux ucsi
    // driver would register zero PDOs as capabilities.
    const uint8_t available = pdo_offset < list->count ? (uint8_t)(list->count - pdo_offset) : 0u;
    const uint8_t returned = num_pdos < available ? num_pdos : available;
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];
    for(uint8_t i = 0; i < returned; ++i) {
        write_le32(&msg[(size_t)i * PDO_BYTES], list->pdos[pdo_offset + i]);
    }
    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, (uint8_t)(returned * PDO_BYTES));
}

// LSB first, as control_get_field reads.
static void write_field(uint8_t* buf, uint32_t bit_offset, uint32_t width, uint64_t value) {
    for(uint32_t i = 0; i < width; ++i) {
        const uint32_t bit = bit_offset + i;
        const uint32_t byte_idx = bit / 8u;
        const uint8_t bit_mask = (uint8_t)(1u << (bit % 8u));
        if((value >> i) & 1u) {
            buf[byte_idx] |= bit_mask;
        } else {
            buf[byte_idx] &= (uint8_t)~bit_mask;
        }
    }
}

// Power Operation Mode values (UCSI 3.0 Table 6-43).
#define CONNSTAT_POM_USB_DEFAULT 1u
#define CONNSTAT_POM_PD          3u
#define CONNSTAT_POM_TYPE_C_1A5  4u
#define CONNSTAT_POM_TYPE_C_3A   5u

// Without a contract: the partner's Rp as a sink, ours as a source.
static uint8_t connstat_power_op_mode(const UcsiPpm* ppm) {
    if(ucsi_ppm_pe_has_contract(ppm)) {
        return CONNSTAT_POM_PD;
    }
    switch(ucsi_ppm_tc_type_c_current(ppm)) {
    case UcsiPpmRpCurrent1A5:
        return CONNSTAT_POM_TYPE_C_1A5;
    case UcsiPpmRpCurrent3A:
        return CONNSTAT_POM_TYPE_C_3A;
    default:
        return CONNSTAT_POM_USB_DEFAULT;
    }
}

// GET_CONNECTOR_STATUS Data bit offsets (UCSI 3.0 Table 6-43).
#define CONNSTAT_OFF_CHANGE_BITMAP    0u
#define CONNSTAT_OFF_POWER_OP_MODE    16u
#define CONNSTAT_OFF_CONNECT_STATUS   19u
#define CONNSTAT_OFF_POWER_DIRECTION  20u
#define CONNSTAT_OFF_PARTNER_FLAGS    21u
#define CONNSTAT_OFF_PARTNER_TYPE     29u
#define CONNSTAT_OFF_RDO              32u
#define CONNSTAT_OFF_BCD_PD           70u
#define CONNSTAT_OFF_ORIENTATION      86u
#define CONNSTAT_OFF_SINK_PATH_STATUS 87u

static uint32_t handle_set_power_level(UcsiPpm* ppm) {
    if(control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER) != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    // As a sink Operating Current is what we request; as a source Max Power
    // and Operating Current cap what we advertise (docs/ucsi-commands.md §7).
    // Output Voltage is for AVS/PPS, which we do not offer.
    const bool is_source = control_get_field(ppm, BIT_SET_POWER_LEVEL_SRC_OR_SINK, 1u) != 0u;
    const uint8_t op_units = (uint8_t)control_get_field(ppm, BIT_SET_POWER_LEVEL_OP_CURRENT, WIDTH_SET_POWER_LEVEL_OP_CURRENT);
    const uint16_t op_current_ma = (uint16_t)(op_units * SET_POWER_LEVEL_OP_CURRENT_STEP_MA);

    if(is_source) {
        const uint32_t power_units = control_get_field(ppm, BIT_SET_POWER_LEVEL_MAX_POWER, WIDTH_SET_POWER_LEVEL_MAX_POWER);
        const bool lsb_1w = control_get_field(ppm, BIT_SET_POWER_LEVEL_LSB_CONTROL, 1u) != 0u;
        const uint32_t max_power_mw = power_units * (lsb_1w ? 1000u : 500u);
        const uint32_t typec_current = control_get_field(ppm, BIT_SET_POWER_LEVEL_TYPEC_CURRENT, WIDTH_SET_POWER_LEVEL_TYPEC_CURRENT);
        if(typec_current != 0u) {
            UCSI_LOG_I(ppm, "set_power_level: type-c current %lu not applied, rp is the sink tx signal", (unsigned long)typec_current);
        }
        switch(ucsi_ppm_pe_src_set_power_level(ppm, max_power_mw, op_current_ma)) {
        case UcsiPpmStatusOk:
            return UCSI_PPM_CCI_COMMAND_COMPLETED;
        case UcsiPpmStatusInvalidArg:
            // No source contract to renegotiate.
            return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
        case UcsiPpmStatusInvalidConfig:
            return fail_with_error(ppm, UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
        default:
            return fail_with_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
        }
    }
    if(!ucsi_ppm_pe_has_contract(ppm) || ppm->tc_role_is_src || ppm->pe_contract.pdo_index == 0u) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    if(op_current_ma != 0u && op_current_ma < ppm->config.sink_min_current_ma) {
        UCSI_LOG_W(ppm, "set_power_level: %u mA is under the %u mA the product can hold", (unsigned)op_current_ma, (unsigned)ppm->config.sink_min_current_ma);
        return fail_with_error(ppm, UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    }
    uint16_t request_ma = op_current_ma;
    if(op_current_ma == 0u) {
        // Our choice, the spec leaves 0 undefined: the contract PDO's maximum.
        request_ma = ucsi_ppm_pdo_fixed_current_ma(ppm->pe_received_pdos[ppm->pe_contract.pdo_index - 1u]);
    }
    ucsi_ppm_pe_opm_supersede(ppm, UcsiPpmPeOpmRequestSinkCurrent);
    switch(ucsi_ppm_pe_request_renegotiate(ppm, request_ma)) {
    case UcsiPpmStatusOk:
        return UCSI_PPM_CCI_COMMAND_COMPLETED;
    case UcsiPpmStatusInvalidArg:
        return fail_with_error(ppm, UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    default:
        return fail_with_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
    }
}

// docs/ucsi-commands.md §7 SET_SINK_PATH. No Sink Path Status Change follows:
// the OPM asked for the change.
static uint32_t handle_set_sink_path(UcsiPpm* ppm) {
    const uint8_t connector = (uint8_t)control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER);
    if(connector != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    if(!ppm->config.sink_path_set) {
        return handle_not_supported(ppm);
    }
    const bool enable = control_get_field(ppm, BIT_SET_SINK_PATH_ENABLE, 1u) != 0u;
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) {
        UCSI_LOG_W(ppm, "sink path %s refused: not sinking", enable ? "on" : "off");
        return fail_with_error(ppm, UCSI_PPM_ERR_SET_SINK_PATH_REJECTED);
    }
    if(!enable && !ppm->config.has_alt_power(ppm->config.hal_ctx)) {
        UCSI_LOG_W(ppm, "sink path off refused: nothing else to run on");
        return fail_with_error(ppm, UCSI_PPM_ERR_SET_SINK_PATH_REJECTED);
    }
    if(enable != ppm->sink_path_enabled) {
        if(!ppm->config.sink_path_set(ppm->config.hal_ctx, enable)) {
            UCSI_LOG_W(ppm, "sink path %s refused by the product", enable ? "on" : "off");
            return fail_with_error(ppm, UCSI_PPM_ERR_SET_SINK_PATH_REJECTED);
        }
        ppm->sink_path_enabled = enable;
        UCSI_LOG_I(ppm, "sink path %s", enable ? "on" : "off");
    }
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

void ucsi_ppm_cmd_sink_path_restore(UcsiPpm* ppm) {
    if(ppm->sink_path_enabled) {
        return;
    }
    ppm->sink_path_enabled = true;
    if(ppm->config.sink_path_set && !ppm->config.sink_path_set(ppm->config.hal_ctx, true)) {
        UCSI_LOG_W(ppm, "sink path back on at detach refused by the product");
    }
}

// Series of chunks, checked and applied only at End of Message
// (docs/ucsi-commands.md §7 SET_PDOS).
static uint32_t handle_set_pdos(UcsiPpm* ppm) {
    // Connector 0 is the broadcast form; with one connector it names the same port.
    const uint8_t connector = (uint8_t)control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER);
    if(connector > UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    const bool source = control_get_field(ppm, BIT_SET_PDOS_SOURCE, 1u) != 0u;
    const uint8_t total = (uint8_t)control_get_field(ppm, BIT_SET_PDOS_NUM_PDOS, WIDTH_SET_PDOS_NUM_PDOS);
    const uint8_t index = (uint8_t)control_get_field(ppm, BIT_SET_PDOS_DATA_INDEX, WIDTH_SET_PDOS_DATA_INDEX);
    const bool end = control_get_field(ppm, BIT_SET_PDOS_END_OF_MESSAGE, 1u) != 0u;
    const uint8_t data_length = ppm->regfile[UCSI_PPM_OFFSET_CONTROL + 1u];

    if(index == 0u) {
        // Drops an unfinished series. Number of PDOs is required only here.
        ppm->set_pdos_stage.count = 0u;
        ppm->set_pdos_stage_total = total;
        ppm->set_pdos_stage_source = source;
        ppm->set_pdos_next_index = 0u;
        if(total == 0u || total > UCSI_PPM_MAX_PDOS) {
            return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
        }
    } else if(index + 1u == ppm->set_pdos_next_index && source == ppm->set_pdos_stage_source) {
        // The spec allows a retry of the last chunk.
        UCSI_LOG_I(ppm, "set_pdos chunk %u repeated, replaced", (unsigned)index);
        ppm->set_pdos_stage.count = (uint8_t)(ppm->set_pdos_stage.count - ppm->set_pdos_last_chunk);
    } else if(index != ppm->set_pdos_next_index || source != ppm->set_pdos_stage_source) {
        UCSI_LOG_W(ppm, "set_pdos chunk %u out of order, expected %u", (unsigned)index, (unsigned)ppm->set_pdos_next_index);
        ppm->set_pdos_next_index = 0u;
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    if(data_length % PDO_BYTES != 0u || ppm->set_pdos_stage.count + data_length / PDO_BYTES > ppm->set_pdos_stage_total) {
        ppm->set_pdos_next_index = 0u;
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    const uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_OUT];
    for(uint8_t i = 0; i < data_length / PDO_BYTES; ++i) {
        ppm->set_pdos_stage.pdos[ppm->set_pdos_stage.count++] = read_le32(&msg[i * PDO_BYTES]);
    }
    ppm->set_pdos_last_chunk = (uint8_t)(data_length / PDO_BYTES);
    ppm->set_pdos_next_index = (uint8_t)(index + 1u);
    if(!end) {
        return UCSI_PPM_CCI_COMMAND_COMPLETED;
    }
    ppm->set_pdos_next_index = 0u;

    const UcsiPpmPdoList* list = &ppm->set_pdos_stage;
    if(list->count != ppm->set_pdos_stage_total) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    uint8_t at = 0u;
    const char* fault = ucsi_ppm_pdo_list_fault(list, &at);
    if(fault) {
        UCSI_LOG_W(ppm, "set_pdos pdo%u %08lX refused: %s", (unsigned)(at + 1u), (unsigned long)list->pdos[at], fault);
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    if(!ucsi_ppm_pdo_fixed_voltages_ascending(list)) {
        UCSI_LOG_W(ppm, "set_pdos: voltages not in ascending order");
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    if(source && !ucsi_ppm_pdo_source_voltages_separable(list)) {
        UCSI_LOG_W(ppm, "set_pdos: source voltages closer than PS_RDY can tell apart");
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    if(source && !ucsi_ppm_pdo_source_currents_on_step(list, ppm->config.source_current_step_ma)) {
        UCSI_LOG_W(ppm, "set_pdos: a source current off the %u mA step", (unsigned)ppm->config.source_current_step_ma);
        return fail_with_error(ppm, UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    }
    if(!source && !ucsi_ppm_pdo_currents_at_least(list, ppm->config.sink_min_current_ma)) {
        UCSI_LOG_W(ppm, "set_pdos: a sink current under the %u mA the product can hold", (unsigned)ppm->config.sink_min_current_ma);
        return fail_with_error(ppm, UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    }
    if(ppm->config.pdos_accept && !ppm->config.pdos_accept(ppm->config.hal_ctx, source, list)) {
        UCSI_LOG_W(ppm, "set_pdos: %u %s pdos refused by the product", (unsigned)list->count, source ? "source" : "sink");
        return fail_with_error(ppm, UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    }

    UcsiPpmStatus status;
    if(source) {
        ppm->config.source_caps = *list;
        status = ucsi_ppm_pe_src_caps_changed(ppm);
    } else {
        ppm->config.sink_caps = *list;
        status = ucsi_ppm_pe_snk_caps_changed(ppm);
    }
    if(status != UcsiPpmStatusOk) {
        // The list stays in place for the next negotiation; only telling the
        // partner now failed.
        return fail_with_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
    }
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

// GET_CABLE_PROPERTY Data (UCSI 3.0 Table 6-40). Without SOP' we report the
// floor of a cable without an e-marker: passive, VBUS carried, 3 A (Type-C
// R2.5 §2.4), USB 2.0, a Type-C plug at the far end.
#define CABLE_SPEED_EXPONENT_MBPS 2u // bits 1:0 of bmSpeedSupported
#define CABLE_SPEED_MANTISSA      480u // bits 15:2
#define CABLE_CURRENT_50MA_UNITS  60u
#define CABLE_VBUS_IN_CABLE       (1u << 0)
#define CABLE_PLUG_END_TYPE_C     (2u << 3)

static uint32_t handle_get_cable_property(UcsiPpm* ppm) {
    const uint8_t connector = (uint8_t)control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER);
    if(connector != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc && ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];
    memset(msg, 0, DATA_LEN_GET_CABLE_PROPERTY);
    write_le16(&msg[0], (uint16_t)(CABLE_SPEED_EXPONENT_MBPS | (CABLE_SPEED_MANTISSA << 2)));
    msg[2] = CABLE_CURRENT_50MA_UNITS;
    // CableType 0 is passive; Latency in byte 4 stays 0, unknown.
    msg[3] = (uint8_t)(CABLE_VBUS_IN_CABLE | CABLE_PLUG_END_TYPE_C);
    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_CABLE_PROPERTY);
}

static uint32_t handle_get_connector_status(UcsiPpm* ppm) {
    if(control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER) != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];
    memset(msg, 0, DATA_LEN_GET_CONNECTOR_STATUS);

    write_field(msg, CONNSTAT_OFF_CHANGE_BITMAP, 16u, ppm->connector_status_change);
    ppm->connector_status_change = 0u;

    const bool is_attached = ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc || ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk;
    // The contract, an AMS in flight inside it or not (docs/ucsi-commands.md, Terms).
    const bool is_pd = ucsi_ppm_pe_has_contract(ppm);

    if(is_attached) {
        write_field(msg, CONNSTAT_OFF_POWER_OP_MODE, 3u, connstat_power_op_mode(ppm));
        write_field(msg, CONNSTAT_OFF_CONNECT_STATUS, 1u, 1u);
        write_field(msg, CONNSTAT_OFF_POWER_DIRECTION, 1u, ppm->tc_role_is_src ? 1u : 0u);

        // Partner Type is the partner's data role, 1 = DFP, 2 = UFP; it follows DR_Swap.
        const uint8_t partner_type = ppm->pe_data_role_is_dfp ? 2u : 1u;
        write_field(msg, CONNSTAT_OFF_PARTNER_TYPE, 3u, partner_type);
        // Partner Flags: USB, assumed once attached.
        write_field(msg, CONNSTAT_OFF_PARTNER_FLAGS, 1u, 1u);

        if(ppm->tc_orientation == (int)UcsiPpmPhyCc2) {
            write_field(msg, CONNSTAT_OFF_ORIENTATION, 1u, 1u);
        }
        if(!ppm->tc_role_is_src && ppm->sink_path_enabled) {
            write_field(msg, CONNSTAT_OFF_SINK_PATH_STATUS, 1u, 1u);
        }
    }

    if(is_pd) {
        write_field(msg, CONNSTAT_OFF_RDO, 32u, ppm->pe_contract.rdo);
        // The contract's revision (docs/protocol.md §7) as BCD; the header's
        // Specification Revision code is one below the major number.
        write_field(msg, CONNSTAT_OFF_BCD_PD, 16u, (uint16_t)(((uint32_t)ppm->prl_our_spec_rev + 1u) << 8));
    }

    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_CONNECTOR_STATUS);
}

void ucsi_ppm_notify_connector_change(UcsiPpm* ppm, uint16_t change_bits) {
    ppm->connector_status_change |= change_bits;

    // A masked change leaves CCI alone too: an OPM that has just sent
    // PPM_RESET expects a CCI with nothing but Reset Completed.
    const uint32_t alert_gate = (uint32_t)change_bits & ppm->notification_mask;
    if(alert_gate == 0u) {
        return;
    }
    // Other CCI bits stay, a Command Completed not yet acknowledged included.
    uint32_t cci = cci_load(ppm);
    cci = (cci & ~UCSI_PPM_CCI_CONNECTOR_CHANGE_MASK) | (((uint32_t)UCSI_PPM_NUM_CONNECTORS & 0x7Fu) << UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT);
    cci_store(ppm, cci);
    if(ppm->config.alert) {
        ppm->config.alert(ppm->config.hal_ctx);
    }
}

static uint32_t handle_get_error_status(UcsiPpm* ppm) {
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];
    write_le16(&msg[ERROR_STATUS_OFFSET_INFO], ppm->error_info);
    memset(&msg[ERROR_STATUS_OFFSET_VENDOR], 0, ERROR_STATUS_VENDOR_RESERVED_BYTES);
    // Read once, so the next failure is not reported mixed with this one.
    ppm->error_info = 0u;
    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_ERROR_STATUS);
}

void ucsi_ppm_cmd_reset_state(UcsiPpm* ppm) {
    ppm->cmd_state = UcsiPpmCmdStateIdle;
    ppm->notification_mask = 0u;
    ppm->current_cc_operation_mode = ppm->config.initial_cc_operation_mode;
    ppm->accept_dr_swap = true;
    ppm->accept_pr_swap = true;
    ucsi_ppm_cmd_sink_path_restore(ppm);
    ppm->config.source_caps = ppm->product_source_caps;
    ppm->config.sink_caps = ppm->product_sink_caps;
    ucsi_ppm_pe_src_power_level_clear(ppm);
    ppm->set_pdos_next_index = 0u;
    ppm->set_pdos_stage.count = 0u;
    ppm->error_info = 0u;
}

void ucsi_ppm_cmd_dispatch(UcsiPpm* ppm) {
    const uint8_t opcode = ppm->regfile[UCSI_PPM_OFFSET_CONTROL_COMMAND];
    if(opcode == 0u) return;

    // Snapshot before the handler runs: SET_NOTIFICATION_ENABLE changes the
    // very mask that gates the alert at the bottom of this function.
    const uint32_t notification_mask_before = ppm->notification_mask;

    // ACK_CC_CI clears CCI bits instead of producing them and is valid in any
    // state: a Connector Change Acknowledge follows no command.
    if(opcode == UCSI_PPM_OPCODE_ACK_CC_CI) {
        // Acknowledge Command (UCSI 3.0 Table 4-3 bit 29) stays until the next
        // command; the Linux ucsi driver blocks on it after every ACK.
        const uint32_t new_cci = handle_ack_cc_ci(ppm) | UCSI_PPM_CCI_ACK_COMMAND;
        cci_store(ppm, new_cci);
        // The Acknowledge Command bit just raised does not keep us waiting.
        if(ppm->cmd_state == UcsiPpmCmdStateWaitForAck && (new_cci & ~UCSI_PPM_CCI_ACK_COMMAND) == 0u) {
            ppm->cmd_state = UcsiPpmCmdStateIdle;
        }
        // Ungated: the mask's Command Completed bit (UCSI 3.0 Table 6-9) is
        // not this indicator, and the ACK that confirms a SET_NOTIFICATION_ENABLE
        // turning notifications off is itself waited for.
        if(ppm->config.alert) {
            ppm->config.alert(ppm->config.hal_ctx);
        }
        return;
    }

    // An unacknowledged Connector Change Indicator is cleared too and comes
    // back with the completion below (docs/ucsi-commands.md §2).
    cci_store(ppm, 0u);

    uint32_t result_cci;
    bool stays_idle = false;
    switch(opcode) {
    case UCSI_PPM_OPCODE_PPM_RESET:
        result_cci = handle_ppm_reset(ppm);
        // Reset Completed is never acknowledged; the next command clears it.
        stays_idle = true;
        break;
    case UCSI_PPM_OPCODE_CANCEL:
        result_cci = handle_cancel(ppm);
        break;
    case UCSI_PPM_OPCODE_CONNECTOR_RESET:
        result_cci = handle_connector_reset(ppm);
        break;
    case UCSI_PPM_OPCODE_GET_CAPABILITY:
        result_cci = handle_get_capability(ppm);
        break;
    case UCSI_PPM_OPCODE_GET_CONNECTOR_CAPABILITY:
        result_cci = handle_get_connector_capability(ppm);
        break;
    case UCSI_PPM_OPCODE_SET_NOTIFICATION_ENABLE:
        result_cci = handle_set_notification_enable(ppm);
        break;
    case UCSI_PPM_OPCODE_SET_CCOM:
        result_cci = handle_set_ccom(ppm);
        break;
    case UCSI_PPM_OPCODE_SET_UOR:
        result_cci = handle_set_uor(ppm);
        break;
    case UCSI_PPM_OPCODE_SET_PDR:
        result_cci = handle_set_pdr(ppm);
        break;
    case UCSI_PPM_OPCODE_GET_CURRENT_CAM:
        result_cci = handle_get_current_cam(ppm);
        break;
    case UCSI_PPM_OPCODE_GET_PDOS:
        result_cci = handle_get_pdos(ppm);
        break;
    case UCSI_PPM_OPCODE_GET_CABLE_PROPERTY:
        result_cci = handle_get_cable_property(ppm);
        break;
    case UCSI_PPM_OPCODE_GET_CONNECTOR_STATUS:
        result_cci = handle_get_connector_status(ppm);
        break;
    case UCSI_PPM_OPCODE_GET_ERROR_STATUS:
        result_cci = handle_get_error_status(ppm);
        break;
    case UCSI_PPM_OPCODE_SET_POWER_LEVEL:
        result_cci = handle_set_power_level(ppm);
        break;
    case UCSI_PPM_OPCODE_SET_SINK_PATH:
        result_cci = handle_set_sink_path(ppm);
        break;
    case UCSI_PPM_OPCODE_SET_PDOS:
        result_cci = handle_set_pdos(ppm);
        break;
    default:
        result_cci = handle_not_supported(ppm);
        break;
    }

    // A change the OPM has not read is announced with the completion: one the
    // handler raised (CONNECTOR_RESET tears the session down synchronously),
    // and one whose indicator this command wiped before the OPM had looked.
    if((uint32_t)ppm->connector_status_change & ppm->notification_mask) {
        result_cci |= ((uint32_t)UCSI_PPM_NUM_CONNECTORS & 0x7Fu) << UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT;
    }
    cci_store(ppm, result_cci | (cci_load(ppm) & UCSI_PPM_CCI_CONNECTOR_CHANGE_MASK));
    ppm->cmd_state = stays_idle ? UcsiPpmCmdStateIdle : UcsiPpmCmdStateWaitForAck;
    // A policy that lowers what we may draw binds from the command, not from
    // the next tick (docs/type-c.md §3).
    ucsi_ppm_tc_update_sink_limits(ppm);

    // The only trace of the OPM on this side, and rare enough for info.
    UCSI_LOG_I(
        ppm,
        "cmd 0x%02X -> cci %08lX%s%s%s",
        (unsigned)opcode,
        (unsigned long)result_cci,
        (result_cci & UCSI_PPM_CCI_ERROR) ? " error" : "",
        (result_cci & UCSI_PPM_CCI_NOT_SUPPORTED) ? " not-supported" : "",
        (result_cci & UCSI_PPM_CCI_RESET_COMPLETED) ? " reset-completed" : "");

    // Gated by Command Completed Notification Enable (UCSI 3.0 Table 6-9)
    // as it was before or after the command, so a command cannot silence its
    // own completion. Reset Completed is exempt: PPM_RESET clears the mask.
    if(result_cci != 0u && ppm->config.alert) {
        const bool reset_completed = (result_cci & UCSI_PPM_CCI_RESET_COMPLETED) != 0u;
        const uint32_t mask = notification_mask_before | ppm->notification_mask;
        const bool cmd_alert_enabled = (mask & UCSI_PPM_NOTIF_CMD_COMPLETED) != 0u;
        if(reset_completed || cmd_alert_enabled) {
            ppm->config.alert(ppm->config.hal_ctx);
        }
    }
}
