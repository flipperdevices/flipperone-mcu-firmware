#pragma once

#include "ucsi_ppm.h"

#ifdef __cplusplus
extern "C" {
#endif

#define UCSI_PPM_PHY_MAX_OBJECTS 7

// Frames PE may have queued and not yet on the wire. One drain of the receive
// FIFO answers each frame it delivers at most once, and PE's own AMS adds one
// more; the FIFO holds three frames at the most.
#define UCSI_PPM_PRL_TX_QUEUE_LEN 4u

// Only SOP is ever sent. The PHY encodes and decodes SOP' and SOP'' too; PE
// drops what arrives on them.
typedef enum {
    UcsiPpmPhySopTypeSop, // port partner
    UcsiPpmPhySopTypeSopPrime, // first cable plug
    UcsiPpmPhySopTypeSopDoublePrime, // second cable plug
} UcsiPpmPhySopType;

typedef struct {
    UcsiPpmPhySopType sop_type;
    uint16_t header;
    uint32_t objects[UCSI_PPM_PHY_MAX_OBJECTS];
    uint8_t object_count; // 0 for a control message
    // Set by PE on the first message of an AMS of ours. The partner's frame
    // in place of its GoodCRC parks this one for a retry and is a Protocol
    // Error for any other (docs/protocol.md §4). The PHY ignores it.
    bool ams_first;
    // Set by PE on a frame that must not start late: the PHY does not begin
    // its write to the chip at or past the time PE gave for this try
    // (ucsi_ppm_phy_set_write_by), and answers Busy.
    bool write_by;
} UcsiPpmPhyPdMsg;

// Message Type field of the PD Message Header (PD R3.2 Tables 6.4 and 6.5).
// Control and Data types share numbers; the Number of Data Objects tells
// them apart.
#define PD_MSG_TYPE_GOODCRC            0x01u
#define PD_MSG_TYPE_ACCEPT             0x03u
#define PD_MSG_TYPE_REJECT             0x04u
#define PD_MSG_TYPE_PING               0x05u
#define PD_MSG_TYPE_PS_RDY             0x06u
#define PD_MSG_TYPE_GET_SOURCE_CAP     0x07u
#define PD_MSG_TYPE_GET_SINK_CAP       0x08u
#define PD_MSG_TYPE_DR_SWAP            0x09u
#define PD_MSG_TYPE_PR_SWAP            0x0Au
#define PD_MSG_TYPE_VCONN_SWAP         0x0Bu
#define PD_MSG_TYPE_WAIT               0x0Cu
#define PD_MSG_TYPE_SOFT_RESET         0x0Du
#define PD_MSG_TYPE_NOT_SUPPORTED      0x10u
#define PD_MSG_TYPE_GET_SOURCE_CAP_EXT 0x11u
#define PD_MSG_TYPE_GET_STATUS         0x12u
#define PD_MSG_TYPE_GET_SINK_CAP_EXT   0x16u
#define PD_MSG_TYPE_GET_REVISION       0x18u
#define PD_MSG_TYPE_SOURCE_CAPS_DATA   0x01u
#define PD_MSG_TYPE_REQUEST_DATA       0x02u
#define PD_MSG_TYPE_SINK_CAPS_DATA     0x04u
#define PD_MSG_TYPE_VENDOR_DEFINED     0x0Fu

// Extended Message types (PD R3.2 Table 6.47), a namespace of their own.
#define PD_EXT_MSG_TYPE_SOURCE_CAPS       0x01u
#define PD_EXT_MSG_TYPE_STATUS            0x02u
#define PD_EXT_MSG_TYPE_FW_UPDATE_REQUEST 0x0Au

// Structured VDM Header (PD R3.2 Table 6.33).
#define VDM_HDR_STRUCTURED_BIT (1u << 15)
#define VDM_HDR_CMD_TYPE_SHIFT 6u
#define VDM_HDR_CMD_TYPE_MASK  (0x3u << VDM_HDR_CMD_TYPE_SHIFT)
#define VDM_CMD_TYPE_REQ       0x0u
#define VDM_CMD_TYPE_ACK       0x1u
#define VDM_CMD_TYPE_NAK       0x2u
#define VDM_CMD_TYPE_BUSY      0x3u

// Specification Revision field of the PD Message Header (PD R3.2 Table 6.2).
// 00b (R1.0, deprecated) is never sent, and an incoming 00b reads as R2.0
// (docs/protocol.md §7).
#define UCSI_PPM_SPEC_REV_1_0 0x0u
#define UCSI_PPM_SPEC_REV_2_0 0x1u
#define UCSI_PPM_SPEC_REV_3_0 0x2u

// Register file layout (UCSI 3.0 Table 4-1).
#define UCSI_PPM_REGFILE_SIZE 528u

// A chip that could not be read to the end is tried again this often, for so
// long; then the port starts over, and a chip still silent is tried at the
// slow pace (docs/protocol.md §3).
#define UCSI_PPM_PHY_UNREAD_RETRY_MS 1u
#define UCSI_PPM_PHY_UNREAD_MAX_MS   50u
#define UCSI_PPM_PHY_STUCK_RETRY_MS  100u

#define UCSI_PPM_OFFSET_VERSION     0u
#define UCSI_PPM_SIZE_VERSION       3u
#define UCSI_PPM_OFFSET_RESERVED1   3u
#define UCSI_PPM_SIZE_RESERVED1     1u
#define UCSI_PPM_OFFSET_CCI         4u
#define UCSI_PPM_SIZE_CCI           4u
#define UCSI_PPM_OFFSET_CONTROL     8u
#define UCSI_PPM_SIZE_CONTROL       8u
#define UCSI_PPM_OFFSET_MESSAGE_IN  16u
#define UCSI_PPM_SIZE_MESSAGE_IN    255u
#define UCSI_PPM_OFFSET_RESERVED2   271u
#define UCSI_PPM_SIZE_RESERVED2     1u
#define UCSI_PPM_OFFSET_MESSAGE_OUT 272u
#define UCSI_PPM_SIZE_MESSAGE_OUT   255u
#define UCSI_PPM_OFFSET_RESERVED3   527u
#define UCSI_PPM_SIZE_RESERVED3     1u

// The opcode byte. A write starting here that leaves it non-zero runs the
// command (docs/ucsi-commands.md §1).
#define UCSI_PPM_OFFSET_CONTROL_COMMAND UCSI_PPM_OFFSET_CONTROL

// UCSI command opcodes (UCSI 3.0 Table A-1).
#define UCSI_PPM_OPCODE_PPM_RESET                0x01u
#define UCSI_PPM_OPCODE_CANCEL                   0x02u
#define UCSI_PPM_OPCODE_CONNECTOR_RESET          0x03u
// CONNECTOR_RESET Reset Type: 0 is Hard Reset, 1 Data Reset.
#define UCSI_PPM_CONNECTOR_RESET_DATA            1u
#define UCSI_PPM_OPCODE_ACK_CC_CI                0x04u
#define UCSI_PPM_OPCODE_SET_NOTIFICATION_ENABLE  0x05u
#define UCSI_PPM_OPCODE_GET_CAPABILITY           0x06u
#define UCSI_PPM_OPCODE_GET_CONNECTOR_CAPABILITY 0x07u
#define UCSI_PPM_OPCODE_SET_CCOM                 0x08u
#define UCSI_PPM_OPCODE_SET_UOR                  0x09u
#define UCSI_PPM_OPCODE_SET_PDR                  0x0Bu
#define UCSI_PPM_OPCODE_GET_CURRENT_CAM          0x0Eu
#define UCSI_PPM_OPCODE_GET_PDOS                 0x10u
#define UCSI_PPM_OPCODE_GET_CABLE_PROPERTY       0x11u
#define UCSI_PPM_OPCODE_GET_CONNECTOR_STATUS     0x12u
#define UCSI_PPM_OPCODE_GET_ERROR_STATUS         0x13u
#define UCSI_PPM_OPCODE_SET_POWER_LEVEL          0x14u
#define UCSI_PPM_OPCODE_SET_SINK_PATH            0x1Cu
#define UCSI_PPM_OPCODE_SET_PDOS                 0x1Du
#define UCSI_PPM_OPCODE_MAX                      0x22u

// CCI bits (UCSI 3.0 Table 4-3).
#define UCSI_PPM_CCI_END_OF_MESSAGE         (1u << 0)
#define UCSI_PPM_CCI_CONNECTOR_CHANGE_SHIFT 1u
#define UCSI_PPM_CCI_CONNECTOR_CHANGE_MASK  (0x7Fu << 1)
#define UCSI_PPM_CCI_DATA_LENGTH_SHIFT      8u
#define UCSI_PPM_CCI_DATA_LENGTH_MASK       (0xFFu << 8)
#define UCSI_PPM_CCI_VENDOR_DEFINED         (1u << 16)
#define UCSI_PPM_CCI_SECURITY_REQUEST       (1u << 23)
#define UCSI_PPM_CCI_FW_UPDATE_REQUEST      (1u << 24)
#define UCSI_PPM_CCI_NOT_SUPPORTED          (1u << 25)
#define UCSI_PPM_CCI_CANCEL_COMPLETED       (1u << 26)
#define UCSI_PPM_CCI_RESET_COMPLETED        (1u << 27)
#define UCSI_PPM_CCI_BUSY                   (1u << 28)
#define UCSI_PPM_CCI_ACK_COMMAND            (1u << 29)
#define UCSI_PPM_CCI_ERROR                  (1u << 30)
#define UCSI_PPM_CCI_COMMAND_COMPLETED      (1u << 31)

// SET_NOTIFICATION_ENABLE (UCSI 3.0 Table 6-9). Bits 1..15 are the positions
// of the Connector Status Change bitmap, so they gate its alerts directly.
// The exception is Sink Path Status Change, bit 16 here and 13 there, which
// nothing raises (docs/ucsi-commands.md §4).
#define UCSI_PPM_NOTIF_CMD_COMPLETED         (1u << 0)

// ACK_CC_CI acknowledge bits in CONTROL (UCSI 3.0 Table 6-7).
#define UCSI_PPM_ACK_CC_CI_BYTE                       2u
#define UCSI_PPM_ACK_CC_CI_CONNECTOR_CHANGE_ACK       (1u << 0)
#define UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK      (1u << 1)

// Error Information bits (UCSI 3.0 Table 6-48).
#define UCSI_PPM_ERR_UNRECOGNIZED_COMMAND       (1u << 0)
#define UCSI_PPM_ERR_NONEXISTENT_CONNECTOR      (1u << 1)
#define UCSI_PPM_ERR_INVALID_CMD_PARAMS         (1u << 2)
#define UCSI_PPM_ERR_INCOMPATIBLE_PARTNER       (1u << 3)
#define UCSI_PPM_ERR_CC_COMMUNICATION           (1u << 4)
#define UCSI_PPM_ERR_DEAD_BATTERY               (1u << 5)
#define UCSI_PPM_ERR_CONTRACT_NEGOTIATION       (1u << 6)
#define UCSI_PPM_ERR_OVERCURRENT                (1u << 7)
#define UCSI_PPM_ERR_UNDEFINED                  (1u << 8)
#define UCSI_PPM_ERR_PARTNER_REJECTED_SWAP      (1u << 9)
#define UCSI_PPM_ERR_HARD_RESET                 (1u << 10)
#define UCSI_PPM_ERR_PPM_POLICY_CONFLICT        (1u << 11)
#define UCSI_PPM_ERR_SWAP_REJECTED              (1u << 12)
#define UCSI_PPM_ERR_REVERSE_CURRENT_PROTECTION (1u << 13)
#define UCSI_PPM_ERR_SET_SINK_PATH_REJECTED     (1u << 14)

// Every command completes inside dispatch, so there is no Busy state
// (docs/ucsi-commands.md §2).
typedef enum {
    UcsiPpmCmdStateIdle = 0,
    UcsiPpmCmdStateWaitForAck,
} UcsiPpmCmdState;

typedef enum {
    UcsiPpmLifecycleAllocated,
    UcsiPpmLifecycleInitialized,
} UcsiPpmLifecycle;

// An explicit contract (docs/ucsi-commands.md, Terms): from the PS_RDY that
// made it until a detach, a reset, a PR_Swap or VBUS lost ends it. A
// renegotiation runs ahead of it in pe_requested_pdo_index and
// pe_current_rdo and leaves it as it was until its own PS_RDY.
typedef struct {
    bool in_place;
    // As a sink the current of our RDO, as a source the PDO's.
    uint16_t voltage_mv;
    uint16_t current_ma;
    uint8_t pdo_index; // 1-based
    uint32_t rdo; // GET_CONNECTOR_STATUS reports it
} UcsiPpmPeContract;

#define UCSI_PPM_PE_SNK_BOUND_VOLTAGES 8u

// A bound on what we may draw as a sink: `ma` with VBUS at any of `mv` or on
// its way between them (docs/type-c.md §3). Voltages past the array set
// `overflow`, and the draw falls to iSnkStdby.
typedef struct {
    bool active;
    bool overflow;
    uint8_t count;
    uint16_t mv[UCSI_PPM_PE_SNK_BOUND_VOLTAGES];
    uint16_t ma;
} UcsiPpmPeSnkBound;

// A switch the product refused: how often, and when last.
typedef struct {
    uint16_t failures;
    uint32_t at_ms;
} UcsiPpmPwrRetry;

struct UcsiPpm {
    UcsiPpmLifecycle lifecycle;
    UcsiPpmConfig config;
    uint8_t regfile[UCSI_PPM_REGFILE_SIZE];

    UcsiPpmCmdState cmd_state;
    uint32_t notification_mask;

    // SET_CCOM's mode; init and PPM_RESET put back the configured one.
    UcsiPpmCcOperationMode current_cc_operation_mode;

    // Accept Swaps of SET_UOR and SET_PDR: our answer to the partner's
    // DR_Swap and PR_Swap. True after init and PPM_RESET.
    bool accept_dr_swap;
    bool accept_pr_swap;

    // Whether we draw from the partner's VBUS. SET_SINK_PATH may switch it off
    // while we sink; detach, init and PPM_RESET put it back on.
    bool sink_path_enabled;

    // A SET_PDOS series being collected (docs/ucsi-commands.md §7).
    // set_pdos_next_index is the Data Index the next chunk must carry, 0
    // when no series is open.
    UcsiPpmPdoList set_pdos_stage;
    uint8_t set_pdos_stage_total;
    uint8_t set_pdos_next_index;
    bool set_pdos_stage_source;
    // PDOs the last accepted chunk added: a retry of that chunk replaces
    // them instead of appending.
    uint8_t set_pdos_last_chunk;
    // The product's own lists, put back by PPM_RESET over what SET_PDOS
    // installed.
    UcsiPpmPdoList product_source_caps;
    UcsiPpmPdoList product_sink_caps;

    // Error Information (docs/ucsi-commands.md §3): a failed command replaces
    // it, an Error connector change ORs its bit in, GET_ERROR_STATUS and
    // PPM_RESET clear it. ACK_CC_CI does not: the Linux ucsi driver ACKs a
    // failed command before it reads the error.
    uint16_t error_info;

    // Set from any context, consumed by the tick. The notifications and the
    // tick's take use an atomic read-modify-write, so a flag raised from an
    // interrupt meanwhile is kept (docs/integration.md §2).
    volatile uint32_t pending_flags;

    // The chip may hold interrupts or a frame we have not read, or some of
    // them may be lost to a failed read (docs/protocol.md §3). Until it is
    // read PRL and PE stand still; _since: when that began, _pumped_at: the
    // last try. _given_up: the port has started over for it, the tries are slow.
    bool phy_unread;
    bool phy_given_up;
    bool phy_lost;
    uint32_t phy_unread_since_ms;
    // When the chip first told of what is being read; a frame that came later
    // among the unread passes for that old. The time our supply has to go on
    // after the partner's message runs from here, not from the reading.
    uint32_t phy_heard_at_ms;
    uint32_t phy_pumped_at_ms;

    // CONTROL0 as last written, without its self-clearing bits. TX_FLUSH and
    // TX_START are written on top of it, not read-modify-written: they sit on
    // the path that has to beat the partner's tReceive.
    uint8_t phy_control0;
    // The pump's burst saw STATUS1.RX_EMPTY clear, so the next receive skips
    // its own read. Cleared by anything that empties the FIFO in between.
    bool phy_rx_nonempty_hint;
    // The toggle finished but its result could not be read; TC reads it
    // again from the tick (docs/protocol.md §2).
    bool phy_toggle_result_pending;
    // A GoodCRC with this header sits in the TX FIFO, to go out on TX_START
    // alone (docs/protocol.md §4). Anything else written to the FIFO flushes
    // it first.
    bool phy_tx_staged;
    uint16_t phy_tx_staged_header;

    // Power Path (ucsi_ppm_pwr.c): our supply and the VBUS discharge path,
    // as last told to the product.
    bool pwr_source_on;
    // The voltage the supply was last set to, 0 while it is off, and when
    // the last power_supply_set returned.
    uint16_t pwr_source_mv;
    uint32_t pwr_source_set_at_ms;
    // The product reported the supply last set ready.
    bool pwr_supply_ready;
    // The product refused an "off": asked again until it takes it.
    bool pwr_off_pending;
    UcsiPpmPwrRetry pwr_off_retry;
    // The discharge path as asked, and as the product confirmed it
    // (UcsiPpmPwrSwitch): a refused write leaves it unknown, asked again.
    bool pwr_discharge_wanted;
    uint8_t pwr_discharge_is;
    // Refusals of each, off and on, since the last one of its own that took:
    // a switch-on alternates them.
    UcsiPpmPwrRetry pwr_discharge_retry[2];
    // VBUS seen up since the supply went on at pwr_on_at_ms, first at
    // pwr_vbus_up_at_ms; until then the tick looks for it.
    uint32_t pwr_vbus_up_at_ms;
    bool pwr_vbus_up;
    // Looks for it past tSrcTurnOn that the bus failed.
    uint8_t pwr_vbus_look_failures;
    uint32_t pwr_on_at_ms;
    // A switch-on (ucsi_ppm_pwr_source_on): its UcsiPpmPwrOnPhase, whether
    // it checks CC, and an event since its checks began that has them made
    // again.
    uint8_t pwr_on_phase;
    bool pwr_on_check_cc;
    // A PR_Swap's prepare step has run: our Rp is on.
    bool pwr_on_prepared;
    bool pwr_on_disturbed;
    // Confirming: VBUS read at vSafe0V then; the reading stands for
    // UCSI_PPM_PWR_VSAFE0V_AGE_MS.
    uint32_t pwr_on_vbus_ok_at_ms;
    // The time the supply may no longer go on at, where the caller gave one.
    bool pwr_on_has_deadline;
    uint32_t pwr_on_deadline_ms;
    // With the product's VBUS reading, which lags by up to
    // config.vbus_read_age_ms: since when the comparator has had VBUS under
    // vSafe0V, for the switch-on and for a drain. A reading counts only once
    // that is the reading's age ago, so it was taken since.
    bool pwr_on_below;
    uint32_t pwr_on_below_since_ms;
    bool pwr_drain_below;
    uint32_t pwr_drain_below_since_ms;

    // tc_state and pe_state are ints, not the enums of ucsi_ppm_tc.h and
    // ucsi_ppm_pe.h, to keep this header free of them.
    int tc_state;
    int tc_orientation;
    // Our power role: from the toggle result at attach, flipped by PR_Swap.
    bool tc_role_is_src;
    // AttachWait entry; AttachWait's timers run from it.
    uint32_t tc_attach_wait_start_ms;
    // AttachWait.SNK saw VBUS; the commit to Attached.SNK waits for it.
    bool tc_vbus_seen;
    // A fall of VBUS went unheeded because a PR_Swap had it coming; looked
    // at again once the swap no longer explains it.
    bool tc_vbus_fall_unheeded;
    // Its VBUSOK read failed at tc_vbus_fall_read_at_ms: tried again a poll
    // period later.
    bool tc_vbus_fall_read_failed;
    uint32_t tc_vbus_fall_read_at_ms;
    // Debounced STATUS0.BC_LVL of the active CC pin (docs/type-c.md §4).
    // `pending` is a candidate that has not yet held for tPDDebounce.
    // Nobody outside ucsi_ppm_tc.c writes any of it.
    uint8_t tc_last_bc_lvl;
    bool tc_bc_lvl_known; // an idle line has been read as a sink
    uint8_t tc_bc_lvl_pending;
    uint32_t tc_bc_lvl_pending_ms;
    bool tc_bc_lvl_pending_valid;
    // The last look failed or met a frame: another is due
    // tc_bc_lvl_reread_in_ms after tc_bc_lvl_looked_at_ms.
    bool tc_bc_lvl_reread;
    uint8_t tc_bc_lvl_reread_in_ms;
    uint32_t tc_bc_lvl_looked_at_ms;

    // The comparator manager (ucsi_ppm_cmp.c). cmp_setting is what MEASURE
    // holds (UcsiPpmCmpSetting), moved at cmp_moved_at_ms.
    uint8_t cmp_setting;
    uint32_t cmp_moved_at_ms;
    // The source's CC detach watch: Rp (HOST_CUR) cmp_watch_rp and the
    // threshold for it. The threshold on the comparator is for
    // cmp_watch_written_rp. It is read once settled after every move
    // (read_owed). Failures count writes, of either, and reads in a row, one
    // budget a settle apart; cmp_fault_pending reports it spent.
    bool cmp_watch;
    uint8_t cmp_watch_rp;
    uint8_t cmp_watch_written_rp;
    bool cmp_watch_read_owed;
    uint32_t cmp_watch_read_at_ms;
    // That read: BC_LVL, COMP, VBUSOK, ACTIVITY (UcsiPpmPhyCcSample).
    uint8_t cmp_watch_bc_lvl;
    bool cmp_watch_comp_above;
    bool cmp_watch_vbus_ok;
    bool cmp_watch_busy;
    uint8_t cmp_watch_failures;
    bool cmp_fault_pending;
    // The Rp in CONTROL0.HOST_CUR; `valid` is cleared when the chip may no
    // longer hold it: a reset, a failed write. When Rp last went to
    // SinkTxNG, by a write that succeeded: tSinkTx runs from there
    // (docs/type-c.md §8).
    uint8_t cmp_host_cur;
    bool cmp_host_cur_valid;
    uint32_t cmp_rp_ng_at_ms;
    // The measurement holding the comparator, for cmp_owner
    // (UcsiPpmCmpOwner): running, or done (1 ok, 2 failed) with its outcome
    // waiting for the owner.
    uint8_t cmp_owner;
    bool cmp_running;
    uint8_t cmp_done;
    uint8_t cmp_req_count;
    uint8_t cmp_next;
    uint16_t cmp_req_mv[2];
    bool cmp_req_check_cc;
    bool cmp_above[2];
    uint32_t cmp_read_at_ms[2];
    uint8_t cmp_cc_bc_lvl;
    bool cmp_cc_comp_above;
    bool cmp_cc_vbus_ok;
    bool cmp_cc_busy;
    // The last measurement ended at cmp_ended_at_ms.
    bool cmp_ended;
    uint32_t cmp_ended_at_ms;
    // Owners waiting for an outcome since cmp_wait_since_ms[owner], and those
    // that asked this pass.
    uint8_t cmp_waiting_mask;
    uint8_t cmp_asked_mask;
    uint32_t cmp_wait_since_ms[8];

    // Sink-side VBUS loss: a detach only if VBUS does not return within
    // tSrcRecover (docs/type-c.md §4). The timestamp is valid while
    // tc_vbus_lost is set.
    uint32_t tc_vbus_lost_at_ms;
    bool tc_vbus_lost;

    // Terminations stay open until tErrorRecovery has passed from here.
    uint32_t tc_error_recovery_start_ms;

    // A write of the chip configuration for the current TC state failed; the
    // tick re-applies all of it until it lands (docs/type-c.md §10). The
    // counter feeds the log line at the end.
    bool tc_phy_config_pending;
    // The roles in SWITCHES1 are not what PE says: a write failed, the tick
    // retries it (docs/type-c.md §7).
    bool tc_header_roles_pending;
    uint16_t tc_phy_config_attempts;
    uint32_t tc_phy_config_at_ms; // the last attempt

    // The last set handed to config.sink_limits, so the callback only fires
    // on real changes. `valid` separates "never reported" from "reported
    // 0 mA". The product acknowledges a set by its seq, from any context.
    UcsiPpmSinkLimits sink_limits;
    bool sink_limits_valid;
    uint32_t sink_limits_applied_seq;

    // Stamped as a frame is handed to the chip (docs/protocol.md §5).
    uint8_t prl_next_tx_msg_id;
    // Duplicate detection (PD R3.2 §7.32.3); valid from the first SOP
    // message after a reset.
    uint8_t prl_last_rx_msg_id;
    bool prl_last_rx_valid;
    // The revision in every header PE builds. Starts at R3.0 and only drops
    // (docs/protocol.md §7).
    uint8_t prl_our_spec_rev;
    // Frames in the order PE queued them, held until a send point
    // (docs/protocol.md §5).
    UcsiPpmPhyPdMsg prl_tx_queue[UCSI_PPM_PRL_TX_QUEUE_LEN];
    uint8_t prl_tx_queue_head;
    uint8_t prl_tx_queue_count;
    // The frame last handed to the chip, MessageID stamped, until its
    // verdict (I_TXSENT, I_RETRYFAIL, I_COLLISION), a frame from the partner,
    // or the verdict is overdue. A collision turns it into the retry below.
    bool prl_tx_inflight_valid;
    UcsiPpmPhyPdMsg prl_tx_inflight_msg;
    uint32_t prl_tx_inflight_at_ms;
    // A software GoodCRC was written at this time. The chip never reports it
    // sent, so the next frame waits a fixed while, and a collision in that
    // window is the GoodCRC's.
    bool prl_tx_goodcrc_recent;
    uint32_t prl_tx_goodcrc_at_ms;
    // The chip was last given a software GoodCRC, not a frame: a collision is
    // the GoodCRC's, whatever frame still awaits its verdict.
    bool prl_tx_goodcrc_last;
    // A frame that collided, to go out again with the same MessageID; the
    // counter is consecutive collisions of this frame (docs/protocol.md §6).
    bool prl_tx_retry_pending;
    UcsiPpmPhyPdMsg prl_tx_retry_msg;
    uint8_t prl_tx_collisions;
    // The frame collided once too often; PE hears of it once the frames the
    // chip holds, which came before anything PE would send in answer, are
    // delivered.
    bool prl_tx_give_up_pending;
    // The MessageIDs start over once the frame in the chip, or the one on its
    // way there, is through (ucsi_ppm_prl_restart_ids).
    bool prl_ids_restart_due;
    bool prl_ids_restart_written; // that frame has been given to the chip
    uint16_t prl_tx_give_up_header;
    bool prl_tx_give_up_ams_first;
    // The header of the frame the transmit verdict being delivered to PE is
    // about: the one in flight for the chip's verdicts, the one given up on
    // for ours. Not the last frame written: a frame the chip never took has
    // a verdict too.
    uint16_t prl_tx_verdict_header;
    // The chip NACKed the FIFO write of the next frame due out, the queue's
    // head or prl_tx_retry_msg (docs/protocol.md §5). The frame stays where it
    // is; prl_tx_refused_at_ms bounds the whole wait, prl_tx_write_at_ms
    // paces the attempts.
    bool prl_tx_refused;
    uint32_t prl_tx_refused_at_ms;
    uint32_t prl_tx_write_at_ms;
    // For the tests.
    uint32_t prl_messages_delivered;

    int pe_state;
    uint32_t pe_timer_start_ms;
    // The partner's last Source_Capabilities.
    uint32_t pe_received_pdos[UCSI_PPM_MAX_PDOS];
    uint8_t pe_received_pdo_count;
    // The partner's capabilities asked for after a contract
    // (docs/policy-engine.md §5): its Sink_Capabilities in either role, its
    // Source_Capabilities as a source; as a sink pe_received_pdos holds
    // those. _known: asked once, the list is what came, empty for a refusal
    // or silence.
    uint32_t pe_partner_snk_pdos[UCSI_PPM_MAX_PDOS];
    uint8_t pe_partner_snk_pdo_count;
    bool pe_partner_snk_known;
    uint32_t pe_partner_src_pdos[UCSI_PPM_MAX_PDOS];
    uint8_t pe_partner_src_pdo_count;
    bool pe_partner_src_known;
    // 1-based.
    uint8_t pe_requested_pdo_index;
    // The contract in place (docs/policy-engine.md §3).
    UcsiPpmPeContract pe_contract;
    // What the Request we Accepted as a source asks of the supply, the
    // contract once PS_RDY is out. Read in SrcTransitionSupply only.
    uint16_t pe_src_pending_voltage_mv;
    uint16_t pe_src_pending_current_ma;
    // A Request waiting to go again (docs/policy-engine.md §2): _wait_ms
    // after _at_ms at the earliest, tSinkRequest after a Wait, 0 for one
    // taken back unsent. _opm: the OPM's, to be told how it ends.
    bool pe_snk_request_retry_pending;
    bool pe_snk_request_retry_opm;
    uint32_t pe_snk_request_retry_rdo;
    uint32_t pe_snk_request_retry_at_ms;
    uint32_t pe_snk_request_retry_wait_ms;
    // The Request out now was the OPM's, and the OPM was reset since: it
    // runs to its end, but a Wait does not send it again.
    bool pe_snk_request_orphaned;
    // Sink bounds that outlive the policy engine's states (docs/type-c.md
    // §3). _moving: from our Request until the partner refuses it, its PS_RDY
    // or VBUS going away; the source may move from the moment the Request is
    // out. _held: the terms of a contract, or of a transition, that ended
    // with VBUS still up; until the next contract or VBUS going away.
    UcsiPpmPeSnkBound pe_snk_moving;
    UcsiPpmPeSnkBound pe_snk_held;
    // The Accept's time; _check_due: the limit went down and the product
    // owes its acknowledgement by tSnkStdby from it.
    uint32_t pe_snk_transition_at_ms;
    bool pe_snk_transition_check_due;
    // Source_Capabilities sent while waiting for a Request, bounded by
    // nCapsCount (PD R3.2 §7.32.6).
    uint8_t pe_caps_counter;
    // The advertisement in SrcSendCapabilities got its GoodCRC: the partner
    // has a PD engine, SenderResponse runs instead of SourceCapability.
    bool pe_src_caps_acked;
    // SrcSendCapabilities, no contract, a Request refused:
    // PE_SRC_Wait_New_Capabilities (PD R3.2 §9.2.3.13). No timer runs;
    // cleared by the next advertisement and on leaving the state.
    bool pe_src_wait_new_caps;
    // SrcRecover: tPSHardReset is over and our VBUS is off, draining.
    bool pe_src_recover_vbus_off;
    // SrcRecover: VBUS has drained to vSafe0V and tSrcRecover is running.
    bool pe_src_recover_drained;
    // PrSwapSnkWaitForSourceOff: the partner's PS_RDY is in, and VBUS is
    // watched down to vSafe0V before our supply goes on.
    bool pe_pr_swap_snk_source_off;
    // PR_Swap to source, our supply switched on: the partner's PS_RDY, from
    // which our VBUS must be first seen up within tNewSRC.
    uint32_t pe_pr_swap_ps_rdy_at_ms;
    // Source-side SET_POWER_LEVEL caps on config.source_caps, 0 = none,
    // applied by pe_src_build_caps to every Source_Capabilities we send.
    // Cleared on detach, reset and SET_PDOS, kept across a Hard Reset.
    uint32_t pe_src_max_power_mw;
    uint16_t pe_src_max_current_ma;
    // The list a Request is judged by is the one the partner holds, not
    // config.source_caps: SET_PDOS, SET_POWER_LEVEL and PPM_RESET change that
    // at once, while the advertisement may wait for tSinkTx. `sent` is the
    // last one handed to the protocol layer; it becomes `seen` at the first
    // Request that finds it written to the chip.
    UcsiPpmPdoList pe_src_caps_sent;
    UcsiPpmPdoList pe_src_caps_seen;
    bool pe_src_caps_sent_unseen;
    // The RDO of the Request last made: ours as a sink, the partner's as a
    // source.
    uint32_t pe_current_rdo;
    // Our Hard Resets, bounded by nHardResetCount (PD R3.2 §7.32.5). A
    // contract resets it.
    uint8_t pe_hard_reset_counter;
    // The partner does not speak PD: a sink spent its Hard Reset budget
    // waiting for Source_Capabilities, or a source's advertisements drew no
    // Request (docs/policy-engine.md §2, §3). Cleared by any PD message from
    // the partner, and on attach and reset.
    bool pe_typec_only;
    // DFP as a source, UFP as a sink at attach and after a Hard Reset;
    // DR_Swap flips it.
    bool pe_data_role_is_dfp;
    // The AMS in flight was started by a UCSI command. The OPM was told the
    // command completed, so a refusal, or a reset that ends the AMS, is
    // reported as an Error change (docs/ucsi-commands.md §4).
    bool pe_ams_opm;
    // An AMS of ours parked until it may start (docs/policy-engine.md §6):
    // a PeDeferredAms, private to ucsi_ppm_pe.c, and the arguments of the
    // ucsi_ppm_pe_request_* call. A source's tSinkTx and a sink's
    // UCSI_PPM_PE_SINK_TX_WAIT_MS run from _at_ms, held at now until Ready.
    uint8_t pe_deferred_ams;
    uint16_t pe_deferred_ams_current_ma;
    bool pe_deferred_ams_to_dfp;
    uint32_t pe_deferred_ams_at_ms;
    // A PR_Swap flipped our power role and the OPM has not been told yet. The
    // Power Direction Changed notification waits for the first explicit
    // contract in the new role (or for the conclusion that there will be
    // none): the Linux ucsi driver reads it as "swap finished", checks that
    // the connector is in PD mode, and resets the connector when it is not.
    bool pe_pr_swap_notify_pending;
    // SrcTransitionSupply: the Accept's GoodCRC, or the end of the verdict
    // window on it, starts tSrcTransition; the supply is told to move when
    // that has passed, never with the Accept (docs/policy-engine.md §3).
    bool pe_src_accept_acked;
    uint32_t pe_src_accept_acked_at_ms;
    bool pe_src_supply_commanded;
    // From where tSrcTransReq counts: the Accept's write to the chip.
    uint32_t pe_src_accept_at_ms;
    // SrcTransitionSupply: PS_RDY is queued; the contract waits for it to
    // reach the partner.
    bool pe_src_ps_rdy_sent;
    // The chip took it. Until then every write of it needs VBUS read in the
    // window in the same worker pass: pe_src_ps_rdy_go, which the pass's end
    // takes back.
    bool pe_src_ps_rdy_written;
    bool pe_src_ps_rdy_go;
    // By when a write of a frame with write_by set must begin, for the try
    // PE last let go.
    uint32_t phy_tx_write_by_ms;
    // Our Accept to the partner's DR_Swap is queued: the role flips at its
    // GoodCRC, or once its verdict window is over (docs/policy-engine.md §4).
    bool pe_dr_swap_accept_pending;
    // When the chip took that Accept: its verdict window runs from there,
    // whatever is written after it.
    bool pe_dr_swap_accept_written;
    uint32_t pe_dr_swap_accept_written_ms;
    // The first message of the AMS this state waits on has been acknowledged.
    // From then on a message the state does not expect is a Protocol Error;
    // before, the partner never saw ours and its message is handled as from
    // Ready (docs/policy-engine.md §7). Cleared on every state change.
    bool pe_ams_started;
    // A chunk of a multi-chunk Extended message arrived in Ready: the
    // Not_Supported for it goes out once tChunkingNotSupported has passed.
    bool pe_chunk_pending;
    uint32_t pe_chunk_at_ms;
    uint8_t pe_chunk_type;

    // Connector Status Change bitmap, accumulated whatever the notification
    // mask; GET_CONNECTOR_STATUS reads and clears it (docs/ucsi-commands.md §4).
    uint16_t connector_status_change;
};

// Connector Status Change bit positions (UCSI 3.0 Table 6-44).
#define UCSI_PPM_CSC_EXTERNAL_SUPPLY_CHANGE  (1u << 1)
#define UCSI_PPM_CSC_POWER_OP_MODE_CHANGE    (1u << 2)
#define UCSI_PPM_CSC_ATTENTION               (1u << 3)
#define UCSI_PPM_CSC_SUPPORTED_PROVIDER_CAPS (1u << 5)
#define UCSI_PPM_CSC_NEGOTIATED_PL_CHANGE    (1u << 6)
#define UCSI_PPM_CSC_PD_RESET_COMPLETE       (1u << 7)
#define UCSI_PPM_CSC_SUPPORTED_CAM_CHANGE    (1u << 8)
#define UCSI_PPM_CSC_BATTERY_CHARGING_STATUS (1u << 9)
#define UCSI_PPM_CSC_PARTNER_CHANGED         (1u << 11)
#define UCSI_PPM_CSC_POWER_DIRECTION_CHANGED (1u << 12)
#define UCSI_PPM_CSC_SINK_PATH_STATUS_CHANGE (1u << 13)
#define UCSI_PPM_CSC_CONNECT_CHANGE          (1u << 14)
#define UCSI_PPM_CSC_ERROR                   (1u << 15)

// ORs change_bits into connector_status_change. Only when they meet
// notification_mask does it stamp the CCI Connector Change Indicator and
// raise the alert, once per call (docs/ucsi-commands.md §4).
void ucsi_ppm_notify_connector_change(UcsiPpm* ppm, uint16_t change_bits);

// No-op without config.log.
void ucsi_ppm_log(
    const UcsiPpm* ppm,
    UcsiPpmLogLevel level,
    const char* module,
    const char* fmt,
    ...) __attribute__((format(printf, 4, 5)));

// Each .c defines TAG before using these.
#define UCSI_LOG_E(ppm, ...) ucsi_ppm_log((ppm), UcsiPpmLogLevelError, TAG, __VA_ARGS__)
#define UCSI_LOG_W(ppm, ...) ucsi_ppm_log((ppm), UcsiPpmLogLevelWarn, TAG, __VA_ARGS__)
#define UCSI_LOG_I(ppm, ...) ucsi_ppm_log((ppm), UcsiPpmLogLevelInfo, TAG, __VA_ARGS__)
#define UCSI_LOG_D(ppm, ...) ucsi_ppm_log((ppm), UcsiPpmLogLevelDebug, TAG, __VA_ARGS__)

#define UCSI_PPM_PENDING_PHY_IRQ           (1u << 0)
#define UCSI_PPM_PENDING_POWER_SUPPLY_RDY  (1u << 1)

// Runs the command whose opcode is in CONTROL[0] (docs/ucsi-commands.md §2).
void ucsi_ppm_cmd_dispatch(UcsiPpm* ppm);

// The command layer's PPM_RESET defaults (docs/ucsi-commands.md §7 PPM_RESET).
void ucsi_ppm_cmd_reset_state(UcsiPpm* ppm);

// Puts a sink path the OPM switched off back on, through the product hook;
// no-op when it is on.
void ucsi_ppm_cmd_sink_path_restore(UcsiPpm* ppm);

// Whether the comparator check before PS_RDY tells every two Fixed voltages
// of a source list apart, both ways (ucsi_ppm_pwr_voltages_distinguishable).
bool ucsi_ppm_pdo_source_voltages_separable(const UcsiPpmPdoList* list);

// Whether the Fixed PDOs of a list go up in voltage, none twice (PD R3.2
// §6.4.1): a position names its voltage only then, for us and the partner.
// What is wrong with the shape of a PDO list, for init and SET_PDOS alike:
// every PDO a Fixed supply with a current, the first at 5 V. NULL when
// nothing is; else the reason, and the PDO's index in `*index`.
const char* ucsi_ppm_pdo_list_fault(const UcsiPpmPdoList* list, uint8_t* index);
// No Fixed PDO of the list under `min_ma`.
bool ucsi_ppm_pdo_currents_at_least(const UcsiPpmPdoList* list, uint16_t min_ma);
bool ucsi_ppm_pdo_fixed_voltages_ascending(const UcsiPpmPdoList* list);

// Whether every Fixed current of a source list is one our supply can set:
// a multiple of the config's source_current_step_ma, any when it is 0. A
// step off the PDO's 10 mA grid allows none.
bool ucsi_ppm_pdo_source_currents_on_step(const UcsiPpmPdoList* list, uint16_t step_ma);

#ifdef __cplusplus
}
#endif
