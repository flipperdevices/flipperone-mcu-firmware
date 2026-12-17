#include <furi.h>
#include "ucsi_ppm_prl.h"
#include "ucsi_ppm_pe.h"
#include "ucsi_ppm_tc.h"

#define TAG "UcsiPrl"

// PD R3.0 Message Header — MessageID field, bits 11:9.
#define MSG_HDR_MSG_ID_SHIFT 9u
#define MSG_HDR_MSG_ID_MASK  ((uint16_t)(0x07u << MSG_HDR_MSG_ID_SHIFT))

// PD R3.0 Message Header — Message Type (bits 4:0) and Number of Data Objects
// (bits 14:12). A Soft_Reset is a Control message: type=0x0D, NDO=0.
#define MSG_HDR_MSG_TYPE_MASK  0x001Fu
#define MSG_HDR_EXTENDED_MASK  ((uint16_t)(1u << 15))
#define MSG_HDR_NUM_OBJ_SHIFT  12u
#define MSG_HDR_NUM_OBJ_MASK   ((uint16_t)(0x07u << MSG_HDR_NUM_OBJ_SHIFT))
#define PD_MSG_TYPE_GOODCRC    0x01u
#define PD_MSG_TYPE_SOFT_RESET 0x0Du
#define PD_MSG_TYPE_REQUEST    0x02u // with data objects

// MessageIDCounter wraps after 0..7 (PD R3.0 §6.8.1 nMessageIDCount = 7).
#define PRL_MSG_ID_WRAP 8u

// PD R3.0 Message Header — Specification Revision, bits 7:6.
#define MSG_HDR_SPEC_REV_SHIFT 6u
#define MSG_HDR_SPEC_REV_MASK  ((uint16_t)(0x03u << MSG_HDR_SPEC_REV_SHIFT))

void ucsi_ppm_prl_reset_spec_rev(UcsiPpm* ppm) {
    // PD R3.0 §6.1.3.1: start out claiming R3.0 and step down once a partner
    // reveals it is older. Starting low instead would strand us on R2.0 with
    // partners that never re-advertise.
    ppm->prl_our_spec_rev = UCSI_PPM_SPEC_REV_3_0;
}

UcsiPpmStatus ucsi_ppm_prl_init(UcsiPpm* ppm) {
    (void)ucsi_ppm_prl_reset(ppm);
    ucsi_ppm_prl_reset_spec_rev(ppm);
    return UcsiPpmStatusOk;
}

// Applies PD R3.0 §6.2.1.1.5 to a received SOP header: we may never operate
// above the partner's revision, so our outgoing revision is the lower of the
// two. It only ratchets down — a partner that starts speaking R3.0 later in
// the same connection does not lift us back up, because the messages we
// already sent committed us. A detach and a Hard Reset clear the ratchet
// (ucsi_ppm_prl_reset); a Soft_Reset keeps it.
static void prl_observe_spec_rev(UcsiPpm* ppm, uint16_t header) {
    uint8_t peer = (uint8_t)((header & MSG_HDR_SPEC_REV_MASK) >> MSG_HDR_SPEC_REV_SHIFT);
    // 00b is the deprecated R1.0 encoding; treat it as R2.0 rather than as a
    // revision below everything we know how to speak.
    if(peer == 0u) peer = UCSI_PPM_SPEC_REV_2_0;
    if(peer >= ppm->prl_our_spec_rev) return;

    UCSI_LOG_I(
        ppm,
        "spec rev: partner is %s, dropping ours to match",
        peer == UCSI_PPM_SPEC_REV_2_0 ? "PD 2.0" : "older");
    ppm->prl_our_spec_rev = peer;
    // The revision itself is not pushed into the chip. SWITCHES1.SPEC_REV
    // governs only the GoodCRC headers the chip builds itself, its encoding
    // stops at R2.0, and it stays pinned there — see SWITCHES1_SPEC_REV_R2_0.
    // The negotiated revision reaches the wire through the headers PE builds.
    // What does change is nRetryCount: an R2.0 partner expects three retries
    // of an unacknowledged frame, and the chip does them.
    const UcsiPpmStatus s = ucsi_ppm_phy_set_retries(ppm, ucsi_ppm_prl_retry_count(ppm));
    if(s != UcsiPpmStatusOk) {
        // The rebuild after a Hard Reset writes it again; until then the chip
        // retries as for R3.0, one attempt short.
        UCSI_LOG_W(ppm, "n_retries not written: %d", (int)s);
    }
}

