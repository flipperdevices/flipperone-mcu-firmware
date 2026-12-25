#include "ucsi_ppm_phy.h"

#include "drivers/fusb302/fusb302_reg.h"

#include <stdio.h>

#define TAG "UcsiPhy"

// Bandgap, receiver and references, measure block, oscillator.
#define PHY_POWER_ALL_ON 0x0Fu

#define HOST_CUR_NONE        0x0u
#define HOST_CUR_USB_DEFAULT 0x1u // 80 µA
#define HOST_CUR_1A5         0x2u // 180 µA
#define HOST_CUR_3A          0x3u // 330 µA

#define CONTROL2_MODE_DRP 0x1u
#define CONTROL2_MODE_SNK 0x2u
#define CONTROL2_MODE_SRC 0x3u

// SWITCHES1.SPEC_REV, the revision in the chip's own GoodCRC headers. The
// datasheet encoding stops at R2.0 (10b and 11b are Do Not Use). Do not set
// the negotiated R3.0 here: 10b, measured on a PD analyser, made the chip stop
// acknowledging whole message types (Get_Source_Cap_Extended, Vendor_Defined;
// types up to 0x0D were still acknowledged), and the partner Soft_Reset in a
// loop. Certified partners also put R2.0 in their GoodCRC while sending R3.0
// (docs/protocol.md §2).
#define SWITCHES1_SPEC_REV_R2_0 0x1u

static UcsiPpmStatus phy_read_reg(UcsiPpm* ppm, uint8_t reg, uint8_t* out_value) {
    const uint8_t addr = ppm->config.fusb302_i2c_addr;
    if(ppm->config.i2c_write_read) {
        return ppm->config.i2c_write_read(ppm->config.hal_ctx, addr, &reg, 1, out_value, 1);
    }
    UcsiPpmStatus s = ppm->config.i2c_write(ppm->config.hal_ctx, addr, &reg, 1);
    if(s != UcsiPpmStatusOk) return s;
    return ppm->config.i2c_read(ppm->config.hal_ctx, addr, out_value, 1);
}

// Datasheet reset value: HOST_CUR=01b, INT_MASK=1.
#define CONTROL0_RESET_VALUE 0x24u

static UcsiPpmStatus phy_write_reg(UcsiPpm* ppm, uint8_t reg, uint8_t value) {
    const uint8_t buf[2] = {reg, value};
    const UcsiPpmStatus s = ppm->config.i2c_write(ppm->config.hal_ctx, ppm->config.fusb302_i2c_addr, buf, 2);
    if(s != UcsiPpmStatusOk) {
        return s;
    }
    // Either reset empties the FIFOs; only SW_RES puts CONTROL0 back to its
    // reset value. Resetting the shadow on PD_RESET too would rewrite INT_MASK
    // with the next flush and leave INT_N silent.
    if(reg == Fusb302RegControl0) {
        ppm->phy_control0 = (uint8_t)(value & ~(FUSB302_CONTROL0_TX_START | FUSB302_CONTROL0_TX_FLUSH));
    } else if(reg == Fusb302RegReset) {
        if(value & FUSB302_RESET_SW_RES) {
            ppm->phy_control0 = CONTROL0_RESET_VALUE;
        }
        ppm->phy_tx_staged = false;
        ppm->phy_rx_nonempty_hint = false;
        ppm->phy_unread = false;
        ppm->phy_block_lost = false;
        ppm->phy_rx_flush_owed = false;
        ppm->phy_toggle_result_pending = false;
    }
    return UcsiPpmStatusOk;
}

// One burst read: consecutive registers, or n bytes from FIFOS, which does
// not auto-increment.
static UcsiPpmStatus phy_read_regs(UcsiPpm* ppm, uint8_t reg, uint8_t* out, size_t n) {
    const uint8_t addr = ppm->config.fusb302_i2c_addr;
    if(ppm->config.i2c_write_read) {
        return ppm->config.i2c_write_read(ppm->config.hal_ctx, addr, &reg, 1, out, n);
    }
    UcsiPpmStatus s = ppm->config.i2c_write(ppm->config.hal_ctx, addr, &reg, 1);
    if(s != UcsiPpmStatusOk) return UcsiPpmStatusBusy; // nothing read
    return ppm->config.i2c_read(ppm->config.hal_ctx, addr, out, n);
}

static UcsiPpmStatus phy_rmw_reg(UcsiPpm* ppm, uint8_t reg, uint8_t mask, uint8_t value) {
    uint8_t cur;
    UcsiPpmStatus s = phy_read_reg(ppm, reg, &cur);
    if(s != UcsiPpmStatusOk) return s;
    const uint8_t next = (uint8_t)((cur & ~mask) | (value & mask));
    return phy_write_reg(ppm, reg, next);
}

// Interrupt masks, docs/protocol.md §2; a set bit masks. I_CRC_CHK is open
// because the chip raises no I_GCRCSENT for the frame it does not acknowledge
// (PRL_HW_GOODCRC_SKIPPED_MSG_TYPE in ucsi_ppm_prl.c), and the software
// GoodCRC for it is due within tReceive.
#define DEFAULT_MASK_VAL (FUSB302_MASK_M_WAKE | FUSB302_MASK_M_ALERT | FUSB302_MASK_M_ACTIVITY)

#define DEFAULT_MASKA_VAL (FUSB302_MASKA_M_SOFTRST | FUSB302_MASKA_M_SOFTFAIL | FUSB302_MASKA_M_OCP_TEMP)

#define DEFAULT_MASKB_VAL 0x00u

static uint8_t mode_to_field(UcsiPpmPhyToggleMode mode) {
    switch(mode) {
    case UcsiPpmPhyToggleModeSrc:
        return CONTROL2_MODE_SRC;
    case UcsiPpmPhyToggleModeSnk:
        return CONTROL2_MODE_SNK;
    case UcsiPpmPhyToggleModeDrp:
    default:
        return CONTROL2_MODE_DRP;
    }
}

