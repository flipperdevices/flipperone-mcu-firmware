#pragma once

// L4 PHY driver — minimal FUSB302 wrapper for the ucsi_ppm library.
// What it does and why: docs/protocol.md.
//
// This driver intentionally has *no* PD or Type-C state-machine logic — it
// only knows FUSB302 register layout and translates raw INT flags into
// typed events for L3 (Type-C SM / PRL / PE).
//
// All I/O goes through the I²C callbacks in UcsiPpmConfig; the driver does
// not depend on Furi/Pico HAL directly.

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
// CONTROL0: TX_START and TX_FLUSH clear themselves once the chip has acted
// on them.
#define FUSB302_CONTROL0_TX_START        (1u << 0)
#define FUSB302_CONTROL0_HOST_CUR_SHIFT  2u
#define FUSB302_CONTROL0_HOST_CUR_MASK   (0x3u << FUSB302_CONTROL0_HOST_CUR_SHIFT)
#define FUSB302_CONTROL0_INT_MASK        (1u << 5)
#define FUSB302_CONTROL0_TX_FLUSH        (1u << 6)
#define FUSB302_CONTROL1_RX_FLUSH        (1u << 2)
#define FUSB302_CONTROL2_TOGGLE          (1u << 0)
#define FUSB302_CONTROL2_MODE_SHIFT      1u
// CONTROL2.TOG_RD_ONLY: the toggle stops only on Rd, never on Ra alone. An
// e-marked cable with nothing on its far end presents Ra on the VCONN pin,
// and with this clear the chip settled on it as SRC every 160 ms: AttachWait,
// BC_LVL check fails, chip reset, toggle again, for as long as the cable was
// in — I2C traffic and log noise with no partner anywhere. Type-C needs Rd on
// a pin (or Ra on both, the Audio Accessory we do not support) before a
// source may leave Unattached, so Ra on one pin should never stop us.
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

// CONTROL2.MODE values (datasheet §6.x; fusb302_reg.h Fusb302Control2RegBits).
typedef enum {
    UcsiPpmPhyToggleModeSrc, // SRC polling — Rp-only
    UcsiPpmPhyToggleModeSnk, // SNK polling — Rd-only
    UcsiPpmPhyToggleModeDrp, // DRP polling — alternating Rp/Rd
} UcsiPpmPhyToggleMode;

// Active CC pin selection for TX/RX routing.
typedef enum {
    UcsiPpmPhyCcNone, // both off (no orientation locked)
    UcsiPpmPhyCc1,
    UcsiPpmPhyCc2,
} UcsiPpmPhyCc;

// Raw TOGSS field (STATUS1A bits 5:3). Interpretation belongs in L3; we just
// surface the bits. Values per datasheet:
//   0b000 — toggle still running (shouldn't appear with I_TOGDONE asserted)
//   0b001 — settled to SRC on CC1
//   0b010 — settled to SRC on CC2
//   0b101 — settled to SNK on CC1
//   0b110 — settled to SNK on CC2
//   0b111 — Audio Accessory (Ra on both CC; SRC1 state)
typedef uint8_t UcsiPpmPhyTogss;

// Events emitted by the pump. Several events carry extra data the pump
// pre-reads to spare L3 a second I²C round-trip.
typedef enum {
    UcsiPpmPhyEventToggleDone,
    UcsiPpmPhyEventVbusChanged,
    UcsiPpmPhyEventBcLvlChanged,
    UcsiPpmPhyEventCompChanged,
    UcsiPpmPhyEventCollision,
    UcsiPpmPhyEventMessageRx, // RX FIFO has a message (or several)
    UcsiPpmPhyEventTxSuccess, // I_TXSENT — GoodCRC received
    UcsiPpmPhyEventTxRetryFail, // I_RETRYFAIL — retries exhausted
    UcsiPpmPhyEventHardResetRx, // I_HARDRST
    UcsiPpmPhyEventHardResetSent, // I_HARDSENT
} UcsiPpmPhyEventKind;

