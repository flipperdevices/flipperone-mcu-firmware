#include "ucsi_ppm_cmp.h"

#include "ucsi_ppm_phy.h"

#define TAG "UcsiCmp"

// How long COMP takes to follow a write that moved it (MEASURE, HOST_CUR,
// MEAS_CC): read earlier, it still answers for the setting before. On the f2
// bench the read right after a MEASURE write was stale and the next, about
// 100 us later, was not; Chromium EC waits 350 us before it reads VBUS
// (docs/protocol.md §2). Two ticks of a millisecond clock are at least one
// millisecond.
#define UCSI_PPM_CMP_SETTLE_MS    2u
// From one measurement's end to the next one's start: a requester asking
// every pass measures this often, on a bus the chip shares.
#define UCSI_PPM_CMP_GAP_MS       8u
// The window's two reads at most this far apart, a late worker in between:
// past it they are no one voltage, and the measurement fails.
#define UCSI_PPM_CMP_PAIR_SPAN_MS UCSI_PPM_CMP_SPAN_MS
// Failed writes or reads of the watch in a row, a settle apart, before the
// manager reports a fault.
#define UCSI_PPM_CMP_WATCH_TRIES  5u

typedef enum {
    // A write failed or the chip was reset: COMP means nothing.
    UcsiPpmCmpSettingUnknown = 0,
    // MEASURE on CC at the detach threshold for cmp_watch_rp.
    UcsiPpmCmpSettingCc,
    // MEASURE on VBUS at cmp_req_mv[cmp_next].
    UcsiPpmCmpSettingVbus,
} UcsiPpmCmpSetting;

static uint32_t cmp_now(const UcsiPpm* ppm) {
    return ppm->config.time_ms(ppm->config.hal_ctx);
}

static uint32_t cmp_remaining(const UcsiPpm* ppm, uint32_t since, uint32_t span) {
    const uint32_t elapsed = (uint32_t)(cmp_now(ppm) - since);
    return elapsed >= span ? 0u : span - elapsed;
}

static uint8_t cmp_bit(UcsiPpmCmpOwner owner) {
    return (uint8_t)(1u << (unsigned)owner);
}

static void cmp_mark_moved(UcsiPpm* ppm) {
    ppm->cmp_moved_at_ms = cmp_now(ppm);
}

static bool cmp_settled(const UcsiPpm* ppm) {
    return cmp_remaining(ppm, ppm->cmp_moved_at_ms, UCSI_PPM_CMP_SETTLE_MS) == 0u;
}

static uint32_t cmp_gap_remaining(const UcsiPpm* ppm) {
    return ppm->cmp_ended ? cmp_remaining(ppm, ppm->cmp_ended_at_ms, UCSI_PPM_CMP_GAP_MS) : 0u;
}

static bool cmp_host_cur_is(const UcsiPpm* ppm, UcsiPpmRpCurrent rp) {
    return ppm->cmp_host_cur_valid && ppm->cmp_host_cur == (uint8_t)rp;
}

// The watch's Rp is on the pin and its threshold on the comparator.
static bool cmp_on_watch(const UcsiPpm* ppm) {
    return ppm->cmp_watch && ppm->cmp_setting == (uint8_t)UcsiPpmCmpSettingCc && ppm->cmp_watch_written_rp == ppm->cmp_watch_rp &&
           cmp_host_cur_is(ppm, (UcsiPpmRpCurrent)ppm->cmp_watch_rp);
}

// A write or read of the watch failed. The budget is checked here, at the
// failure, whoever retries.
static void cmp_watch_failed(UcsiPpm* ppm, const char* what) {
    ppm->cmp_watch_failures++;
    if(ppm->cmp_watch_failures >= UCSI_PPM_CMP_WATCH_TRIES) {
        ppm->cmp_watch_failures = 0u;
        ppm->cmp_watch_read_owed = false;
        if(!ppm->cmp_fault_pending) {
            UCSI_LOG_W(ppm, "cc watch: %s failed %u times", what, (unsigned)UCSI_PPM_CMP_WATCH_TRIES);
        }
        ppm->cmp_fault_pending = true;
    }
}

bool ucsi_ppm_cmp_watching(const UcsiPpm* ppm) {
    return cmp_on_watch(ppm) && !ppm->cmp_running && cmp_settled(ppm);
}

bool ucsi_ppm_cmp_watch_on(const UcsiPpm* ppm) {
    return ppm->cmp_watch;
}

