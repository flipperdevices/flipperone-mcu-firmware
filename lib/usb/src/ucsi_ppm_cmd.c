#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_pe.h"
#include "ucsi_ppm_tc.h"

#include <string.h>

#define TAG "UcsiCmd"

// --- Spec-derived constants ------------------------------------------------

// MESSAGE_IN response sizes per command (docs/ucsi-commands.md §7).
#define DATA_LEN_GET_CAPABILITY           16u
#define DATA_LEN_GET_CONNECTOR_CAPABILITY 4u
#define DATA_LEN_GET_CONNECTOR_STATUS     19u
#define DATA_LEN_GET_CABLE_PROPERTY       5u
#define DATA_LEN_GET_ERROR_STATUS         16u

// docs/policy-engine.md §9: a single PDO is 32 bits = 4 bytes; SPR allows up to 7 PDOs.
#define PDO_BYTES         4u
#define SPR_MAX_PDO_COUNT 7u

// GET_ERROR_STATUS layout (docs/ucsi-commands.md §7).
#define ERROR_STATUS_OFFSET_INFO           0u // 2 bytes
#define ERROR_STATUS_OFFSET_VENDOR         2u
#define ERROR_STATUS_VENDOR_RESERVED_BYTES 14u

// GET_CAPABILITY response field offsets (docs/ucsi-commands.md §7).
#define GET_CAP_OFF_BM_ATTRIBUTES   0u // 4 bytes
#define GET_CAP_OFF_NUM_CONNECTORS  4u // 7 bits + 1 reserved
#define GET_CAP_OFF_BM_OPTIONAL     5u // 3 bytes (24 bits)
#define GET_CAP_OFF_NUM_ALT_MODES   8u // 1 byte
#define GET_CAP_OFF_RESERVED        9u // 1 byte
#define GET_CAP_OFF_BCD_BC          10u // 2 bytes
#define GET_CAP_OFF_BCD_PD          12u // 2 bytes
#define GET_CAP_OFF_BCD_TYPEC       14u // 2 bytes
#define GET_CAP_NUM_CONNECTORS_MASK 0x7Fu // 7-bit field

// GET_CONNECTOR_CAPABILITY response bit positions (docs/ucsi-commands.md §7).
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

// SET_CCOM CC Operation Mode bits (docs/ucsi-commands.md §7).
#define SET_CCOM_RP_ONLY  (1u << 0)
#define SET_CCOM_RD_ONLY  (1u << 1)
#define SET_CCOM_DRP      (1u << 2)
#define SET_CCOM_DISABLED (1u << 3)

// SET_UOR / SET_PDR role bits (docs/ucsi-commands.md §7) — same layout,
// reused. Bits 0/1 are "initiate swap" and are mutually exclusive in SET_UOR.
#define ROLE_INITIATE_PRIMARY   (1u << 0) // swap to DFP (SET_UOR) / Source (SET_PDR)
#define ROLE_INITIATE_SECONDARY (1u << 1) // swap to UFP / Sink
#define ROLE_ACCEPT_SWAPS       (1u << 2)
#define ROLE_INITIATE_MASK      (ROLE_INITIATE_PRIMARY | ROLE_INITIATE_SECONDARY)

// CONTROL parameter bit offsets within the 64-bit CONTROL register
// (docs/ucsi-commands.md §7).
#define BIT_SET_CCOM_CC_MODE   23u
#define WIDTH_SET_CCOM_CC_MODE 4u

// Connector Number, shared by every connector-scoped command; each checks
// it, and SET_PDOS alone also accepts 0 (docs/ucsi-commands.md §2).
#define BIT_CONNECTOR_NUMBER   16u
#define WIDTH_CONNECTOR_NUMBER 7u

// CONNECTOR_RESET parameters (docs/ucsi-commands.md §7).
#define BIT_CONNECTOR_RESET_TYPE  23u
#define CONNECTOR_RESET_TYPE_DATA 1u

#define BIT_ROLE   23u // shared by SET_UOR / SET_PDR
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

// SET_POWER_LEVEL parameters (docs/ucsi-commands.md §7).
#define BIT_SET_POWER_LEVEL_SRC_OR_SINK     23u
#define BIT_SET_POWER_LEVEL_MAX_POWER       24u
#define WIDTH_SET_POWER_LEVEL_MAX_POWER     8u
#define BIT_SET_POWER_LEVEL_TYPEC_CURRENT   32u
#define WIDTH_SET_POWER_LEVEL_TYPEC_CURRENT 3u
#define BIT_SET_POWER_LEVEL_LSB_CONTROL     35u
#define BIT_SET_POWER_LEVEL_OP_CURRENT      36u
#define WIDTH_SET_POWER_LEVEL_OP_CURRENT   7u

// SET_SINK_PATH (docs/ucsi-commands.md §7).
#define BIT_SET_SINK_PATH_ENABLE 23u

