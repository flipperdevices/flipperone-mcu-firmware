#include "ucsi_ppm_phy.h"

#include "drivers/fusb302/fusb302_reg.h"

#include <stdio.h>

#define TAG "UcsiPhy"

// All POWER blocks on (bandgap, receiver/refs, measure, oscillator).
// docs/protocol.md §2 — full power for PD communication.
#define PHY_POWER_ALL_ON 0x0Fu

// HOST_CUR field values (CONTROL0[3:2]).
#define HOST_CUR_NONE        0x0u
#define HOST_CUR_USB_DEFAULT 0x1u // 80 µA
#define HOST_CUR_1A5         0x2u // 180 µA
#define HOST_CUR_3A          0x3u // 330 µA

// CONTROL2.MODE field values.
#define CONTROL2_MODE_DRP 0x1u
#define CONTROL2_MODE_SNK 0x2u
#define CONTROL2_MODE_SRC 0x3u

// CONTROL2.TOG_SAVE_PWR: 40 ms tDIS between toggle cycles (datasheet).
#define CONTROL2_TOG_SAVE_PWR 0x1u
// CONTROL2.TOG_RD_ONLY: the toggle stops only on Rd, never on Ra alone. An
// e-marked cable with nothing on its far end presents Ra on the VCONN pin,
// and with this clear the chip settled on it as SRC every 160 ms: AttachWait,
// BC_LVL check fails, chip reset, toggle again, for as long as the cable was
// in — I2C traffic and log noise with no partner anywhere. Type-C needs Rd on
// a pin (or Ra on both, the Audio Accessory we do not support) before a
// source may leave Unattached, so Ra on one pin should never stop us.
#define CONTROL2_TOG_RD_ONLY (1u << 5)

// SWITCHES1.SPEC_REV — the revision the chip stamps into the GoodCRC headers it
// builds itself. The field's encoding stops at R2.0: 00 = R1.0 (deprecated),
// 01 = R2.0, and 10/11 are marked Do Not Use.
//
// Not a detail to "fix" for consistency with a negotiated R3.0. Programming 10b
// here was measured on a PD analyser to make the chip stop acknowledging whole
// message types — Get_Source_Cap_Extended and Vendor_Defined went out on the
// wire with no GoodCRC at all, so the partner retried three times, gave up and
// Soft_Reset, in a loop. Everything with a type code up to 0x0D still got
// acknowledged, which is what made it look like a content problem for so long.
//
// It is also what the protocol expects: certified partners put R2.0 in their own
// GoodCRC while sending R3.0 messages. GoodCRC revision is not part of revision
// negotiation — the messages our PE builds carry prl_our_spec_rev, and that is
// where the negotiated value belongs.
#define SWITCHES1_SPEC_REV_R2_0 0x1u

// --- I²C helpers -----------------------------------------------------------

static UcsiPpmStatus phy_read_reg(UcsiPpm* ppm, uint8_t reg, uint8_t* out_value) {
    const uint8_t addr = ppm->config.fusb302_i2c_addr;
    if(ppm->config.i2c_write_read) {
        return ppm->config.i2c_write_read(ppm->config.hal_ctx, addr, &reg, 1, out_value, 1);
    }
    UcsiPpmStatus s = ppm->config.i2c_write(ppm->config.hal_ctx, addr, &reg, 1);
    if(s != UcsiPpmStatusOk) return s;
    return ppm->config.i2c_read(ppm->config.hal_ctx, addr, out_value, 1);
}

// CONTROL0 bits that clear themselves once the chip has acted on them.
#define CONTROL0_TX_START    (1u << 0)
#define CONTROL0_TX_FLUSH    (1u << 6)
// CONTROL0 after a reset: HOST_CUR=01b, INT_MASK=1 (datasheet reset value 0x24).
#define CONTROL0_RESET_VALUE 0x24u
// RESET register: SW_RES resets the whole chip, PD_RESET only the PD logic.
#define RESET_SW_RES         (1u << 0)
#define RESET_PD_RESET       (1u << 1)

static UcsiPpmStatus phy_write_reg(UcsiPpm* ppm, uint8_t reg, uint8_t value) {
    const uint8_t buf[2] = {reg, value};
    const UcsiPpmStatus s = ppm->config.i2c_write(ppm->config.hal_ctx, ppm->config.fusb302_i2c_addr, buf, 2);
    if(s != UcsiPpmStatusOk) {
        return s;
    }
    // Keep the shadow of CONTROL0 (its self-clearing bits never stay), and
    // forget what a reset took out of the chip with it: either kind empties
    // the FIFOs, only SW_RES puts CONTROL0 back to its reset value. Treating
    // PD_RESET the same would rewrite INT_MASK with the next flush and leave
    // INT_N silent.
    if(reg == Fusb302RegControl0) {
        ppm->phy_control0 = (uint8_t)(value & ~(CONTROL0_TX_START | CONTROL0_TX_FLUSH));
    } else if(reg == Fusb302RegReset) {
        if(value & RESET_SW_RES) {
            ppm->phy_control0 = CONTROL0_RESET_VALUE;
        }
        ppm->phy_tx_staged = false;
        ppm->phy_rx_nonempty_hint = false;
        ppm->phy_toggle_result_pending = false;
    }
    return UcsiPpmStatusOk;
}

