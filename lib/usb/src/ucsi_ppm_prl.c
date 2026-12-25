#include "ucsi_ppm_prl.h"
#include "ucsi_ppm_pe.h"
#include "ucsi_ppm_tc.h"

#define TAG "UcsiPrl"

// Message Header fields, PD R3.2 Table 6.2.
#define MSG_HDR_MSG_ID_SHIFT 9u
#define MSG_HDR_MSG_ID_MASK  ((uint16_t)(0x07u << MSG_HDR_MSG_ID_SHIFT))

#define MSG_HDR_MSG_TYPE_MASK  0x001Fu
#define MSG_HDR_EXTENDED_MASK  ((uint16_t)(1u << 15))
#define MSG_HDR_NUM_OBJ_SHIFT  12u
#define MSG_HDR_NUM_OBJ_MASK   ((uint16_t)(0x07u << MSG_HDR_NUM_OBJ_SHIFT))

// MessageIDCounter runs 0..nMessageIDCount, which is 7 (PD R3.2 §7.32.1,
// Table 7.11).
#define PRL_MSG_ID_WRAP 8u

#define MSG_HDR_SPEC_REV_SHIFT 6u
#define MSG_HDR_SPEC_REV_MASK  ((uint16_t)(0x03u << MSG_HDR_SPEC_REV_SHIFT))

void ucsi_ppm_prl_reset_spec_rev(UcsiPpm* ppm) {
    // Start high and step down (PD R3.2 §6.1.3.1). Starting low would strand
    // us on R2.0 with partners that never re-advertise.
    ppm->prl_our_spec_rev = UCSI_PPM_SPEC_REV_3_0;
}

UcsiPpmStatus ucsi_ppm_prl_init(UcsiPpm* ppm) {
    (void)ucsi_ppm_prl_reset(ppm);
    ucsi_ppm_prl_reset_spec_rev(ppm);
    return UcsiPpmStatusOk;
}

// Lowers our revision to the partner's (PD R3.2 §6.1.3). Only ever down: the
// frames already sent committed us (docs/protocol.md §7).
static void prl_observe_spec_rev(UcsiPpm* ppm, uint16_t header) {
    uint8_t peer = (uint8_t)((header & MSG_HDR_SPEC_REV_MASK) >> MSG_HDR_SPEC_REV_SHIFT);
    // Deprecated R1.0, read as R2.0 (PD R3.2 Table 6.2).
    if(peer == 0u) peer = UCSI_PPM_SPEC_REV_2_0;
    if(peer >= ppm->prl_our_spec_rev) return;

    UCSI_LOG_I(
        ppm,
        "spec rev: partner is %s, dropping ours to match",
        peer == UCSI_PPM_SPEC_REV_2_0 ? "PD 2.0" : "older");
    ppm->prl_our_spec_rev = peer;
    // The revision is not written to the chip: SWITCHES1.SPEC_REV only sets
    // the chip's GoodCRC header and stays pinned at R2.0 (docs/protocol.md §2).
    // The chip's retry count does follow it.
    const UcsiPpmStatus s = ucsi_ppm_phy_set_retries(ppm, ucsi_ppm_prl_retry_count(ppm));
    if(s != UcsiPpmStatusOk) {
        // The rebuild after a Hard Reset writes it again; until then the chip
        // retries as for R3.0, one attempt short.
        UCSI_LOG_W(ppm, "n_retries not written: %d", (int)s);
    }
}

uint8_t ucsi_ppm_prl_retry_count(const UcsiPpm* ppm) {
    // nRetryCount: 2 in PD R3.2 Table 7.11, 3 in PD R2.0.
    return ppm->prl_our_spec_rev >= UCSI_PPM_SPEC_REV_3_0 ? 2u : 3u;
}