// SET_PDOS (docs/ucsi-commands.md §7).
#define BIT_SET_PDOS_SOURCE                26u
#define BIT_SET_PDOS_NUM_PDOS              27u
#define WIDTH_SET_PDOS_NUM_PDOS            4u
#define BIT_SET_PDOS_DATA_INDEX            31u
#define WIDTH_SET_PDOS_DATA_INDEX          7u
#define BIT_SET_PDOS_END_OF_MESSAGE        38u
#define SET_POWER_LEVEL_OP_CURRENT_STEP_MA 50u

// --- byte / field helpers --------------------------------------------------

// Writes a little-endian uint16_t into dst[0..1].
static void write_le16(uint8_t* dst, uint16_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
}

// Writes a little-endian uint32_t into dst[0..3].
static void write_le32(uint8_t* dst, uint32_t v) {
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

// Reads a little-endian uint32_t from src[0..3].
static uint32_t read_le32(const uint8_t* src) {
    return ((uint32_t)src[0]) | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

// Extracts a `width`-bit field from CONTROL starting at bit `bit_offset`.
// UCSI command parameters (docs/ucsi-commands.md §7) are specified by their bit
// offset within the 64-bit CONTROL register; fields routinely straddle byte
// boundaries. The helper isolates that detail.
static uint32_t control_get_field(const UcsiPpm* ppm, uint8_t bit_offset, uint8_t width) {
    const uint8_t* ctrl = &ppm->regfile[UCSI_PPM_OFFSET_CONTROL];
    uint32_t v = 0;
    for(uint8_t i = 0; i < width; ++i) {
        const uint8_t bit = (uint8_t)(bit_offset + i);
        v |= (uint32_t)((ctrl[bit / 8u] >> (bit % 8u)) & 1u) << i;
    }
    return v;
}

// --- CCI helpers -----------------------------------------------------------

static void cci_store(UcsiPpm* ppm, uint32_t cci) {
    write_le32(&ppm->regfile[UCSI_PPM_OFFSET_CCI], cci);
}

static uint32_t cci_load(const UcsiPpm* ppm) {
    return read_le32(&ppm->regfile[UCSI_PPM_OFFSET_CCI]);
}

static uint32_t cci_with_data_length(uint32_t flags, uint8_t data_length) {
    return flags | ((uint32_t)data_length << UCSI_PPM_CCI_DATA_LENGTH_SHIFT);
}

// --- bmAttributes / bmOptionalFeatures packing -----------------------------
// UCSI 3.0 Table 6-14, Table 6-88.

#define BMATTR_DISABLED_STATE   (1u << 0)
#define BMATTR_BATTERY_CHARGING (1u << 1)
#define BMATTR_USB_PD           (1u << 2)
#define BMATTR_TYPEC_CURRENT    (1u << 6)
#define BMATTR_POWER_AC         (1u << 8)
#define BMATTR_POWER_OTHER      (1u << 10)
#define BMATTR_POWER_VBUS       (1u << 14)

#define BMOPT_SET_CCOM              (1u << 0)
#define BMOPT_SET_POWER_LEVEL       (1u << 1) // always 1 per spec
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
    uint32_t v = BMOPT_SET_POWER_LEVEL; // always set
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

// --- handlers --------------------------------------------------------------
// Each handler reads CONTROL bytes from regfile, writes any payload to
// MESSAGE_IN, and returns the CCI bits the dispatcher should write back.

static uint32_t fail_with_error(UcsiPpm* ppm, uint16_t error_bits);

static uint32_t handle_ppm_reset(UcsiPpm* ppm) {
    // docs/ucsi-commands.md §2: PPM_RESET is always valid; CCI shows Reset Completed,
    // and all other CCI bits MUST be 0. The bit clears on
    // the next command (not via ACK_CC_CI).
    const UcsiPpmCcOperationMode mode_before = ppm->current_cc_operation_mode;
    ucsi_ppm_cmd_reset_state(ppm);
    // The configured mode goes on CC at once while nobody is attached, as a
    // SET_CCOM would put it; an attached partner keeps it until the detach.
    if(ppm->current_cc_operation_mode != mode_before) {
        ucsi_ppm_tc_cc_mode_changed(ppm);
    }
    memset(&ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN], 0, UCSI_PPM_SIZE_MESSAGE_IN);
    memset(&ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_OUT], 0, UCSI_PPM_SIZE_MESSAGE_OUT);
    return UCSI_PPM_CCI_RESET_COMPLETED;
}

