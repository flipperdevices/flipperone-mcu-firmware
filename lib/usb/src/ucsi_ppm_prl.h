#pragma once

// PD protocol layer between PE and the FUSB302, SOP only: docs/protocol.md.

#include "ucsi_ppm.h"
#include "ucsi_ppm_i.h"
#include "ucsi_ppm_phy.h"

#ifdef __cplusplus
extern "C" {
#endif

// prl_init runs from ucsi_ppm_init; prl_reset on every Hard Reset, detach and
// PPM reset, and also restarts the revision; prl_soft_reset before our
// Soft_Reset, keeping the revision. None touches the chip (docs/protocol.md §7).
UcsiPpmStatus ucsi_ppm_prl_init(UcsiPpm* ppm);
UcsiPpmStatus ucsi_ppm_prl_reset(UcsiPpm* ppm);
UcsiPpmStatus ucsi_ppm_prl_soft_reset(UcsiPpm* ppm);

// The send point (docs/protocol.md §5): puts the next queued frame, or else a
// parked retry, on the wire, unless INT_N is low or the chip's one transmit
// FIFO is busy. With nothing to send it stages the GoodCRC for the partner's
// next frame.
// The tick's: an outcome due, a frame given up on, is told to PE here.
void ucsi_ppm_prl_flush_tx(UcsiPpm* ppm);

// The same for PE's own steps: only writes. An outcome due stays for the
// tick's send point, and nothing goes out before it.
void ucsi_ppm_prl_send_now(UcsiPpm* ppm);

// PE_SRC_Startup and PE_SNK_Startup reset the protocol layer (PD R3.2
// §9.2.3.1, §9.2.4.1): both MessageID counters start over. With `after_tx`
// that is once the frame queued last is through, which still carries the old
// numbering: at its GoodCRC, at the partner's next message, or before the
// next frame of ours.
void ucsi_ppm_prl_restart_ids(UcsiPpm* ppm, bool after_tx);

// Milliseconds until a held-back frame may go out, UCSI_PPM_NO_TIMEOUT when
// nothing is queued or parked. The fallback for a verdict interrupt that never
// comes.
uint32_t ucsi_ppm_prl_next_timeout_ms(const UcsiPpm* ppm);

// True once every frame handed to ucsi_ppm_prl_send_message has been written
// to the chip, `at_ms` then the time of the last write. False while one is
// queued, refused by the chip or parked after a collision.
bool ucsi_ppm_prl_tx_written(const UcsiPpm* ppm, uint32_t* at_ms);

// Takes back the frames of one Message Type, Data or Control, not yet written
// to the chip: queued, parked for a retry, or given up on after collisions
// with PE not yet told. The frame in flight stays. True when there was one.
bool ucsi_ppm_prl_drop_unsent(UcsiPpm* ppm, uint8_t msg_type, bool data);
// The same for the first message of an AMS of ours, whatever its type.
bool ucsi_ppm_prl_drop_unsent_ams_first(UcsiPpm* ppm);

// Takes back every frame not yet written to the chip, for an AMS that ended
// without them (docs/protocol.md §5). The frame in flight stays; its verdict
// still comes.
void ucsi_ppm_prl_cancel_unsent(UcsiPpm* ppm);

// Whether the transmit verdict PE is being handed is about a frame of this
// Message Type, Data or Control. Valid inside a TxSuccess or TxRetryFail.
bool ucsi_ppm_prl_tx_verdict_is_for(const UcsiPpm* ppm, uint8_t msg_type, bool data);

// Drops a parked retry the message that just arrived made obsolete: a Source
// that re-advertised gets a fresh Request, not the one that collided. No-op
// with no retry parked.
void ucsi_ppm_prl_discard_retry(UcsiPpm* ppm);

// nRetryCount for the partner's revision (docs/protocol.md §1). TC writes it
// to the chip at attach and at the rebuild after a Hard Reset; PRL rewrites it
// when the revision steps down.
uint8_t ucsi_ppm_prl_retry_count(const UcsiPpm* ppm);

// Restores the advertised PD revision to R3.0, for a new partner or after a
// Hard Reset (docs/protocol.md §7). A Soft_Reset keeps the revision.
void ucsi_ppm_prl_reset_spec_rev(UcsiPpm* ppm);

// Queues a copy of `msg`; the MessageID is stamped when a send point hands it
// to the chip. UcsiPpmStatusBusy when the queue is full, the frame dropped.
UcsiPpmStatus ucsi_ppm_prl_send_message(UcsiPpm* ppm, UcsiPpmPhyPdMsg* msg);

// TC gets each PHY event first, PE after. A frame that collided more than
// PRL_COLLISION_RETRY_MAX times reaches PE as a TxRetryFail.
void ucsi_ppm_prl_handle_phy_event(UcsiPpm* ppm, const UcsiPpmPhyEvent* event);

#ifdef __cplusplus
}
#endif