// Reads three consecutive registers in one burst (auto-increment).
// Used for the interrupt-pump fast path.
static UcsiPpmStatus phy_read_regs(UcsiPpm* ppm, uint8_t reg, uint8_t* out, size_t n) {
    const uint8_t addr = ppm->config.fusb302_i2c_addr;
    if(ppm->config.i2c_write_read) {
        return ppm->config.i2c_write_read(ppm->config.hal_ctx, addr, &reg, 1, out, n);
    }
    UcsiPpmStatus s = ppm->config.i2c_write(ppm->config.hal_ctx, addr, &reg, 1);
    if(s != UcsiPpmStatusOk) return s;
    return ppm->config.i2c_read(ppm->config.hal_ctx, addr, out, n);
}

// Read-modify-write a single register. Useful for sticky bits we don't
// want to clobber. Returns InvalidArg if shift/width are off.
static UcsiPpmStatus phy_rmw_reg(UcsiPpm* ppm, uint8_t reg, uint8_t mask, uint8_t value) {
    uint8_t cur;
    UcsiPpmStatus s = phy_read_reg(ppm, reg, &cur);
    if(s != UcsiPpmStatusOk) return s;
    const uint8_t next = (uint8_t)((cur & ~mask) | (value & mask));
    return phy_write_reg(ppm, reg, next);
}

// --- masks -----------------------------------------------------------------

// Default mask set per docs/protocol.md §2.
// "Mask=0" means "interrupt fires", "Mask=1" means "masked off".
//
// INTERRUPT: open BC_LVL, COLLISION, CRC_CHK, COMP_CHNG, VBUSOK. Mask WAKE,
// ALERT, ACTIVITY.
//
// CRC_CHK is open because I_GCRCSENT is not raised for every frame: the chip
// does not acknowledge Get_Source_Cap_Extended (ucsi_ppm_prl.c,
// PRL_HW_GOODCRC_SKIPPED_MSG_TYPE), and the software GoodCRC for it has 1.1 ms
// (tReceive). With only the GoodCRC interrupt that frame was found by chance,
// off the BC_LVL noise a frame makes, after the partner's third retry.
#define DEFAULT_MASK_VAL ((1u << 2 /* WAKE */) | (1u << 3 /* ALERT */) | (1u << 6 /* ACTIVITY */))

// INTERRUPTA: open HARDRST, TXSENT, HARDSENT, RETRYFAIL, TOGDONE.
// Mask SOFTRST (we detect via RX FIFO), SOFTFAIL (we don't use AUTO_SOFTRESET),
// OCP_TEMP (we don't source VCONN).
#define DEFAULT_MASKA_VAL ((1u << 1 /* SOFTRST */) | (1u << 5 /* SOFTFAIL */) | (1u << 7 /* OCP_TEMP */))

// INTERRUPTB: open GCRCSENT only.
#define DEFAULT_MASKB_VAL 0x00u

// --- helpers for typed setters ---------------------------------------------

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

// MDAC field is 6 bits (MEASURE[5:0]); each step is 42 mV on the comparator
// reference. When MEAS_VBUS=1 the VBUS input is divided by 10, so the
// effective threshold step on actual VBUS is 420 mV.
//
// The code is one-based: datasheet Table 20 lists 00_0000 → 42 mV and
// 11_0000 (48) → 2.058 V, i.e. threshold = (MDAC + 1) × 42 mV. Getting this
// wrong costs a whole LSB — 420 mV once the VBUS divider is in play.
#define MDAC_LSB_MV       42u
#define MDAC_VBUS_DIVISOR 10u
#define MDAC_VBUS_STEP_MV (MDAC_LSB_MV * MDAC_VBUS_DIVISOR)
#define MDAC_FIELD_MASK   0x3Fu
#define MEASURE_MEAS_VBUS (1u << 6)

// STATUS0.COMP is bit 5 (datasheet Fusb302Status0RegBits).
#define STATUS0_COMP (1u << 5)

// --- lifecycle -------------------------------------------------------------

UcsiPpmStatus ucsi_ppm_phy_sw_reset(UcsiPpm* ppm) {
    // RESET.SW_RESET self-clears in hardware.
    return phy_write_reg(ppm, Fusb302RegReset, RESET_SW_RES);
}

UcsiPpmStatus ucsi_ppm_phy_pd_reset(UcsiPpm* ppm) {
    // RESET.PD_RESET self-clears.
    return phy_write_reg(ppm, Fusb302RegReset, RESET_PD_RESET);
}