bool ucsi_ppm_cmp_cc_read_since(const UcsiPpm* ppm, uint32_t since_ms, UcsiPpmPhyCcSample* out) {
    if(!ucsi_ppm_cmp_watching(ppm) || ppm->cmp_watch_read_owed || (int32_t)(ppm->cmp_watch_read_at_ms - since_ms) < 0) {
        return false;
    }
    out->bc_lvl = ppm->cmp_watch_bc_lvl;
    out->comp_above = ppm->cmp_watch_comp_above;
    out->vbus_ok = ppm->cmp_watch_vbus_ok;
    out->busy = ppm->cmp_watch_busy;
    return true;
}

// Puts the watch's Rp on the pin, where it is not, and its threshold on the
// comparator: one setting (docs/protocol.md §2). A failed write leaves the
// setting unknown and is tried again a settle later, by cmp_keep_watch
// alone.
static void cmp_write_watch(UcsiPpm* ppm) {
    const UcsiPpmRpCurrent rp = (UcsiPpmRpCurrent)ppm->cmp_watch_rp;
    // Every write moves COMP, a failed one too, as it may have taken; the
    // settle counts from when the last of them is done, however long the bus
    // took.
    ppm->cmp_watch_read_owed = true;
    if(!cmp_host_cur_is(ppm, rp)) {
        const bool was_ng = cmp_host_cur_is(ppm, UcsiPpmRpCurrent1A5);
        ppm->cmp_host_cur_valid = false;
        if(ucsi_ppm_phy_set_host_cur(ppm, rp) != UcsiPpmStatusOk) {
            cmp_mark_moved(ppm);
            ppm->cmp_setting = (uint8_t)UcsiPpmCmpSettingUnknown;
            cmp_watch_failed(ppm, "rp write");
            return;
        }
        ppm->cmp_host_cur = (uint8_t)rp;
        ppm->cmp_host_cur_valid = true;
        if(rp == UcsiPpmRpCurrent1A5 && !was_ng) {
            ppm->cmp_rp_ng_at_ms = cmp_now(ppm);
        }
    }
    const UcsiPpmStatus s = ucsi_ppm_phy_set_cc_threshold(ppm, rp);
    cmp_mark_moved(ppm);
    if(s != UcsiPpmStatusOk) {
        ppm->cmp_setting = (uint8_t)UcsiPpmCmpSettingUnknown;
        cmp_watch_failed(ppm, "threshold write");
        return;
    }
    ppm->cmp_setting = (uint8_t)UcsiPpmCmpSettingCc;
    ppm->cmp_watch_written_rp = ppm->cmp_watch_rp;
}

static bool cmp_arm(UcsiPpm* ppm) {
    const UcsiPpmStatus s = ucsi_ppm_phy_arm_vbus_compare(ppm, ppm->cmp_req_mv[ppm->cmp_next]);
    cmp_mark_moved(ppm);
    if(s != UcsiPpmStatusOk) {
        ppm->cmp_setting = (uint8_t)UcsiPpmCmpSettingUnknown;
        return false;
    }
    ppm->cmp_setting = (uint8_t)UcsiPpmCmpSettingVbus;
    return true;
}

// The measurement under way ends; its outcome waits for its owner, and the
// watch goes back on.
static void cmp_finish(UcsiPpm* ppm, bool ok) {
    ppm->cmp_running = false;
    ppm->cmp_done = ok ? 1u : 2u;
    ppm->cmp_ended = true;
    ppm->cmp_ended_at_ms = cmp_now(ppm);
    if(ppm->cmp_watch) {
        cmp_write_watch(ppm);
    }
}

// Frees the comparator of the measurement and its outcome.
static void cmp_release(UcsiPpm* ppm) {
    if(ppm->cmp_running) {
        ppm->cmp_running = false;
        ppm->cmp_ended = true;
        ppm->cmp_ended_at_ms = cmp_now(ppm);
        if(ppm->cmp_watch) {
            cmp_write_watch(ppm);
        }
    }
    ppm->cmp_owner = (uint8_t)UcsiPpmCmpOwnerNone;
    ppm->cmp_done = 0u;
}

static void cmp_wait(UcsiPpm* ppm, UcsiPpmCmpOwner owner) {
    if(!(ppm->cmp_waiting_mask & cmp_bit(owner))) {
        ppm->cmp_waiting_mask |= cmp_bit(owner);
        ppm->cmp_wait_since_ms[owner] = cmp_now(ppm);
    }
}

