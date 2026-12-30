/** @file
 * Three countdowns owned by the desktop thread. The views only draw snapshots.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define POCKET_TIMERS_COUNT (3U)

typedef enum {
    PocketTimerReady,
    PocketTimerRunning,
    PocketTimerPaused,
    PocketTimerDone,
    PocketTimerMax,
} PocketTimerState;

typedef struct {
    uint32_t duration_ms;
    // When linked, includes the wait before this timer starts.
    uint32_t remaining_ms;
    PocketTimerState state;
} PocketTimer;

typedef struct {
    PocketTimer slots[POCKET_TIMERS_COUNT];
    uint32_t last_ms;
    uint8_t selected;
    bool linked;
} PocketTimers;

typedef enum {
    PocketTimersActionTick,
    PocketTimersActionPrevious,
    PocketTimersActionNext,
    PocketTimersActionLess,
    PocketTimersActionMore,
    PocketTimersActionMinuteLess,
    PocketTimersActionMinuteMore,
    PocketTimersActionToggle,
    PocketTimersActionReset,
    PocketTimersActionSync,
    PocketTimersActionMax,
} PocketTimersAction;

typedef enum {
    PocketTimersCueNone,
    PocketTimersCueStart,
    PocketTimersCueFinish,
    PocketTimersCueMax,
} PocketTimersCue;

void pocket_timers_init(PocketTimers* instance);

bool pocket_timers_running(const PocketTimers* instance);

bool pocket_timers_can_sync(const PocketTimers* instance);

/** Advance before applying an action. A late tick produces at most one cue. */
PocketTimersCue pocket_timers_update(PocketTimers* instance, uint32_t now_ms, PocketTimersAction action);

/** Time until the next start or finish, rounded up. */
uint16_t pocket_timer_seconds(const PocketTimer* instance);

/** True during the first few seconds of a countdown's active part. */
bool pocket_timer_starting(const PocketTimer* instance);