UcsiPpmStatus ucsi_ppm_phy_init(UcsiPpm* ppm) {
    UcsiPpmStatus s;

    s = ucsi_ppm_phy_sw_reset(ppm);
    if(s != UcsiPpmStatusOk) return s;

    // CONTROL0.HOST_CUR is back at its reset value, so whatever Rp the caller
    // believes it last programmed is no longer on the pin. Invalidated here
    // rather than at every call site — this is the event that stales it.
    ppm->tc_source_rp_applied_valid = false;

    s = phy_write_reg(ppm, Fusb302RegPower, PHY_POWER_ALL_ON);
    if(s != UcsiPpmStatusOk) return s;

    // Open the masks we care about and close the noisy / unused ones.
    s = phy_write_reg(ppm, Fusb302RegMask, DEFAULT_MASK_VAL);
    if(s != UcsiPpmStatusOk) return s;
    s = phy_write_reg(ppm, Fusb302RegMaskA, DEFAULT_MASKA_VAL);
    if(s != UcsiPpmStatusOk) return s;
    s = phy_write_reg(ppm, Fusb302RegMaskB, DEFAULT_MASKB_VAL);
    if(s != UcsiPpmStatusOk) return s;

    // Global INT_MASK = 0 (interrupts enabled to INT pin). CONTROL0 reset
    // value is 0x24 (HOST_CUR=01b, INT_MASK=1), so after SW_RESET the pin is
    // masked until this clears it. tx_flush/auto_pre stay 0.
    s = phy_rmw_reg(ppm, Fusb302RegControl0, 1u << 5 /* INT_MASK */, 0u);
    if(s != UcsiPpmStatusOk) return s;

    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_deinit(UcsiPpm* ppm) {
    // Best-effort: drop terminations, disable AUTO_CRC, stop toggling.
    // Ignore individual errors — we're tearing down.
    (void)phy_write_reg(ppm, Fusb302RegSwitches0, 0x00u);
    (void)phy_write_reg(ppm, Fusb302RegSwitches1, 0x00u);
    (void)phy_write_reg(ppm, Fusb302RegControl2, 0x00u);
    return UcsiPpmStatusOk;
}

// --- Type-C primitives -----------------------------------------------------

UcsiPpmStatus ucsi_ppm_phy_start_toggle(UcsiPpm* ppm, UcsiPpmPhyToggleMode mode) {
    // A new toggle: whatever result the old one left is of no interest.
    ppm->phy_toggle_result_pending = false;
    // CONTROL2: TOGGLE=1, MODE, TOG_RD_ONLY=1 (settle on Rd only — see the
    // constant), TOG_SAVE_PWR=01b (40 ms tDIS), WAKE_EN=0.
    //
    // The FSM advances on the 0→1 edge of TOGGLE (FUSB302 datasheet §14.2.4),
    // so if we're re-arming after a previous attach settled, the chip already
    // has TOGGLE=1 latched. Drop it to 0 first so the re-write below produces
    // the required edge — otherwise the toggle never restarts and we miss any
    // subsequent attach.
    UcsiPpmStatus s = phy_write_reg(ppm, Fusb302RegControl2, 0u);
    if(s != UcsiPpmStatusOk) return s;
    const uint8_t val = (uint8_t)(1u /* TOGGLE */ | ((mode_to_field(mode) & 0x3u) << 1) | CONTROL2_TOG_RD_ONLY | (CONTROL2_TOG_SAVE_PWR << 6));
    return phy_write_reg(ppm, Fusb302RegControl2, val);
}

UcsiPpmStatus ucsi_ppm_phy_stop_toggle(UcsiPpm* ppm) {
    // CONTROL2.TOGGLE = 0; preserve other bits (use RMW).
    return phy_rmw_reg(ppm, Fusb302RegControl2, 1u /* TOGGLE */, 0u);
}

UcsiPpmStatus ucsi_ppm_phy_read_toggle_result(UcsiPpm* ppm, UcsiPpmPhyTogss* out) {
    uint8_t status1a;
    UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegStatus1A, &status1a);
    if(s != UcsiPpmStatusOk) return s;
    // TOGSS is bits 5:3 (datasheet, Fusb302Status1ARegBits).
    *out = (uint8_t)((status1a >> 3) & 0x07u);
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_lock_polarity(UcsiPpm* ppm, UcsiPpmPhyCc cc) {
    // SWITCHES0: PDWN1/PDWN2 set when used as sink; MEAS_CC*; PU_EN* when source.
    // Here we only touch MEAS_CC* — Rp/Rd enable bits are managed by the
    // role/toggle setters separately to avoid stomping each other.
    uint8_t sw0;
    UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegSwitches0, &sw0);
    if(s != UcsiPpmStatusOk) return s;
    sw0 = (uint8_t)(sw0 & ~((1u << 2 /* MEAS_CC1 */) | (1u << 3 /* MEAS_CC2 */)));
    if(cc == UcsiPpmPhyCc1) sw0 |= (1u << 2);
    if(cc == UcsiPpmPhyCc2) sw0 |= (1u << 3);
    s = phy_write_reg(ppm, Fusb302RegSwitches0, sw0);
    if(s != UcsiPpmStatusOk) return s;

    // SWITCHES1: TX_CC1/TX_CC2 select the BMC transmit driver.
    uint8_t sw1;
    s = phy_read_reg(ppm, Fusb302RegSwitches1, &sw1);
    if(s != UcsiPpmStatusOk) return s;
    sw1 = (uint8_t)(sw1 & ~((1u << 0 /* TX_CC1 */) | (1u << 1 /* TX_CC2 */)));
    if(cc == UcsiPpmPhyCc1) sw1 |= (1u << 0);
    if(cc == UcsiPpmPhyCc2) sw1 |= (1u << 1);
    return phy_write_reg(ppm, Fusb302RegSwitches1, sw1);
}

// Defined with the rest of the MDAC arithmetic further down; the table of
// thresholds and the reasoning behind them live there.
static uint8_t rp_current_to_mdac(UcsiPpmRpCurrent c);