static uint8_t rp_current_to_field(UcsiPpmRpCurrent c) {
    switch(c) {
    case UcsiPpmRpCurrent1A5:
        return HOST_CUR_1A5;
    case UcsiPpmRpCurrent3A:
        return HOST_CUR_3A;
    case UcsiPpmRpCurrentUsbDefault:
    default:
        return HOST_CUR_USB_DEFAULT;
    }
}

// MEASURE.MDAC threshold is (code + 1) * MDAC_LSB_MV, not code * LSB
// (datasheet Table 20: 00_0000 is 42 mV). With MEAS_VBUS the chip divides
// VBUS by MDAC_VBUS_DIVISOR.
#define MDAC_LSB_MV       42u
#define MDAC_VBUS_DIVISOR 10u
#define MDAC_VBUS_STEP_MV (MDAC_LSB_MV * MDAC_VBUS_DIVISOR)
#define MDAC_FIELD_MASK   0x3Fu

UcsiPpmStatus ucsi_ppm_phy_sw_reset(UcsiPpm* ppm) {
    return phy_write_reg(ppm, Fusb302RegReset, FUSB302_RESET_SW_RES);
}

UcsiPpmStatus ucsi_ppm_phy_pd_reset(UcsiPpm* ppm) {
    return phy_write_reg(ppm, Fusb302RegReset, FUSB302_RESET_PD_RESET);
}

