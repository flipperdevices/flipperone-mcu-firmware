#pragma once

// FUSB302 driver: register layout, and interrupt flags turned into typed
// events for the layers above (docs/protocol.md). No PD or Type-C state logic
// belongs here. All I/O goes through the callbacks in UcsiPpmConfig.

#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"

#ifdef __cplusplus
extern "C" {
#endif

// FUSB302 register bits (datasheet register map).
#define FUSB302_SWITCHES0_MEAS_CC1       (1u << 2)
#define FUSB302_SWITCHES0_MEAS_CC2       (1u << 3)
#define FUSB302_SWITCHES1_TX_CC1         (1u << 0)
#define FUSB302_SWITCHES1_TX_CC2         (1u << 1)
#define FUSB302_SWITCHES1_AUTO_CRC       (1u << 2)
#define FUSB302_SWITCHES1_SPEC_REV_SHIFT 5u
#define FUSB302_SWITCHES1_SPEC_REV_MASK  (0x3u << FUSB302_SWITCHES1_SPEC_REV_SHIFT)
#define FUSB302_MEASURE_MEAS_VBUS        (1u << 6)
// CONTROL0: TX_START and TX_FLUSH clear themselves once the chip acts on them.
#define FUSB302_CONTROL0_TX_START        (1u << 0)
#define FUSB302_CONTROL0_HOST_CUR_SHIFT  2u
#define FUSB302_CONTROL0_HOST_CUR_MASK   (0x3u << FUSB302_CONTROL0_HOST_CUR_SHIFT)
#define FUSB302_CONTROL0_INT_MASK        (1u << 5)
#define FUSB302_CONTROL0_TX_FLUSH        (1u << 6)
#define FUSB302_CONTROL1_RX_FLUSH        (1u << 2)
#define FUSB302_CONTROL2_TOGGLE          (1u << 0)
#define FUSB302_CONTROL2_MODE_SHIFT      1u
// CONTROL2.TOG_RD_ONLY: the toggle stops on Rd only, never on Ra alone. With
// it clear, an e-marked cable with nothing on its far end (Ra on the VCONN
// pin) stopped the toggle as SRC every 160 ms for as long as it was plugged
// in. Type-C needs Rd on a pin before a source leaves Unattached; Ra on both
// is an Audio Accessory, which we do not support.
#define FUSB302_CONTROL2_TOG_RD_ONLY     (1u << 5)
// CONTROL2.TOG_SAVE_PWR: 40 ms tDIS between toggle cycles.
#define FUSB302_CONTROL2_TOG_SAVE_PWR    (1u << 6)
#define FUSB302_CONTROL3_AUTO_RETRY      (1u << 0)
#define FUSB302_CONTROL3_N_RETRIES_SHIFT 1u
#define FUSB302_CONTROL3_N_RETRIES_MASK  (0x3u << FUSB302_CONTROL3_N_RETRIES_SHIFT)
#define FUSB302_CONTROL3_AUTO_SOFTRESET  (1u << 3)
#define FUSB302_CONTROL3_AUTO_HARDRESET  (1u << 4)
#define FUSB302_MASK_M_WAKE              (1u << 2)
#define FUSB302_MASK_M_ALERT             (1u << 3)
#define FUSB302_MASK_M_CRC_CHK           (1u << 4)
#define FUSB302_MASK_M_ACTIVITY          (1u << 6)
#define FUSB302_MASKA_M_SOFTRST          (1u << 1)
#define FUSB302_MASKA_M_SOFTFAIL         (1u << 5)
#define FUSB302_MASKA_M_OCP_TEMP         (1u << 7)
// RESET: SW_RES resets the whole chip, PD_RESET only the PD logic.
#define FUSB302_RESET_SW_RES             (1u << 0)
#define FUSB302_RESET_PD_RESET           (1u << 1)
#define FUSB302_STATUS0_COMP             (1u << 5)

typedef enum {
    UcsiPpmPhyToggleModeSrc,
    UcsiPpmPhyToggleModeSnk,
    UcsiPpmPhyToggleModeDrp,
} UcsiPpmPhyToggleMode;

typedef enum {
    UcsiPpmPhyCcNone, // both off
    UcsiPpmPhyCc1,
    UcsiPpmPhyCc2,
} UcsiPpmPhyCc;

// Raw STATUS1A.TOGSS, interpreted by Type-C. Datasheet values: 000 still
// running, 001/010 SRC on CC1/CC2, 101/110 SNK on CC1/CC2, 111 Audio
// Accessory (Ra on both CC pins), others undefined.
typedef uint8_t UcsiPpmPhyTogss;

typedef enum {
    UcsiPpmPhyEventToggleDone,
    UcsiPpmPhyEventVbusChanged,
    UcsiPpmPhyEventBcLvlChanged,
    UcsiPpmPhyEventCompChanged,
    UcsiPpmPhyEventCollision,
    UcsiPpmPhyEventMessageRx, // RX FIFO has a message (or several)
    UcsiPpmPhyEventTxSuccess, // I_TXSENT: GoodCRC received
    UcsiPpmPhyEventTxRetryFail, // I_RETRYFAIL: retries exhausted
    UcsiPpmPhyEventHardResetRx, // I_HARDRST
    UcsiPpmPhyEventHardResetSent, // I_HARDSENT
} UcsiPpmPhyEventKind;

// BC_LVL means something only while the CC line is idle: during BMC traffic
// the reading is noise. Discard it when cc_busy is set.
typedef struct {
    uint8_t level; // STATUS0.BC_LVL
    bool cc_busy; // STATUS0.ACTIVITY
} UcsiPpmPhyBcLvl;

typedef struct {
    UcsiPpmPhyEventKind kind;
    union {
        UcsiPpmPhyTogss togss; // ToggleDone
        bool vbus_ok; // VbusChanged
        UcsiPpmPhyBcLvl bc_lvl; // BcLvlChanged
        bool comp_above; // CompChanged (STATUS0.COMP)
    } u;
} UcsiPpmPhyEvent;

typedef void (*UcsiPpmPhyEventSink)(void* ctx, const UcsiPpmPhyEvent* event);

// SW_RES, all power blocks on, the interrupt masks of docs/protocol.md §2,
// INT_MASK cleared. Leaves the chip silent: no toggle, no PD, only the Rd on
// both CC pins that the reset leaves.
UcsiPpmStatus ucsi_ppm_phy_init(UcsiPpm* ppm);

// Best-effort: terminations, SWITCHES1 (AUTO_CRC, TX routing) and the toggle
// all off. The chip stays powered.
UcsiPpmStatus ucsi_ppm_phy_deinit(UcsiPpm* ppm);

UcsiPpmStatus ucsi_ppm_phy_sw_reset(UcsiPpm* ppm);

UcsiPpmStatus ucsi_ppm_phy_pd_reset(UcsiPpm* ppm);

// The pump emits UcsiPpmPhyEventToggleDone when the toggle settles on a
// partner.
UcsiPpmStatus ucsi_ppm_phy_start_toggle(UcsiPpm* ppm, UcsiPpmPhyToggleMode mode);

UcsiPpmStatus ucsi_ppm_phy_stop_toggle(UcsiPpm* ppm);

// Reads STATUS1A.TOGSS. The pump already does this on I_TOGDONE; call it
// only when that read failed (phy_toggle_result_pending).
UcsiPpmStatus ucsi_ppm_phy_read_toggle_result(UcsiPpm* ppm, UcsiPpmPhyTogss* out);

// MEAS_CC* in SWITCHES0 and TX_CC* in SWITCHES1 on the given CC pin;
// UcsiPpmPhyCcNone clears both.
UcsiPpmStatus ucsi_ppm_phy_lock_polarity(UcsiPpm* ppm, UcsiPpmPhyCc cc);

// CONTROL0.HOST_CUR. Rp is on the pin only with PU_EN set; its CC detach
// threshold goes with it (ucsi_ppm_phy_set_cc_threshold), written by the
// comparator manager (ucsi_ppm_cmp.c).
UcsiPpmStatus ucsi_ppm_phy_set_host_cur(UcsiPpm* ppm, UcsiPpmRpCurrent current);

// MEASURE on CC at the detach threshold for `current` (docs/protocol.md §2).
UcsiPpmStatus ucsi_ppm_phy_set_cc_threshold(UcsiPpm* ppm, UcsiPpmRpCurrent current);

// Source role on the given CC: sink PDWN bits off, PU_EN on it (on both pins
// when `rp_on_both`, as AttachWait.SRC wants), MEAS_CC* and TX_CC* on it,
// VCONN bits kept.
UcsiPpmStatus ucsi_ppm_phy_set_source_termination(UcsiPpm* ppm, UcsiPpmPhyCc cc, bool rp_on_both);

// Sink role: Rd on both pins, Rp off, MEAS_CC* on the given CC. VCONN bits
// and SWITCHES1 are left alone.
UcsiPpmStatus ucsi_ppm_phy_set_sink_termination(UcsiPpm* ppm, UcsiPpmPhyCc cc);

// SWITCHES0 = 0: no Rp, no Rd, no VCONN, nothing measured. SW_RES leaves Rd
// on both pins (datasheet Table 18), a sink to whatever is attached, so a
// Disabled connector and ErrorRecovery need this written explicitly.
UcsiPpmStatus ucsi_ppm_phy_open_terminations(UcsiPpm* ppm);

// The STATUS0.VBUSOK level, for VBUS that was up before init and so never
// raised I_VBUSOK.
UcsiPpmStatus ucsi_ppm_phy_read_vbusok(UcsiPpm* ppm, bool* out_vbus_ok);

// SWITCHES1 POWERROLE and DATAROLE for the chip's auto-GoodCRC header; keep
// them in step with the roles. Takes no revision: SPEC_REV is pinned to R2.0
// (SWITCHES1_SPEC_REV_R2_0 in ucsi_ppm_phy.c).
UcsiPpmStatus ucsi_ppm_phy_set_msg_header_bits(UcsiPpm* ppm, bool power_role_src, bool data_role_dfp);

// HalError unless SWITCHES1 reads back these roles.
UcsiPpmStatus ucsi_ppm_phy_check_msg_header_bits(UcsiPpm* ppm, bool power_role_src, bool data_role_dfp);

// UcsiPpmPhyPdMsg and its SOP type are in ucsi_ppm_i.h: UcsiPpm holds a
// message by value.

// At attach: PD_RESET, both FIFOs flushed, AUTO_CRC on, CONTROL3 AUTO_RETRY
// with `n_retries` (retries after the first attempt, clamped to 3; see
// ucsi_ppm_prl_retry_count), the toggle stopped last (docs/protocol.md §2).
UcsiPpmStatus ucsi_ppm_phy_enable_pd(UcsiPpm* ppm, uint8_t n_retries);

// Rewrites CONTROL3.N_RETRIES alone, for when the partner's revision becomes
// known after PD was enabled.
UcsiPpmStatus ucsi_ppm_phy_set_retries(UcsiPpm* ppm, uint8_t n_retries);

// Clears SWITCHES1.AUTO_CRC, nothing else.
UcsiPpmStatus ucsi_ppm_phy_disable_pd(UcsiPpm* ppm);

// Logs the registers that govern PD receive and GoodCRC transmit, tagged with
// `when`. One I2C read per register, so call it at transitions, not per event.
void ucsi_ppm_phy_log_config(UcsiPpm* ppm, const char* when);

// CONTROL3.SEND_HARD_RESET; the pump emits UcsiPpmPhyEventHardResetSent once
// it is out.
UcsiPpmStatus ucsi_ppm_phy_send_hard_reset(UcsiPpm* ppm);

// Set the self-clearing flush bit and return without waiting.
UcsiPpmStatus ucsi_ppm_phy_flush_tx(UcsiPpm* ppm);
UcsiPpmStatus ucsi_ppm_phy_flush_rx(UcsiPpm* ppm);

// One burst write to FIFOS, the TX FIFO flushed first; waiting for the
// previous frame's verdict is the caller's job (docs/protocol.md §5). The
// verdict comes from the pump as TxSuccess or TxRetryFail. The header's
// Number of Data Objects is overwritten with `object_count`.
UcsiPpmStatus ucsi_ppm_phy_send_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);

