#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BATTERY_SCOPE_SAMPLES (60)
#define BATTERY_SCOPE_GAP     (INT32_MAX)

typedef struct {
    int32_t ma[BATTERY_SCOPE_SAMPLES]; // Newest first, BATTERY_SCOPE_GAP for a missed reading
    uint32_t bucket_ms;
    size_t count;
    size_t valid;
    size_t low;
    size_t high;
    int32_t average_ma;
} BatteryScopeTrace;

void battery_scope_record(BatteryScopeTrace* instance, uint32_t now_ms, bool known, int16_t current_ma);