static bool cmp_can_start(const UcsiPpm* ppm, const UcsiPpmCmpRequest* req) {
    if(ppm->cmp_running || cmp_gap_remaining(ppm) != 0u || !cmp_settled(ppm)) {
        return false;
    }
    // CC is read between two measurements, whatever the requester: a
    // partner gone meanwhile is caught there. The CC read of a request
    // stands for the watch as well: on it, settled, its own read done.
    if(ppm->cmp_watch && ppm->cmp_watch_read_owed) {
        return false;
    }
    return !req->check_cc || cmp_on_watch(ppm);
}

// The measurement under way, or its outcome, was asked for with `req`.
static bool cmp_same_request(const UcsiPpm* ppm, const UcsiPpmCmpRequest* req) {
    return ppm->cmp_req_count == req->count && ppm->cmp_req_mv[0] == req->mv[0] && (req->count < 2u || ppm->cmp_req_mv[1] == req->mv[1]) &&
           ppm->cmp_req_check_cc == req->check_cc;
}

UcsiPpmCmpResult ucsi_ppm_cmp_measure(UcsiPpm* ppm, UcsiPpmCmpOwner owner, const UcsiPpmCmpRequest* req, UcsiPpmCmpOutcome* out) {
    if(owner == UcsiPpmCmpOwnerNone || owner >= UcsiPpmCmpOwnerCount || req->count == 0u || req->count > 2u) {
        return UcsiPpmCmpFailed;
    }
    ppm->cmp_asked_mask |= cmp_bit(owner);
    // An outcome answers the request it was made for: another one from the
    // same owner starts over.
    if(ppm->cmp_owner == (uint8_t)owner && !cmp_same_request(ppm, req)) {
        cmp_release(ppm);
    }
    if(ppm->cmp_owner == (uint8_t)owner) {
        if(ppm->cmp_done != 0u) {
            const bool ok = ppm->cmp_done == 1u;
            out->above[0] = ppm->cmp_above[0];
            out->above[1] = ppm->cmp_above[1];
            out->read_at_ms = ppm->cmp_read_at_ms[ppm->cmp_req_count > 1u ? 1u : 0u];
            out->cc.bc_lvl = ppm->cmp_cc_bc_lvl;
            out->cc.comp_above = ppm->cmp_cc_comp_above;
            out->cc.vbus_ok = ppm->cmp_cc_vbus_ok;
            out->cc.busy = ppm->cmp_cc_busy;
            ppm->cmp_owner = (uint8_t)UcsiPpmCmpOwnerNone;
            ppm->cmp_done = 0u;
            ppm->cmp_waiting_mask &= (uint8_t)~cmp_bit(owner);
            return ok ? UcsiPpmCmpDone : UcsiPpmCmpFailed;
        }
        return UcsiPpmCmpPending;
    }
    cmp_wait(ppm, owner);
    if(ppm->cmp_owner != (uint8_t)UcsiPpmCmpOwnerNone) {
        return UcsiPpmCmpPending;
    }
    if(req->check_cc && !ppm->cmp_watch) {
        ppm->cmp_waiting_mask &= (uint8_t)~cmp_bit(owner);
        return UcsiPpmCmpFailed;
    }
    if(!cmp_can_start(ppm, req)) {
        return UcsiPpmCmpPending;
    }
    ppm->cmp_owner = (uint8_t)owner;
    ppm->cmp_req_count = req->count;
    ppm->cmp_req_mv[0] = req->mv[0];
    ppm->cmp_req_mv[1] = req->count > 1u ? req->mv[1] : 0u;
    ppm->cmp_req_check_cc = req->check_cc;
    ppm->cmp_next = 0u;
    ppm->cmp_above[0] = false;
    ppm->cmp_above[1] = false;
    UcsiPpmPhyCcSample cc = {0};
    ppm->cmp_running = true;
    const bool cc_read = !req->check_cc || ucsi_ppm_phy_read_cc_sample(ppm, &cc) == UcsiPpmStatusOk;
    ppm->cmp_cc_bc_lvl = cc.bc_lvl;
    ppm->cmp_cc_comp_above = cc.comp_above;
    ppm->cmp_cc_vbus_ok = cc.vbus_ok;
    ppm->cmp_cc_busy = cc.busy;
    if(!cc_read) {
        cmp_finish(ppm, false);
        return ucsi_ppm_cmp_measure(ppm, owner, req, out);
    }
    // The CC read above and this write in one call: nothing runs between.
    if(!cmp_arm(ppm)) {
        cmp_finish(ppm, false);
        return ucsi_ppm_cmp_measure(ppm, owner, req, out);
    }
    return UcsiPpmCmpPending;
}