uint8_t ucsi_ppm_prl_retry_count(const UcsiPpm* ppm) {
    // PD R3.0 counter parameters: nRetryCount is 2, and 3 for an R2.0 partner.
    return ppm->prl_our_spec_rev >= UCSI_PPM_SPEC_REV_3_0 ? 2u : 3u;
}

// Soft_Reset and Hard Reset both land here, the Hard Reset through
// ucsi_ppm_prl_reset, which also starts the revision over as the spec has it
// (§6.1.3.1). A Soft_Reset resynchronises MessageID counters with the same
// partner at the same revision.
UcsiPpmStatus ucsi_ppm_prl_soft_reset(UcsiPpm* ppm) {
    ppm->prl_next_tx_msg_id = 0u;
    ppm->prl_last_rx_msg_id = 0u;
    ppm->prl_last_rx_valid = false;
    // Queued frames belong to the exchange that just got reset. Sending them
    // afterwards would put stale MessageIDs on a counter that restarted at 0.
    // Same for a frame awaiting the chip's verdict or parked for a retry.
    ppm->prl_tx_queue_head = 0u;
    ppm->prl_tx_queue_count = 0u;
    ppm->prl_tx_inflight_valid = false;
    ppm->prl_tx_retry_pending = false;
    ppm->prl_tx_refused = false;
    ppm->prl_tx_collisions = 0u;
    ppm->prl_messages_delivered = 0u;
    return UcsiPpmStatusOk;
}

UcsiPpmStatus ucsi_ppm_prl_reset(UcsiPpm* ppm) {
    (void)ucsi_ppm_prl_soft_reset(ppm);
    // The reset that brought us here emptied the chip's FIFOs as well, so no
    // acknowledgement of ours is on the wire. After a Soft_Reset of ours it
    // may be: the chip is untouched, and that frame waits for it.
    ppm->prl_tx_goodcrc_recent = false;
    // A Hard Reset starts the revision over (PD R3.2 §6.1.3.1: the detection
    // runs again, from the highest we support); a Soft_Reset keeps it.
    ucsi_ppm_prl_reset_spec_rev(ppm);
    return UcsiPpmStatusOk;
}

// Consecutive collisions of one frame before we stop trying and tell PE the
// transmission failed. PD 3.0 avoids collisions through Rp, so a partner that
// keeps talking over us this many times in a row is either R2.0 and unlucky or
// not listening to Rp at all; either way the Soft_Reset PE escalates to
// resynchronises faster than another round. Three retries is also what the
// chip spends on a frame that draws no GoodCRC from an R3.0 partner
// (nRetryCount 2 plus the first attempt).
#define PRL_COLLISION_RETRY_MAX 3u

// A frame handed to the chip draws a verdict — I_TXSENT, I_RETRYFAIL or
// I_COLLISION — within about 10 ms at the worst: AUTO_RETRY's three repeats of
// a 1.4 ms frame, each followed by tReceive. Past this the verdict was lost
// (an interrupt that never reached us) and waiting on it any longer would only
// hold the next frame hostage.
#define PRL_TX_VERDICT_MAX_MS 15u

// A GoodCRC we write ourselves draws no verdict at all — measured on the chip
// (2026-12-10): no I_TXSENT, no retry, no I_RETRYFAIL. Its time on the wire,
// ~0.5 ms plus the I2C write, is all there is to wait for before the next
// frame may be written into the one transmit FIFO.
#define PRL_GOODCRC_WIRE_MS 2u

// A FIFO write the chip NACKs is "not now", not "never": after the SWITCHES0
// flip of a power-role swap it refuses the bus for tens of milliseconds
// (measured 2026-12-10), and the PS_RDY written into that window was simply
// lost. So the frame stays in its slot and the write is tried again, this
// often, until the chip takes it — or until it has refused for this long,
// which no post-flip settling explains. Past that the frame is given up the
// way an exhausted retry is: PE hears TxRetryFail and resets the link, which
// is also what the partner is about to do without its PS_RDY.
#define PRL_TX_WRITE_RETRY_MS 5u
#define PRL_TX_REFUSED_MAX_MS 250u

static uint32_t prl_now_ms(const UcsiPpm* ppm) {
    return ppm->config.time_ms(ppm->config.hal_ctx);
}

// The frame PE queued first of those still waiting. Only with a non-empty
// queue.
static UcsiPpmPhyPdMsg* prl_queue_head(UcsiPpm* ppm) {
    return &ppm->prl_tx_queue[ppm->prl_tx_queue_head];
}