static uint32_t handle_get_capability(UcsiPpm* ppm) {
    // docs/ucsi-commands.md §7 — 16 bytes of layout.
    const UcsiPpmConfig* c = &ppm->config;
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];

    write_le32(&msg[GET_CAP_OFF_BM_ATTRIBUTES], pack_bm_attributes(c));
    msg[GET_CAP_OFF_NUM_CONNECTORS] = (uint8_t)(UCSI_PPM_NUM_CONNECTORS & GET_CAP_NUM_CONNECTORS_MASK);

    // bmOptionalFeatures is a 24-bit field; write 16 bits + 1 byte.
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
    // docs/ucsi-commands.md §7 — 4 bytes (32 bits) of layout.
    const UcsiPpmConfig* c = &ppm->config;
    uint32_t cap = 0;

    // Operation Mode (bits 0..7).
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
        break; // no Rp/Rd/DRP bit
    }
    if(c->connector_usb2_capable) cap |= CONN_CAP_OP_MODE_USB2;
    if(c->connector_usb3_capable) cap |= CONN_CAP_OP_MODE_USB3;

    // Provider/Consumer + swap flags (bits 8..13).
    const bool drp = (c->initial_cc_operation_mode == UcsiPpmCcModeDrp);
    const bool rp = drp || (c->initial_cc_operation_mode == UcsiPpmCcModeRpOnly);
    const bool rd = drp || (c->initial_cc_operation_mode == UcsiPpmCcModeRdOnly);
    if(rp) cap |= CONN_CAP_PROVIDER;
    if(rd) cap |= CONN_CAP_CONSUMER;
    if(drp) cap |= CONN_CAP_SWAP_TO_DFP | CONN_CAP_SWAP_TO_UFP | CONN_CAP_SWAP_TO_SRC | CONN_CAP_SWAP_TO_SNK;

    // Partner PD Revision (bits 27..28): the revision the contract runs at,
    // coded as in the PD header (1 = 2.0, 2 = 3.0), 0 without a contract.
    // The Linux driver re-reads this command after a connector change for
    // this field alone. Extended Operation Mode (14..21), Misc (22..25),
    // RCP (26) and Reserved (29..31) are zero: no USB4, no EPR.
    if(ucsi_ppm_pe_has_contract(ppm)) {
        cap |= ((uint32_t)ppm->prl_our_spec_rev & 0x3u) << CONN_CAP_PARTNER_PD_REV_SHIFT;
    }

    write_le32(&ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN], cap);
    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_CONNECTOR_CAPABILITY);
}