UcsiPpmStatus ucsi_ppm_phy_set_rp_current(UcsiPpm* ppm, UcsiPpmRpCurrent current) {
    // CONTROL0.HOST_CUR bits 3:2.
    const uint8_t v = (uint8_t)((rp_current_to_field(current) & 0x3u) << 2);
    UcsiPpmStatus s = phy_rmw_reg(ppm, Fusb302RegControl0, 0xCu /* HOST_CUR mask */, v);
    if(s != UcsiPpmStatusOk) return s;

    // Rp and the detach comparator are one setting, not two: the CC voltage a
    // connected partner produces scales with the pull-up current, so a
    // threshold left behind from the previous Rp either misses disconnects or
    // — worse, and this is the real hazard when we raise Rp to SinkTxOk —
    // declares a detach on a partner that is still there. MEAS_VBUS stays 0 so
    // the comparator watches the CC pin selected by SWITCHES0.MEAS_CC*.
    return phy_write_reg(
        ppm, Fusb302RegMeasure, (uint8_t)(rp_current_to_mdac(current) & MDAC_FIELD_MASK));
}

UcsiPpmStatus ucsi_ppm_phy_read_vbusok(UcsiPpm* ppm, bool* out_vbus_ok) {
    if(!out_vbus_ok) return UcsiPpmStatusInvalidArg;
    uint8_t status0;
    UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegStatus0, &status0);
    if(s != UcsiPpmStatusOk) return s;
    *out_vbus_ok = (status0 & (1u << 7)) != 0u; // STATUS0.VBUSOK
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_set_source_termination(UcsiPpm* ppm, UcsiPpmPhyCc cc, bool rp_on_both) {
    // SWITCHES0 for source: assert Rp via PU_EN_CCx, route MEAS to the same
    // CC, drop the sink PDWN bits the chip may have latched while toggling.
    // We do this with a single write (RMW preserves VCONN_CC* alone) because
    // the chip's toggle FSM does NOT keep PU_EN asserted after I_TOGDONE —
    // without an explicit PU_EN, CC floats and BC_LVL reads vNoRd within a
    // few ms of attach.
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

    // SWITCHES1.TX_CCx routes the BMC TX driver. Without it the chip can't
    // transmit PD frames and NACKs any write to FIFOS — easy to miss when
    // re-arming the chip post-SW_RESET (e.g. across a PR_Swap), so handle it
    // alongside the source termination.
    const uint8_t sw1_mask = (uint8_t)((1u << 0) | (1u << 1));
    uint8_t sw1_value = 0u;
    if(cc == UcsiPpmPhyCc1) sw1_value |= (1u << 0); // TX_CC1
    if(cc == UcsiPpmPhyCc2) sw1_value |= (1u << 1); // TX_CC2
    return phy_rmw_reg(ppm, Fusb302RegSwitches1, sw1_mask, sw1_value);
}

UcsiPpmStatus ucsi_ppm_phy_set_sink_termination(UcsiPpm* ppm, UcsiPpmPhyCc cc) {
    // PDWN1 | PDWN2 on, PU_EN* off, MEAS on the active CC. RMW keeps the
    // VCONN bits alone, like the source side. The TX_CC routing in SWITCHES1
    // is left to ucsi_ppm_phy_lock_polarity, which the caller runs first.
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
    // Datasheet Table 18: SWITCHES0 reset value is 0x03. A plain write, not
    // RMW — every bit in here is something we want off.
    return phy_write_reg(ppm, Fusb302RegSwitches0, 0x00u);
}

UcsiPpmStatus ucsi_ppm_phy_set_msg_header_bits(UcsiPpm* ppm, bool power_role_src, bool data_role_dfp) {
    // SWITCHES1: AUTO_CRC (bit 2), DATA_ROLE (bit 4), SPEC_REV (bits 6:5),
    // POWER_ROLE (bit 7). We touch the role/rev bits and leave AUTO_CRC alone.
    const uint8_t mask = (uint8_t)((1u << 4) | (3u << 5) | (1u << 7));
    const uint8_t value = (uint8_t)(((data_role_dfp ? 1u : 0u) << 4) | (SWITCHES1_SPEC_REV_R2_0 << 5) | ((power_role_src ? 1u : 0u) << 7));
    return phy_rmw_reg(ppm, Fusb302RegSwitches1, mask, value);
}

// --- PD path ---------------------------------------------------------------