UcsiPpmStatus ucsi_ppm_phy_init(UcsiPpm* ppm) {
    UcsiPpmStatus s;

    s = ucsi_ppm_phy_sw_reset(ppm);
    if(s != UcsiPpmStatusOk) return s;

    // HOST_CUR is back at its reset value, whatever Rp was written.
    ppm->cmp_host_cur_valid = false;

    s = phy_write_reg(ppm, Fusb302RegPower, PHY_POWER_ALL_ON);
    if(s != UcsiPpmStatusOk) return s;

    s = phy_write_reg(ppm, Fusb302RegMask, DEFAULT_MASK_VAL);
    if(s != UcsiPpmStatusOk) return s;
    s = phy_write_reg(ppm, Fusb302RegMaskA, DEFAULT_MASKA_VAL);
    if(s != UcsiPpmStatusOk) return s;
    s = phy_write_reg(ppm, Fusb302RegMaskB, DEFAULT_MASKB_VAL);
    if(s != UcsiPpmStatusOk) return s;

    // SW_RES leaves INT_MASK set: INT_N stays silent until this.
    s = phy_rmw_reg(ppm, Fusb302RegControl0, FUSB302_CONTROL0_INT_MASK, 0u);
    if(s != UcsiPpmStatusOk) return s;

    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_deinit(UcsiPpm* ppm) {
    (void)phy_write_reg(ppm, Fusb302RegSwitches0, 0x00u);
    (void)phy_write_reg(ppm, Fusb302RegSwitches1, 0x00u);
    (void)phy_write_reg(ppm, Fusb302RegControl2, 0x00u);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_start_toggle(UcsiPpm* ppm, UcsiPpmPhyToggleMode mode) {
    ppm->phy_toggle_result_pending = false;
    // The toggle starts on the 0 to 1 edge of TOGGLE. After a settled toggle
    // TOGGLE is still 1, and writing 1 again would never restart it.
    UcsiPpmStatus s = phy_write_reg(ppm, Fusb302RegControl2, 0u);
    if(s != UcsiPpmStatusOk) return s;
    const uint8_t val = (uint8_t)(FUSB302_CONTROL2_TOGGLE | ((mode_to_field(mode) & 0x3u) << FUSB302_CONTROL2_MODE_SHIFT) | FUSB302_CONTROL2_TOG_RD_ONLY |
                                  FUSB302_CONTROL2_TOG_SAVE_PWR);
    return phy_write_reg(ppm, Fusb302RegControl2, val);
}

UcsiPpmStatus ucsi_ppm_phy_stop_toggle(UcsiPpm* ppm) {
    return phy_rmw_reg(ppm, Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE, 0u);
}

UcsiPpmStatus ucsi_ppm_phy_read_toggle_result(UcsiPpm* ppm, UcsiPpmPhyTogss* out) {
    uint8_t status1a;
    UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegStatus1A, &status1a);
    if(s != UcsiPpmStatusOk) return s;
    // TOGSS, bits 5:3.
    *out = (uint8_t)((status1a >> 3) & 0x07u);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_lock_polarity(UcsiPpm* ppm, UcsiPpmPhyCc cc) {
    // Of SWITCHES0 only MEAS_CC*: the Rp and Rd bits belong to the
    // termination setters.
    uint8_t sw0;
    UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegSwitches0, &sw0);
    if(s != UcsiPpmStatusOk) return s;
    sw0 = (uint8_t)(sw0 & ~(FUSB302_SWITCHES0_MEAS_CC1 | FUSB302_SWITCHES0_MEAS_CC2));
    if(cc == UcsiPpmPhyCc1) {
        sw0 |= FUSB302_SWITCHES0_MEAS_CC1;
    }
    if(cc == UcsiPpmPhyCc2) {
        sw0 |= FUSB302_SWITCHES0_MEAS_CC2;
    }
    s = phy_write_reg(ppm, Fusb302RegSwitches0, sw0);
    if(s != UcsiPpmStatusOk) return s;

    uint8_t sw1;
    s = phy_read_reg(ppm, Fusb302RegSwitches1, &sw1);
    if(s != UcsiPpmStatusOk) return s;
    sw1 = (uint8_t)(sw1 & ~(FUSB302_SWITCHES1_TX_CC1 | FUSB302_SWITCHES1_TX_CC2));
    if(cc == UcsiPpmPhyCc1) {
        sw1 |= FUSB302_SWITCHES1_TX_CC1;
    }
    if(cc == UcsiPpmPhyCc2) {
        sw1 |= FUSB302_SWITCHES1_TX_CC2;
    }
    return phy_write_reg(ppm, Fusb302RegSwitches1, sw1);
}

static uint8_t rp_current_to_mdac(UcsiPpmRpCurrent c);

UcsiPpmStatus ucsi_ppm_phy_set_host_cur(UcsiPpm* ppm, UcsiPpmRpCurrent current) {
    const uint8_t v = (uint8_t)((rp_current_to_field(current) & 0x3u) << FUSB302_CONTROL0_HOST_CUR_SHIFT);
    return phy_rmw_reg(ppm, Fusb302RegControl0, FUSB302_CONTROL0_HOST_CUR_MASK, v);
}

UcsiPpmStatus ucsi_ppm_phy_set_cc_threshold(UcsiPpm* ppm, UcsiPpmRpCurrent current) {
    // Rp and the detach threshold are one setting (docs/protocol.md §2): a
    // threshold left from a lower Rp declares a detach on a partner that is
    // still there. MEAS_VBUS stays 0, so the comparator watches MEAS_CC*.
    return phy_write_reg(ppm, Fusb302RegMeasure, (uint8_t)(rp_current_to_mdac(current) & MDAC_FIELD_MASK));
}

UcsiPpmStatus ucsi_ppm_phy_read_vbusok(UcsiPpm* ppm, bool* out_vbus_ok) {
    if(!out_vbus_ok) return UcsiPpmStatusInvalidArg;
    uint8_t status0;
    UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegStatus0, &status0);
    if(s != UcsiPpmStatusOk) return s;
    *out_vbus_ok = (status0 & (1u << 7)) != 0u; // VBUSOK
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_set_source_termination(UcsiPpm* ppm, UcsiPpmPhyCc cc, bool rp_on_both) {
    // The toggle FSM does not keep PU_EN after I_TOGDONE: without this write
    // CC floats and BC_LVL reads vNoRd within a few ms of attach. The RMW
    // keeps the VCONN bits.
    const uint8_t sw0_mask = (uint8_t)((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 6) | (1u << 7));
    uint8_t sw0_value = 0u;
    if(cc == UcsiPpmPhyCc1) {
        sw0_value |= (1u << 2) | (1u << 6); // MEAS_CC1, PU_EN1
    } else if(cc == UcsiPpmPhyCc2) {
        sw0_value |= (1u << 3) | (1u << 7); // MEAS_CC2, PU_EN2
    }
    if(rp_on_both) {
        sw0_value |= (1u << 6) | (1u << 7); // PU_EN1, PU_EN2
    }
    UcsiPpmStatus s = phy_rmw_reg(ppm, Fusb302RegSwitches0, sw0_mask, sw0_value);
    if(s != UcsiPpmStatusOk) return s;

    // Without TX_CC* the chip NACKs every write to FIFOS. SW_RES clears it,
    // so it is set here with the termination.
    const uint8_t sw1_mask = (uint8_t)((1u << 0) | (1u << 1));
    uint8_t sw1_value = 0u;
    if(cc == UcsiPpmPhyCc1) sw1_value |= (1u << 0); // TX_CC1
    if(cc == UcsiPpmPhyCc2) sw1_value |= (1u << 1); // TX_CC2
    return phy_rmw_reg(ppm, Fusb302RegSwitches1, sw1_mask, sw1_value);
}

UcsiPpmStatus ucsi_ppm_phy_set_sink_termination(UcsiPpm* ppm, UcsiPpmPhyCc cc) {
    // RMW keeps the VCONN bits. TX_CC* in SWITCHES1 stays as
    // ucsi_ppm_phy_lock_polarity or the source termination left it.
    const uint8_t sw0_mask = (uint8_t)((1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 6) | (1u << 7));
    uint8_t sw0_value = (uint8_t)((1u << 0) | (1u << 1)); // PDWN1, PDWN2
    if(cc == UcsiPpmPhyCc1) {
        sw0_value |= (1u << 2); // MEAS_CC1
    } else if(cc == UcsiPpmPhyCc2) {
        sw0_value |= (1u << 3); // MEAS_CC2
    }
    return phy_rmw_reg(ppm, Fusb302RegSwitches0, sw0_mask, sw0_value);
}

UcsiPpmStatus ucsi_ppm_phy_open_terminations(UcsiPpm* ppm) {
    return phy_write_reg(ppm, Fusb302RegSwitches0, 0x00u);
}

UcsiPpmStatus ucsi_ppm_phy_set_msg_header_bits(UcsiPpm* ppm, bool power_role_src, bool data_role_dfp) {
    // DATAROLE bit 4, SPECREV bits 6:5, POWERROLE bit 7; AUTO_CRC untouched.
    const uint8_t mask = (uint8_t)((1u << 4) | (3u << 5) | (1u << 7));
    const uint8_t value = (uint8_t)(((data_role_dfp ? 1u : 0u) << 4) | (SWITCHES1_SPEC_REV_R2_0 << 5) | ((power_role_src ? 1u : 0u) << 7));
    return phy_rmw_reg(ppm, Fusb302RegSwitches1, mask, value);
}

UcsiPpmStatus ucsi_ppm_phy_check_msg_header_bits(UcsiPpm* ppm, bool power_role_src, bool data_role_dfp) {
    uint8_t sw1;
    const UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegSwitches1, &sw1);
    if(s != UcsiPpmStatusOk) {
        return s;
    }
    const bool src = (sw1 & (1u << 7)) != 0u;
    const bool dfp = (sw1 & (1u << 4)) != 0u;
    return src == power_role_src && dfp == data_role_dfp ? UcsiPpmStatusOk : UcsiPpmStatusHalError;
}