static uint32_t handle_set_notification_enable(UcsiPpm* ppm) {
    // docs/ucsi-commands.md §7: 17-bit Notification Enable bitmap at CONTROL bit 16.
    ppm->notification_mask = control_get_field(ppm, BIT_NOTIFICATION_MASK, WIDTH_NOTIFICATION_MASK);
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

static uint32_t handle_ack_cc_ci(UcsiPpm* ppm) {
    // docs/ucsi-commands.md §7: ACK_CC_CI clears the acknowledged indicators in CCI.
    // We honour both Command Completed Ack (bit 1) and Connector Change Ack
    // (bit 0). Anything else stays as-is.
    const uint8_t ack = ppm->regfile[UCSI_PPM_OFFSET_CONTROL + UCSI_PPM_ACK_CC_CI_BYTE];
    uint32_t cci = cci_load(ppm);

    if(ack & UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK) {
        // Error Information survives this ACK on purpose: the Linux ucsi
        // driver acknowledges a failed command first (ucsi_run_command) and
        // sends GET_ERROR_STATUS after, so clearing here would leave it
        // reading 0 every time. GET_ERROR_STATUS clears it instead.
        cci &=
            ~(UCSI_PPM_CCI_COMMAND_COMPLETED | UCSI_PPM_CCI_DATA_LENGTH_MASK | UCSI_PPM_CCI_NOT_SUPPORTED | UCSI_PPM_CCI_ERROR | UCSI_PPM_CCI_CANCEL_COMPLETED |
              UCSI_PPM_CCI_BUSY);
    }
    if(ack & UCSI_PPM_ACK_CC_CI_CONNECTOR_CHANGE_ACK) {
        cci &= ~UCSI_PPM_CCI_CONNECTOR_CHANGE_MASK;
    }
    return cci;
}

static uint32_t handle_cancel(UcsiPpm* ppm) {
    // docs/ucsi-commands.md §7. Every handler here completes synchronously, so the
    // Busy Indicator never shows and a CANCEL only ever arrives after the
    // command it meant to stop has finished: there is nothing to cancel. The
    // OPM still waits for the completion of the CANCEL itself — the Linux
    // ucsi driver blocks on Command Completed after sending one — so answer
    // it as a completed command with Cancel Completed set, rather than drop
    // it and leave the OPM hanging.
    (void)ppm;
    return UCSI_PPM_CCI_COMMAND_COMPLETED | UCSI_PPM_CCI_CANCEL_COMPLETED;
}

static uint32_t handle_not_supported(UcsiPpm* ppm) {
    (void)ppm;
    // Per Table 4-3 / docs/ucsi-commands.md §2: Not Supported is its own indicator,
    // distinct from Error. Both Command Completed and Not Supported are set.
    return UCSI_PPM_CCI_COMMAND_COMPLETED | UCSI_PPM_CCI_NOT_SUPPORTED;
}

// Records an error and returns the CCI that should be reported. Error
// Information describes the most recent failure, so a new one replaces
// what an OPM never came to read; GET_ERROR_STATUS hands it over and clears
// it (docs/ucsi-commands.md §3).
static uint32_t fail_with_error(UcsiPpm* ppm, uint16_t error_bits) {
    ppm->error_info = error_bits;
    return UCSI_PPM_CCI_COMMAND_COMPLETED | UCSI_PPM_CCI_ERROR;
}

static uint32_t handle_connector_reset(UcsiPpm* ppm) {
    // docs/ucsi-commands.md §7, UCSI 3.0 §6.5.3.
    const uint8_t connector = (uint8_t)control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER);
    if(connector != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }

    // Data Reset exits Alternate Modes and resets the USB data path with VBUS
    // kept up; mandatory for USB4 ports only, and we are not one. The spec's
    // answer for that case is the Not Supported indicator, connector untouched.
    if(control_get_field(ppm, BIT_CONNECTOR_RESET_TYPE, 1u) == CONNECTOR_RESET_TYPE_DATA) {
        return handle_not_supported(ppm);
    }

    // Hard Reset: "the connector shall go through a disconnect-connect
    // sequence" — Type-C ErrorRecovery, not a PD Hard Reset. The partner sees
    // CC open and detaches on its own.
    const bool attached = ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc ||
                          ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk;
    if(!attached) {
        // Nothing to disconnect; the connector is already between partners.
        // Success rather than an error: the OPM asked for a state we are in.
        UCSI_LOG_I(ppm, "connector reset with nothing attached, no-op");
        return UCSI_PPM_CCI_COMMAND_COMPLETED;
    }

    // Dead battery (§6.5.3): as a sink the partner's VBUS may be all that
    // powers us, and opening CC makes it take that away. Only the product
    // knows whether a battery or another input would carry us through.
    if(ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk && !ppm->config.has_alt_power(ppm->config.hal_ctx)) {
        UCSI_LOG_W(ppm, "connector reset refused: sink on partner VBUS with no other power");
        return fail_with_error(ppm, UCSI_PPM_ERR_DEAD_BATTERY);
    }

    ucsi_ppm_tc_connector_reset(ppm);
    // Completed means started (§6.5.3). The OPM follows the rest through the
    // Connect Change notifications: one for the detach the teardown just
    // raised, one for the re-attach when the partner comes back.
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

// GET_CURRENT_CAM Data: one byte per active Alternate Mode, 0xFF meaning the
// connector is in none (docs/ucsi-commands.md §7).
#define GET_CURRENT_CAM_NONE     0xFFu
#define DATA_LEN_GET_CURRENT_CAM 1u

static uint32_t handle_get_current_cam(UcsiPpm* ppm) {
    // Optional for a port without Alternate Modes, and Not Supported would be
    // a correct answer; the Linux ucsi driver sends it once it has registered
    // partner alternate modes and logs an error when refused. "Not in any
    // Alternate Mode" is just as true and costs nothing.
    //
    // TODO(v2): a real answer, one index per active mode out of the list
    // GET_ALTERNATE_MODES reports, once Alternate Modes exist in this library
    // (VDM Discover Identity/SVIDs/Modes, Enter_Mode — docs/policy-engine.md §9).
    // Until then there is no mode to be in, so this is not a stub but the
    // whole truth.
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
    // docs/ucsi-commands.md §7.
    const uint8_t cc_mode_bits = (uint8_t)control_get_field(ppm, BIT_SET_CCOM_CC_MODE, WIDTH_SET_CCOM_CC_MODE);

    if(cc_mode_bits == 0) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }

    // OPM provides a "subset of acceptable modes"; PPM picks the most capable.
    UcsiPpmCcOperationMode chosen;
    if(cc_mode_bits & SET_CCOM_DRP) {
        chosen = UcsiPpmCcModeDrp;
    } else if(cc_mode_bits & SET_CCOM_RP_ONLY) {
        chosen = UcsiPpmCcModeRpOnly;
    } else if(cc_mode_bits & SET_CCOM_RD_ONLY) {
        chosen = UcsiPpmCcModeRdOnly;
    } else { // SET_CCOM_DISABLED
        if(!ppm->config.supports_disabled_state) {
            return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
        }
        chosen = UcsiPpmCcModeDisabled;
    }
    const bool changed = chosen != ppm->current_cc_operation_mode;
    ppm->current_cc_operation_mode = chosen;
    // With nobody attached the new mode goes on CC now; with a partner it
    // waits for the detach (docs/ucsi-commands.md §7).
    if(changed) ucsi_ppm_tc_cc_mode_changed(ppm);
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

static uint32_t handle_set_uor(UcsiPpm* ppm) {
    if(control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER) != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    // docs/ucsi-commands.md §7.
    const uint8_t role = (uint8_t)control_get_field(ppm, BIT_ROLE, WIDTH_ROLE);

    // Initiate-DFP and Initiate-UFP are mutually exclusive (spec).
    if((role & ROLE_INITIATE_MASK) == ROLE_INITIATE_MASK) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }

    // accept-swap policy flag is always stored regardless of contract state.
    ppm->accept_dr_swap = (role & ROLE_ACCEPT_SWAPS) != 0u;

    if((role & ROLE_INITIATE_MASK) != 0u) {
        // Initiate a DR_Swap toward the requested role. Requires an active
        // PD contract — otherwise there's nothing to swap.
        const bool to_dfp = (role & ROLE_INITIATE_PRIMARY) != 0u;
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
    // docs/ucsi-commands.md §7.
    const uint8_t role = (uint8_t)control_get_field(ppm, BIT_ROLE, WIDTH_ROLE);

    if(role == 0u) {
        // Spec: "Все 0 — нелегально".
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }

    // Swap-to-Source and swap-to-Sink are mutually exclusive, as in SET_UOR.
    if((role & ROLE_INITIATE_MASK) == ROLE_INITIATE_MASK) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }

    ppm->accept_pr_swap = (role & ROLE_ACCEPT_SWAPS) != 0u;

    // Becoming the source takes the partner's VBUS away, and as a sink that
    // may be all that powers us (docs/integration.md §6): the same refusal
    // CONNECTOR_RESET makes, before the contract is even looked at.
    if((role & ROLE_INITIATE_PRIMARY) != 0u && ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk &&
       !ppm->config.has_alt_power(ppm->config.hal_ctx)) {
        UCSI_LOG_W(ppm, "set_pdr to source refused: sink on partner VBUS with no other power");
        return fail_with_error(ppm, UCSI_PPM_ERR_DEAD_BATTERY);
    }

    // Initiate a PR_Swap toward the requested role. Either needs an explicit
    // contract in the opposite role; PE refuses otherwise, and the spec wants
    // the command failed when there is no active connection to swap.
    if((role & ROLE_INITIATE_MASK) != 0u) {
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
    // docs/ucsi-commands.md §7.
    const bool partner_pdo = control_get_field(ppm, BIT_GET_PDOS_PARTNER, WIDTH_GET_PDOS_PARTNER) != 0u;
    const uint8_t pdo_offset = (uint8_t)control_get_field(ppm, BIT_GET_PDOS_OFFSET, WIDTH_GET_PDOS_OFFSET);
    const uint8_t num_pdos = (uint8_t)(control_get_field(ppm, BIT_GET_PDOS_NUM_MINUS_ONE,
                                                         WIDTH_GET_PDOS_NUM_MINUS_ONE) + 1u); // value+1, range 1..4
    const bool want_source = control_get_field(ppm, BIT_GET_PDOS_SOURCE, WIDTH_GET_PDOS_SOURCE) != 0u;
    // Source Capabilities Type (bits 35..36) and Range (bits 37..38) are
    // ignored: the lists are what they are.

    // The partner's lists are what the policy engine asked it for after the
    // contract, or evaluated as a sink (docs/policy-engine.md §5); until the
    // answer is in, and for a partner without the list, they are empty. With
    // no contract and no advertisement there is no PD partner to speak of.
    UcsiPpmPdoList partner_list = {0};
    const UcsiPpmPdoList* list;
    if(partner_pdo) {
        if(!ppm->pe_explicit_contract && ppm->pe_received_pdo_count == 0u) {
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

    // The PDOs there are, no more: the OPM counts them by Data Length, and
    // the Linux driver asks for the next four whenever four came back, so a
    // zero-padded answer would register zero PDOs as capabilities.
    const uint8_t available = pdo_offset < list->count ? (uint8_t)(list->count - pdo_offset) : 0u;
    const uint8_t returned = num_pdos < available ? num_pdos : available;
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];
    for(uint8_t i = 0; i < returned; ++i) {
        write_le32(&msg[(size_t)i * PDO_BYTES], list->pdos[pdo_offset + i]);
    }
    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, (uint8_t)(returned * PDO_BYTES));
}

// Writes a `width`-bit field at bit offset `bit_offset` into `buf`, LSB first.
// Symmetric counterpart to control_get_field; handles fields that straddle
// byte boundaries (GET_CONNECTOR_STATUS layout has plenty of those).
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

// PD with a contract, else the Type-C Current the port runs at: the partner's
// Rp as a sink, ours as a source (docs/ucsi-commands.md §7).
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

// Bit offsets within the GET_CONNECTOR_STATUS payload (docs/ucsi-commands.md §7).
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
    // docs/ucsi-commands.md §7. As a Sink the Operating Current is what we Request;
    // as a Source USB PD Max Power and Operating Current cap what we
    // advertise. USB Type-C Current is read but not applied: with a PD
    // contract in place Rp carries the SinkTx signal, not a current limit.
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
    if(!ucsi_ppm_pe_has_contract(ppm) || ppm->tc_role_is_src || ppm->pe_contract_pdo_index == 0u) {
        // No sink contract to renegotiate.
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    uint16_t request_ma = op_current_ma;
    if(op_current_ma == 0u) {
        // 0 = "PPM-decides" per spec — re-request the contract PDO's max.
        // Fixed-Supply PDO bits 9:0 = Maximum Current in 10 mA units.
        const uint32_t pdo = ppm->pe_received_pdos[ppm->pe_contract_pdo_index - 1u];
        request_ma = (uint16_t)((pdo & 0x3FFu) * 10u);
    }
    switch(ucsi_ppm_pe_request_renegotiate(ppm, request_ma)) {
    case UcsiPpmStatusOk:
        return UCSI_PPM_CCI_COMMAND_COMPLETED;
    case UcsiPpmStatusInvalidArg:
        return fail_with_error(ppm, UCSI_PPM_ERR_PPM_POLICY_CONFLICT);
    default:
        return fail_with_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
    }
}

// SET_SINK_PATH (docs/ucsi-commands.md §7). Whether the command exists at all is
// the product's call: without config.sink_path_set there is no switch to
// throw and the answer is Not Supported. With it, the path can only be
// switched while we are the one drawing, and only off when something else
// keeps us alive; anything else is Set Sink Path Rejected. The OPM asked
// for the change, so no Sink Path Status Change notification follows it.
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

// SET_PDOS (docs/ucsi-commands.md §7) replaces our own source or sink PDO list. The
// OPM may split the list over several commands: Data Index 0 opens a series,
// each chunk appends what MESSAGE_OUT holds, End of Message closes it, and
// only then is anything checked or applied. A chunk out of order fails and
// drops the series. The shape we insist on is what the rest of the stack
// assumes (docs/policy-engine.md §9): Fixed PDOs only, vSafe5V first, at most seven.
// Beyond that the product decides through config.pdos_accept.
static uint32_t handle_set_pdos(UcsiPpm* ppm) {
    // Connector 0 is the broadcast form the command defines; with one
    // connector it names the same port.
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
        // A new series, whatever an unfinished one had collected is gone.
        // Number of PDOs is only required here (later chunks may repeat it).
        ppm->set_pdos_stage.count = 0u;
        ppm->set_pdos_stage_total = total;
        ppm->set_pdos_stage_source = source;
        ppm->set_pdos_next_index = 0u;
        if(total == 0u || total > UCSI_PPM_MAX_PDOS) {
            return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
        }
    } else if(index + 1u == ppm->set_pdos_next_index && source == ppm->set_pdos_stage_source) {
        // The last chunk again, as the spec allows for a retry: it replaces
        // what it added the first time.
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
    for(uint8_t i = 0; i < list->count; ++i) {
        const bool fixed = ucsi_ppm_pdo_is_fixed(list->pdos[i]);
        if(!fixed || (i == 0u && ucsi_ppm_pdo_fixed_voltage_mv(list->pdos[0]) != 5000u)) {
            UCSI_LOG_W(
                ppm,
                "set_pdos pdo%u %08lX refused: %s",
                (unsigned)(i + 1u),
                (unsigned long)list->pdos[i],
                fixed ? "the first must be 5 V" : "not a fixed supply");
            return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
        }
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
        // The list is in place and serves the next negotiation; what failed
        // is telling the partner now.
        return fail_with_error(ppm, UCSI_PPM_ERR_CC_COMMUNICATION);
    }
    return UCSI_PPM_CCI_COMMAND_COMPLETED;
}

// GET_CABLE_PROPERTY answers (docs/ucsi-commands.md §7). We never talk to the cable
// plug (no SOP'), so what we report is the floor Type-C R2.0 guarantees for
// any cable without an e-marker: passive, VBUS carried, 3 A (§4.6.1), USB 2.0
// signalling (480 Mb/s), a Type-C plug at the far end. A cable that is more
// than that exists only through the e-marker we do not read.
#define CABLE_SPEED_EXPONENT_MBPS 2u // bits 1:0 of bmSpeedSupported
#define CABLE_SPEED_MANTISSA      480u // bits 15:2
#define CABLE_CURRENT_50MA_UNITS  60u // 3 A
#define CABLE_VBUS_IN_CABLE       (1u << 0)
#define CABLE_PLUG_END_TYPE_C     (2u << 3)

static uint32_t handle_get_cable_property(UcsiPpm* ppm) {
    const uint8_t connector = (uint8_t)control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER);
    if(connector != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    // No partner, no cable to describe.
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc && ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) {
        return fail_with_error(ppm, UCSI_PPM_ERR_INVALID_CMD_PARAMS);
    }
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];
    memset(msg, 0, DATA_LEN_GET_CABLE_PROPERTY);
    write_le16(&msg[0], (uint16_t)(CABLE_SPEED_EXPONENT_MBPS | (CABLE_SPEED_MANTISSA << 2)));
    msg[2] = CABLE_CURRENT_50MA_UNITS;
    // Byte 3: VBUSInCable, CableType (0 = passive), Directionality (0 =
    // fixed), Plug End Type, Mode Support (0), Cable PD Revision (0).
    msg[3] = (uint8_t)(CABLE_VBUS_IN_CABLE | CABLE_PLUG_END_TYPE_C);
    // Byte 4: Latency 0 (unknown), the rest reserved.
    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_CABLE_PROPERTY);
}