UcsiPpmStatus ucsi_ppm_phy_enable_pd(UcsiPpm* ppm, uint8_t n_retries) {
    // The receiver is off while the toggle runs, and it stays off until the
    // last write below. Everything that empties a FIFO happens before that: a
    // flush while a frame comes in leaves the frame in the FIFO without its
    // SOP token, read back as garbage though the chip acknowledged it, and a
    // partner that advertises the moment VBUS is up puts its first frame
    // exactly there (docs/protocol.md §2).

    // Reset only the PD logic block — clears any stale RX FIFO / framer
    // state from before the role was decided. RESET.PD_RESET self-clears.
    UcsiPpmStatus s = ucsi_ppm_phy_pd_reset(ppm);
    if(s != UcsiPpmStatusOk) return s;

    // Start the attached session with empty FIFOs. Between the toggle
    // settling and this call the partner may already have transmitted, and
    // with AUTO_CRC still off those frames were never acknowledged — they are
    // stale by definition and must not be the first thing PRL sees.
    (void)ucsi_ppm_phy_flush_rx(ppm);
    (void)ucsi_ppm_phy_flush_tx(ppm);

    // SWITCHES1.AUTO_CRC = 1, with SPEC_REV pinned to R2.0 — see the constant's
    // comment for why the negotiated revision must not go here.
    s = phy_rmw_reg(
        ppm,
        Fusb302RegSwitches1,
        (uint8_t)((1u << 2 /* AUTO_CRC */) | (3u << 5 /* SPEC_REV */)),
        (uint8_t)((1u << 2) | (SWITCHES1_SPEC_REV_R2_0 << 5)));
    if(s != UcsiPpmStatusOk) return s;

    // CONTROL3: AUTO_RETRY=1, N_RETRIES, AUTO_SOFTRESET=0, AUTO_HARDRESET=0.
    // We keep the higher-level reset logic in PE rather than letting the
    // chip auto-fire it (docs/protocol.md §2).
    if(n_retries > 3u) n_retries = 3u;
    const uint8_t mask = (uint8_t)((1u << 0 /* AUTO_RETRY */) | (3u << 1 /* N_RETRIES */) | (1u << 3 /* AUTO_SOFTRESET */) | (1u << 4 /* AUTO_HARDRESET */));
    const uint8_t val = (uint8_t)((1u << 0) | ((uint32_t)n_retries << 1));
    s = phy_rmw_reg(ppm, Fusb302RegControl3, mask, val);
    if(s != UcsiPpmStatusOk) {
        return s;
    }

    // Stop the toggle FSM last — once TOGSS has settled the chip needs
    // TOGGLE=0 to arm PD receive, and from here every frame it takes is
    // acknowledged and read whole. Preserve other CONTROL2 bits.
    return phy_rmw_reg(ppm, Fusb302RegControl2, 1u /* TOGGLE */, 0u);
}

UcsiPpmStatus ucsi_ppm_phy_set_retries(UcsiPpm* ppm, uint8_t n_retries) {
    if(n_retries > 3u) n_retries = 3u;
    return phy_rmw_reg(ppm, Fusb302RegControl3, (uint8_t)(3u << 1 /* N_RETRIES */), (uint8_t)((uint32_t)n_retries << 1));
}

void ucsi_ppm_phy_log_config(UcsiPpm* ppm, const char* when) {
    // The registers that decide whether the chip can receive a PD frame and
    // answer it with GoodCRC. Read individually — they are not contiguous.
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
    return phy_rmw_reg(ppm, Fusb302RegSwitches1, 1u << 2 /* AUTO_CRC */, 0u);
}

UcsiPpmStatus ucsi_ppm_phy_send_hard_reset(UcsiPpm* ppm) {
    // CONTROL3.SEND_HARD_RESET = 1 (self-clearing).
    return phy_rmw_reg(ppm, Fusb302RegControl3, 1u << 6, 1u << 6);
}

UcsiPpmStatus ucsi_ppm_phy_flush_tx(UcsiPpm* ppm) {
    // CONTROL0.TX_FLUSH = 1 (self-clearing), written over the shadow rather
    // than read back first: one transaction. No blocking wait — caller
    // observes via STATUS1.TX_EMPTY if needed. docs/protocol.md §5.
    ppm->phy_tx_staged = false;
    return phy_write_reg(ppm, Fusb302RegControl0, (uint8_t)(ppm->phy_control0 | CONTROL0_TX_FLUSH));
}

UcsiPpmStatus ucsi_ppm_phy_tx_start(UcsiPpm* ppm) {
    ppm->phy_tx_staged = false;
    return phy_write_reg(ppm, Fusb302RegControl0, (uint8_t)(ppm->phy_control0 | CONTROL0_TX_START));
}

UcsiPpmStatus ucsi_ppm_phy_flush_rx(UcsiPpm* ppm) {
    // CONTROL1.RX_FLUSH = 1 (self-clearing).
    const UcsiPpmStatus s = phy_rmw_reg(ppm, Fusb302RegControl1, 1u << 2, 1u << 2);
    if(s == UcsiPpmStatusOk) ppm->phy_rx_nonempty_hint = false;
    return s;
}

// --- PD message TX ---------------------------------------------------------

// PACKSYM token marker is the top 3 bits (0b100, i.e. 0x80); low 5 bits
// carry the count of payload bytes that follow.
#define PACKSYM_LEN_MASK 0x1Fu

// Message Header "Number of Data Objects" field (bits 14:12). Patched from
// `object_count` so the spec invariant (PD R3.0 §6.2.1.1.5) is preserved
// even if the caller passed a stale header.
#define MSG_HDR_NUM_OBJ_SHIFT 12u
#define MSG_HDR_NUM_OBJ_MASK  (0x07u << MSG_HDR_NUM_OBJ_SHIFT)

// SOP destination tokens (FUSB302 datasheet Table 26 / fusb302_reg.h
// FUSB302_TX_TOKEN_*).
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