UcsiPpmStatus ucsi_ppm_phy_enable_pd(UcsiPpm* ppm, uint8_t n_retries) {
    // The receiver is off while the toggle runs and stays off until the last
    // write below, so every FIFO flush goes first: a flush during a reception
    // leaves the frame without its SOP token, read back as garbage though the
    // chip acknowledged it (docs/protocol.md §2).
    UcsiPpmStatus s = ucsi_ppm_phy_pd_reset(ppm);
    if(s != UcsiPpmStatusOk) return s;

    (void)ucsi_ppm_phy_flush_rx(ppm);
    (void)ucsi_ppm_phy_flush_tx(ppm);

    s = phy_rmw_reg(
        ppm,
        Fusb302RegSwitches1,
        (uint8_t)(FUSB302_SWITCHES1_AUTO_CRC | FUSB302_SWITCHES1_SPEC_REV_MASK),
        (uint8_t)(FUSB302_SWITCHES1_AUTO_CRC | (SWITCHES1_SPEC_REV_R2_0 << FUSB302_SWITCHES1_SPEC_REV_SHIFT)));
    if(s != UcsiPpmStatusOk) return s;

    // The chip's Soft_Reset and Hard Reset automation stays off: the PE
    // decides when a reset is due (docs/protocol.md §1).
    if(n_retries > 3u) n_retries = 3u;
    const uint8_t mask =
        (uint8_t)(FUSB302_CONTROL3_AUTO_RETRY | FUSB302_CONTROL3_N_RETRIES_MASK | FUSB302_CONTROL3_AUTO_SOFTRESET | FUSB302_CONTROL3_AUTO_HARDRESET);
    const uint8_t val = (uint8_t)(FUSB302_CONTROL3_AUTO_RETRY | ((uint32_t)n_retries << FUSB302_CONTROL3_N_RETRIES_SHIFT));
    s = phy_rmw_reg(ppm, Fusb302RegControl3, mask, val);
    if(s != UcsiPpmStatusOk) {
        return s;
    }

    // TOGGLE=0 arms PD receive; from here every frame is acknowledged and
    // read whole.
    return phy_rmw_reg(ppm, Fusb302RegControl2, FUSB302_CONTROL2_TOGGLE, 0u);
}

UcsiPpmStatus ucsi_ppm_phy_set_retries(UcsiPpm* ppm, uint8_t n_retries) {
    if(n_retries > 3u) n_retries = 3u;
    return phy_rmw_reg(ppm, Fusb302RegControl3, FUSB302_CONTROL3_N_RETRIES_MASK, (uint8_t)((uint32_t)n_retries << FUSB302_CONTROL3_N_RETRIES_SHIFT));
}

void ucsi_ppm_phy_log_config(UcsiPpm* ppm, const char* when) {
    if(ppm->config.log == NULL || (ppm->config.log_enabled != NULL && !ppm->config.log_enabled(ppm->config.hal_ctx, UcsiPpmLogLevelInfo))) {
        return;
    }
    // Not contiguous, so read one by one.
    static const uint8_t regs[] = {
        Fusb302RegSwitches0,
        Fusb302RegSwitches1,
        Fusb302RegControl2,
        Fusb302RegControl3,
        Fusb302RegPower,
    };
    uint8_t v[sizeof(regs)] = {0};
    for(size_t i = 0; i < sizeof(regs); ++i) {
        if(phy_read_reg(ppm, regs[i], &v[i]) != UcsiPpmStatusOk) v[i] = 0xFFu;
    }
    UCSI_LOG_I(
        ppm,
        "%s: sw0=%02X sw1=%02X ctl2=%02X ctl3=%02X pwr=%02X",
        when,
        (unsigned)v[0],
        (unsigned)v[1],
        (unsigned)v[2],
        (unsigned)v[3],
        (unsigned)v[4]);
}

UcsiPpmStatus ucsi_ppm_phy_disable_pd(UcsiPpm* ppm) {
    return phy_rmw_reg(ppm, Fusb302RegSwitches1, FUSB302_SWITCHES1_AUTO_CRC, 0u);
}

UcsiPpmStatus ucsi_ppm_phy_send_hard_reset(UcsiPpm* ppm) {
    // CONTROL3.SEND_HARD_RESET, self-clearing.
    return phy_rmw_reg(ppm, Fusb302RegControl3, 1u << 6, 1u << 6);
}

UcsiPpmStatus ucsi_ppm_phy_flush_tx(UcsiPpm* ppm) {
    // Written over the shadow rather than read back first: one transaction.
    ppm->phy_tx_staged = false;
    return phy_write_reg(ppm, Fusb302RegControl0, (uint8_t)(ppm->phy_control0 | FUSB302_CONTROL0_TX_FLUSH));
}

UcsiPpmStatus ucsi_ppm_phy_tx_start(UcsiPpm* ppm) {
    ppm->phy_tx_staged = false;
    return phy_write_reg(ppm, Fusb302RegControl0, (uint8_t)(ppm->phy_control0 | FUSB302_CONTROL0_TX_START));
}

UcsiPpmStatus ucsi_ppm_phy_flush_rx(UcsiPpm* ppm) {
    // CONTROL1.RX_FLUSH, self-clearing.
    const UcsiPpmStatus s = phy_rmw_reg(ppm, Fusb302RegControl1, 1u << 2, 1u << 2);
    if(s == UcsiPpmStatusOk) {
        ppm->phy_rx_nonempty_hint = false;
    }
    ppm->phy_rx_flush_owed = s != UcsiPpmStatusOk;
    ppm->phy_unread = ppm->phy_rx_flush_owed;
    if(ppm->phy_unread) {
        (void)__atomic_fetch_or(&ppm->pending_flags, UCSI_PPM_PENDING_PHY_IRQ, __ATOMIC_SEQ_CST);
    }
    return s;
}

