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
// past it the first read is taken again.
#define UCSI_PPM_CMP_PAIR_SPAN_MS (3u * UCSI_PPM_CMP_SETTLE_MS)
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

// The watch's threshold for the Rp in force is on the comparator.
static bool cmp_on_watch(const UcsiPpm* ppm) {
    return ppm->cmp_watch && ppm->cmp_setting == (uint8_t)UcsiPpmCmpSettingCc && ppm->cmp_watch_written_rp == ppm->cmp_watch_rp;
}

bool ucsi_ppm_cmp_watching(const UcsiPpm* ppm) {
    return cmp_on_watch(ppm) && !ppm->cmp_running && cmp_settled(ppm);
}

// Puts the watch's threshold on the comparator. A failed write leaves the
// setting unknown and is tried again a settle later.
static void cmp_write_watch(UcsiPpm* ppm) {
    const UcsiPpmRpCurrent rp = (UcsiPpmRpCurrent)ppm->cmp_watch_rp;
    const UcsiPpmStatus s = ucsi_ppm_phy_set_cc_threshold(ppm, rp);
    cmp_mark_moved(ppm);
    ppm->cmp_watch_read_owed = true;
    if(s != UcsiPpmStatusOk) {
        ppm->cmp_setting = (uint8_t)UcsiPpmCmpSettingUnknown;
        ppm->cmp_watch_failures++;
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
    // The CC read stands for the watch: on it, settled, its own read done.
    if(req->check_cc) {
        return cmp_on_watch(ppm) && !ppm->cmp_watch_read_owed;
    }
    return true;
}

UcsiPpmCmpResult ucsi_ppm_cmp_measure(UcsiPpm* ppm, UcsiPpmCmpOwner owner, const UcsiPpmCmpRequest* req, UcsiPpmCmpOutcome* out) {
    if(owner == UcsiPpmCmpOwnerNone || owner >= UcsiPpmCmpOwnerCount || req->count == 0u || req->count > 2u) {
        return UcsiPpmCmpFailed;
    }
    ppm->cmp_asked_mask |= cmp_bit(owner);
    if(ppm->cmp_owner == (uint8_t)owner) {
        if(ppm->cmp_done != 0u) {
            const bool ok = ppm->cmp_done == 1u;
            out->above[0] = ppm->cmp_above[0];
            out->above[1] = ppm->cmp_above[1];
            out->cc_bc_lvl = ppm->cmp_cc_bc_lvl;
            out->cc_comp_above = ppm->cmp_cc_comp_above;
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
    ppm->cmp_next = 0u;
    ppm->cmp_above[0] = false;
    ppm->cmp_above[1] = false;
    ppm->cmp_cc_bc_lvl = 0u;
    ppm->cmp_cc_comp_above = false;
    ppm->cmp_running = true;
    if(req->check_cc && ucsi_ppm_phy_read_cc_level(ppm, &ppm->cmp_cc_bc_lvl, &ppm->cmp_cc_comp_above) != UcsiPpmStatusOk) {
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

void ucsi_ppm_cmp_watch_cc(UcsiPpm* ppm, UcsiPpmRpCurrent rp) {
    ppm->cmp_watch = true;
    ppm->cmp_watch_rp = (uint8_t)rp;
    // Rp and its threshold are one setting (docs/protocol.md §2); a
    // measurement holding the comparator puts it on at its end.
    if(!ppm->cmp_running && !cmp_on_watch(ppm)) {
        cmp_write_watch(ppm);
    }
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
        // Two reads that far apart are no one voltage: the first again.
        ppm->cmp_next = 0u;
    } else if(i + 1u < ppm->cmp_req_count) {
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
        if(ppm->cmp_watch_failures >= UCSI_PPM_CMP_WATCH_TRIES) {
            ppm->cmp_watch_failures = 0u;
            UCSI_LOG_W(ppm, "cc watch not written");
            return UCSI_PPM_CMP_EVENT_FAULT;
        }
        cmp_write_watch(ppm);
        return 0u;
    }
    if(!ppm->cmp_watch_read_owed) {
        return 0u;
    }
    bool above = false;
    if(ucsi_ppm_phy_read_comp(ppm, &above) != UcsiPpmStatusOk) {
        ppm->cmp_watch_failures++;
        if(ppm->cmp_watch_failures >= UCSI_PPM_CMP_WATCH_TRIES) {
            ppm->cmp_watch_failures = 0u;
            ppm->cmp_watch_read_owed = false;
            UCSI_LOG_W(ppm, "cc watch not readable");
            return UCSI_PPM_CMP_EVENT_FAULT;
        }
        cmp_mark_moved(ppm);
        return 0u;
    }
    ppm->cmp_watch_read_owed = false;
    ppm->cmp_watch_failures = 0u;
    return above ? UCSI_PPM_CMP_EVENT_CC_OPEN : 0u;
}

unsigned ucsi_ppm_cmp_tick(UcsiPpm* ppm) {
    cmp_step(ppm);
    return cmp_keep_watch(ppm);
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