// By when the write of a frame with write_by set must begin, checked with
// the transmit FIFO flushed and, where the product can, with the bus taken
// for the write (config.i2c_write_by).
void ucsi_ppm_phy_set_write_by(UcsiPpm* ppm, uint32_t write_by_ms);

// Reads one frame from the RX FIFO. An empty FIFO returns Ok with
// *out_received false and reads nothing. Call in a loop on MessageRx: several
// frames can queue between events. A token other than SOP, SOP' or SOP''
// flushes the RX FIFO and returns Internal.
UcsiPpmStatus ucsi_ppm_phy_recv_message(UcsiPpm* ppm, UcsiPpmPhyPdMsg* out, bool* out_received);

// Called from inside a receive the moment the SOP token and the header are
// in, before the objects and the CRC are read out: `head` has sop_type and
// header only. That is all a GoodCRC needs, and the partner's tReceive is
// running.
typedef void (*UcsiPpmPhyRxHeadFn)(void* ctx, const UcsiPpmPhyPdMsg* head);

// ucsi_ppm_phy_recv_message with the header callback; NULL for none.
UcsiPpmStatus ucsi_ppm_phy_recv_message_ex(UcsiPpm* ppm, UcsiPpmPhyPdMsg* out, bool* out_received, UcsiPpmPhyRxHeadFn on_head, void* ctx);