// PACKSYM's low 5 bits: the number of payload bytes that follow.
#define PACKSYM_LEN_MASK 0x1Fu

// Message Header Number of Data Objects (PD R3.2 §6.2.2).
#define MSG_HDR_NUM_OBJ_SHIFT 12u
#define MSG_HDR_NUM_OBJ_MASK  (0x07u << MSG_HDR_NUM_OBJ_SHIFT)

// FUSB302 datasheet Table 41.
static void emit_sop_tokens(uint8_t* buf, UcsiPpmPhySopType sop_type) {
    switch(sop_type) {
    case UcsiPpmPhySopTypeSop:
        buf[0] = FUSB302_TX_TOKEN_SYNC1;
        buf[1] = FUSB302_TX_TOKEN_SYNC1;
        buf[2] = FUSB302_TX_TOKEN_SYNC1;
        buf[3] = FUSB302_TX_TOKEN_SYNC2;
        break;
    case UcsiPpmPhySopTypeSopPrime:
        buf[0] = FUSB302_TX_TOKEN_SYNC1;
        buf[1] = FUSB302_TX_TOKEN_SYNC1;
        buf[2] = FUSB302_TX_TOKEN_SYNC3;
        buf[3] = FUSB302_TX_TOKEN_SYNC3;
        break;
    case UcsiPpmPhySopTypeSopDoublePrime:
    default:
        buf[0] = FUSB302_TX_TOKEN_SYNC1;
        buf[1] = FUSB302_TX_TOKEN_SYNC3;
        buf[2] = FUSB302_TX_TOKEN_SYNC1;
        buf[3] = FUSB302_TX_TOKEN_SYNC3;
        break;
    }
}

// Register address, SOP tokens, PACKSYM, header, objects, JAMCRC EOP TXOFF TXON.
#define PHY_TX_FRAME_MAX (1u + 4u + 1u + 2u + 4u * UCSI_PPM_PHY_MAX_OBJECTS + 4u)

// Lays the frame out as the FIFOS burst write; without `start` the TXON
// token is left off and the frame waits in the FIFO for TX_START.
static size_t phy_build_frame(uint8_t* buf, const UcsiPpmPhyPdMsg* msg, bool start) {
    size_t len = 0u;

    buf[len++] = Fusb302RegFifos;

    emit_sop_tokens(&buf[len], msg->sop_type);
    len += 4u;

    const uint8_t payload_bytes = (uint8_t)(2u + 4u * msg->object_count);
    buf[len++] = (uint8_t)(FUSB302_TX_TOKEN_PACKSYM | (payload_bytes & PACKSYM_LEN_MASK));

    const uint16_t header = (uint16_t)((msg->header & ~MSG_HDR_NUM_OBJ_MASK) | ((uint16_t)(msg->object_count & 0x07u) << MSG_HDR_NUM_OBJ_SHIFT));
    buf[len++] = (uint8_t)(header & 0xFFu);
    buf[len++] = (uint8_t)((header >> 8) & 0xFFu);

    for(uint8_t i = 0; i < msg->object_count; ++i) {
        const uint32_t obj = msg->objects[i];
        buf[len++] = (uint8_t)(obj & 0xFFu);
        buf[len++] = (uint8_t)((obj >> 8) & 0xFFu);
        buf[len++] = (uint8_t)((obj >> 16) & 0xFFu);
        buf[len++] = (uint8_t)((obj >> 24) & 0xFFu);
    }

    buf[len++] = FUSB302_TX_TOKEN_JAMCRC;
    buf[len++] = FUSB302_TX_TOKEN_EOP;
    buf[len++] = FUSB302_TX_TOKEN_TXOFF;
    if(start) {
        buf[len++] = FUSB302_TX_TOKEN_TXON;
    }
    return len;
}

static bool phy_msg_is_sendable(const UcsiPpmPhyPdMsg* msg) {
    if(!msg) {
        return false;
    }
    if(msg->object_count > UCSI_PPM_PHY_MAX_OBJECTS) {
        return false;
    }
    return msg->sop_type == UcsiPpmPhySopTypeSop || msg->sop_type == UcsiPpmPhySopTypeSopPrime || msg->sop_type == UcsiPpmPhySopTypeSopDoublePrime;
}