static void prl_queue_pop(UcsiPpm* ppm) {
    ppm->prl_tx_queue_head = (uint8_t)((ppm->prl_tx_queue_head + 1u) % UCSI_PPM_PRL_TX_QUEUE_LEN);
    ppm->prl_tx_queue_count--;
}

// The frame the next write would hand to the chip: what PE queued goes before
// a parked retry (docs/protocol.md §6). NULL with nothing to send.
static UcsiPpmPhyPdMsg* prl_next_to_send(UcsiPpm* ppm) {
    if(ppm->prl_tx_queue_count > 0u) return prl_queue_head(ppm);
    if(ppm->prl_tx_retry_pending) return &ppm->prl_tx_retry_msg;
    return NULL;
}

// True while a software GoodCRC may still be on the wire.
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

// True while a frame handed to the chip still awaits its verdict. A verdict
// overdue by PRL_TX_VERDICT_MAX_MS is presumed lost and the frame sent.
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
    // Sent, as far as anyone will tell: its collision count goes with it,
    // unless a retry parked behind it still owns the count.
    if(!ppm->prl_tx_retry_pending) ppm->prl_tx_collisions = 0u;
    return false;
}

// Whether the chip's one transmit FIFO may take another frame. A second frame
// written while the first is being clocked out corrupts both.
static void prl_stage_goodcrc(UcsiPpm* ppm);

static bool prl_tx_busy(UcsiPpm* ppm) {
    return prl_frame_in_flight(ppm) || prl_goodcrc_on_wire(ppm);
}

// Hands one message to the PHY, stamping the MessageID as it goes.
static UcsiPpmStatus prl_transmit(UcsiPpm* ppm, UcsiPpmPhyPdMsg* msg) {
    // Stamp the next MessageID into the header. Other header fields
    // (msg type, NDO etc) are left alone — PE owns them.
    msg->header = (uint16_t)((msg->header & ~MSG_HDR_MSG_ID_MASK) | ((uint16_t)(ppm->prl_next_tx_msg_id & 0x07u) << MSG_HDR_MSG_ID_SHIFT));

    // A refused write is reported by the caller, once per frame, and the
    // frame is tried again with this same MessageID: the counter has not
    // moved.
    const UcsiPpmStatus s = ucsi_ppm_phy_send_message(ppm, msg);
    if(s != UcsiPpmStatusOk) {
        return s;
    }
    UCSI_LOG_I(
        ppm,
        "tx type=0x%02X ndo=%u id=%u", (unsigned)(msg->header & 0x1Fu), (unsigned)((msg->header >> 12) & 0x07u), (unsigned)(ppm->prl_next_tx_msg_id & 0x07u));

    // Advance only on successful enqueue. PD R3.0 §6.8.1 says the counter
    // increments after each message sent (regardless of GoodCRC outcome —
    // the retried frame keeps the same MessageID per the spec, but FUSB302
    // handles retry in hardware transparently).
    ppm->prl_next_tx_msg_id = (uint8_t)((ppm->prl_next_tx_msg_id + 1u) % PRL_MSG_ID_WRAP);

    // Kept, stamped, until the chip says what became of it: a collision turns
    // this copy into the retry.
    ppm->prl_tx_inflight_msg = *msg;
    ppm->prl_tx_inflight_valid = true;
    ppm->prl_tx_inflight_at_ms = prl_now_ms(ppm);
    return UcsiPpmStatusOk;
}

// Puts a frame the chip refused on the wire again, unchanged. Not through
// prl_transmit: that would stamp a fresh MessageID and advance the counter,
// and this frame already carries the ID the counter moved past when it was
// first handed over. The partner never saw it, so reusing the ID cannot be
// mistaken for a duplicate (PD R3.0 §6.8.1 — a retry keeps its MessageID).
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
    // The response timer PE armed measured from a transmission that never
    // happened; this is the one the partner will actually answer.
    ucsi_ppm_pe_on_tx_retried(ppm);
    return UcsiPpmStatusOk;
}