static uint32_t handle_get_connector_status(UcsiPpm* ppm) {
    if(control_get_field(ppm, BIT_CONNECTOR_NUMBER, WIDTH_CONNECTOR_NUMBER) != UCSI_PPM_NUM_CONNECTORS) {
        return fail_with_error(ppm, UCSI_PPM_ERR_NONEXISTENT_CONNECTOR);
    }
    // 19 bytes (152 bits) of packed layout per docs/ucsi-commands.md §7.
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];
    memset(msg, 0, DATA_LEN_GET_CONNECTOR_STATUS);

    // Connector Status Change bitmap — return current value and reset
    // (spec: "Сбрасывается при чтении GET_CONNECTOR_STATUS").
    write_field(msg, CONNSTAT_OFF_CHANGE_BITMAP, 16u, ppm->connector_status_change);
    ppm->connector_status_change = 0u;

    const bool is_attached = ppm->tc_state == (int)UcsiPpmTcStateAttachedSrc || ppm->tc_state == (int)UcsiPpmTcStateAttachedSnk;
    // The contract, an AMS in flight inside it or not (docs/ucsi-commands.md, Terms).
    const bool is_pd = ucsi_ppm_pe_has_contract(ppm);

    if(is_attached) {
        write_field(msg, CONNSTAT_OFF_POWER_OP_MODE, 3u, connstat_power_op_mode(ppm));
        write_field(msg, CONNSTAT_OFF_CONNECT_STATUS, 1u, 1u);
        write_field(msg, CONNSTAT_OFF_POWER_DIRECTION, 1u, ppm->tc_role_is_src ? 1u : 0u);

        // Partner Type (Table 6-43): 1 = DFP attached, 2 = UFP attached.
        // We're DFP when pe_data_role_is_dfp (modified independently by
        // DR_Swap from the power role) — partner is the opposite.
        const uint8_t partner_type = ppm->pe_data_role_is_dfp ? 2u : 1u;
        write_field(msg, CONNSTAT_OFF_PARTNER_TYPE, 3u, partner_type);
        // Partner Flags bit 0 = USB capability; we assume true once attached.
        write_field(msg, CONNSTAT_OFF_PARTNER_FLAGS, 1u, 1u);

        // Orientation: 0 = direct (CC1), 1 = flipped (CC2).
        if(ppm->tc_orientation == (int)UcsiPpmPhyCc2) {
            write_field(msg, CONNSTAT_OFF_ORIENTATION, 1u, 1u);
        }
        // Sink Path Status — 1 when consuming (sink-side attached) and the
        // OPM has not switched the path off with SET_SINK_PATH.
        if(!ppm->tc_role_is_src && ppm->sink_path_enabled) {
            write_field(msg, CONNSTAT_OFF_SINK_PATH_STATUS, 1u, 1u);
        }
    }

    if(is_pd) {
        write_field(msg, CONNSTAT_OFF_RDO, 32u, ppm->pe_contract_rdo);
        // The revision the contract runs at (protocol.md §7), as BCD: the
        // 2-bit Specification Revision code is one below the major number.
        write_field(msg, CONNSTAT_OFF_BCD_PD, 16u, (uint16_t)(((uint32_t)ppm->prl_our_spec_rev + 1u) << 8));
    }

    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_CONNECTOR_STATUS);
}