UcsiPpmStatus ucsi_ppm_phy_stage_goodcrc(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* ack) {
    if(!phy_msg_is_sendable(ack)) {
        return UcsiPpmStatusInvalidArg;
    }
    // Always, not only when a GoodCRC is believed staged: after a verdict
    // presumed lost the FIFO may still hold a frame, which would go out in
    // front of this GoodCRC.
    const UcsiPpmStatus fs = ucsi_ppm_phy_flush_tx(ppm);
    if(fs != UcsiPpmStatusOk) {
        return fs;
    }
    uint8_t buf[PHY_TX_FRAME_MAX];
    const size_t len = phy_build_frame(buf, ack, false);
    const UcsiPpmStatus s = ppm->config.i2c_write(ppm->config.hal_ctx, ppm->config.fusb302_i2c_addr, buf, len);
    if(s != UcsiPpmStatusOk) {
        return s;
    }
    ppm->phy_tx_staged = true;
    ppm->phy_tx_staged_header = ack->header;
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_send_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    if(!phy_msg_is_sendable(msg)) {
        return UcsiPpmStatusInvalidArg;
    }
    // A staged GoodCRC or the remains of a collided frame would go out in
    // front of this one as one corrupt transmission (docs/protocol.md §5).
    const UcsiPpmStatus fs = ucsi_ppm_phy_flush_tx(ppm);
    if(fs != UcsiPpmStatusOk) {
        return fs;
    }
    // The flush took the bus, however long that was: a frame with a
    // deadline is looked at again before the write that starts it.
    if(msg->write_by && (int32_t)(ppm->config.time_ms(ppm->config.hal_ctx) - ppm->phy_tx_write_by_ms) >= 0) {
        return UcsiPpmStatusBusy;
    }

    uint8_t buf[PHY_TX_FRAME_MAX];
    const size_t len = phy_build_frame(buf, msg, true);

    // Extended messages only: rare, and the ones whose bytes get compared with
    // an analyser capture. PACKSYM, header and objects; the fixed tokens
    // around them are skipped.
    if(msg->header & (1u << 15)) {
        char hex[3u * (1u + 2u + 4u * UCSI_PPM_PHY_MAX_OBJECTS) + 1u];
        size_t pos = 0u;
        for(size_t i = 5u; i < len - 4u && pos + 4u <= sizeof(hex); ++i) {
            pos += (size_t)snprintf(&hex[pos], sizeof(hex) - pos, "%02X ", buf[i]);
        }
        hex[pos] = '\0';
        UCSI_LOG_D(ppm, "tx frame %s", hex);
    }

    // The write waits for the bus too: a product that can look at the clock
    // with the bus in hand does, for a frame with a deadline.
    if(msg->write_by && ppm->config.i2c_write_by) {
        return ppm->config.i2c_write_by(ppm->config.hal_ctx, ppm->config.fusb302_i2c_addr, buf, len, ppm->phy_tx_write_by_ms);
    }
    return ppm->config.i2c_write(ppm->config.hal_ctx, ppm->config.fusb302_i2c_addr, buf, len);
}

void ucsi_ppm_phy_set_write_by(UcsiPpm* ppm, uint32_t write_by_ms) {
    ppm->phy_tx_write_by_ms = write_by_ms;
}

// Checked by the chip, read out and discarded.
#define RX_CRC_BYTES 4u

UcsiPpmStatus ucsi_ppm_phy_recv_message(UcsiPpm* ppm, UcsiPpmPhyPdMsg* out, bool* out_received) {
    return ucsi_ppm_phy_recv_message_ex(ppm, out, out_received, NULL, NULL);
}

UcsiPpmStatus ucsi_ppm_phy_recv_message_ex(UcsiPpm* ppm, UcsiPpmPhyPdMsg* out, bool* out_received, UcsiPpmPhyRxHeadFn on_head, void* ctx) {
    if(!out || !out_received) return UcsiPpmStatusInvalidArg;
    *out_received = false;

    if(ppm->phy_rx_flush_owed) {
        return ucsi_ppm_phy_flush_rx(ppm);
    }
    // Until the read of the frame begins it is whole in the FIFO.
    ppm->phy_unread = true;

    // A read of an empty FIFO dequeues an undefined byte and misaligns the
    // next frame. The pump's burst may have read RX_EMPTY already.
    UcsiPpmStatus s;
    if(ppm->phy_rx_nonempty_hint) {
        ppm->phy_rx_nonempty_hint = false;
    } else {
        uint8_t status1;
        s = phy_read_reg(ppm, Fusb302RegStatus1, &status1);
        if(s != UcsiPpmStatusOk) return s;
        const Fusb302Status1RegBits s1_bits = *((const Fusb302Status1RegBits*)&status1);
        if(s1_bits.rx_empty) {
            ppm->phy_unread = false;
            return UcsiPpmStatusOk;
        }
    }

    uint8_t head[3];
    s = phy_read_regs(ppm, Fusb302RegFifos, head, sizeof(head));
    if(s == UcsiPpmStatusBusy) return s;
    if(s != UcsiPpmStatusOk) {
        // Any of the bytes may be gone from the FIFO.
        (void)ucsi_ppm_phy_flush_rx(ppm);
        return s;
    }
    ppm->phy_unread = false;

    switch(head[0] & FUSB302_RX_TOKEN_SOP_MASK) {
    case FUSB302_RX_TOKEN_SOP:
        out->sop_type = UcsiPpmPhySopTypeSop;
        break;
    case FUSB302_RX_TOKEN_SOP1:
        out->sop_type = UcsiPpmPhySopTypeSopPrime;
        break;
    case FUSB302_RX_TOKEN_SOP2:
        out->sop_type = UcsiPpmPhySopTypeSopDoublePrime;
        break;
    default:
        // The debug SOP tokens need ENSOP1DB/ENSOP2DB, never set, so the FIFO
        // is out of step with us: drop everything (docs/protocol.md §4).
        UCSI_LOG_W(ppm, "rx token %02X unrecognized, flushing fifo", (unsigned)head[0]);
        (void)ucsi_ppm_phy_flush_rx(ppm);
        return UcsiPpmStatusInternal;
    }

    out->header = (uint16_t)(head[1] | ((uint16_t)head[2] << 8));
    out->object_count = (uint8_t)((out->header >> 12) & 0x07u);

    // A GoodCRC the chip left to us goes out from here; the rest of the frame
    // can be read behind it.
    if(on_head) {
        on_head(ctx, out);
    }

    uint8_t tail[UCSI_PPM_PHY_MAX_OBJECTS * 4u + RX_CRC_BYTES];
    const size_t tail_len = (size_t)out->object_count * 4u + RX_CRC_BYTES;
    s = phy_read_regs(ppm, Fusb302RegFifos, tail, tail_len);
    if(s != UcsiPpmStatusOk) {
        // What is left of the frame would be read as the next one's head.
        (void)ucsi_ppm_phy_flush_rx(ppm);
        return s;
    }

    for(uint8_t i = 0; i < out->object_count; ++i) {
        const size_t base = (size_t)i * 4u;
        out->objects[i] = (uint32_t)tail[base + 0] | ((uint32_t)tail[base + 1] << 8) | ((uint32_t)tail[base + 2] << 16) | ((uint32_t)tail[base + 3] << 24);
    }

    *out_received = true;
    return UcsiPpmStatusOk;
}

