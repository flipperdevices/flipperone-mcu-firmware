#include "pocket_timers_i.h"
#include <furi.h>

#define POCKET_TIMERS_STEP_MS         (15000U)
#define POCKET_TIMERS_MINUTE_MS       (60000U)
#define POCKET_TIMERS_LIMIT_MS        (100U * POCKET_TIMERS_MINUTE_MS - POCKET_TIMERS_STEP_MS)
#define POCKET_TIMERS_START_NOTICE_MS (5000U)

void pocket_timers_init(PocketTimers* instance) {
    furi_check(instance);
    *instance = (PocketTimers){0};
    const uint8_t minutes[POCKET_TIMERS_COUNT] = {3, 10, 25};
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        const uint32_t duration = minutes[i] * POCKET_TIMERS_MINUTE_MS;
        instance->slots[i] = (PocketTimer){.duration_ms = duration, .remaining_ms = duration, .state = PocketTimerReady};
    }
}

bool pocket_timers_running(const PocketTimers* instance) {
    furi_check(instance);
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        if(instance->slots[i].state == PocketTimerRunning) {
            return true;
        }
    }
    return false;
}

bool pocket_timers_can_sync(const PocketTimers* instance) {
    furi_check(instance);
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        const PocketTimerState state = instance->slots[i].state;
        if(state == PocketTimerRunning || state == PocketTimerPaused) {
            return false;
        }
    }
    return true;
}

uint16_t pocket_timer_seconds(const PocketTimer* instance) {
    furi_check(instance);
    const uint32_t remaining = instance->remaining_ms;
    const uint32_t next = remaining > instance->duration_ms ? remaining - instance->duration_ms : remaining;
    return (next + 999U) / 1000U;
}

bool pocket_timer_starting(const PocketTimer* instance) {
    furi_check(instance);
    return instance->state == PocketTimerRunning && instance->remaining_ms <= instance->duration_ms &&
           instance->duration_ms - instance->remaining_ms < POCKET_TIMERS_START_NOTICE_MS;
}

static PocketTimersCue pocket_timers_advance(PocketTimers* instance, uint32_t now_ms) {
    furi_assert(instance);
    // Unsigned elapsed time also covers a wrap of the millisecond tick.
    const uint32_t elapsed = now_ms - instance->last_ms;
    instance->last_ms = now_ms;
    PocketTimersCue cue = PocketTimersCueNone;
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        PocketTimer* timer = &instance->slots[i];
        if(timer->state != PocketTimerRunning) {
            continue;
        }
        const bool waiting = timer->remaining_ms > timer->duration_ms;
        if(elapsed >= timer->remaining_ms) {
            timer->remaining_ms = 0;
            timer->state = PocketTimerDone;
            instance->linked = false;
            cue = PocketTimersCueFinish;
        } else {
            timer->remaining_ms -= elapsed;
            if(waiting && timer->remaining_ms <= timer->duration_ms) {
                cue = PocketTimersCueStart;
            }
        }
    }
    return cue;
}

static void pocket_timers_sync(PocketTimers* instance) {
    furi_assert(instance);
    uint32_t longest = 0;
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        longest = MAX(longest, instance->slots[i].duration_ms);
    }
    // One common finish time. No separate deadlines to move on pause or resume.
    for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
        instance->slots[i].remaining_ms = longest;
        instance->slots[i].state = PocketTimerRunning;
    }
    instance->linked = true;
}

static void pocket_timers_adjust(PocketTimer* instance, PocketTimersAction action) {
    furi_assert(instance);
    const bool increase = action == PocketTimersActionMore || action == PocketTimersActionMinuteMore;
    const bool minute = action == PocketTimersActionMinuteLess || action == PocketTimersActionMinuteMore;
    const uint32_t step = minute ? POCKET_TIMERS_MINUTE_MS : POCKET_TIMERS_STEP_MS;
    if(increase) {
        instance->duration_ms = MIN(instance->duration_ms + step, POCKET_TIMERS_LIMIT_MS);
    } else {
        instance->duration_ms = MAX(instance->duration_ms, step + POCKET_TIMERS_STEP_MS) - step;
    }
    instance->remaining_ms = instance->duration_ms;
    instance->state = PocketTimerReady;
}

static void pocket_timers_toggle(PocketTimer* instance) {
    furi_assert(instance);
    if(instance->state == PocketTimerRunning) {
        instance->state = PocketTimerPaused;
    } else {
        if(instance->state != PocketTimerPaused) {
            instance->remaining_ms = instance->duration_ms;
        }
        instance->state = PocketTimerRunning;
    }
}

PocketTimersCue pocket_timers_update(PocketTimers* instance, uint32_t now_ms, PocketTimersAction action) {
    furi_check(instance);
    PocketTimer* selected = &instance->slots[instance->selected];
    // Expiry can change the meaning of a key before the next screen refresh.
    const PocketTimerState state = selected->state;
    const bool linked = instance->linked;
    const bool can_sync = action == PocketTimersActionSync && pocket_timers_can_sync(instance);
    const PocketTimersCue cue = pocket_timers_advance(instance, now_ms);
    switch(action) {
    case PocketTimersActionTick:
        break;
    case PocketTimersActionPrevious:
    case PocketTimersActionNext:
        if(!linked) {
            const size_t step = action == PocketTimersActionNext ? 1 : POCKET_TIMERS_COUNT - 1;
            instance->selected = (instance->selected + step) % POCKET_TIMERS_COUNT;
        }
        break;
    case PocketTimersActionLess:
    case PocketTimersActionMore:
    case PocketTimersActionMinuteLess:
    case PocketTimersActionMinuteMore:
        if(state == PocketTimerReady || state == PocketTimerDone) {
            pocket_timers_adjust(selected, action);
        }
        break;
    case PocketTimersActionSync:
        if(can_sync) {
            pocket_timers_sync(instance);
        }
        break;
    case PocketTimersActionToggle:
        if(state == PocketTimerRunning && selected->state == PocketTimerDone) {
            break;
        }
        if(linked) {
            for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
                pocket_timers_toggle(&instance->slots[i]);
            }
        } else {
            pocket_timers_toggle(selected);
        }
        break;
    case PocketTimersActionReset:
        for(size_t i = 0; i < POCKET_TIMERS_COUNT; i++) {
            PocketTimer* timer = &instance->slots[i];
            if(linked || timer == selected) {
                timer->remaining_ms = timer->duration_ms;
                timer->state = PocketTimerReady;
            }
        }
        instance->linked = false;
        break;
    default:
        furi_crash("Invalid timer action");
    }
    return cue;
}