void ucsi_ppm_notify_connector_change(UcsiPpm* ppm, uint16_t change_bits) {
    // Accumulate — bitmap is part of port state and persists across the
    // notification mask filter (docs/ucsi-commands.md §4).
    ppm->connector_status_change |= change_bits;

    // The OPM hears of the change only if at least one of the raised bits is
    // enabled in the notification mask: UCSI Notification Enable (UCSI 3.0
    // Table 6-25) bits 1..15 map 1:1 to the Connector Status Change bitmap
    // bits (Table 6-44); bit 0 is Command Completed and unrelated to this
    // path. Unheard, the change leaves CCI alone too: an OPM that has just
    // sent PPM_RESET expects a CCI with nothing but its Reset Completed.
    const uint32_t alert_gate = (uint32_t)change_bits & ppm->notification_mask;
    if(alert_gate == 0u) {
        return;
    }
    // Stamp our connector number (1) into CCI.Connector Change Indicator,
    // preserving all other CCI bits (e.g., Command Completed in flight).
    uint32_t cci = cci_load(ppm);
    cci = (cci & ~UCSI_PPM_CCI_CONNECTOR_CHANGE_MASK) | (((uint32_t)UCSI_PPM_NUM_CONNECTORS & 0x7Fu) << UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT);
    cci_store(ppm, cci);
    if(ppm->config.alert) {
        ppm->config.alert(ppm->config.hal_ctx);
    }
}