// [reg_addr] + 4 SOP + 1 PACKSYM + 2 header + 4*N objects + 4 trailing.
// Max: 1 + 11 + 4*7 = 40 bytes.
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

    // Patch NumberOfDataObjects then write header LE.
    const uint16_t header = (uint16_t)((msg->header & ~MSG_HDR_NUM_OBJ_MASK) | ((uint16_t)(msg->object_count & 0x07u) << MSG_HDR_NUM_OBJ_SHIFT));
    buf[len++] = (uint8_t)(header & 0xFFu);
    buf[len++] = (uint8_t)((header >> 8) & 0xFFu);

    // Data objects, little-endian.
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
    // Always, not only when a GoodCRC is believed staged: a verdict presumed
    // lost after the drain window leaves the chip holding what it holds, and
    // whatever that is would go out in front of this GoodCRC.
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
    // Whatever the FIFO holds would go out in front of this frame as one
    // corrupt transmission: a staged GoodCRC, or what a collision left of a
    // frame the chip does not retry. The flush costs one register write and
    // makes the FIFO's state irrelevant.
    const UcsiPpmStatus fs = ucsi_ppm_phy_flush_tx(ppm);
    if(fs != UcsiPpmStatusOk) {
        return fs;
    }

    uint8_t buf[PHY_TX_FRAME_MAX];
    const size_t len = phy_build_frame(buf, msg, true);

    // Extended messages only — rare enough not to flood, and the one case where
    // what we believe we built and what reaches the wire have to be compared
    // byte for byte. Dumps the framed payload (PACKSYM length, header, objects)
    // and skips the fixed SOP and CRC/EOP tokens around it.
    if(msg->header & (1u << 15)) {
        char hex[3u * (1u + 2u + 4u * UCSI_PPM_PHY_MAX_OBJECTS) + 1u];
        size_t pos = 0u;
        for(size_t i = 5u; i < len - 4u && pos + 4u <= sizeof(hex); ++i) {
            pos += (size_t)snprintf(&hex[pos], sizeof(hex) - pos, "%02X ", buf[i]);
        }
        hex[pos] = '\0';
        UCSI_LOG_D(ppm, "tx frame %s", hex);
    }

    return ppm->config.i2c_write(ppm->config.hal_ctx, ppm->config.fusb302_i2c_addr, buf, len);
}

// --- PD message RX ---------------------------------------------------------

// RX CRC32 follows the payload in the FIFO; we read and discard the bytes
// (hardware has already validated the CRC).
#define RX_CRC_BYTES 4u

UcsiPpmStatus ucsi_ppm_phy_recv_message(UcsiPpm* ppm, UcsiPpmPhyPdMsg* out, bool* out_received) {
    return ucsi_ppm_phy_recv_message_ex(ppm, out, out_received, NULL, NULL);
}

UcsiPpmStatus ucsi_ppm_phy_recv_message_ex(UcsiPpm* ppm, UcsiPpmPhyPdMsg* out, bool* out_received, UcsiPpmPhyRxHeadFn on_head, void* ctx) {
    if(!out || !out_received) return UcsiPpmStatusInvalidArg;
    *out_received = false;

    // STATUS1.RX_EMPTY tells us whether to bother reading FIFOS at all —
    // a stray read would dequeue an undefined byte and corrupt the next
    // message boundary. The pump's burst may have read it already.
    UcsiPpmStatus s;
    if(ppm->phy_rx_nonempty_hint) {
        ppm->phy_rx_nonempty_hint = false;
    } else {
        uint8_t status1;
        s = phy_read_reg(ppm, Fusb302RegStatus1, &status1);
        if(s != UcsiPpmStatusOk) return s;
        const Fusb302Status1RegBits s1_bits = *((const Fusb302Status1RegBits*)&status1);
        if(s1_bits.rx_empty) return UcsiPpmStatusOk;
    }

    // SOP token + header (3 bytes from FIFOS).
    uint8_t head[3];
    s = phy_read_regs(ppm, Fusb302RegFifos, head, sizeof(head));
    if(s != UcsiPpmStatusOk) return s;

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
        // SOP'_DEBUG / SOP''_DEBUG aren't in our v1 enum. We also never
        // enable ENSOP1/ENSOP2 in CONTROL1, so seeing those tokens means the
        // FIFO is out of sync with us.
        //
        // We have already consumed a token and two header bytes and cannot
        // know how many more belong to this frame, so there is no way to skip
        // forward safely. Returning without draining would leave the FIFO
        // permanently misaligned and permanently non-empty — every later read
        // would land mid-frame and fail the same way, killing reception for
        // good. Dropping everything is the only recovery available.
        UCSI_LOG_W(ppm, "rx token %02X unrecognized, flushing fifo", (unsigned)head[0]);
        (void)ucsi_ppm_phy_flush_rx(ppm);
        return UcsiPpmStatusInternal;
    }

    out->header = (uint16_t)(head[1] | ((uint16_t)head[2] << 8));
    out->object_count = (uint8_t)((out->header >> 12) & 0x07u);

    // The acknowledgement, if the chip left it to us, goes out from here:
    // the rest of the frame can be read behind it.
    if(on_head) {
        on_head(ctx, out);
    }

    // Objects + trailing CRC32 (drained but ignored).
    uint8_t tail[UCSI_PPM_PHY_MAX_OBJECTS * 4u + RX_CRC_BYTES];
    const size_t tail_len = (size_t)out->object_count * 4u + RX_CRC_BYTES;
    s = phy_read_regs(ppm, Fusb302RegFifos, tail, tail_len);
    if(s != UcsiPpmStatusOk) return s;

    for(uint8_t i = 0; i < out->object_count; ++i) {
        const size_t base = (size_t)i * 4u;
        out->objects[i] = (uint32_t)tail[base + 0] | ((uint32_t)tail[base + 1] << 8) | ((uint32_t)tail[base + 2] << 16) | ((uint32_t)tail[base + 3] << 24);
    }

    *out_received = true;
    return UcsiPpmStatusOk;
}