// Smallest code whose threshold is >= voltage_mv.
static uint8_t mv_to_mdac(uint32_t voltage_mv, uint32_t step_mv) {
    if(voltage_mv <= step_mv) return 0u;
    uint32_t v = ((voltage_mv + (step_mv - 1u)) / step_mv) - 1u;
    if(v > MDAC_FIELD_MASK) v = MDAC_FIELD_MASK;
    return (uint8_t)v;
}

static uint8_t vbus_mv_to_mdac(uint16_t voltage_mv) {
    return mv_to_mdac(voltage_mv, MDAC_VBUS_STEP_MV);
}

// Source-side detach threshold per Rp, near the middle of the window in
// Type-C R2.5 Table 4-37; the thresholds are in docs/protocol.md §2. The
// reset code 49 sits below the voltage a live Rd may present at Rp 3 A.
static uint8_t rp_current_to_mdac(UcsiPpmRpCurrent c) {
    switch(c) {
    case UcsiPpmRpCurrent3A:
        return 54u;
    case UcsiPpmRpCurrent1A5:
        return 32u;
    case UcsiPpmRpCurrentUsbDefault:
    default:
        return 31u;
    }
}

uint16_t ucsi_ppm_phy_vbus_threshold_mv(uint16_t voltage_mv, bool round_up) {
    const uint32_t steps_max = MDAC_FIELD_MASK + 1u;
    uint32_t steps = round_up ? (voltage_mv + MDAC_VBUS_STEP_MV - 1u) / MDAC_VBUS_STEP_MV : voltage_mv / MDAC_VBUS_STEP_MV;
    if(steps < 1u) {
        steps = 1u;
    }
    if(steps > steps_max) {
        steps = steps_max;
    }
    return (uint16_t)(steps * MDAC_VBUS_STEP_MV);
}

UcsiPpmStatus ucsi_ppm_phy_arm_vbus_compare(UcsiPpm* ppm, uint16_t voltage_mv) {
    const uint8_t mdac = vbus_mv_to_mdac(voltage_mv);
    const uint8_t measure = (uint8_t)(FUSB302_MEASURE_MEAS_VBUS | (mdac & MDAC_FIELD_MASK));
    return phy_write_reg(ppm, Fusb302RegMeasure, measure);
}

UcsiPpmStatus ucsi_ppm_phy_read_comp(UcsiPpm* ppm, bool* above) {
    if(!above) {
        return UcsiPpmStatusInvalidArg;
    }
    uint8_t status0;
    const UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegStatus0, &status0);
    if(s != UcsiPpmStatusOk) return s;
    *above = (status0 & FUSB302_STATUS0_COMP) != 0u;
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_read_cc_sample(UcsiPpm* ppm, UcsiPpmPhyCcSample* out) {
    uint8_t status0;
    const UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegStatus0, &status0);
    if(s != UcsiPpmStatusOk) {
        return s;
    }
    out->bc_lvl = (uint8_t)(status0 & 0x03u);
    out->comp_above = (status0 & FUSB302_STATUS0_COMP) != 0u;
    out->busy = (status0 & (1u << 6)) != 0u; // ACTIVITY
    out->vbus_ok = (status0 & (1u << 7)) != 0u; // VBUSOK
    return UcsiPpmStatusOk;
}

static void emit(UcsiPpmPhyEventSink sink, void* ctx, UcsiPpmPhyEventKind kind) {
    UcsiPpmPhyEvent ev = {.kind = kind};
    sink(ctx, &ev);
}

bool ucsi_ppm_phy_int_asserted(const UcsiPpm* ppm) {
    if(!ppm->config.gpio_read_fusb302_int) {
        return false;
    }
    // Active low.
    return !ppm->config.gpio_read_fusb302_int(ppm->config.hal_ctx);
}