static uint32_t handle_get_error_status(UcsiPpm* ppm) {
    // docs/ucsi-commands.md §7. 16 bytes total: 2 bytes Error Information + 14 bytes
    // vendor-defined (0 in v1).
    uint8_t* msg = &ppm->regfile[UCSI_PPM_OFFSET_MESSAGE_IN];
    write_le16(&msg[ERROR_STATUS_OFFSET_INFO], ppm->error_info);
    memset(&msg[ERROR_STATUS_OFFSET_VENDOR], 0, ERROR_STATUS_VENDOR_RESERVED_BYTES);
    // Read once: the OPM now has the reason, and the next failure must not
    // be reported mixed with this one.
    ppm->error_info = 0u;
    return cci_with_data_length(UCSI_PPM_CCI_COMMAND_COMPLETED, DATA_LEN_GET_ERROR_STATUS);
}

// --- entry points ----------------------------------------------------------

void ucsi_ppm_cmd_reset_state(UcsiPpm* ppm) {
    ppm->cmd_state = UcsiPpmCmdStateIdle;
    ppm->notification_mask = 0u;
    ppm->current_cc_operation_mode = ppm->config.initial_cc_operation_mode;
    // Defaults documented in docs/ucsi-commands.md §7 PPM_RESET: accept swaps,
    // the sink path on (through the product hook if the OPM had it off),
    // the product's own PDO lists, no SET_PDOS series open.
    ppm->accept_dr_swap = true;
    ppm->accept_pr_swap = true;
    ucsi_ppm_cmd_sink_path_restore(ppm);
    ppm->config.source_caps = ppm->product_source_caps;
    ppm->config.sink_caps = ppm->product_sink_caps;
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

    // ACK_CC_CI is special: it consumes CCI bits rather than producing them,
    // and is allowed in *any* state. The Connector Change Acknowledge in
    // particular arrives without a preceding UCSI command (it acks an async
    // event raised by L3 via ucsi_ppm_notify_connector_change).
    if(opcode == UCSI_PPM_OPCODE_ACK_CC_CI) {
        // Table 4-3 bit 29: the PPM reports completion of ACK_CC_CI itself
        // through the Acknowledge Command Indicator, which stays set until
        // the next command clears CCI. An OPM that waits on a notification
        // rather than polling blocks here until it sees the bit — Linux
        // ucsi_sync_control_common does exactly that for every ACK.
        const uint32_t new_cci = handle_ack_cc_ci(ppm) | UCSI_PPM_CCI_ACK_COMMAND;
        cci_store(ppm, new_cci);
        // Drop back to Idle once every *acknowledged* indicator is gone and
        // we were waiting on a command response (otherwise we were already
        // Idle). The indicator raised just above does not keep us waiting.
        if(ppm->cmd_state == UcsiPpmCmdStateWaitForAck && (new_cci & ~UCSI_PPM_CCI_ACK_COMMAND) == 0u) {
            ppm->cmd_state = UcsiPpmCmdStateIdle;
        }
        // Deliberately ungated: Table 6-25 bit 0 enables *Command Completed*
        // notifications (CCI bit 31), and this is a different indicator. It
        // must also survive an OPM turning notifications off, since the ACK
        // that confirms the disabling command is itself sent this way.
        if(ppm->config.alert) {
            ppm->config.alert(ppm->config.hal_ctx);
        }
        return;
    }

    // For every other command, clear CCI before running the handler (the spec
    // says PPM clears stale indicators on next command — see docs/ucsi-commands.md §2
    // note about Reset Completed Indicator).
    cci_store(ppm, 0u);

    uint32_t result_cci;
    bool stays_idle = false;
    switch(opcode) {
    case UCSI_PPM_OPCODE_PPM_RESET:
        result_cci = handle_ppm_reset(ppm);
        // PPM_RESET completes back to Idle; OPM sees Reset Completed and
        // clears it implicitly by sending the next command.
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

    // A handler may raise a connector change on its way — CONNECTOR_RESET
    // tears the session down synchronously — and the indicator it set in CCI
    // must not be lost under the command's own result.
    cci_store(ppm, result_cci | (cci_load(ppm) & UCSI_PPM_CCI_CONNECTOR_CHANGE_MASK));
    ppm->cmd_state = stays_idle ? UcsiPpmCmdStateIdle : UcsiPpmCmdStateWaitForAck;

    // One line per command is the only trace of the OPM on this side. Rare
    // enough to keep at info: the host sends a handful at init and then only
    // reacts to notifications.
    UCSI_LOG_I(
        ppm,
        "cmd 0x%02X -> cci %08lX%s%s%s",
        (unsigned)opcode,
        (unsigned long)result_cci,
        (result_cci & UCSI_PPM_CCI_ERROR) ? " error" : "",
        (result_cci & UCSI_PPM_CCI_NOT_SUPPORTED) ? " not-supported" : "",
        (result_cci & UCSI_PPM_CCI_RESET_COMPLETED) ? " reset-completed" : "");

    // OPM alert: gated by SET_NOTIFICATION_ENABLE bit 0 (Command Completed
    // Notification Enable, UCSI 3.0 Table 6-25). Reset Completed is
    // exempt — PPM_RESET clears notification_mask back to 0, so without
    // this carve-out OPM would never see the reset acknowledged.
    //
    // The mask is taken from both before and after the handler ran, because
    // SET_NOTIFICATION_ENABLE changes it: a command must never be able to
    // silence its own completion, or an OPM that waits for the notification
    // hangs on the very command that flipped the mask.
    if(result_cci != 0u && ppm->config.alert) {
        const bool reset_completed = (result_cci & UCSI_PPM_CCI_RESET_COMPLETED) != 0u;
        const uint32_t mask = notification_mask_before | ppm->notification_mask;
        const bool cmd_alert_enabled = (mask & UCSI_PPM_NOTIF_CMD_COMPLETED) != 0u;
        if(reset_completed || cmd_alert_enabled) {
            ppm->config.alert(ppm->config.hal_ctx);
        }
    }
}