// --- Measurements (MDAC + BC_LVL) ------------------------------------------

// Smallest code whose threshold is >= voltage_mv, i.e. ceil(v / step) - 1
// (conservative for "above X mV" detection — see header doc).
static uint8_t mv_to_mdac(uint32_t voltage_mv, uint32_t step_mv) {
    if(voltage_mv <= step_mv) return 0u;
    uint32_t v = ((voltage_mv + (step_mv - 1u)) / step_mv) - 1u;
    if(v > MDAC_FIELD_MASK) v = MDAC_FIELD_MASK;
    return (uint8_t)v;
}

static uint8_t vbus_mv_to_mdac(uint16_t voltage_mv) {
    return mv_to_mdac(voltage_mv, MDAC_VBUS_STEP_MV);
}

// Comparator reference for source-side detach detection, per Rp.
//
// The threshold has to sit between the highest CC voltage a legally-terminated
// partner can present and the lowest voltage at which disconnect may be
// declared. Type-C R2.5 Table 4-37 gives both for a current-source pull-up,
// which is what the FUSB302 uses (80/180/330 µA):
//
//   Rp        Rd connected, max   Disconnect threshold, min   we pick
//   3.0 A     2.181 V             2.432 V                     2.310 V (code 54)
//   1.5 A     1.320 V             1.441 V                     1.386 V (code 32)
//   default   1.320 V             1.321 V                     1.344 V (code 31)
//
// Chosen near the middle of each window. The USB-default window is degenerate —
// the two bounds abut, both set by the CC clamp — so there the only requirement
// is to clear 1.320 V, and the margin above it is one LSB.
//
// This is why MDAC cannot stay at its reset code (49 → 2.100 V): that is *below*
// the 2.181 V a legal partner may present at Rp 3.0 A, so raising Rp to
// SinkTxOk with the reset threshold in place turns a working connection into a
// spurious "comp above mdac" detach.
static uint8_t rp_current_to_mdac(UcsiPpmRpCurrent c) {
    switch(c) {
    case UcsiPpmRpCurrent3A:
        return 54u; // 2.310 V
    case UcsiPpmRpCurrent1A5:
        return 32u; // 1.386 V
    case UcsiPpmRpCurrentUsbDefault:
    default:
        return 31u; // 1.344 V
    }
}