// BC_LVL is a level measured on the active CC pin, so it is only meaningful
// while the line is idle — during BMC traffic CC swings across the whole
// range and the reading is noise. STATUS0.ACTIVITY says which of the two we
// sampled, and consumers must discard the reading when it is set.
typedef struct {
    uint8_t level; // 2-bit STATUS0.BC_LVL
    bool cc_busy; // STATUS0.ACTIVITY — reading is not trustworthy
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

// Brings up FUSB302: SW_RESET, POWER=0x0F (all blocks on), all relevant
// interrupt masks open, global INT_MASK = 0. After init the chip is silent:
// no TOGGLE running, no PD, only the Rd on both pins that the reset leaves.
// L3 starts the desired activity via the calls below.
UcsiPpmStatus ucsi_ppm_phy_init(UcsiPpm* ppm);

// Best-effort teardown: terminations Open (Rd/Rp/VCONN all off), AUTO_CRC
// off, TOGGLE off. Leaves chip powered but inert.
UcsiPpmStatus ucsi_ppm_phy_deinit(UcsiPpm* ppm);

// Full software reset (RESET.SW_RESET = 1). Resets all registers to default.
// Used internally by init and by ucsi_ppm_reset.
UcsiPpmStatus ucsi_ppm_phy_sw_reset(UcsiPpm* ppm);

// PD-only reset (RESET.PD_RESET = 1): clears FIFOs, MessageID counters,
// retry counter. Used by ucsi_ppm_phy_enable_pd at attach.
UcsiPpmStatus ucsi_ppm_phy_pd_reset(UcsiPpm* ppm);

// Starts FUSB302 auto-toggling in the selected mode. Emits TOGGLE_DONE when
// the chip detects a partner.
UcsiPpmStatus ucsi_ppm_phy_start_toggle(UcsiPpm* ppm, UcsiPpmPhyToggleMode mode);

// Stops auto-toggle (CONTROL2.TOGGLE = 0).
UcsiPpmStatus ucsi_ppm_phy_stop_toggle(UcsiPpm* ppm);

// Reads STATUS1A.TOGSS. Caller must consult this after a TOGGLE_DONE event
// (or read it explicitly when needed).
UcsiPpmStatus ucsi_ppm_phy_read_toggle_result(UcsiPpm* ppm, UcsiPpmPhyTogss* out);

// Locks polarity on the given CC pin (MEAS_CC* in SWITCHES0, TX_CC* in
// SWITCHES1). Pass UcsiPpmPhyCcNone to clear both.
UcsiPpmStatus ucsi_ppm_phy_lock_polarity(UcsiPpm* ppm, UcsiPpmPhyCc cc);

// Sets advertised Rp current (CONTROL0.HOST_CUR). Only meaningful when
// SWITCHES0.PU_EN* is enabled.
UcsiPpmStatus ucsi_ppm_phy_set_rp_current(UcsiPpm* ppm, UcsiPpmRpCurrent current);

// Configures SWITCHES0 for source role on the given CC: clears the sink
// PDWN bits, asserts PU_EN for the active CC (for both CCs when
// `rp_on_both`, as AttachWait.SRC wants), routes MEAS to the active CC.
// Call once after TOGGLE_DONE picks SRC — the chip's toggle FSM does NOT
// keep PU_EN latched on its own.
UcsiPpmStatus ucsi_ppm_phy_set_source_termination(UcsiPpm* ppm, UcsiPpmPhyCc cc, bool rp_on_both);

// Configures SWITCHES0 for sink role: Rd on both pins, Rp off, MEAS routed
// to the given CC. Call once after TOGGLE_DONE picks SNK. Explicit for the
// same reason as the source side, and because after
// ucsi_ppm_phy_open_terminations the PDWN bits are definitely clear.
UcsiPpmStatus ucsi_ppm_phy_set_sink_termination(UcsiPpm* ppm, UcsiPpmPhyCc cc);

// SWITCHES0 = 0: no Rp, no Rd, no VCONN, nothing measured — the connector
// presents as nothing at all. Not what SW_RESET leaves behind: the register
// resets to 0x03, Rd on both pins, so a freshly reset chip looks like a sink
// to whatever is attached. A Disabled connector and a disconnect the partner
// has to notice (ErrorRecovery) both need this written explicitly.
UcsiPpmStatus ucsi_ppm_phy_open_terminations(UcsiPpm* ppm);

// Reads the current STATUS0.VBUSOK level — non-edge polling, useful when
// the partner's VBUS was already up before phy_init ran (no I_VBUSOK edge
// ever fired so the event-driven path misses it).
UcsiPpmStatus ucsi_ppm_phy_read_vbusok(UcsiPpm* ppm, bool* out_vbus_ok);

// Sets the header bits FUSB302 uses to build auto-GoodCRC responses:
// SWITCHES1.{POWER_ROLE, DATA_ROLE, SPEC_REV}. Must reflect the current
// negotiated PD state.
// Takes no revision: SWITCHES1.SPEC_REV is pinned to what the chip supports,
// and passing the negotiated revision through here is what broke auto-GoodCRC.
UcsiPpmStatus ucsi_ppm_phy_set_msg_header_bits(UcsiPpm* ppm, bool power_role_src, bool data_role_dfp);

// PD messages
//
// UCSI_PPM_PHY_MAX_OBJECTS, UcsiPpmPhySopType and UcsiPpmPhyPdMsg live in
// ucsi_ppm_i.h: the UcsiPpm struct holds a deferred outgoing message by value,
// and this header already depends on that struct, so the definitions have to sit
// below it in the include graph rather than here.

// Enables PD reception: SWITCHES1.AUTO_CRC = 1, CONTROL3.{AUTO_RETRY,
// N_RETRIES}. Pass n_retries in 0..3 (datasheet field is "retries beyond
// the initial attempt"; nRetryCount, 2 or 3 by the partner's revision —
// ucsi_ppm_prl_retry_count).
UcsiPpmStatus ucsi_ppm_phy_enable_pd(UcsiPpm* ppm, uint8_t n_retries);

// Rewrites CONTROL3.N_RETRIES alone, for when the partner's revision becomes
// known after PD was enabled.
UcsiPpmStatus ucsi_ppm_phy_set_retries(UcsiPpm* ppm, uint8_t n_retries);

// Disables AUTO_CRC. Used when partner detaches.
UcsiPpmStatus ucsi_ppm_phy_disable_pd(UcsiPpm* ppm);

// Logs the registers that govern PD receive and GoodCRC transmit, tagged with
// `when`. Costs five I2C reads, so call it at transitions, not per event.
void ucsi_ppm_phy_log_config(UcsiPpm* ppm, const char* when);

// Triggers Hard Reset BMC pattern (CONTROL3.SEND_HARD_RESET = 1).
// Self-clearing in hardware; emits HARD_RESET_SENT event on completion.
UcsiPpmStatus ucsi_ppm_phy_send_hard_reset(UcsiPpm* ppm);

// FIFO management. Both are non-blocking writes of the corresponding flush
// bit; FUSB302 self-clears them. docs/protocol.md §5.
UcsiPpmStatus ucsi_ppm_phy_flush_tx(UcsiPpm* ppm);
UcsiPpmStatus ucsi_ppm_phy_flush_rx(UcsiPpm* ppm);

// Encodes the PD message into the FUSB302 TX FIFO and triggers transmission
// via a single I²C burst write to the FIFOS register:
//   SOP destination tokens (4 bytes) +
//   PACKSYM with payload length +
//   PD message header (2 bytes, little-endian) +
//   data objects (4 bytes each, little-endian) +
//   JAMCRC + EOP + TXOFF + TXON
//
// The hardware computes CRC32, encodes BMC, and transmits. Completion
// surfaces later via `pump` as TxSuccess (I_TXSENT) or TxRetryFail
// (I_RETRYFAIL). The TX FIFO is flushed first, so a staged GoodCRC or the
// remains of a collided frame cannot go out in front of this one; waiting
// for the previous frame's verdict is the caller's job (docs/protocol.md §5).
//
// The "Number of Data Objects" field (header bits 14:12) is overwritten to
// match `object_count` so the spec invariant (PD R3.0 §6.2.1.1.5) holds
// even if the caller's header value is stale.
UcsiPpmStatus ucsi_ppm_phy_send_message(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg);

// Reads one PD message from the RX FIFO into `*out`. Drains:
//   1 byte SOP token + 2 bytes header + 4*N bytes objects + 4 bytes CRC32
//
// The CRC has already been validated by FUSB302 auto-GoodCRC (any failure
// surfaces as the chip ignoring the message and never raising I_GCRCSENT);
// the trailing 4 bytes are read out and discarded.
//
// On an empty FIFO (STATUS1.RX_EMPTY=1) returns Ok with *out_received=false
// and consumes no FIFO bytes. On non-empty: *out_received=true and *out is
// populated. Caller should call this in a loop after I_GCRCSENT — multiple
// messages can stack between events.
//
// Receiving SOP'_DEBUG or SOP''_DEBUG tokens (we don't enable those code
// paths in v1) returns Internal as a "chip in unexpected state" signal.
UcsiPpmStatus ucsi_ppm_phy_recv_message(UcsiPpm* ppm, UcsiPpmPhyPdMsg* out, bool* out_received);

// Called from inside a receive the moment the SOP token and the header are
// in, before the objects and the CRC are read out: `head` has sop_type and
// header, nothing else. A GoodCRC needs no more than that, and the partner's
// tReceive clock is running.
typedef void (*UcsiPpmPhyRxHeadFn)(void* ctx, const UcsiPpmPhyPdMsg* head);

// ucsi_ppm_phy_recv_message with the header callback; NULL for none.
UcsiPpmStatus ucsi_ppm_phy_recv_message_ex(UcsiPpm* ppm, UcsiPpmPhyPdMsg* out, bool* out_received, UcsiPpmPhyRxHeadFn on_head, void* ctx);

// Writes a GoodCRC into the TX FIFO without starting the transmitter: it
// goes out when ucsi_ppm_phy_tx_start is written, one two-byte I2C
// transaction instead of the twelve-byte frame. A frame already staged is
// flushed first. ucsi_ppm_phy_send_message, the flushes and the resets drop
// the staged frame (phy_tx_staged); the caller re-stages when idle.
UcsiPpmStatus ucsi_ppm_phy_stage_goodcrc(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* ack);

// CONTROL0.TX_START: sends what the TX FIFO holds.
UcsiPpmStatus ucsi_ppm_phy_tx_start(UcsiPpm* ppm);

// One-shot VBUS threshold check. Programs MEASURE with MEAS_VBUS=1 and the
// MDAC value closest to (and >=) `voltage_mv`, then reads STATUS0.COMP.
// `*above` is set to true if VBUS is currently above the threshold.
//
// Resolution is coarse — VBUS is divided by 10 inside the chip, so the
// effective MDAC step is 420 mV. The threshold rounds **up** to keep
// "above X mV" detections conservative (the actual threshold is >= X mV).
// Used for vSafe0V / vSafe5V detection (docs/protocol.md §2).
UcsiPpmStatus ucsi_ppm_phy_measure_vbus_threshold(UcsiPpm* ppm, uint16_t voltage_mv, bool* above);

// Arms continuous VBUS threshold monitoring. Programs MEASURE the same way
// as `measure_vbus_threshold` but doesn't read STATUS0 — instead, I_COMP_CHNG
// fires whenever VBUS crosses the threshold in either direction (subsequent
// `pump` calls emit `UcsiPpmPhyEventCompChanged` with `comp_above`).
// Used by PE during Hard Reset / PR_Swap (docs/integration.md §1: the policy
// engine drives the chip directly here).
UcsiPpmStatus ucsi_ppm_phy_arm_vbus_compare(UcsiPpm* ppm, uint16_t voltage_mv);

// Reads STATUS0.BC_LVL (2-bit field). Used by Type-C SM after polarity lock
// to determine partner Rp current level for `Power Operation Mode` in
// GET_CONNECTOR_STATUS (docs/type-c.md §2):
//   0b00 — < 200 mV (no Rd / not present)
//   0b01 — > 200 mV, < 660 mV  (USB Default 80 µA / 500 mA)
//   0b10 — > 660 mV, < 1.23 V  (1.5 A capability)
//   0b11 — > 1.23 V            (3 A capability)
// Caller must ensure SWITCHES0.MEAS_CC{1,2} is set on the active CC pin
// before calling.
UcsiPpmStatus ucsi_ppm_phy_read_bc_lvl(UcsiPpm* ppm, uint8_t* out_bc_lvl);

// Reads INTERRUPT, INTERRUPTA, INTERRUPTB (which clears them in HW) and
// emits a typed event for each asserted bit via `sink`. Bits whose
// follow-up state is needed (TOGSS, VBUSOK, BC_LVL, COMP) are read and
// included in the event. Call from `ucsi_ppm_tick` or right after
// `ucsi_ppm_notify_fusb302_irq` raised its flag.
//
// The sink callback is invoked synchronously from this function; it must
// not call back into ucsi_ppm public API (docs/integration.md §2).
UcsiPpmStatus ucsi_ppm_phy_pump(UcsiPpm* ppm, UcsiPpmPhyEventSink sink, void* sink_ctx);

// True while the chip holds INT_N low: an interrupt register has a bit the
// pump has not read yet. False when there is no pin to read.
bool ucsi_ppm_phy_int_asserted(const UcsiPpm* ppm);

#ifdef __cplusplus
}
#endif
