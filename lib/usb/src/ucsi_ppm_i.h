#pragma once

#include "ucsi_ppm.h"

#ifdef __cplusplus
extern "C" {
#endif

// Maximum number of Data Objects in a PD message (spec: 7).
#define UCSI_PPM_PHY_MAX_OBJECTS 7

// Frames PE may have queued and not yet on the wire. One drain of the receive
// FIFO answers each frame it delivers at most once, and PE's own AMS adds one
// more; the FIFO holds three frames at the most.
#define UCSI_PPM_PRL_TX_QUEUE_LEN 4u

// SOP* destination for outgoing / incoming PD messages.
// v1 only originates SOP (port partner); SOP'/SOP'' are reserved for future
// cable communication and are accepted by the encoder for forward compat.
typedef enum {
    UcsiPpmPhySopTypeSop, // SOP — port partner
    UcsiPpmPhySopTypeSopPrime, // SOP' — first cable plug
    UcsiPpmPhySopTypeSopDoublePrime, // SOP'' — second cable plug
} UcsiPpmPhySopType;

typedef struct {
    UcsiPpmPhySopType sop_type;
    uint16_t header;
    uint32_t objects[UCSI_PPM_PHY_MAX_OBJECTS];
    uint8_t object_count; // 0..7; control messages use 0
    // Set by the policy engine on the first message of an AMS of ours, read
    // by the protocol layer: the partner's frame in place of its GoodCRC is a
    // collision for this one and a Protocol Error for any other
    // (docs/protocol.md §6). The PHY ignores it.
    bool ams_first;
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

// PD Message Header Specification Revision, bits 7:6 (PD R3.0 §6.2.1.1.5).
// 00b is R1.0 (deprecated) and 11b is reserved; neither is ever sent, and an
// incoming 00b is read as R2.0 per docs/protocol.md §7.
#define UCSI_PPM_SPEC_REV_1_0 0x0u
#define UCSI_PPM_SPEC_REV_2_0 0x1u
#define UCSI_PPM_SPEC_REV_3_0 0x2u

// UCSI 3.0 Table 4-1: register file layout. Total size 528 bytes.
#define UCSI_PPM_REGFILE_SIZE 528u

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

// CONTROL[0] is the Command opcode byte. A non-zero write to this byte
// triggers command processing (docs/ucsi-commands.md §2, docs/integration.md §5).
#define UCSI_PPM_OFFSET_CONTROL_COMMAND UCSI_PPM_OFFSET_CONTROL

// UCSI command opcodes (UCSI 3.0 Table 6-87, Appendix A.1).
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

// SET_NOTIFICATION_ENABLE bit positions (UCSI 3.0 Table 6-25). Bits 1..15
// line up with the Connector Status Change bitmap (Table 6-44) and gate the
// alerts raised via ucsi_ppm_notify_connector_change; the one exception,
// Sink Path Status Change (bit 16 here, bit 13 there), is never raised. Bit
// 0 gates the L2 Command Completed alert independently.
#define UCSI_PPM_NOTIF_CMD_COMPLETED         (1u << 0)

// ACK_CC_CI bits in CONTROL (docs/ucsi-commands.md §7).
// CONTROL bit 16 = byte 2 bit 0.
#define UCSI_PPM_ACK_CC_CI_BYTE                       2u
#define UCSI_PPM_ACK_CC_CI_CONNECTOR_CHANGE_ACK       (1u << 0)
#define UCSI_PPM_ACK_CC_CI_COMMAND_COMPLETED_ACK      (1u << 1)

// Error Information bits (docs/ucsi-commands.md §7 GET_ERROR_STATUS).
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

// L2 command state machine (docs/ucsi-commands.md §2).
// Busy/Processing are reserved for later; in v1 all handlers are synchronous.
typedef enum {
    UcsiPpmCmdStateIdle = 0,
    UcsiPpmCmdStateWaitForAck,
} UcsiPpmCmdState;

typedef enum {
    UcsiPpmLifecycleAllocated,
    UcsiPpmLifecycleInitialized,
} UcsiPpmLifecycle;

struct UcsiPpm {
    UcsiPpmLifecycle lifecycle;
    UcsiPpmConfig config;
    uint8_t regfile[UCSI_PPM_REGFILE_SIZE];

    // L2 command state.
    UcsiPpmCmdState cmd_state;
    // 17-bit notification mask set via SET_NOTIFICATION_ENABLE
    // (docs/ucsi-commands.md §7). Defaults to 0 — all notifications off.
    uint32_t notification_mask;

    // Runtime CC mode after SET_CCOM (docs/ucsi-commands.md §7). Resets to
    // config.initial_cc_operation_mode on init / PPM_RESET.
    UcsiPpmCcOperationMode current_cc_operation_mode;

    // Policy flags for swap requests from the partner (docs/ucsi-commands.md §7
    // SET_UOR, SET_PDR). Both default to true after init / PPM_RESET; updated by
    // SET_UOR bit 2 / SET_PDR bit 2.
    bool accept_dr_swap;
    bool accept_pr_swap;

    // SET_SINK_PATH (docs/ucsi-commands.md §7): whether we are taking power from
    // the partner's VBUS. The OPM may switch it off while attached as a
    // sink; detach, init and PPM_RESET put it back on. Only meaningful with
    // config.sink_path_set, without it the command is Not Supported.
    bool sink_path_enabled;

    // SET_PDOS may arrive in chunks (docs/ucsi-commands.md §7): the list collects
    // here until End of Message, set_pdos_next_index is the Data Index the
    // next chunk must carry (0 between series, so any series starts over).
    UcsiPpmPdoList set_pdos_stage;
    uint8_t set_pdos_stage_total;
    uint8_t set_pdos_next_index;
    bool set_pdos_stage_source;
    // PDOs the last accepted chunk added: a retry of that chunk replaces
    // them instead of appending.
    uint8_t set_pdos_last_chunk;
    // The lists the product configured, put back by PPM_RESET in place of
    // what SET_PDOS replaced (docs/ucsi-commands.md §7).
    UcsiPpmPdoList product_source_caps;
    UcsiPpmPdoList product_sink_caps;

    // Error Information of the last failed command (docs/ucsi-commands.md
    // §3): overwritten by the next failure, cleared when GET_ERROR_STATUS
    // reads it or by PPM_RESET. ACK_CC_CI does not clear it: Linux ACKs the
    // failed command before it reads the error.
    uint16_t error_info;

    // Flags set by the notify_* entry points, from any context, and consumed
    // in the tick; both sides use an atomic read-modify-write, so a flag
    // raised from an interrupt while the tick takes its own is kept
    // (docs/integration.md §2).
    volatile uint32_t pending_flags;

    // L4 PHY (ucsi_ppm_phy.c).
    //   phy_control0            — CONTROL0 as last written, without its
    //                             self-clearing bits. TX_FLUSH and TX_START
    //                             are single writes on top of it instead of a
    //                             read-modify-write: they sit on the path that
    //                             has to beat the partner's tReceive.
    //   phy_rx_nonempty_hint    — the pump's burst saw STATUS1.RX_EMPTY clear,
    //                             so the next receive skips its own read of it.
    //                             Cleared by whatever empties the FIFO in
    //                             between: a reset, a flush.
    //   phy_toggle_result_pending
    //                           — the toggle finished but its result could
    //                             not be read; TC reads it again from the
    //                             tick (docs/protocol.md §2).
    //   phy_tx_staged / phy_tx_staged_header
    //                           — a GoodCRC with this header sits in the TX
    //                             FIFO, to go out on TX_START alone. Anything
    //                             else written to the FIFO flushes it first.
    uint8_t phy_control0;
    bool phy_rx_nonempty_hint;
    bool phy_toggle_result_pending;
    bool phy_tx_staged;
    uint16_t phy_tx_staged_header;

    // L3 Type-C state machine (ucsi_ppm_tc.c). Defined inline to avoid an
    // extra forward declaration / pointer chase.
    //   tc_state                 — current Type-C SM state (UcsiPpmTcState).
    //   tc_orientation           — active CC pin once TOGGLE has settled.
    //   tc_role_is_src           — true after TOGSS settled SRC; false after SNK.
    //   tc_attach_wait_start_ms  — time_ms() at AttachWait entry; basis for
    //                              the CCDebounce timer.
    //   tc_vbus_seen             — true after VBUS_OK observed in AttachWait;
    //                              gate for the AttachWait → Attached commit.
    // We keep the values as raw ints/bool here to avoid pulling more types
    // into this header; the actual UcsiPpmTcState enum lives in ucsi_ppm_tc.h.
    int tc_state;
    int tc_orientation;
    bool tc_role_is_src;
    uint32_t tc_attach_wait_start_ms;
    bool tc_vbus_seen;
    // AttachWait.SRC has the product's discharge path on while VBUS is
    // above vSafe0V.
    bool tc_attach_wait_discharging;
    // Debounced STATUS0.BC_LVL on the active CC pin. Cached so the sink
    // current limit can be recomputed without another I2C round trip.
    // `pending` holds a candidate that has not sat still for tPDDebounce yet:
    // a raw reading is only trustworthy while the line is idle, and CC
    // changes must be debounced before acting on them (Type-C R2.0 §4.5.2.2).
    uint8_t tc_last_bc_lvl;
    uint8_t tc_bc_lvl_pending;
    uint32_t tc_bc_lvl_pending_ms;
    bool tc_bc_lvl_pending_valid;
    // Last Rp we actually programmed into CONTROL0.HOST_CUR, so the
    // level-triggered source-side policy in ucsi_ppm_tc_update_source_rp costs
    // no I2C when nothing changed. `valid` is cleared whenever the chip is
    // re-initialised behind our back and the cache can no longer be trusted.
    uint8_t tc_source_rp_applied;
    bool tc_source_rp_applied_valid;

    // Sink-side VBUS loss. A Hard Reset drops VBUS on purpose and brings it
    // back within tSrcRecover, so a loss only becomes a detach if it fails to
    // return in time. Zero timestamp when VBUS is present.
    uint32_t tc_vbus_lost_at_ms;
    bool tc_vbus_lost;

    // When ErrorRecovery was entered: terminations stay open until
    // tErrorRecovery has elapsed from here, then detection restarts.
    uint32_t tc_error_recovery_start_ms;

    // The chip's configuration for the current TC state did not all land
    // (a transaction failed). TC owns that configuration and re-applies it
    // from the tick until it does, so a bus that was busy for a while does
    // not leave the chip half-programmed for good. The counter is for the
    // log line that says how long it took.
    bool tc_phy_config_pending;
    uint16_t tc_phy_config_attempts;

    // Last value handed to config.sink_current_limit, so the callback only
    // fires on real changes. `valid` separates "never reported" from
    // "reported 0 mA".
    uint16_t sink_current_limit_ma;
    UcsiPpmSinkLimitSource sink_current_limit_source;
    bool sink_current_limit_valid;

    // L3 PRL (Protocol Layer) state, ucsi_ppm_prl.c.
    //   prl_next_tx_msg_id      — MessageID stamped into the next outgoing
    //                             header (PD R3.0 §6.2.1.1.4, 3-bit field).
    //   prl_last_rx_msg_id      — MessageID of the last accepted SOP message,
    //                             used for duplicate detection (PD §6.8.1).
    //   prl_last_rx_valid       — gate for last_rx_msg_id: only meaningful
    //                             after the first non-dup SOP delivery.
    //   prl_messages_delivered  — running count of non-duplicate messages
    //                             passed up to PE (introspection / tests;
    //                             real PE would just consume them).
    //   prl_our_spec_rev        — Specification Revision we stamp into every
    //                             outgoing header, and into SWITCHES1 so the
    //                             chip's auto-GoodCRC agrees with us. Starts at
    //                             R3.0 and only ever drops (PD R3.0 §6.2.1.1.5:
    //                             a port must not operate above its partner's
    //                             revision). Reset on detach / Hard Reset.
    //   prl_tx_queue / prl_tx_queue_head / prl_tx_queue_count
    //                           — outgoing frames in the order PE queued them.
    //                             PE answers from inside the RX drain and the
    //                             PHY is half duplex, so an answer waits here
    //                             until the receive FIFO is empty; the frames
    //                             leave one at a time, each after the previous
    //                             one's verdict (docs/protocol.md §5).
    //   prl_tx_inflight_valid / prl_tx_inflight_msg / prl_tx_inflight_at_ms
    //                           — the frame last handed to the chip, MessageID
    //                             already stamped, until the chip reports its
    //                             fate (I_TXSENT, I_RETRYFAIL or I_COLLISION),
    //                             a frame from the partner shows the wire is
    //                             free, or the verdict is overdue. A collision
    //                             turns it into the retry below.
    //   prl_tx_goodcrc_recent / prl_tx_goodcrc_at_ms
    //                           — a software GoodCRC was written at this time.
    //                             The chip never reports one done, so the next
    //                             frame waits a fixed while, and a collision in
    //                             that window is the GoodCRC's, not a retry.
    //   prl_tx_retry_pending / prl_tx_retry_msg / prl_tx_collisions
    //                           — a frame the chip refused to put on the wire
    //                             because the partner was transmitting. Goes
    //                             out again, same MessageID, once the receive
    //                             side has been drained and nothing else is in
    //                             flight; see docs/protocol.md §6. The counter is
    //                             consecutive collisions of this one frame.
    uint8_t prl_next_tx_msg_id;
    uint8_t prl_last_rx_msg_id;
    bool prl_last_rx_valid;
    uint8_t prl_our_spec_rev;
    UcsiPpmPhyPdMsg prl_tx_queue[UCSI_PPM_PRL_TX_QUEUE_LEN];
    uint8_t prl_tx_queue_head;
    uint8_t prl_tx_queue_count;
    bool prl_tx_inflight_valid;
    UcsiPpmPhyPdMsg prl_tx_inflight_msg;
    uint32_t prl_tx_inflight_at_ms;
    bool prl_tx_goodcrc_recent;
    uint32_t prl_tx_goodcrc_at_ms;
    bool prl_tx_retry_pending;
    UcsiPpmPhyPdMsg prl_tx_retry_msg;
    uint8_t prl_tx_collisions;
    // The frame collided once too often; PE hears of it once the frames the
    // chip holds, which came before anything PE would send in answer, are
    // delivered.
    bool prl_tx_give_up_pending;
    // The chip refused the FIFO write of the next frame due out, the queue's
    // head or prl_tx_retry_msg (NACK on the bus — it does that for a while after the
    // power-role flip). The frame stays where it is and the write is tried
    // again; prl_tx_refused_at_ms bounds the whole wait, prl_tx_write_at_ms
    // paces the attempts.
    bool prl_tx_refused;
    uint32_t prl_tx_refused_at_ms;
    uint32_t prl_tx_write_at_ms;
    uint32_t prl_messages_delivered;

    // L3 PE (Policy Engine) — ucsi_ppm_pe.c.
    //   pe_state                 — current PE state (UcsiPpmPeState).
    //   pe_timer_start_ms        — start of the currently-armed PE timer.
    //   pe_received_pdos[]       — most recent Source_Capabilities payload.
    //   pe_received_pdo_count    — number of PDOs in pe_received_pdos.
    //   pe_requested_pdo_index   — 1-based PDO position we last Request-ed.
    //   pe_negotiated_voltage_mv — committed contract voltage after PS_RDY.
    //   pe_negotiated_current_ma — committed contract current after PS_RDY.
    int pe_state;
    uint32_t pe_timer_start_ms;
    uint32_t pe_received_pdos[UCSI_PPM_MAX_PDOS];
    uint8_t pe_received_pdo_count;
    // The partner's capabilities asked for after a contract (docs/policy-
    // engine.md §5): its Sink_Capabilities in either role, its
    // Source_Capabilities as a source when its sink PDO says Dual-Role Power;
    // as a sink pe_received_pdos holds those. _known: asked once, the list
    // is what came, empty for a refusal or silence. Cleared at attach and
    // after a Hard Reset; the source list again after a PR_Swap to source.
    uint32_t pe_partner_snk_pdos[UCSI_PPM_MAX_PDOS];
    uint8_t pe_partner_snk_pdo_count;
    bool pe_partner_snk_known;
    uint32_t pe_partner_src_pdos[UCSI_PPM_MAX_PDOS];
    uint8_t pe_partner_src_pdo_count;
    bool pe_partner_src_known;
    uint8_t pe_requested_pdo_index;
    uint16_t pe_negotiated_voltage_mv;
    uint16_t pe_negotiated_current_ma;
    // The Request behind the contract in place, as it was when PS_RDY sealed
    // it: pe_requested_pdo_index / pe_current_rdo describe the Request on the
    // wire and move ahead of the contract while a renegotiation is out; when
    // the Source Rejects or Waits, these restore them to the standing terms.
    uint8_t pe_contract_pdo_index;
    uint32_t pe_contract_rdo;
    // A Wait answered our Request (PD R3.2 §8.3.3.3.4): the same RDO goes out
    // again once tSinkRequest has passed, measured by pe_timer_start_ms while
    // the PE sits in SnkReady.
    bool pe_snk_request_retry_pending;
    uint32_t pe_snk_request_retry_rdo;
    // Source-side: counts retransmissions of Source_Capabilities while waiting
    // for partner's Request. Bounded by nCapsCount (PD R3.0 §7.10.4) — exceeding
    // it means partner is Type-C only / non-PD-capable.
    uint8_t pe_caps_counter;
    // The advertisement in SrcSendCapabilities got its GoodCRC: the partner
    // has a PD engine, SenderResponse runs instead of SourceCapability.
    bool pe_src_caps_acked;
    // SrcSendCapabilities, no contract, a Request refused: PE_SRC_Wait_New_
    // Capabilities (PD R3.2 §9.2.3.13). No timer runs; cleared by the next
    // advertisement and on leaving the state.
    bool pe_src_wait_new_caps;
    // SrcRecover: tPSHardReset is over and our VBUS is off, draining.
    bool pe_src_recover_vbus_off;
    // SrcRecover: VBUS has drained to vSafe0V and tSrcRecover is running.
    bool pe_src_recover_drained;
    // Source-side SET_POWER_LEVEL caps on config.source_caps, 0 = none. Every
    // Source_Capabilities we send and every Request we judge goes through
    // pe_src_advertised_caps, which applies them. Cleared with the rest of
    // the PE state on detach and reset, kept across a Hard Reset.
    uint32_t pe_src_max_power_mw;
    uint16_t pe_src_max_current_ma;
    // Current PD RDO held by the explicit contract — sink side stores the
    // RDO we sent; source side stores partner's RDO. Surfaced through
    // GET_CONNECTOR_STATUS (docs/ucsi-commands.md §7 bits 32..63).
    uint32_t pe_current_rdo;
    // Bounded retry count for self-initiated Hard Resets. PD R3.0 caps it at
    // nHardResetCount = 2 (Table 7.12). Reset on entry to *Ready.
    uint8_t pe_hard_reset_counter;
    // Set once a sink has spent its whole Hard Reset budget waiting for
    // Source_Capabilities that never came: the partner is Type-C only, so we
    // stop asking and live on the Rp advertisement (PD R3.0 §8.3.3.4.1).
    // Cleared by any PD message from the partner, and on attach / reset.
    bool pe_typec_only;
    // Current data role. Initialised from tc_role_is_src at attach (sink=UFP,
    // source=DFP) and updated independently by DR_Swap (PD R3.0 §6.3.10).
    // Drives the Data Role bit in outgoing PD headers and Partner Type
    // reported via GET_CONNECTOR_STATUS.
    bool pe_data_role_is_dfp;
    // A Sink-initiated AMS the Source has not licensed yet: PD 3.0 collision
    // avoidance (R3.2 §7.2) forbids opening one while Rp reads SinkTxNG, so the
    // request is parked here instead of being sent and left to time out. The PE
    // tick replays it once Rp returns to SinkTxOk, and gives up after
    // UCSI_PPM_PE_SINK_TX_WAIT_MS measured from _at_ms. Values are the
    // arguments of whichever ucsi_ppm_pe_request_* call was deferred; the kind
    // is a PeDeferredAms enum, private to ucsi_ppm_pe.c.
    // An explicit contract is in force (docs/ucsi-commands.md, Terms): from
    // the PS_RDY that made it until a detach, a Hard Reset or a PR_Swap ends
    // it. An AMS inside it does not.
    bool pe_explicit_contract;
    // The AMS in flight was started by a UCSI command. The OPM was told the
    // command completed, so a refusal, or a reset that ends the AMS, is
    // reported as an Error change (docs/ucsi-commands.md §4).
    bool pe_ams_opm;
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
    // In SrcTransitionSupply: the product has reported the supply ready. PS_RDY
    // also waits for VBUS to be at the new voltage, polled from the tick.
    bool pe_src_supply_ready;
    // SrcTransitionSupply: the Accept's GoodCRC, or the end of the verdict
    // window on it, starts tSrcTransition; the supply is told to move when
    // that has passed, never with the Accept (docs/policy-engine.md §3).
    bool pe_src_accept_acked;
    uint32_t pe_src_accept_acked_at_ms;
    bool pe_src_supply_commanded;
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

    // Accumulated Connector Status Change bitmap (UCSI 3.0 Table
    // 6-44). PE / TC layers OR new bits in via ucsi_ppm_notify_connector_change;
    // GET_CONNECTOR_STATUS reads + clears it. Not gated by notification mask
    // — the mask only filters the OPM-facing alert (docs/ucsi-commands.md §4).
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

// L3 → L2 event hook. PE/TC call this when they cross a state boundary OPM
// might care about. Accumulates `change_bits` in the change bitmap, stamps
// CCI.Connector Change Indicator (=our port number), and raises the alert
// callback IF any of the raised CSC bits intersect notification_mask
// (docs/ucsi-commands.md §4 — mask gates alert only; bitmap/CCI persist). Safe
// to call multiple times in a single tick — bits OR together and the alert
// fires once per call when gated through.
void ucsi_ppm_notify_connector_change(UcsiPpm* ppm, uint16_t change_bits);

// Route a message to the host through config.log. No-op when the integrator
// did not provide a log callback, so log sites are free to be verbose.
// Defined in ucsi_ppm.c.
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

// pending_flags bits.
#define UCSI_PPM_PENDING_PHY_IRQ           (1u << 0)
#define UCSI_PPM_PENDING_POWER_SUPPLY_RDY  (1u << 1)

// L2 entry point: invoked by L1 (register_write) when a non-zero CONTROL[0]
// is detected. Reads the opcode + payload from the regfile, dispatches to
// the handler, updates CCI / MESSAGE_IN, transitions cmd_state, and calls
// the alert callback if CCI ends up non-zero. Defined in ucsi_ppm_cmd.c.
void ucsi_ppm_cmd_dispatch(UcsiPpm* ppm);

// Reset L2 command state to defaults (cmd_state = Idle, notification_mask = 0).
// Called from ucsi_ppm_init / ucsi_ppm_reset. Defined in ucsi_ppm_cmd.c.
void ucsi_ppm_cmd_reset_state(UcsiPpm* ppm);

// Detach: a sink path the OPM switched off goes back on, so the next
// partner is taken as the product expects. No-op when it was never off.
void ucsi_ppm_cmd_sink_path_restore(UcsiPpm* ppm);

#ifdef __cplusplus
}
#endif