UcsiPpmStatus ucsi_ppm_phy_measure_vbus_threshold(UcsiPpm* ppm, uint16_t voltage_mv, bool* above) {
    if(!above) return UcsiPpmStatusInvalidArg;
    const uint8_t mdac = vbus_mv_to_mdac(voltage_mv);
    const uint8_t measure = (uint8_t)(MEASURE_MEAS_VBUS | (mdac & MDAC_FIELD_MASK));
    UcsiPpmStatus s = phy_write_reg(ppm, Fusb302RegMeasure, measure);
    if(s != UcsiPpmStatusOk) return s;
    // The two I²C round-trips (write MEASURE then read STATUS0) far exceed
    // the ~30 µs comparator settling time, so we read once and trust it.
    uint8_t status0;
    s = phy_read_reg(ppm, Fusb302RegStatus0, &status0);
    if(s != UcsiPpmStatusOk) return s;
    *above = (status0 & STATUS0_COMP) != 0u;
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_phy_arm_vbus_compare(UcsiPpm* ppm, uint16_t voltage_mv) {
    const uint8_t mdac = vbus_mv_to_mdac(voltage_mv);
    const uint8_t measure = (uint8_t)(MEASURE_MEAS_VBUS | (mdac & MDAC_FIELD_MASK));
    return phy_write_reg(ppm, Fusb302RegMeasure, measure);
}

UcsiPpmStatus ucsi_ppm_phy_read_bc_lvl(UcsiPpm* ppm, uint8_t* out_bc_lvl) {
    if(!out_bc_lvl) return UcsiPpmStatusInvalidArg;
    uint8_t status0;
    UcsiPpmStatus s = phy_read_reg(ppm, Fusb302RegStatus0, &status0);
    if(s != UcsiPpmStatusOk) return s;
    *out_bc_lvl = (uint8_t)(status0 & 0x03u); // bits 0:1
    return UcsiPpmStatusOk;
}

// --- Interrupt pump --------------------------------------------------------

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

    // Sampled before the reads clear anything, so it says whether the chip was
    // actually asking for service. A pump that finds flags set while the pin
    // reads high means the edge was lost between chip and CPU; flags with the
    // pin low mean we simply did not come when called.
    const bool int_asserted = ucsi_ppm_phy_int_asserted(ppm);

    // INTERRUPTA, INTERRUPTB, STATUS0, STATUS1 and INTERRUPT are 0x3E..0x42:
    // one burst instead of a read per register. Every I2C start and address
    // here is on the path from a frame the chip does not acknowledge to the
    // GoodCRC we owe for it within tReceive.
    uint8_t block[5];
    UcsiPpmStatus s = phy_read_regs(ppm, Fusb302RegInterruptA, block, sizeof(block));
    if(s != UcsiPpmStatusOk) return s;
    const uint8_t inta = block[0];
    const uint8_t intb = block[1];
    const uint8_t status0 = block[2];
    const uint8_t status1 = block[3];
    const uint8_t intr = block[4];

    // A transaction the bus corrupted can still come back as success: the
    // PIO master detects a NACK on the address byte only, and data bytes
    // nobody drives read as ones. Decoded, a block of 0xFF is every event
    // at once — Rp 3 A, collision, VBUS back, a Hard Reset from the partner
    // — and that is exactly what took a port down on the bench (2026-12-10,
    // another master on the bus while the host booted). The chip itself
    // never produces it: INTERRUPTB bits 7:1 are reserved and read 0, and a
    // FIFO is not both empty and full. Such a block is a bus fault.
    if((intb & 0xFEu) || ((status1 & 0x30u) == 0x30u) || ((status1 & 0x0Cu) == 0x0Cu)) {
        UCSI_LOG_W(
            ppm,
            "irq block implausible a=%02X b=%02X sts0=%02X sts1=%02X int=%02X: bus fault, dropped",
            (unsigned)inta,
            (unsigned)intb,
            (unsigned)status0,
            (unsigned)status1,
            (unsigned)intr);
        return UcsiPpmStatusHalError;
    }

    // The receive need not read STATUS1 again before its first frame, as long
    // as nothing between here and the drain empties the FIFO: the rebuild
    // after a Hard Reset and a flush clear the hint (phy_write_reg,
    // ucsi_ppm_phy_flush_rx), so the receive reads STATUS1 itself then.
    const bool rx_empty = (status1 & (1u << 5)) != 0u; // STATUS1.RX_EMPTY
    ppm->phy_rx_nonempty_hint = !rx_empty;

    // Ground truth for anything the chip tells us, with STATUS0 next to the
    // edges that reported it: the handlers below act on its levels.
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

    // INTERRUPT bits (datasheet Fusb302InterruptRegBits but unused — we go
    // by raw bit positions per docs/protocol.md §2).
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

    // INTERRUPTA bits (Fusb302InterruptARegBits). A Hard Reset, received or
    // sent, ends the session the rest of the burst belongs to: the verdict on
    // a frame from before it and a collision are not delivered
    // (docs/protocol.md §3, §7).
    const bool hard_reset = (inta & ((1u << 0) | (1u << 3))) != 0u;
    if(inta & (1u << 0)) emit(sink, sink_ctx, UcsiPpmPhyEventHardResetRx); // I_HARDRST
    if(inta & (1u << 3)) emit(sink, sink_ctx, UcsiPpmPhyEventHardResetSent); // I_HARDSENT
    if(!hard_reset) {
        // The verdict before the collision: one frame is in flight at a time,
        // so the two are for different frames, and with the verdict taken the
        // collision is a GoodCRC's (docs/protocol.md §6).
        if(inta & (1u << 2)) emit(sink, sink_ctx, UcsiPpmPhyEventTxSuccess); // I_TXSENT
        if(inta & (1u << 4)) emit(sink, sink_ctx, UcsiPpmPhyEventTxRetryFail); // I_RETRYFAIL
        if(intr & (1u << 1)) emit(sink, sink_ctx, UcsiPpmPhyEventCollision); // I_COLLISION
    }
    if(inta & (1u << 6)) { // I_TOGDONE
        // Without the result there is no event to deliver: a made-up TOGSS
        // of 0 would read as "toggle still running" and TC would wait for
        // an edge the chip has already produced. The toggle FSM holds its
        // result, so TC reads it again from the tick (docs/protocol.md §2).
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

    // INTERRUPTB bit 0 == I_GCRCSENT — auto-GoodCRC fired in response to a
    // good incoming packet. Treat as "RX has a message" so PRL pulls it.
    // INTERRUPT bit 4 == I_CRC_CHK — a frame with a good CRC is in the FIFO,
    // acknowledged by the chip or not; this one comes first and for every
    // frame, the partner's GoodCRC to ours included.
    bool rx_pending = ((intb & (1u << 0)) != 0u) || ((intr & (1u << 4)) != 0u);

    // Interrupts are not the only way a frame reaches the FIFO: anything that
    // landed while AUTO_CRC was still off (the window between attach and
    // enable_pd) is sitting there with no interrupt to announce it. Draining
    // only on the interrupt leaves it at the head of the FIFO forever, where
    // it shadows every later message. STATUS1 came with the burst.
    if(!rx_pending && !rx_empty) {
        UCSI_LOG_D(ppm, "rx fifo not empty without an interrupt (sts1=%02X)", (unsigned)status1);
        rx_pending = true;
    }

    if(rx_pending) {
        emit(sink, sink_ctx, UcsiPpmPhyEventMessageRx);
        ppm->phy_rx_nonempty_hint = false;
    }

    return UcsiPpmStatusOk;
}