// Writes a GoodCRC into the TX FIFO without TXON, flushing the FIFO first;
// ucsi_ppm_phy_tx_start then sends it with one register write instead of the
// whole frame. A TX flush, ucsi_ppm_phy_send_message and the resets drop the
// staged frame (phy_tx_staged); the caller stages it again when idle.
UcsiPpmStatus ucsi_ppm_phy_stage_goodcrc(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* ack);

// CONTROL0.TX_START: sends what the TX FIFO holds.
UcsiPpmStatus ucsi_ppm_phy_tx_start(UcsiPpm* ppm);

// The VBUS threshold the comparator can be set to nearest `voltage_mv`, up or
// down: its DAC steps 420 mV (FUSB302 vMDACstepVBUS), from 420 mV to
// 26.88 V.
uint16_t ucsi_ppm_phy_vbus_threshold_mv(uint16_t voltage_mv, bool round_up);

// MEASURE on VBUS with the lowest MDAC threshold >= `voltage_mv` (exact for
// one ucsi_ppm_phy_vbus_threshold_mv returns). COMP follows only after the
// comparator settles (docs/protocol.md §8): ucsi_ppm_phy_read_comp comes a
// tick later, and the CC detach threshold goes back after it. The comparator
// manager owns the sequence (ucsi_ppm_cmp.c).
UcsiPpmStatus ucsi_ppm_phy_arm_vbus_compare(UcsiPpm* ppm, uint16_t voltage_mv);