UcsiPpmStatus ucsi_ppm_phy_pump(UcsiPpm* ppm, UcsiPpmPhyEventSink sink, void* sink_ctx) {
    if(!sink) return UcsiPpmStatusInvalidArg;

    // Sampled before the reads clear anything. Flags set with the pin high
    // mean the edge was lost between chip and CPU; with the pin low, the
    // service came late.
    const bool int_asserted = ucsi_ppm_phy_int_asserted(ppm);

    // INTERRUPTA..INTERRUPT are contiguous: one burst. Every I2C transaction
    // here is on the path from a frame the chip does not acknowledge to the
    // GoodCRC we owe for it within tReceive.
    uint8_t block[5];
    UcsiPpmStatus s = phy_read_regs(ppm, Fusb302RegInterruptA, block, sizeof(block));
    if(s != UcsiPpmStatusOk) {
        ppm->phy_unread = true;
        if(s != UcsiPpmStatusBusy) {
            ppm->phy_block_lost = true;
        }
        return s;
    }
    uint8_t inta = block[0];
    const uint8_t intb = block[1];
    const uint8_t status0 = block[2];
    const uint8_t status1 = block[3];
    uint8_t intr = block[4];

    // A corrupted burst can come back as success, all ones (docs/protocol.md
    // §3). The chip never produces this: INTERRUPTB bits 7:1 are reserved and
    // read 0, and a FIFO is not both empty and full.
    if((intb & 0xFEu) || ((status1 & 0x30u) == 0x30u) || ((status1 & 0x0Cu) == 0x0Cu)) {
        UCSI_LOG_W(
            ppm,
            "irq block implausible a=%02X b=%02X sts0=%02X sts1=%02X int=%02X: bus fault, dropped",
            (unsigned)inta,
            (unsigned)intb,
            (unsigned)status0,
            (unsigned)status1,
            (unsigned)intr);
        ppm->phy_unread = true;
        ppm->phy_block_lost = true;
        return UcsiPpmStatusHalError;
    }
    ppm->phy_unread = ppm->phy_rx_flush_owed;
    if(ppm->phy_block_lost) {
        // Of what a lost block cleared, the levels and the toggle's result can
        // still be read; a frame's verdict or a Hard Reset cannot
        // (docs/protocol.md §3).
        ppm->phy_block_lost = false;
        intr |= (1u << 0) | (1u << 5) | (1u << 7); // I_BC_LVL, I_COMP_CHNG, I_VBUSOK
        inta |= 1u << 6; // I_TOGDONE
    }

    // Lets the receive skip its STATUS1 read. Whatever empties the FIFO
    // before the drain (a reset, an RX flush) clears the hint.
    const bool rx_empty = (status1 & (1u << 5)) != 0u; // STATUS1.RX_EMPTY
    ppm->phy_rx_nonempty_hint = !rx_empty;

    // STATUS0 logged next to the edges: the handlers below act on its levels.
    if(intr || inta || intb) {
        UCSI_LOG_D(
            ppm,
            "irq int=%02X a=%02X b=%02X sts0=%02X n=%u",
            (unsigned)intr,
            (unsigned)inta,
            (unsigned)intb,
            (unsigned)status0,
            (unsigned)int_asserted);
    }

    if(intr & (1u << 0)) { // I_BC_LVL
        UcsiPpmPhyEvent ev = {
            .kind = UcsiPpmPhyEventBcLvlChanged,
            .u.bc_lvl =
                {
                    .level = (uint8_t)(status0 & 0x03u),
                    .cc_busy = (status0 & (1u << 6)) != 0u, // STATUS0.ACTIVITY
                },
        };
        sink(sink_ctx, &ev);
    }
    if(intr & (1u << 5)) { // I_COMP_CHNG
        UcsiPpmPhyEvent ev = {
            .kind = UcsiPpmPhyEventCompChanged,
            .u.comp_above = ((status0 & (1u << 5)) != 0u), // STATUS0.COMP
        };
        sink(sink_ctx, &ev);
    }
    if(intr & (1u << 7)) { // I_VBUSOK
        UcsiPpmPhyEvent ev = {
            .kind = UcsiPpmPhyEventVbusChanged,
            .u.vbus_ok = ((status0 & (1u << 7)) != 0u), // STATUS0.VBUSOK
        };
        sink(sink_ctx, &ev);
    }

    // A Hard Reset, received or sent, ends the session the rest of the burst
    // belongs to: no verdict, no collision (docs/protocol.md §3, §7).
    const bool hard_reset = (inta & ((1u << 0) | (1u << 3))) != 0u;
    if(inta & (1u << 0)) emit(sink, sink_ctx, UcsiPpmPhyEventHardResetRx); // I_HARDRST
    if(inta & (1u << 3)) emit(sink, sink_ctx, UcsiPpmPhyEventHardResetSent); // I_HARDSENT
    if(!hard_reset) {
        // The verdict before the collision: with one frame in flight at a
        // time they belong to different frames, and with the verdict taken
        // the collision is a GoodCRC's (docs/protocol.md §3, §6).
        if(inta & (1u << 2)) emit(sink, sink_ctx, UcsiPpmPhyEventTxSuccess); // I_TXSENT
        if(inta & (1u << 4)) emit(sink, sink_ctx, UcsiPpmPhyEventTxRetryFail); // I_RETRYFAIL
        if(intr & (1u << 1)) emit(sink, sink_ctx, UcsiPpmPhyEventCollision); // I_COLLISION
    }
    if(inta & (1u << 6)) { // I_TOGDONE
        // No event without the result: a made-up TOGSS of 0 reads as "still
        // running" and TC would wait for an edge already gone. The chip holds
        // the result, so TC reads it again from the tick (docs/protocol.md §2).
        UcsiPpmPhyTogss togss = 0u;
        if(ucsi_ppm_phy_read_toggle_result(ppm, &togss) == UcsiPpmStatusOk) {
            ppm->phy_toggle_result_pending = false;
            UcsiPpmPhyEvent ev = {
                .kind = UcsiPpmPhyEventToggleDone,
                .u.togss = togss,
            };
            sink(sink_ctx, &ev);
        } else {
            ppm->phy_toggle_result_pending = true;
            UCSI_LOG_W(ppm, "togdone without a readable result, read again at the next tick");
        }
    }

    // I_GCRCSENT: the chip acknowledged a frame. I_CRC_CHK: a frame with a
    // good CRC is in the FIFO, acknowledged or not; it comes first and for
    // every frame, the partner's GoodCRC to ours included.
    bool rx_pending = ((intb & (1u << 0)) != 0u) || ((intr & (1u << 4)) != 0u);

    // A frame that landed while AUTO_CRC was off raised no interrupt and would
    // sit at the head of the FIFO in front of every later one
    // (docs/protocol.md §3).
    if(!rx_pending && !rx_empty) {
        UCSI_LOG_D(ppm, "rx fifo not empty without an interrupt (sts1=%02X)", (unsigned)status1);
        rx_pending = true;
    }

    if(rx_pending) {
        emit(sink, sink_ctx, UcsiPpmPhyEventMessageRx);
        ppm->phy_rx_nonempty_hint = false;
    } else {
        // Empty: nothing left to read again or to flush.
        ppm->phy_unread = false;
        ppm->phy_rx_flush_owed = false;
    }

    return ppm->phy_unread ? UcsiPpmStatusHalError : UcsiPpmStatusOk;
}