UcsiPpmStatus ucsi_ppm_prl_soft_reset(UcsiPpm* ppm) {
    ppm->prl_next_tx_msg_id = 0u;
    ppm->prl_last_rx_msg_id = 0u;
    ppm->prl_last_rx_valid = false;
    // Queued, in-flight and parked frames belong to the exchange just reset.
    ppm->prl_tx_queue_head = 0u;
    ppm->prl_tx_queue_count = 0u;
    ppm->prl_tx_inflight_valid = false;
    ppm->prl_tx_retry_pending = false;
    ppm->prl_tx_refused = false;
    ppm->prl_tx_give_up_pending = false;
    ppm->prl_ids_restart_due = false;
    ppm->prl_ids_restart_written = false;
    ppm->prl_tx_collisions = 0u;
    ppm->prl_messages_delivered = 0u;
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_prl_reset(UcsiPpm* ppm) {
    (void)ucsi_ppm_prl_soft_reset(ppm);
    // The reset that brought us here emptied the chip's FIFOs, so no GoodCRC
    // of ours is on the wire. Not so after our Soft_Reset, which leaves the
    // chip alone; hence not in ucsi_ppm_prl_soft_reset.
    ppm->prl_tx_goodcrc_recent = false;
    ppm->prl_tx_goodcrc_last = false;
    // A Hard Reset reruns the detection (PD R3.2 §6.1.3.1).
    ucsi_ppm_prl_reset_spec_rev(ppm);
    return UcsiPpmStatusOk;
}

// Retries of one frame after a collision; the next collision is a transmit
// failure (docs/protocol.md §6).
#define PRL_COLLISION_RETRY_MAX 3u

// Past this a verdict (I_TXSENT, I_RETRYFAIL, I_COLLISION) is presumed lost
// and the frame sent (docs/protocol.md §5, §8).
#define PRL_TX_VERDICT_MAX_MS 15u

// A GoodCRC we write ourselves draws no verdict at all, measured: no I_TXSENT,
// no retry, no I_RETRYFAIL. About 0.5 ms on the wire plus the I2C write.
#define PRL_GOODCRC_WIRE_MS 2u

// Measured: after the SWITCHES0 flip of a power-role swap the chip NACKs FIFO
// writes for tens of milliseconds, and a PS_RDY written then was lost. A
// refused write is retried this often, and given up as a TxRetryFail after
// refusals for longer than any post-flip settling.
#define PRL_TX_WRITE_RETRY_MS 5u
#define PRL_TX_REFUSED_MAX_MS 250u

static uint32_t prl_now_ms(const UcsiPpm* ppm) {
    return ppm->config.time_ms(ppm->config.hal_ctx);
}

// Only with a non-empty queue.
static UcsiPpmPhyPdMsg* prl_queue_head(UcsiPpm* ppm) {
    return &ppm->prl_tx_queue[ppm->prl_tx_queue_head];
}

static void prl_queue_pop(UcsiPpm* ppm) {
    ppm->prl_tx_queue_head = (uint8_t)((ppm->prl_tx_queue_head + 1u) % UCSI_PPM_PRL_TX_QUEUE_LEN);
    ppm->prl_tx_queue_count--;
}

// What PE queued goes before a parked retry (docs/protocol.md §6). NULL with
// nothing to send.
static UcsiPpmPhyPdMsg* prl_next_to_send(UcsiPpm* ppm) {
    if(ppm->prl_tx_queue_count > 0u) return prl_queue_head(ppm);
    if(ppm->prl_tx_retry_pending) return &ppm->prl_tx_retry_msg;
    return NULL;
}

static bool prl_goodcrc_on_wire(UcsiPpm* ppm) {
    if(!ppm->prl_tx_goodcrc_recent) {
        return false;
    }
    if((uint32_t)(prl_now_ms(ppm) - ppm->prl_tx_goodcrc_at_ms) < PRL_GOODCRC_WIRE_MS) {
        return true;
    }
    ppm->prl_tx_goodcrc_recent = false;
    return false;
}

static bool prl_frame_in_flight(UcsiPpm* ppm) {
    if(!ppm->prl_tx_inflight_valid) {
        return false;
    }
    if((uint32_t)(prl_now_ms(ppm) - ppm->prl_tx_inflight_at_ms) < PRL_TX_VERDICT_MAX_MS) {
        return true;
    }
    UCSI_LOG_W(
        ppm,
        "no verdict on type=0x%02X id=%u in %u ms, presumed sent",
        (unsigned)(ppm->prl_tx_inflight_msg.header & MSG_HDR_MSG_TYPE_MASK),
        (unsigned)((ppm->prl_tx_inflight_msg.header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u),
        (unsigned)PRL_TX_VERDICT_MAX_MS);
    ppm->prl_tx_inflight_valid = false;
    // The collision count goes with the frame, unless a parked retry owns it.
    if(!ppm->prl_tx_retry_pending) ppm->prl_tx_collisions = 0u;
    return false;
}

static void prl_stage_goodcrc(UcsiPpm* ppm);

// The chip has one transmit FIFO: a second frame written while the first is
// being clocked out corrupts both.
static bool prl_tx_busy(UcsiPpm* ppm) {
    return prl_frame_in_flight(ppm) || prl_goodcrc_on_wire(ppm);
}

static void prl_restart_ids(UcsiPpm* ppm) {
    ppm->prl_ids_restart_due = false;
    ppm->prl_ids_restart_written = false;
    ppm->prl_next_tx_msg_id = 0u;
    ppm->prl_last_rx_valid = false;
}

void ucsi_ppm_prl_restart_ids(UcsiPpm* ppm, bool after_tx) {
    if(after_tx) {
        ppm->prl_ids_restart_due = true;
    } else {
        prl_restart_ids(ppm);
    }
}

// The frame the restart waits for is written and not to be repeated after a
// collision: whatever comes next is numbered anew.
static void prl_restart_ids_if_through(UcsiPpm* ppm) {
    if(ppm->prl_ids_restart_due && ppm->prl_ids_restart_written && !ppm->prl_tx_retry_pending && !ppm->prl_tx_give_up_pending) {
        prl_restart_ids(ppm);
    }
}

static UcsiPpmStatus prl_transmit(UcsiPpm* ppm, UcsiPpmPhyPdMsg* msg) {
    msg->header = (uint16_t)((msg->header & ~MSG_HDR_MSG_ID_MASK) | ((uint16_t)(ppm->prl_next_tx_msg_id & 0x07u) << MSG_HDR_MSG_ID_SHIFT));

    // A refused write is retried with this same MessageID: the counter has
    // not moved. The caller logs the refusal.
    const UcsiPpmStatus s = ucsi_ppm_phy_send_message(ppm, msg);
    if(s != UcsiPpmStatusOk) {
        return s;
    }
    UCSI_LOG_I(
        ppm,
        "tx type=0x%02X ndo=%u id=%u", (unsigned)(msg->header & 0x1Fu), (unsigned)((msg->header >> 12) & 0x07u), (unsigned)(ppm->prl_next_tx_msg_id & 0x07u));

    // Advanced once the chip takes the frame, whatever its verdict: the chip's
    // retries keep the ID in hardware, and a frame that ends without a GoodCRC
    // is aborted, which advances the counter too (PD R3.2 §7.32.2).
    ppm->prl_next_tx_msg_id = (uint8_t)((ppm->prl_next_tx_msg_id + 1u) % PRL_MSG_ID_WRAP);

    ppm->prl_ids_restart_written = ppm->prl_ids_restart_due;
    // Kept until the verdict: a collision turns this copy into the retry.
    ppm->prl_tx_inflight_msg = *msg;
    ppm->prl_tx_inflight_valid = true;
    ppm->prl_tx_inflight_at_ms = prl_now_ms(ppm);
    ppm->prl_tx_goodcrc_last = false;
    ucsi_ppm_pe_on_tx_written(ppm, msg);
    return UcsiPpmStatusOk;
}

// Sends the parked retry unchanged. Not through prl_transmit, which would
// stamp a fresh MessageID: a retry keeps its own (PD R3.2 §7.32.2), and the
// partner never saw it, so it cannot pass for a duplicate.
static UcsiPpmStatus prl_retransmit(UcsiPpm* ppm) {
    const UcsiPpmStatus s = ucsi_ppm_phy_send_message(ppm, &ppm->prl_tx_retry_msg);
    if(s != UcsiPpmStatusOk) {
        return s;
    }
    ppm->prl_tx_retry_pending = false;
    UCSI_LOG_I(
        ppm,
        "tx retry after collision type=0x%02X id=%u attempt=%u",
        (unsigned)(ppm->prl_tx_retry_msg.header & MSG_HDR_MSG_TYPE_MASK),
        (unsigned)((ppm->prl_tx_retry_msg.header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u),
        (unsigned)ppm->prl_tx_collisions);
    ppm->prl_tx_inflight_msg = ppm->prl_tx_retry_msg;
    ppm->prl_tx_inflight_valid = true;
    ppm->prl_tx_inflight_at_ms = prl_now_ms(ppm);
    ppm->prl_tx_goodcrc_last = false;
    ucsi_ppm_pe_on_tx_written(ppm, &ppm->prl_tx_retry_msg);
    // PE's response timer ran from a transmission that never happened.
    ucsi_ppm_pe_on_tx_retried(ppm);
    return UcsiPpmStatusOk;
}

// PE hears a TxRetryFail, as when the chip gives up on a frame. The frames
// behind it stay queued; the Soft_Reset PE answers with usually clears them.
static void prl_give_up_refused(UcsiPpm* ppm) {
    const UcsiPpmPhyPdMsg* msg = prl_next_to_send(ppm);
    UCSI_LOG_W(
        ppm,
        "type=0x%02X refused by the chip for %lu ms, giving up",
        (unsigned)(msg->header & MSG_HDR_MSG_TYPE_MASK),
        (unsigned long)(prl_now_ms(ppm) - ppm->prl_tx_refused_at_ms));
    const uint16_t header = msg->header;
    if(ppm->prl_tx_queue_count > 0u) {
        prl_queue_pop(ppm);
    } else {
        ppm->prl_tx_retry_pending = false;
        ppm->prl_tx_collisions = 0u;
    }
    ppm->prl_tx_refused = false;
    ppm->prl_tx_verdict_header = header;
    const UcsiPpmPhyEvent fail = {.kind = UcsiPpmPhyEventTxRetryFail};
    ucsi_ppm_pe_handle_phy_event(ppm, &fail);
}

void ucsi_ppm_prl_discard_retry(UcsiPpm* ppm) {
    if(!ppm->prl_tx_retry_pending) return;
    UCSI_LOG_I(
        ppm,
        "collided type=0x%02X id=%u superseded, not retried",
        (unsigned)(ppm->prl_tx_retry_msg.header & MSG_HDR_MSG_TYPE_MASK),
        (unsigned)((ppm->prl_tx_retry_msg.header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u));
    ppm->prl_tx_retry_pending = false;
    ppm->prl_tx_refused = false;
    ppm->prl_tx_collisions = 0u;
}

static bool prl_header_is(uint16_t header, uint8_t msg_type, bool data) {
    const bool extended = (header & MSG_HDR_EXTENDED_MASK) != 0u;
    const bool has_objects = (header & MSG_HDR_NUM_OBJ_MASK) != 0u;
    return !extended && (header & MSG_HDR_MSG_TYPE_MASK) == msg_type && has_objects == data;
}

bool ucsi_ppm_prl_tx_verdict_is_for(const UcsiPpm* ppm, uint8_t msg_type, bool data) {
    return prl_header_is(ppm->prl_tx_verdict_header, msg_type, data);
}

typedef struct {
    bool ams_first; // any first message of an AMS of ours; else by type
    uint8_t msg_type;
    bool data;
} PrlFrameMatch;

static bool prl_frame_matches(const PrlFrameMatch* match, uint16_t header, bool ams_first) {
    return match->ams_first ? ams_first : prl_header_is(header, match->msg_type, match->data);
}

static bool prl_drop_matching(UcsiPpm* ppm, const PrlFrameMatch* match) {
    bool any = false;
    // The queue is rebuilt in place, the frames that stay keeping their order.
    const uint8_t count = ppm->prl_tx_queue_count;
    const uint8_t head = ppm->prl_tx_queue_head;
    uint8_t kept = 0u;
    for(uint8_t i = 0; i < count; ++i) {
        const UcsiPpmPhyPdMsg* msg = &ppm->prl_tx_queue[(head + i) % UCSI_PPM_PRL_TX_QUEUE_LEN];
        if(prl_frame_matches(match, msg->header, msg->ams_first)) {
            any = true;
            // The refusal was of the head: the next one starts its own count.
            if(i == 0u) {
                ppm->prl_tx_refused = false;
            }
            continue;
        }
        ppm->prl_tx_queue[(head + kept) % UCSI_PPM_PRL_TX_QUEUE_LEN] = *msg;
        kept++;
    }
    ppm->prl_tx_queue_count = kept;
    if(ppm->prl_tx_retry_pending && prl_frame_matches(match, ppm->prl_tx_retry_msg.header, ppm->prl_tx_retry_msg.ams_first)) {
        any = true;
        ppm->prl_tx_retry_pending = false;
        ppm->prl_tx_collisions = 0u;
        if(kept == 0u) {
            ppm->prl_tx_refused = false;
        }
    }
    if(ppm->prl_tx_give_up_pending && prl_frame_matches(match, ppm->prl_tx_give_up_header, ppm->prl_tx_give_up_ams_first)) {
        any = true;
        ppm->prl_tx_give_up_pending = false;
    }
    return any;
}

bool ucsi_ppm_prl_drop_unsent(UcsiPpm* ppm, uint8_t msg_type, bool data) {
    const PrlFrameMatch match = {.msg_type = msg_type, .data = data};
    return prl_drop_matching(ppm, &match);
}

bool ucsi_ppm_prl_drop_unsent_ams_first(UcsiPpm* ppm) {
    const PrlFrameMatch match = {.ams_first = true};
    return prl_drop_matching(ppm, &match);
}

void ucsi_ppm_prl_cancel_unsent(UcsiPpm* ppm) {
    if(ppm->prl_tx_queue_count > 0u || ppm->prl_tx_retry_pending || ppm->prl_tx_give_up_pending) {
        UCSI_LOG_I(ppm, "unsent frames dropped with their ams");
    }
    ppm->prl_tx_queue_head = 0u;
    ppm->prl_tx_queue_count = 0u;
    ppm->prl_tx_retry_pending = false;
    ppm->prl_tx_give_up_pending = false;
    ppm->prl_tx_refused = false;
    ppm->prl_tx_collisions = 0u;
}

// Queued, not sent: PE answers from inside the drain, and transmitting there
// drives CC while frames are still being read out (docs/protocol.md §5).
UcsiPpmStatus ucsi_ppm_prl_send_message(UcsiPpm* ppm, UcsiPpmPhyPdMsg* msg) {
    if(!msg) return UcsiPpmStatusInvalidArg;

    if(ppm->prl_tx_queue_count >= UCSI_PPM_PRL_TX_QUEUE_LEN) {
        // Something upstream queues without a send point in between. The
        // newest goes: it answers a frame the partner will send again.
        UCSI_LOG_W(
            ppm,
            "tx queue full, type=0x%02X dropped",
            (unsigned)(msg->header & MSG_HDR_MSG_TYPE_MASK));
        return UcsiPpmStatusBusy;
    }
    const uint8_t tail = (uint8_t)((ppm->prl_tx_queue_head + ppm->prl_tx_queue_count) % UCSI_PPM_PRL_TX_QUEUE_LEN);
    ppm->prl_tx_queue[tail] = *msg;
    ppm->prl_tx_queue_count++;
    return UcsiPpmStatusOk;
}

bool ucsi_ppm_prl_tx_written(const UcsiPpm* ppm, uint32_t* at_ms) {
    if(ppm->prl_tx_queue_count > 0u || ppm->prl_tx_retry_pending || ppm->prl_tx_give_up_pending) {
        return false;
    }
    *at_ms = ppm->prl_tx_inflight_at_ms;
    return true;
}

uint32_t ucsi_ppm_prl_next_timeout_ms(const UcsiPpm* ppm) {
    // Held until the chip is read: the pump's timer brings that pass.
    if(ppm->prl_tx_give_up_pending && ppm->phy_unread) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    if(ppm->prl_tx_queue_count == 0u && !ppm->prl_tx_retry_pending) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    const uint32_t now = prl_now_ms(ppm);
    uint32_t wait = UCSI_PPM_NO_TIMEOUT;
    if(ppm->prl_tx_inflight_valid) {
        const uint32_t age = (uint32_t)(now - ppm->prl_tx_inflight_at_ms);
        wait = age < PRL_TX_VERDICT_MAX_MS ? PRL_TX_VERDICT_MAX_MS - age : 0u;
    }
    // A frame PE holds back is written in a pass PE's own timers bring.
    const UcsiPpmPhyPdMsg* next = ppm->prl_tx_queue_count > 0u ? &ppm->prl_tx_queue[ppm->prl_tx_queue_head] : &ppm->prl_tx_retry_msg;
    if(!ucsi_ppm_pe_tx_may_write(ppm, next)) {
        return wait;
    }
    if(ppm->prl_tx_goodcrc_recent) {
        const uint32_t age = (uint32_t)(now - ppm->prl_tx_goodcrc_at_ms);
        const uint32_t w = age < PRL_GOODCRC_WIRE_MS ? PRL_GOODCRC_WIRE_MS - age : 0u;
        if(w < wait) {
            wait = w;
        }
    }
    if(ppm->prl_tx_refused) {
        const uint32_t age = (uint32_t)(now - ppm->prl_tx_write_at_ms);
        const uint32_t w = age < PRL_TX_WRITE_RETRY_MS ? PRL_TX_WRITE_RETRY_MS - age : 0u;
        if(w < wait) {
            wait = w;
        }
    }
    return wait;
}

static void prl_deliver_give_up(UcsiPpm* ppm);

static void prl_send_point(UcsiPpm* ppm, bool tell) {
    // INT_N low: the chip has something to report first, and a collision read
    // after our write would be pinned on our frame (docs/protocol.md §5). The
    // flag brings the tick straight back, unless the chip is stuck: then the
    // tick's own timer pumps it.
    if(ucsi_ppm_phy_int_asserted(ppm)) {
        if(ppm->phy_irq_retry_ms == 0u) {
            (void)__atomic_fetch_or(&ppm->pending_flags, UCSI_PPM_PENDING_PHY_IRQ, __ATOMIC_SEQ_CST);
        }
        return;
    }
    // A collision give-up deferred until the receive FIFO was drained, with
    // nothing in it to drain.
    if(tell) {
        prl_deliver_give_up(ppm);
    }
    if(ppm->prl_tx_give_up_pending) {
        return;
    }
    if(!prl_tx_busy(ppm)) {
        prl_restart_ids_if_through(ppm);
    }
    if(ppm->prl_tx_queue_count == 0u && !ppm->prl_tx_retry_pending) {
        if(!prl_tx_busy(ppm)) {
            prl_stage_goodcrc(ppm);
        }
        return;
    }
    // The verdict's interrupt or the tick ucsi_ppm_prl_next_timeout_ms asks
    // for brings us back.
    if(prl_tx_busy(ppm)) {
        return;
    }
    const uint32_t now = prl_now_ms(ppm);
    if(ppm->prl_tx_refused) {
        if((uint32_t)(now - ppm->prl_tx_write_at_ms) < PRL_TX_WRITE_RETRY_MS) {
            return;
        }
        if((uint32_t)(now - ppm->prl_tx_refused_at_ms) >= PRL_TX_REFUSED_MAX_MS) {
            if(tell) {
                prl_give_up_refused(ppm);
            }
            return;
        }
    }
    // Queued frames before the parked retry: an answer inside the partner's
    // AMS lets that AMS finish before our collided first message follows
    // (PD R3.2 §7.2). A frame leaves the queue only with a write that succeeds.
    // A frame that speaks of the wire as it is now is PE's to let go, at
    // every write of it.
    if(!ucsi_ppm_pe_tx_may_write(ppm, prl_next_to_send(ppm))) {
        return;
    }
    UcsiPpmStatus s;
    if(ppm->prl_tx_queue_count > 0u) {
        s = prl_transmit(ppm, prl_queue_head(ppm));
        if(s == UcsiPpmStatusOk) {
            prl_queue_pop(ppm);
        }
    } else {
        s = prl_retransmit(ppm);
    }
    if(s == UcsiPpmStatusOk) {
        ppm->prl_tx_refused = false;
        return;
    }
    ppm->prl_tx_write_at_ms = now;
    if(!ppm->prl_tx_refused) {
        ppm->prl_tx_refused = true;
        ppm->prl_tx_refused_at_ms = now;
        const UcsiPpmPhyPdMsg* msg = prl_next_to_send(ppm);
        UCSI_LOG_W(
            ppm,
            "chip refuses the write of type=0x%02X: %d, retrying",
            (unsigned)(msg->header & MSG_HDR_MSG_TYPE_MASK),
            (int)s);
    }
}

void ucsi_ppm_prl_flush_tx(UcsiPpm* ppm) {
    prl_send_point(ppm, true);
}

void ucsi_ppm_prl_send_now(UcsiPpm* ppm) {
    prl_send_point(ppm, false);
}

// Delivers the TxRetryFail prl_park_inflight_for_retry deferred, not before
// the frame that may have collided with ours is read.
static void prl_deliver_give_up(UcsiPpm* ppm) {
    if(!ppm->prl_tx_give_up_pending || ppm->phy_unread) {
        return;
    }
    ppm->prl_tx_give_up_pending = false;
    ppm->prl_tx_verdict_header = ppm->prl_tx_give_up_header;
    const UcsiPpmPhyEvent fail = {.kind = UcsiPpmPhyEventTxRetryFail};
    ucsi_ppm_pe_handle_phy_event(ppm, &fail);
}

static void prl_give_up_after_drain(UcsiPpm* ppm, const UcsiPpmPhyPdMsg* msg) {
    if(ppm->prl_tx_give_up_pending) {
        // One collision a pump, and the give-up is delivered after its drain.
        UCSI_LOG_W(ppm, "give-up of type=0x%02X already pending", (unsigned)(ppm->prl_tx_give_up_header & MSG_HDR_MSG_TYPE_MASK));
        return;
    }
    ppm->prl_tx_give_up_pending = true;
    ppm->prl_tx_give_up_header = msg->header;
    ppm->prl_tx_give_up_ams_first = msg->ams_first;
}

// The frame in flight collided, or the partner spoke in place of its GoodCRC:
// it is parked for a retry after the partner's AMS (docs/protocol.md §6).
static void prl_park_inflight_for_retry(UcsiPpm* ppm, const char* why) {
    ppm->prl_tx_inflight_valid = false;
    ucsi_ppm_pe_on_tx_unsent(ppm, &ppm->prl_tx_inflight_msg);

    // A frame given up on is a TxRetryFail to PE, but only after the drain:
    // the partner's frame that won the bus came before anything PE sends
    // about the failure. Never dropped quietly: PE would wait on it, or time
    // what follows from a frame that never went out.
    if(ppm->prl_tx_retry_pending) {
        // One slot: the newer frame, an answer, is given up on. The parked
        // one is more likely the first message of our own AMS, which nobody
        // repeats.
        UCSI_LOG_W(
            ppm,
            "%s: type=0x%02X with retry type=0x%02X already parked, giving up",
            why,
            (unsigned)(ppm->prl_tx_inflight_msg.header & MSG_HDR_MSG_TYPE_MASK),
            (unsigned)(ppm->prl_tx_retry_msg.header & MSG_HDR_MSG_TYPE_MASK));
        prl_give_up_after_drain(ppm, &ppm->prl_tx_inflight_msg);
        return;
    }

    ppm->prl_tx_collisions++;
    if(ppm->prl_tx_collisions > PRL_COLLISION_RETRY_MAX) {
        UCSI_LOG_W(
            ppm,
            "type=0x%02X collided %u times, giving up",
            (unsigned)(ppm->prl_tx_inflight_msg.header & MSG_HDR_MSG_TYPE_MASK),
            (unsigned)ppm->prl_tx_collisions);
        ppm->prl_tx_collisions = 0u;
        prl_give_up_after_drain(ppm, &ppm->prl_tx_inflight_msg);
        return;
    }

    ppm->prl_tx_retry_msg = ppm->prl_tx_inflight_msg;
    ppm->prl_tx_retry_pending = true;
    UCSI_LOG_I(
        ppm,
        "%s, type=0x%02X id=%u will be retried",
        why,
        (unsigned)(ppm->prl_tx_retry_msg.header & MSG_HDR_MSG_TYPE_MASK),
        (unsigned)((ppm->prl_tx_retry_msg.header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u));
}

// Get_Source_Cap_Extended, the one Message Type the chip's AUTO_CRC does not
// acknowledge (docs/protocol.md §4). Measured on an analyser: Vendor_Defined,
// Get_Status, Get_Sink_Cap_Extended, Get_Source_Info, Get_Revision and the
// extended Get_Battery_Cap and Get_Manufacturer_Info all drew the chip's
// GoodCRC 80 us after the frame; 0x11 never did, with a header that differed
// from an acknowledged Get_Sink_Cap_Extended in the type field alone.
#define PRL_HW_GOODCRC_SKIPPED_MSG_TYPE 0x11u

// Carries the acknowledged frame's MessageID (PD R3.2 §6.3.1), so it bypasses
// prl_transmit and our counter. Revision R2.0 like the chip's own GoodCRC,
// which PD R3.2 §6.1.3 allows in answer to R2.0 and R3.x frames.
static UcsiPpmPhyPdMsg prl_goodcrc_for(const UcsiPpm* ppm, uint8_t msg_id) {
    uint16_t hdr = (uint16_t)PD_MSG_TYPE_GOODCRC;
    if(ppm->pe_data_role_is_dfp) {
        hdr |= (uint16_t)(1u << 5);
    }
    hdr |= (uint16_t)((uint32_t)UCSI_PPM_SPEC_REV_2_0 << MSG_HDR_SPEC_REV_SHIFT);
    if(ppm->tc_role_is_src) {
        hdr |= (uint16_t)(1u << 8);
    }
    hdr |= (uint16_t)(((uint32_t)msg_id & 0x07u) << MSG_HDR_MSG_ID_SHIFT);
    const UcsiPpmPhyPdMsg ack = {
        .sop_type = UcsiPpmPhySopTypeSop,
        .header = hdr,
        .object_count = 0u,
    };
    return ack;
}

static uint8_t prl_expected_rx_msg_id(const UcsiPpm* ppm) {
    return ppm->prl_last_rx_valid ? (uint8_t)((ppm->prl_last_rx_msg_id + 1u) % PRL_MSG_ID_WRAP) : 0u;
}

// Acknowledges the frame the chip does not. Runs from inside the receive the
// moment the header is in: the partner's tReceive, 1.1 ms, runs from the end
// of its frame. A staged GoodCRC with the right header takes one short write
// to start; otherwise the whole frame is written (docs/protocol.md §4).
static void prl_on_rx_head(void* ctx, const UcsiPpmPhyPdMsg* rx) {
    UcsiPpm* ppm = (UcsiPpm*)ctx;
    if(rx->sop_type != UcsiPpmPhySopTypeSop) {
        return;
    }
    if(rx->header & MSG_HDR_EXTENDED_MASK) {
        return;
    }
    const uint8_t msg_type = (uint8_t)(rx->header & MSG_HDR_MSG_TYPE_MASK);
    if(msg_type != PRL_HW_GOODCRC_SKIPPED_MSG_TYPE) {
        return;
    }
    const uint8_t msg_id = (uint8_t)((rx->header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u);

    // A swap since staging may have changed the role bits.
    const UcsiPpmPhyPdMsg ack = prl_goodcrc_for(ppm, msg_id);
    UcsiPpmStatus s;
    bool staged = false;
    if(ppm->phy_tx_staged && ppm->phy_tx_staged_header == ack.header) {
        staged = true;
        s = ucsi_ppm_phy_tx_start(ppm);
    } else {
        s = ucsi_ppm_phy_send_message(ppm, &ack);
    }
    // Logged only once the frame is on its way: a log first eats into tReceive.
    if(s != UcsiPpmStatusOk) {
        UCSI_LOG_W(ppm, "sw goodcrc for type=0x%02X failed: %d", (unsigned)msg_type, (int)s);
        return;
    }
    // No verdict will come (PRL_GOODCRC_WIRE_MS); the answer PE is about to
    // queue waits on this clock.
    ppm->prl_tx_goodcrc_recent = true;
    ppm->prl_tx_goodcrc_at_ms = prl_now_ms(ppm);
    ppm->prl_tx_goodcrc_last = true;
    // Compare with tReceive, 1.1 ms from the frame's end; for a frame
    // announced by BC_LVL the edge comes a little before that end.
    const uint32_t irq_age_us = ppm->config.irq_age_us ? ppm->config.irq_age_us(ppm->config.hal_ctx) : 0u;
    UCSI_LOG_I(
        ppm,
        "sw goodcrc type=0x%02X id=%u%s, %lu us after irq",
        (unsigned)msg_type,
        (unsigned)msg_id,
        staged ? " (staged)" : "",
        (unsigned long)irq_age_us);
}

// Stages the GoodCRC for the partner's next frame so prl_on_rx_head has only
// TX_START to write. The chip's AUTO_CRC leaves the FIFO alone; anything we
// send flushes it. Only while attached: PD enable resets the FIFO.
static void prl_stage_goodcrc(UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc && ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) {
        return;
    }
    const uint8_t msg_id = prl_expected_rx_msg_id(ppm);
    const UcsiPpmPhyPdMsg ack = prl_goodcrc_for(ppm, msg_id);
    if(ppm->phy_tx_staged && ppm->phy_tx_staged_header == ack.header) {
        return;
    }
    const UcsiPpmStatus s = ucsi_ppm_phy_stage_goodcrc(ppm, &ack);
    if(s != UcsiPpmStatusOk) {
        // Debug: the chip refuses FIFO writes for a while after the power-role
        // flip, and this is tried again every tick.
        UCSI_LOG_D(ppm, "goodcrc id=%u not staged: %d", (unsigned)msg_id, (int)s);
        return;
    }
    UCSI_LOG_D(ppm, "goodcrc id=%u staged", (unsigned)msg_id);
}

// The per-frame steps and their order: docs/protocol.md §4.
static void prl_drain_rx_fifo(UcsiPpm* ppm) {
    while(1) {
        UcsiPpmPhyPdMsg msg = {0};
        bool received = false;
        // The software GoodCRC goes out first, duplicates included: it is on a
        // 1.1 ms clock.
        const UcsiPpmStatus s = ucsi_ppm_phy_recv_message_ex(ppm, &msg, &received, prl_on_rx_head, ppm);
        if(s != UcsiPpmStatusOk) {
            // Logged: a silent failure looks like "nothing arrived" and hides
            // a stalled receiver.
            UCSI_LOG_W(ppm, "rx failed: %d", (int)s);
            break;
        }
        if(!received) break;

        const uint8_t msg_type = (uint8_t)(msg.header & MSG_HDR_MSG_TYPE_MASK);
        const uint8_t num_obj = (uint8_t)((msg.header & MSG_HDR_NUM_OBJ_MASK) >> MSG_HDR_NUM_OBJ_SHIFT);
        const bool plain_control = num_obj == 0u && (msg.header & MSG_HDR_EXTENDED_MASK) == 0u;

        // A frame the partner repeats, its GoodCRC from us lost, says nothing
        // new about ours in flight: dropped before it can pass for a message
        // spoken over our frame. Soft_Reset restarts the numbering and is
        // never a duplicate; the revision is read off a duplicate too.
        const bool sop = msg.sop_type == UcsiPpmPhySopTypeSop;
        const bool goodcrc = plain_control && msg_type == PD_MSG_TYPE_GOODCRC;
        const bool soft_reset = plain_control && msg_type == PD_MSG_TYPE_SOFT_RESET;
        const uint8_t rx_id = (uint8_t)((msg.header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u);
        if(sop && !goodcrc) {
            // The partner answers our last frame of the old numbering, or
            // speaks after it.
            prl_restart_ids_if_through(ppm);
        }
        if(sop && !goodcrc && !soft_reset && ppm->prl_last_rx_valid && ppm->prl_last_rx_msg_id == rx_id) {
            if(!ppm->tc_role_is_src || (msg_type == PD_MSG_TYPE_REQUEST_DATA && num_obj != 0u)) {
                prl_observe_spec_rev(ppm, msg.header);
            }
            // Already acknowledged. Logged: the one place a frame vanishes
            // before PE, which otherwise looks like a partner gone quiet.
            UCSI_LOG_I(ppm, "rx dup type=0x%02X id=%u ext=%u dropped", (unsigned)msg_type, (unsigned)rx_id, (msg.header & MSG_HDR_EXTENDED_MASK) ? 1u : 0u);
            continue;
        }

        // Half duplex: a frame from the partner means ours is off the wire
        // (docs/protocol.md §4 step 2). A collision would already have been
        // reported: the pump's events come before its received frames.
        // Past its verdict window our frame is presumed sent, as the send
        // point presumes: what the partner says then is no answer in its
        // place.
        if(prl_frame_in_flight(ppm)) {
            const bool goodcrc_or_soft_reset = plain_control && (msg_type == PD_MSG_TYPE_GOODCRC || msg_type == PD_MSG_TYPE_SOFT_RESET);
            if(goodcrc_or_soft_reset || ucsi_ppm_pe_tx_answered_by(ppm, &msg)) {
                UCSI_LOG_D(
                    ppm,
                    "rx type=0x%02X with type=0x%02X in flight: presumed sent",
                    (unsigned)msg_type,
                    (unsigned)(ppm->prl_tx_inflight_msg.header & MSG_HDR_MSG_TYPE_MASK));
                ppm->prl_tx_inflight_valid = false;
                if(!ppm->prl_tx_retry_pending) {
                    ppm->prl_tx_collisions = 0u;
                }
            } else if(ppm->prl_tx_inflight_msg.ams_first) {
                (void)ucsi_ppm_phy_flush_tx(ppm);
                prl_park_inflight_for_retry(ppm, "partner spoke first");
            } else {
                (void)ucsi_ppm_phy_flush_tx(ppm);
                UCSI_LOG_W(
                    ppm,
                    "rx type=0x%02X in place of the goodcrc to type=0x%02X",
                    (unsigned)msg_type,
                    (unsigned)(ppm->prl_tx_inflight_msg.header & MSG_HDR_MSG_TYPE_MASK));
                ppm->prl_tx_inflight_valid = false;
                if(!ppm->prl_tx_retry_pending) {
                    ppm->prl_tx_collisions = 0u;
                }
                if(ucsi_ppm_pe_on_tx_preempted(ppm, &msg)) {
                    continue;
                }
            }
        }

        // A GoodCRC in the FIFO is a stray: its MessageID would poison
        // prl_last_rx_msg_id. Logged: without it an acknowledged transmission
        // and a stalled receiver look the same in a trace.
        if(msg_type == PD_MSG_TYPE_GOODCRC && num_obj == 0u) {
            UCSI_LOG_D(ppm, "rx goodcrc id=%u", (unsigned)((msg.header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u));
            continue;
        }

        // As a source only the Request counts (PD R3.2 §6.1.3.1); a
        // Get_Sink_Cap in its place is answered at our highest.
        if(sop && (!ppm->tc_role_is_src || (msg_type == PD_MSG_TYPE_REQUEST_DATA && num_obj != 0u))) {
            prl_observe_spec_rev(ppm, msg.header);
        }

        // The partner's counter restarted at 0 (PD R3.2 §7.32.2, §7.32.3).
        if(soft_reset && sop) {
            ppm->prl_next_tx_msg_id = 0u;
            ppm->prl_last_rx_valid = false;
            // The parked retry carries a MessageID from the old numbering.
            ppm->prl_tx_retry_pending = false;
            ppm->prl_tx_collisions = 0u;
            // Answers queued earlier in this drain belong to the abandoned
            // exchange, and would take the MessageID the partner expects on
            // the Accept.
            while(ppm->prl_tx_queue_count > 0u) {
                UCSI_LOG_I(ppm, "soft reset: queued type=0x%02X dropped", (unsigned)(prl_queue_head(ppm)->header & MSG_HDR_MSG_TYPE_MASK));
                prl_queue_pop(ppm);
            }
            ppm->prl_tx_refused = false;
        }

        // The MessageID duplicates are told by (PD R3.2 §7.32.3), SOP only.
        // SOP'/SOP'' are never enabled in the chip; one that arrives anyway
        // goes up as is.
        if(sop) {
            ppm->prl_last_rx_msg_id = rx_id;
            ppm->prl_last_rx_valid = true;
        }

        // ext= is needed: Control, Data and Extended types share the numbers.
        UCSI_LOG_I(
            ppm,
            "rx type=0x%02X ndo=%u id=%u sop=%u ext=%u",
            (unsigned)msg_type,
            (unsigned)num_obj,
            (unsigned)((msg.header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u),
            (unsigned)msg.sop_type,
            (msg.header & MSG_HDR_EXTENDED_MASK) ? 1u : 0u);
        ucsi_ppm_pe_handle_message(ppm, &msg);
        ppm->prl_messages_delivered++;
    }
    prl_deliver_give_up(ppm);
}

void ucsi_ppm_prl_handle_phy_event(UcsiPpm* ppm, const UcsiPpmPhyEvent* event) {
    switch(event->kind) {
    case UcsiPpmPhyEventMessageRx:
        prl_drain_rx_fifo(ppm);
        break;
    case UcsiPpmPhyEventHardResetRx:
    case UcsiPpmPhyEventHardResetSent:
        // A Hard Reset resets the protocol layer (PD R3.2 §7.1.3), and the
        // FIFOs go with it: a frame from before it would have PE answer a
        // partner that has torn the session down (docs/protocol.md §7). The
        // pump emits Hard Reset events before MessageRx, so this runs first.
        (void)ucsi_ppm_phy_flush_rx(ppm);
        (void)ucsi_ppm_phy_flush_tx(ppm);
        UCSI_LOG_I(ppm, "hard reset: fifos flushed, msg ids cleared");
        (void)ucsi_ppm_prl_reset(ppm);
        break;
    case UcsiPpmPhyEventTxSuccess:
    case UcsiPpmPhyEventTxRetryFail:
        // Logged: nothing else in a trace tells a frame that got out from one
        // that did not.
        UCSI_LOG_D(
            ppm,
            "tx outcome: %s",
            event->kind == UcsiPpmPhyEventTxSuccess ? "goodcrc received" : "retries exhausted");
        ppm->prl_tx_verdict_header = ppm->prl_tx_inflight_msg.header;
        // A retry parked meanwhile stays parked: this verdict is for an answer
        // that went ahead of it, and the collision count stays with the retry.
        ppm->prl_tx_inflight_valid = false;
        if(!ppm->prl_tx_retry_pending) ppm->prl_tx_collisions = 0u;
        if(event->kind == UcsiPpmPhyEventTxSuccess) {
            prl_restart_ids_if_through(ppm);
        }
        // PE gets the same event next and decides what a failure means. The
        // counters stay: PE resets them itself before its Soft_Reset.
        break;
    case UcsiPpmPhyEventCollision:
        // The chip found the bus busy and did not transmit (PD R3.2 §5.2.2);
        // the retry is ours (docs/protocol.md §6). The partner's frame is
        // drained right after this event. What the chip was given last
        // collided, however late the event is served: the verdict window
        // presumes a frame sent only for want of a verdict.
        if(ppm->prl_tx_goodcrc_last || !ppm->prl_tx_inflight_valid) {
            // So the collided frame was a GoodCRC, ours or the chip's, which
            // the partner's retransmission will draw again; a frame of ours
            // still awaiting its verdict was given to the chip before it. The
            // chip may keep the aborted frame's bytes, and a staged GoodCRC
            // that collided is spent.
            UCSI_LOG_I(ppm, "collision of a goodcrc, flushed");
            (void)ucsi_ppm_phy_flush_tx(ppm);
            ppm->prl_tx_goodcrc_recent = false;
            ppm->prl_tx_goodcrc_last = false;
            break;
        }
        // The datasheet does not say whether the aborted bytes stay in the
        // FIFO; a retry appended behind them would go out as one corrupt frame.
        (void)ucsi_ppm_phy_flush_tx(ppm);
        prl_park_inflight_for_retry(ppm, "collision");
        break;
    default:
        break;
    }
}