// The frame the chip keeps refusing is let go, and PE hears what it hears
// when the chip gives up on a frame of its own: the message did not get
// through. The frames behind it stay queued; what PE does about the failure
// usually clears them anyway (a Soft_Reset resets the whole layer).
static void prl_give_up_refused(UcsiPpm* ppm) {
    const UcsiPpmPhyPdMsg* msg = prl_next_to_send(ppm);
    UCSI_LOG_W(
        ppm,
        "type=0x%02X refused by the chip for %lu ms, giving up",
        (unsigned)(msg->header & MSG_HDR_MSG_TYPE_MASK),
        (unsigned long)(prl_now_ms(ppm) - ppm->prl_tx_refused_at_ms));
    if(ppm->prl_tx_queue_count > 0u) {
        prl_queue_pop(ppm);
    } else {
        ppm->prl_tx_retry_pending = false;
        ppm->prl_tx_collisions = 0u;
    }
    ppm->prl_tx_refused = false;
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

// Queues a message rather than putting it on the wire straight away.
//
// PE builds its answers from inside the RX drain, and the FUSB302 is half
// duplex: transmitting there means we start driving CC while still reading
// frames out of the receive FIFO. Short answers got away with it; the 30-byte
// Source_Capabilities_Extended is on the wire roughly three times as long, and
// that is exactly the message around which partners started retransmitting
// their request and then Soft_Resetting. So finish receiving first — the send
// points (ucsi_ppm_prl_flush_tx) put the frames out in this order, one per
// verdict, once the FIFO is empty.
UcsiPpmStatus ucsi_ppm_prl_send_message(UcsiPpm* ppm, UcsiPpmPhyPdMsg* msg) {
    if(!msg) return UcsiPpmStatusInvalidArg;

    if(ppm->prl_tx_queue_count >= UCSI_PPM_PRL_TX_QUEUE_LEN) {
        // More answers than one drain can draw: something upstream is
        // queueing without a send point in between. The newest is the one
        // dropped; it answers a frame the partner will ask about again.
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

uint32_t ucsi_ppm_prl_next_timeout_ms(const UcsiPpm* ppm) {
    if(ppm->prl_tx_queue_count == 0u && !ppm->prl_tx_retry_pending) {
        return UCSI_PPM_NO_TIMEOUT;
    }
    // Something waits for the chip: come back when the wait is over, even if
    // the verdict interrupt never arrives.
    const uint32_t now = prl_now_ms(ppm);
    uint32_t wait = UCSI_PPM_NO_TIMEOUT;
    if(ppm->prl_tx_inflight_valid) {
        const uint32_t age = (uint32_t)(now - ppm->prl_tx_inflight_at_ms);
        wait = age < PRL_TX_VERDICT_MAX_MS ? PRL_TX_VERDICT_MAX_MS - age : 0u;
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

void ucsi_ppm_prl_flush_tx(UcsiPpm* ppm) {
    // INT_N low means the chip has something to say first: a frame coming
    // in, a verdict, a collision. A frame written before that is read goes
    // out blind, and a collision read afterwards gets pinned on it, though
    // it hit a GoodCRC sent milliseconds earlier. Pump first; the flag has
    // the tick come straight back here.
    if(ucsi_ppm_phy_int_asserted(ppm)) {
        ppm->pending_flags |= UCSI_PPM_PENDING_PHY_IRQ;
        return;
    }
    // A failure the collision handler put off until the receive FIFO was
    // drained, with nothing in it to drain.
    prl_deliver_give_up(ppm);
    if(ppm->prl_tx_queue_count == 0u && !ppm->prl_tx_retry_pending) {
        // Nothing to send and nothing on its way: the FIFO is free for the
        // acknowledgement of whatever comes next.
        if(!prl_tx_busy(ppm)) {
            prl_stage_goodcrc(ppm);
        }
        return;
    }
    // Never behind a frame still awaiting its verdict, nor behind a GoodCRC
    // of ours still on the wire: the chip has one transmit FIFO, and a second
    // frame written while the first is being clocked out corrupts both. The
    // flush after the next pump — the verdict's own interrupt, or the tick
    // ucsi_ppm_prl_next_timeout_ms asks for — puts the frame out.
    if(prl_tx_busy(ppm)) {
        return;
    }
    const uint32_t now = prl_now_ms(ppm);
    if(ppm->prl_tx_refused) {
        if((uint32_t)(now - ppm->prl_tx_write_at_ms) < PRL_TX_WRITE_RETRY_MS) {
            return;
        }
        if((uint32_t)(now - ppm->prl_tx_refused_at_ms) >= PRL_TX_REFUSED_MAX_MS) {
            prl_give_up_refused(ppm);
            return;
        }
    }
    // What PE queued goes first, oldest first. If it is an answer inside the
    // partner's AMS, that AMS has to finish before the collided first message
    // of our own may follow (PD R3.2 §7.2). The frame leaves the queue with
    // the write that succeeds; the next one waits for this one's verdict.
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

// The frame in flight did not get out, or the partner spoke in place of its
// GoodCRC: it is parked for a retry once the partner's AMS is over
// (docs/protocol.md §6).
static void prl_deliver_give_up(UcsiPpm* ppm) {
    if(!ppm->prl_tx_give_up_pending) {
        return;
    }
    ppm->prl_tx_give_up_pending = false;
    const UcsiPpmPhyEvent fail = {.kind = UcsiPpmPhyEventTxRetryFail};
    ucsi_ppm_pe_handle_phy_event(ppm, &fail);
}

static void prl_park_inflight_for_retry(UcsiPpm* ppm, const char* why) {
    ppm->prl_tx_inflight_valid = false;

    if(ppm->prl_tx_retry_pending) {
        // A second frame while the first still waits — the partner keeps
        // talking. One slot, so the newer one is dropped; it is a reply sent
        // out of the flush, and the partner's SenderResponseTimer will have
        // it ask again. The older one is more likely the first message of
        // our own AMS, which nobody will repeat for us.
        UCSI_LOG_W(
            ppm,
            "%s: type=0x%02X with retry type=0x%02X already parked, dropped",
            why,
            (unsigned)(ppm->prl_tx_inflight_msg.header & MSG_HDR_MSG_TYPE_MASK),
            (unsigned)(ppm->prl_tx_retry_msg.header & MSG_HDR_MSG_TYPE_MASK));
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
        // To PE this is indistinguishable from the chip exhausting its own
        // retries: the message did not get through. Same event, same
        // escalation path, but only once the frames the chip holds are
        // delivered: the partner's frame that won the bus was received
        // before anything PE sends in answer to the failure, and must not be
        // read as spoken over that.
        ppm->prl_tx_give_up_pending = true;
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

// The one Message Type the chip's AUTO_CRC does not acknowledge.
//
// Measured on a CY4500. Two early captures: 137 of 137 frames with a type at or
// below 0x0D got a GoodCRC from us, 0 of 90 above it did — and all 90 were
// Get_Source_Cap_Extended, which is where the "above 0x0D" reading came from.
// A capture with an iPhone (2026-12-10) separated the two: Vendor_Defined 0x0F,
// Get_Status 0x12, Get_Sink_Cap_Extended 0x16, Get_Source_Info 0x17,
// Get_Revision 0x18 and the extended Get_Battery_Cap and Get_Manufacturer_Info
// were all acknowledged by the chip 80 us after the frame; Get_Source_Cap_Extended
// never was, in either round of three retries, with a header that differed from
// the acknowledged Get_Sink_Cap_Extended in the type field alone. The datasheet
// documents no such filter. Without our acknowledgement the partner retries
// three times at tReceive, reports a transmission error to its policy engine
// and Soft_Resets, in a loop.
#define PRL_HW_GOODCRC_SKIPPED_MSG_TYPE 0x11u

// The GoodCRC we send for a frame with MessageID `msg_id`. It carries the ID
// of the frame being acknowledged, not one from our own counter, so it never
// goes through prl_transmit and leaves prl_next_tx_msg_id alone (PD R3.0
// §6.3.1). Revision R2.0 to match the GoodCRC the chip builds for every
// other frame; partners do the same, sending R2.0 acknowledgements for R3.0
// messages.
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

// The MessageID the partner's next frame will carry: one past the last, or 0
// after a reset of the counters.
static uint8_t prl_expected_rx_msg_id(const UcsiPpm* ppm) {
    return ppm->prl_last_rx_valid ? (uint8_t)((ppm->prl_last_rx_msg_id + 1u) % PRL_MSG_ID_WRAP) : 0u;
}

// Acknowledges a frame the chip declined to. Runs from inside the receive, the
// moment the header is in: the partner starts CRCReceiveTimer (tReceive,
// 1.1 ms max) when it stops driving CC, and a GoodCRC that misses that window
// counts for nothing. Reaching this point costs the wake-up, the pump's burst
// read and the three FIFO bytes; what it costs from here depends on whether
// the GoodCRC was staged in the TX FIFO beforehand with the right MessageID —
// then one two-byte write starts it — or has to be written in full.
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

    // The staged frame serves only if it is the one we would build now: the
    // MessageID, and the role bits, which a swap may have changed since.
    const UcsiPpmPhyPdMsg ack = prl_goodcrc_for(ppm, msg_id);
    UcsiPpmStatus s;
    bool staged = false;
    if(ppm->phy_tx_staged && ppm->phy_tx_staged_header == ack.header) {
        staged = true;
        s = ucsi_ppm_phy_tx_start(ppm);
    } else {
        s = ucsi_ppm_phy_send_message(ppm, &ack);
    }
    // Logged after the frame is on its way, never before.
    if(s != UcsiPpmStatusOk) {
        UCSI_LOG_W(ppm, "sw goodcrc for type=0x%02X failed: %d", (unsigned)msg_type, (int)s);
        return;
    }
    // Nothing will report this frame done (PRL_GOODCRC_WIRE_MS), so the clock
    // starts here; the answer PE is about to queue waits for it.
    ppm->prl_tx_goodcrc_recent = true;
    ppm->prl_tx_goodcrc_at_ms = prl_now_ms(ppm);
    // The whole budget is tReceive, 1.1 ms from the end of the frame; the
    // edge is a little before that end for a frame announced by BC_LVL.
    const uint32_t irq_age_us = ppm->config.irq_age_us ? ppm->config.irq_age_us(ppm->config.hal_ctx) : 0u;
    UCSI_LOG_I(
        ppm,
        "sw goodcrc type=0x%02X id=%u%s, %lu us after irq",
        (unsigned)msg_type,
        (unsigned)msg_id,
        staged ? " (staged)" : "",
        (unsigned long)irq_age_us);
}

// Puts the GoodCRC for the partner's next frame into the TX FIFO while
// nothing else needs it, so that prl_on_rx_head has only TX_START to write.
// The chip's own AUTO_CRC leaves the FIFO alone; anything we send flushes the
// staged frame first and this stages it again. Only while attached: before
// that the FIFO is reset along with the PD block.
static void prl_stage_goodcrc(UcsiPpm* ppm) {
    if(ppm->tc_state != (int)UcsiPpmTcStateAttachedSrc && ppm->tc_state != (int)UcsiPpmTcStateAttachedSnk) {
        return;
    }
    const uint8_t msg_id = prl_expected_rx_msg_id(ppm);
    const UcsiPpmPhyPdMsg ack = prl_goodcrc_for(ppm, msg_id);
    // Staged already with this MessageID and these roles; a role change
    // since then makes a new frame (docs/protocol.md §4).
    if(ppm->phy_tx_staged && ppm->phy_tx_staged_header == ack.header) {
        return;
    }
    const UcsiPpmStatus s = ucsi_ppm_phy_stage_goodcrc(ppm, &ack);
    if(s != UcsiPpmStatusOk) {
        // Debug, not a warning: the chip refuses every FIFO write for a while
        // after the power-role flip, and this is tried again on every tick.
        UCSI_LOG_D(ppm, "goodcrc id=%u not staged: %d", (unsigned)msg_id, (int)s);
        return;
    }
    UCSI_LOG_D(ppm, "goodcrc id=%u staged", (unsigned)msg_id);
}

// Drains every pending PD message from the RX FIFO, applies SOP duplicate
// detection, and (eventually) delivers each non-dup to PE.
static void prl_drain_rx_fifo(UcsiPpm* ppm) {
    while(1) {
        UcsiPpmPhyPdMsg msg = {0};
        bool received = false;
        // The acknowledgement the chip leaves to us goes out from inside the
        // receive, before dedup, before PE, before the spec-revision check:
        // it is on a 1.1 ms clock and everything else here can wait. A
        // duplicate still needs its acknowledgement, which is why that runs
        // even for frames we are about to discard.
        const UcsiPpmStatus s = ucsi_ppm_phy_recv_message_ex(ppm, &msg, &received, prl_on_rx_head, ppm);
        if(s != UcsiPpmStatusOk) {
            // The PHY resynchronizes the FIFO itself where it can; say so
            // either way, because a silent failure here looks exactly like
            // "nothing arrived" and hides a stalled receiver.
            UCSI_LOG_W(ppm, "rx failed: %d", (int)s);
            break;
        }
        if(!received) break;

        const uint8_t msg_type = (uint8_t)(msg.header & MSG_HDR_MSG_TYPE_MASK);
        const uint8_t num_obj = (uint8_t)((msg.header & MSG_HDR_NUM_OBJ_MASK) >> MSG_HDR_NUM_OBJ_SHIFT);
        const bool plain_control = num_obj == 0u && (msg.header & MSG_HDR_EXTENDED_MASK) == 0u;

        // The bus is half duplex: a frame from the partner means ours is off
        // the wire. A collision would have been reported before this drain,
        // the pump reads INTERRUPT first. A stray copy of the partner's
        // GoodCRC, or its Soft_Reset, means ours was acknowledged or is moot;
        // so does the answer our frame waited for. Anything else came in
        // place of the GoodCRC: for the first message of an AMS of ours the
        // partner's AMS went first and ours goes again after it, as after a
        // collision; for any other frame the AMS under way is cut short, a
        // Protocol Error (docs/protocol.md §6), and the message that cut it
        // is not answered.
        if(ppm->prl_tx_inflight_valid) {
            const bool goodcrc_or_soft_reset = plain_control && (msg_type == PD_MSG_TYPE_GOODCRC || msg_type == PD_MSG_TYPE_SOFT_RESET);
            if(goodcrc_or_soft_reset || ucsi_ppm_pe_tx_answered_by(ppm, &msg)) {
                UCSI_LOG_D(
                    ppm,
                    "rx type=0x%02X with type=0x%02X in flight: presumed sent",
                    (unsigned)msg_type,
                    (unsigned)(ppm->prl_tx_inflight_msg.header & MSG_HDR_MSG_TYPE_MASK));
                ppm->prl_tx_inflight_valid = false;
                // The count belongs to the frame (docs/protocol.md §6), unless
                // a retry parked behind it still owns it.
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

        // Soft_Reset frames reset PRL state before dedup (PD R3.0 §6.8.1.2).
        // The partner's MessageIDCounter has just rolled back to 0, so our
        // stored last_rx_msg_id would otherwise dedup the legitimate frame.

        // GoodCRC belongs to the protocol layer and never reaches PE (PD R3.0
        // §6.3.1). The chip answers incoming frames itself via AUTO_CRC, so a
        // copy landing in the FIFO is a stray we drop before dedup — its
        // MessageID mirrors the frame being acked and would poison
        // prl_last_rx_msg_id for the next real message.
        //
        // Logged rather than dropped silently: an acknowledged transmission
        // and a stalled receiver look identical in a trace otherwise.
        if(msg_type == PD_MSG_TYPE_GOODCRC && num_obj == 0u) {
            UCSI_LOG_D(ppm, "rx goodcrc id=%u", (unsigned)((msg.header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u));
            continue;
        }

        // Before dedup: a duplicate still carries the partner's revision, and
        // this must run on every SOP frame that reaches us, not only the ones
        // PE ends up seeing. As a source the detection runs on the Request
        // (PD R3.2 §6.1.3.1): anything else in its place, a Get_Sink_Cap
        // say, is a protocol error answered at our highest.
        if(msg.sop_type == UcsiPpmPhySopTypeSop && (!ppm->tc_role_is_src || (msg_type == PD_MSG_TYPE_REQUEST && num_obj != 0u))) {
            prl_observe_spec_rev(ppm, msg.header);
        }

        const bool is_soft_reset = (msg_type == PD_MSG_TYPE_SOFT_RESET && num_obj == 0u);
        if(is_soft_reset && msg.sop_type == UcsiPpmPhySopTypeSop) {
            ppm->prl_next_tx_msg_id = 0u;
            ppm->prl_last_rx_valid = false;
            // A frame parked for retry was stamped from the counter that just
            // restarted; sent after the Accept, it would carry a MessageID from
            // the previous numbering into the new one.
            ppm->prl_tx_retry_pending = false;
            ppm->prl_tx_collisions = 0u;
            // Answers queued earlier in this drain belong to the exchange
            // the partner just abandoned; after the Accept they would carry
            // MessageIDs the partner expects on the Accept.
            while(ppm->prl_tx_queue_count > 0u) {
                UCSI_LOG_I(ppm, "soft reset: queued type=0x%02X dropped", (unsigned)(prl_queue_head(ppm)->header & MSG_HDR_MSG_TYPE_MASK));
                prl_queue_pop(ppm);
            }
            ppm->prl_tx_refused = false;
        }

        // SOP duplicate detection (PD R3.0 §6.8.1.1). SOP'/SOP'' aren't in
        // scope for v1 — pass them through without dedup (the chip won't
        // ack them either since ENSOP* is 0 in init, but be safe).
        if(msg.sop_type == UcsiPpmPhySopTypeSop) {
            const uint8_t rx_id = (uint8_t)((msg.header >> MSG_HDR_MSG_ID_SHIFT) & 0x07u);
            if(ppm->prl_last_rx_valid && ppm->prl_last_rx_msg_id == rx_id) {
                // Hardware already sent GoodCRC; we just discard the frame.
                // Logged because this is the one place a frame vanishes without
                // reaching PE: a trace with a silent hole here looks exactly
                // like a partner that went quiet on its own.
                UCSI_LOG_I(
                    ppm,
                    "rx dup type=0x%02X id=%u ext=%u dropped",
                    (unsigned)msg_type,
                    (unsigned)rx_id,
                    (msg.header & MSG_HDR_EXTENDED_MASK) ? 1u : 0u);
                continue;
            }
            ppm->prl_last_rx_msg_id = rx_id;
            ppm->prl_last_rx_valid = true;
        }

        // Deliver to PE for state-machine processing.
        // ext= is not decoration: Control, Data and Extended message types are
        // three separate namespaces, so the type number alone is ambiguous.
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
        // PD R3.0 §6.8.2: a Hard Reset resets the protocol layer on both ends
        // and discards everything in flight. Clearing our MessageID counters
        // is only half of that — the chip's FIFOs still hold frames from
        // before the reset. Delivering one afterwards makes PE answer a
        // partner that has already torn the session down, which then times
        // out waiting for a reply that can never come.
        //
        // Safe to do here: the pump emits HardResetRx (INTERRUPTA) before
        // MessageRx (INTERRUPTB), so the stale frame is gone before we drain.
        (void)ucsi_ppm_phy_flush_rx(ppm);
        (void)ucsi_ppm_phy_flush_tx(ppm);
        UCSI_LOG_I(ppm, "hard reset: fifos flushed, msg ids cleared");
        // PE coordination (state machine effects) lives elsewhere.
        (void)ucsi_ppm_prl_reset(ppm);
        break;
    case UcsiPpmPhyEventTxSuccess:
    case UcsiPpmPhyEventTxRetryFail:
        // Whether the partner acknowledged what we sent is the line between "the
        // chip put a good frame on the wire" and "it did not" — and nothing else
        // in the trace distinguishes those two.
        UCSI_LOG_D(
            ppm,
            "tx outcome: %s",
            event->kind == UcsiPpmPhyEventTxSuccess ? "goodcrc received" : "retries exhausted");
        // Either way the frame has met its fate and the FIFO is free. A retry
        // parked meanwhile stays parked: this verdict is for the frame the
        // chip did put on the wire, an answer that went ahead of the retry,
        // and the retry leaves through the next flush. The collision count
        // is the retry's then, and stays with it.
        ppm->prl_tx_inflight_valid = false;
        if(!ppm->prl_tx_retry_pending) ppm->prl_tx_collisions = 0u;
        // What to do about a failure is PE's concern (continue / Soft Reset /
        // Hard Reset). PE receives the same phy event via
        // ucsi_ppm_pe_handle_phy_event; PRL counters stay put — PE resets them
        // explicitly when it initiates Soft Reset (so msg_id=0 goes out).
        break;
    case UcsiPpmPhyEventCollision:
        // The partner was already driving CC when the chip went to transmit, so
        // it did not: our frame is still ours to send, theirs is in the receive
        // FIFO and gets drained right after this (the pump orders the collision
        // before the received frames, and a verdict from the same burst, which
        // is for an earlier frame, before the collision). PD 2.0 PHYs are
        // expected to wait for an idle bus
        // and then transmit (§5.7); the FUSB302 aborts and raises this instead,
        // so the wait-and-retry is ours to do — docs/protocol.md §6.
        if(!prl_frame_in_flight(ppm)) {
            // Not a message of ours, so a GoodCRC: the partner started its
            // retransmission before ours got out, did not see it, and will
            // send the frame again for the drain to acknowledge once more.
            // Nothing to retry. What the chip kept of the aborted frame must
            // not end up in front of the next one, and the staged
            // acknowledgement, if that is what collided, is spent.
            UCSI_LOG_I(ppm, "collision with no message in flight: a goodcrc, flushed");
            (void)ucsi_ppm_phy_flush_tx(ppm);
            ppm->prl_tx_goodcrc_recent = false;
            break;
        }
        // The datasheet says only that the transmit "is not done"; whether the
        // aborted bytes stay in the FIFO it does not say, and a retry appended
        // behind them would go out as one corrupt frame.
        (void)ucsi_ppm_phy_flush_tx(ppm);
        prl_park_inflight_for_retry(ppm, "collision");
        break;
    default:
        // ToggleDone / VBUS / BC_LVL / Comp — not for PRL.
        break;
    }
}