void ucsi_ppm_cmp_cancel(UcsiPpm* ppm, UcsiPpmCmpOwner owner) {
    if(owner == UcsiPpmCmpOwnerNone || owner >= UcsiPpmCmpOwnerCount) {
        return;
    }
    ppm->cmp_waiting_mask &= (uint8_t)~cmp_bit(owner);
    if(ppm->cmp_owner == (uint8_t)owner) {
        cmp_release(ppm);
    }
}

uint32_t ucsi_ppm_cmp_grace_left_ms(const UcsiPpm* ppm, UcsiPpmCmpOwner owner) {
    if(owner >= UcsiPpmCmpOwnerCount || !(ppm->cmp_waiting_mask & cmp_bit(owner))) {
        return UCSI_PPM_CMP_GRACE_MS;
    }
    return cmp_remaining(ppm, ppm->cmp_wait_since_ms[owner], UCSI_PPM_CMP_GRACE_MS);
}

bool ucsi_ppm_cmp_waiting(const UcsiPpm* ppm, UcsiPpmCmpOwner owner) {
    return owner < UcsiPpmCmpOwnerCount && (ppm->cmp_waiting_mask & cmp_bit(owner)) != 0u;
}

bool ucsi_ppm_cmp_watch_cc(UcsiPpm* ppm, UcsiPpmRpCurrent rp) {
    const bool changed = !ppm->cmp_watch || ppm->cmp_watch_rp != (uint8_t)rp;
    ppm->cmp_watch = true;
    ppm->cmp_watch_rp = (uint8_t)rp;
    // A new setting is written now, or by the measurement holding the
    // comparator at its end; a failed one only on cmp_keep_watch's schedule.
    if(changed && !ppm->cmp_running && !cmp_on_watch(ppm)) {
        cmp_write_watch(ppm);
    }
    return changed;
}

bool ucsi_ppm_cmp_rp_applied(const UcsiPpm* ppm, UcsiPpmRpCurrent* rp) {
    if(!ppm->cmp_watch || !cmp_host_cur_is(ppm, (UcsiPpmRpCurrent)ppm->cmp_watch_rp)) {
        return false;
    }
    *rp = (UcsiPpmRpCurrent)ppm->cmp_host_cur;
    return true;
}

bool ucsi_ppm_cmp_rp_ng_since(const UcsiPpm* ppm, uint32_t* at_ms) {
    UcsiPpmRpCurrent rp;
    if(!ucsi_ppm_cmp_rp_applied(ppm, &rp) || rp != UcsiPpmRpCurrent1A5) {
        return false;
    }
    *at_ms = ppm->cmp_rp_ng_at_ms;
    return true;
}

void ucsi_ppm_cmp_unwatch_cc(UcsiPpm* ppm) {
    ppm->cmp_watch = false;
    ppm->cmp_watch_read_owed = false;
    ppm->cmp_watch_failures = 0u;
}

void ucsi_ppm_cmp_moved(UcsiPpm* ppm) {
    // A measurement on VBUS does not care where CC is.
    if(ppm->cmp_setting == (uint8_t)UcsiPpmCmpSettingVbus) {
        return;
    }
    cmp_mark_moved(ppm);
    if(ppm->cmp_watch) {
        ppm->cmp_watch_read_owed = true;
    }
}

void ucsi_ppm_cmp_reset(UcsiPpm* ppm) {
    ppm->cmp_setting = (uint8_t)UcsiPpmCmpSettingUnknown;
    ppm->cmp_watch = false;
    ppm->cmp_watch_read_owed = false;
    ppm->cmp_watch_failures = 0u;
    ppm->cmp_fault_pending = false;
    ppm->cmp_host_cur_valid = false;
    ppm->cmp_owner = (uint8_t)UcsiPpmCmpOwnerNone;
    ppm->cmp_running = false;
    ppm->cmp_done = 0u;
    ppm->cmp_ended = false;
    ppm->cmp_waiting_mask = 0u;
    ppm->cmp_asked_mask = 0u;
    cmp_mark_moved(ppm);
}

bool ucsi_ppm_cmp_on_comp_edge(UcsiPpm* ppm, bool above) {
    // Off the watch, or not settled on it: the read at the settle decides.
    if(!ucsi_ppm_cmp_watching(ppm) || ppm->cmp_watch_read_owed) {
        return false;
    }
    return above;
}