// STATUS0.COMP: whether the input MEASURE selects is above its threshold.
UcsiPpmStatus ucsi_ppm_phy_read_comp(UcsiPpm* ppm, bool* above);

// STATUS0.BC_LVL of the CC pin MEAS_CC* selects. Datasheet: 00 below 200 mV,
// 01 below 660 mV, 10 below 1.23 V, 11 above. Trust it only while the line
// is idle (docs/type-c.md §2).
UcsiPpmStatus ucsi_ppm_phy_read_bc_lvl(UcsiPpm* ppm, uint8_t* out_bc_lvl);

// One STATUS0 read, as it bears on CC: BC_LVL as above, COMP (with MEASURE
// on CC, whether the pin is above the MDAC threshold), VBUSOK, and ACTIVITY
// (the line busy, BC_LVL meaningless).
typedef struct {
    uint8_t bc_lvl;
    bool comp_above;
    bool vbus_ok;
    bool busy;
} UcsiPpmPhyCcSample;

UcsiPpmStatus ucsi_ppm_phy_read_cc_sample(UcsiPpm* ppm, UcsiPpmPhyCcSample* out);

// One burst read of the interrupt and status registers (the read clears the
// interrupts), delivered to `sink` as events in the order of
// docs/protocol.md §3. `sink` runs synchronously and may not call back into
// the core (docs/integration.md §2).
UcsiPpmStatus ucsi_ppm_phy_pump(UcsiPpm* ppm, UcsiPpmPhyEventSink sink, void* sink_ctx);

// True while the chip holds INT_N low: an interrupt register has a bit the
// pump has not read yet. False when there is no pin to read.
bool ucsi_ppm_phy_int_asserted(const UcsiPpm* ppm);

#ifdef __cplusplus
}
#endif
