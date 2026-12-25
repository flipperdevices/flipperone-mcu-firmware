#pragma once

// The comparator manager, internal to ucsi_ppm: the one owner of the FUSB302
// comparator (MEASURE and STATUS0.COMP, docs/protocol.md §2). It knows what
// the comparator is set to, waits for it to settle after every write, takes
// one measurement of VBUS at a time for one requester, and puts the source's
// CC detach watch back after it. COMP is interpreted only for a setting that
// is known and has settled: a write that failed leaves the setting unknown,
// and the manager writes it again before anything reads COMP.

#include "ucsi_ppm_i.h"
#include "ucsi_ppm_phy.h"

#ifdef __cplusplus
extern "C" {
#endif

// Who a measurement is for. One requester at a time holds the comparator;
// the others wait for it. The outcome goes to its requester alone, once.
typedef enum {
    UcsiPpmCmpOwnerNone = 0,
    // Power Path: vSafe0V before our supply goes on.
    UcsiPpmCmpOwnerSourceOn,
    // Power Path: VBUS up at tSrcTurnOn.
    UcsiPpmCmpOwnerVbusUp,
    // Power Path: VBUS inside the window before PS_RDY.
    UcsiPpmCmpOwnerWindow,
    // The policy engine: vSafe0V during a PR_Swap or a Hard Reset.
    UcsiPpmCmpOwnerPeSafe0v,
    UcsiPpmCmpOwnerCount,
} UcsiPpmCmpOwner;

typedef enum {
    // Not answered yet: asked again from a later tick, which the manager's
    // deadline brings (ucsi_ppm_cmp_next_timeout_ms).
    UcsiPpmCmpPending,
    UcsiPpmCmpDone,
    // A chip access failed.
    UcsiPpmCmpFailed,
} UcsiPpmCmpResult;

// A measurement: `count` (1 or 2) VBUS thresholds read in turn, and, with
// `check_cc`, the CC pin first, on the settled detach watch and in the same
// call that sets the first threshold.
typedef struct {
    uint16_t mv[2];
    uint8_t count;
    bool check_cc;
} UcsiPpmCmpRequest;

typedef struct {
    // Whether VBUS was above mv[i], and when the last of them was read.
    bool above[2];
    uint32_t read_at_ms;
    // With check_cc: the CC pin on the detach threshold.
    UcsiPpmPhyCcSample cc;
} UcsiPpmCmpOutcome;

// Events ucsi_ppm_cmp_tick reports to Type-C.
#define UCSI_PPM_CMP_EVENT_CC_OPEN (1u << 0)
// The detach watch could not be put back or read: whether a partner is on
// CC is unknown.
#define UCSI_PPM_CMP_EVENT_FAULT   (1u << 1)

// How long a requester waits past its own deadline for an outcome, counted
// from its first Pending: the gap after the last measurement, a settle and
// two thresholds. Past it the deadline holds.
// Reads further apart than this are no one voltage: three settles.
#define UCSI_PPM_CMP_SPAN_MS 6u

// How long COMP takes to follow a write that moved it (MEASURE, HOST_CUR,
// MEAS_CC): read earlier, it still answers for the setting before. On the f2
// bench the read right after a MEASURE write was stale and the next, about
// 100 us later, was not; Chromium EC waits 350 us before it reads VBUS
// (docs/protocol.md §2). Two ticks of a millisecond clock are at least one
// millisecond.
#define UCSI_PPM_CMP_SETTLE_MS 2u
// The least a window measurement takes: its two thresholds, a settle each.
#define UCSI_PPM_CMP_WINDOW_MIN_MS (2u * UCSI_PPM_CMP_SETTLE_MS)

#define UCSI_PPM_CMP_GRACE_MS 20u

// Asks for a measurement, or takes its outcome. The first call queues it;
// the outcome is given on the call in the worker pass it comes in, and not
// after that pass (ucsi_ppm_cmp_pass_end). A request from another owner
// waits while one is under way.
UcsiPpmCmpResult ucsi_ppm_cmp_measure(UcsiPpm* ppm, UcsiPpmCmpOwner owner, const UcsiPpmCmpRequest* req, UcsiPpmCmpOutcome* out);

// Drops `owner`'s request, under way or waiting: the comparator goes back to
// the watch.
void ucsi_ppm_cmp_cancel(UcsiPpm* ppm, UcsiPpmCmpOwner owner);

// What is left of UCSI_PPM_CMP_GRACE_MS for `owner`'s request waiting now;
// all of it with none.
uint32_t ucsi_ppm_cmp_grace_left_ms(const UcsiPpm* ppm, UcsiPpmCmpOwner owner);

// `owner` has a request waiting for its outcome.
bool ucsi_ppm_cmp_waiting(const UcsiPpm* ppm, UcsiPpmCmpOwner owner);

// The source's CC detach watch: Rp `rp` on the pin (HOST_CUR) and the
// threshold for it on the comparator whenever no measurement holds it. A
// new `rp` is written now, or at the end of the measurement under way; a
// failed write is retried a settle later, within one budget of failures
// (UCSI_PPM_CMP_EVENT_FAULT). True when `rp` is new; calling it again with
// the same is a no-op.
bool ucsi_ppm_cmp_watch_cc(UcsiPpm* ppm, UcsiPpmRpCurrent rp);

// The watch's Rp, when the chip holds it: written and not reset since.
bool ucsi_ppm_cmp_rp_applied(const UcsiPpm* ppm, UcsiPpmRpCurrent* rp);

// Rp is SinkTxNG, put on the pin at `*at_ms` by a write that succeeded:
// tSinkTx counts from there (docs/type-c.md §8).
bool ucsi_ppm_cmp_rp_ng_since(const UcsiPpm* ppm, uint32_t* at_ms);

// No CC watch: a sink, or no partner.
void ucsi_ppm_cmp_unwatch_cc(UcsiPpm* ppm);

// Something besides the manager moved COMP: the pin MEAS_CC selects, or
// the termination. The watch is read again once it has settled.
void ucsi_ppm_cmp_moved(UcsiPpm* ppm);

// The chip was reset: the setting is unknown, the requests dropped.
void ucsi_ppm_cmp_reset(UcsiPpm* ppm);

// A COMP edge from the pump. True when it says CC is open: the watch on CC,
// settled, and COMP above. An edge on any other setting says nothing about
// CC; the read at the watch's settle decides.
bool ucsi_ppm_cmp_on_comp_edge(UcsiPpm* ppm, bool above);

// The watch is on CC and settled: COMP and BC_LVL speak for the CC pin now.
bool ucsi_ppm_cmp_watching(const UcsiPpm* ppm);

// The CC watch is wanted (ucsi_ppm_cmp_watch_cc): a source's Rp is on.
bool ucsi_ppm_cmp_watch_on(const UcsiPpm* ppm);

// The watch is on and was read, settled, at or after `since_ms` with no
// move since; that read in `*out`. A CC open in it is reported as well
// (UCSI_PPM_CMP_EVENT_CC_OPEN).
bool ucsi_ppm_cmp_cc_read_since(const UcsiPpm* ppm, uint32_t since_ms, UcsiPpmPhyCcSample* out);

// Steps the measurement under way, starts a waiting one, puts the watch
// back and reads it at its settle. Returns UCSI_PPM_CMP_EVENT_* bits.
unsigned ucsi_ppm_cmp_tick(UcsiPpm* ppm);

// The end of a worker pass: outcomes not taken are dropped, and requests not
// asked for again this pass are forgotten.
void ucsi_ppm_cmp_pass_end(UcsiPpm* ppm);

uint32_t ucsi_ppm_cmp_next_timeout_ms(const UcsiPpm* ppm);

#ifdef __cplusplus
}
#endif