// Steps the measurement under way: reads the threshold that has settled and
// sets the next.
static void cmp_step(UcsiPpm* ppm) {
    if(!ppm->cmp_running || !cmp_settled(ppm)) {
        return;
    }
    bool above = false;
    if(ucsi_ppm_phy_read_comp(ppm, &above) != UcsiPpmStatusOk) {
        cmp_finish(ppm, false);
        return;
    }
    const uint32_t now = cmp_now(ppm);
    const uint8_t i = ppm->cmp_next;
    ppm->cmp_above[i] = above;
    ppm->cmp_read_at_ms[i] = now;
    if(i == 1u && (uint32_t)(now - ppm->cmp_read_at_ms[0]) > UCSI_PPM_CMP_PAIR_SPAN_MS) {
        // Two reads that far apart are no one voltage. Taking the first
        // again could go on as long as the worker is late, with CC unwatched:
        // the comparator goes back to CC and the requester asks again.
        cmp_finish(ppm, false);
        return;
    }
    if(i + 1u < ppm->cmp_req_count) {
        ppm->cmp_next++;
    } else {
        cmp_finish(ppm, true);
        return;
    }
    if(!cmp_arm(ppm)) {
        cmp_finish(ppm, false);
    }
}

// The watch back on after a failed write, and read once settled: an edge
// in the settle was not taken (ucsi_ppm_cmp_on_comp_edge), and an open pin
// raises none after it.
static unsigned cmp_keep_watch(UcsiPpm* ppm) {
    if(!ppm->cmp_watch || ppm->cmp_running || !cmp_settled(ppm)) {
        return 0u;
    }
    if(!cmp_on_watch(ppm)) {
        cmp_write_watch(ppm);
        return 0u;
    }
    if(!ppm->cmp_watch_read_owed) {
        return 0u;
    }
    UcsiPpmPhyCcSample cc;
    if(ucsi_ppm_phy_read_cc_sample(ppm, &cc) != UcsiPpmStatusOk) {
        cmp_watch_failed(ppm, "read");
        cmp_mark_moved(ppm);
        return 0u;
    }
    ppm->cmp_watch_read_owed = false;
    ppm->cmp_watch_failures = 0u;
    ppm->cmp_watch_read_at_ms = cmp_now(ppm);
    ppm->cmp_watch_bc_lvl = cc.bc_lvl;
    ppm->cmp_watch_comp_above = cc.comp_above;
    ppm->cmp_watch_vbus_ok = cc.vbus_ok;
    ppm->cmp_watch_busy = cc.busy;
    return cc.comp_above ? UCSI_PPM_CMP_EVENT_CC_OPEN : 0u;
}

unsigned ucsi_ppm_cmp_tick(UcsiPpm* ppm) {
    cmp_step(ppm);
    unsigned events = cmp_keep_watch(ppm);
    if(ppm->cmp_fault_pending) {
        ppm->cmp_fault_pending = false;
        events |= UCSI_PPM_CMP_EVENT_FAULT;
    }
    return events;
}

void ucsi_ppm_cmp_pass_end(UcsiPpm* ppm) {
    // Given to the requesters of the pass it came in: by the next one the bus
    // may have moved without an edge to tell.
    if(ppm->cmp_done != 0u) {
        ppm->cmp_waiting_mask &= (uint8_t)~cmp_bit((UcsiPpmCmpOwner)ppm->cmp_owner);
        ppm->cmp_owner = (uint8_t)UcsiPpmCmpOwnerNone;
        ppm->cmp_done = 0u;
    }
    // A requester that stopped asking left; the next one waits from its own
    // first ask.
    ppm->cmp_waiting_mask &= ppm->cmp_asked_mask;
    ppm->cmp_asked_mask = 0u;
}

uint32_t ucsi_ppm_cmp_next_timeout_ms(const UcsiPpm* ppm) {
    const uint32_t settle = cmp_remaining(ppm, ppm->cmp_moved_at_ms, UCSI_PPM_CMP_SETTLE_MS);
    if(ppm->cmp_running) {
        return settle;
    }
    uint32_t next = UCSI_PPM_NO_TIMEOUT;
    if(ppm->cmp_watch && (!cmp_on_watch(ppm) || ppm->cmp_watch_read_owed)) {
        next = settle;
    }
    if(ppm->cmp_waiting_mask != 0u && ppm->cmp_owner == (uint8_t)UcsiPpmCmpOwnerNone) {
        uint32_t start = cmp_gap_remaining(ppm);
        if(settle > start) {
            start = settle;
        }
        if(start < next) {
            next = start;
        }
    }
    return next;
}
