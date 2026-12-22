/**
 * @file
 * Backlight timeout presets and the text shown for a timeout value.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    const char* text;
    uint32_t timeout_ms;
} BacklightTimePreset;

static const BacklightTimePreset backlight_time_presets[] = {
    {"3 sec", 3000},
    {"10 sec", 10000},
    {"1 min", 60000},
    {"Never", 0},
};

static inline uint32_t backlight_time_diff(uint32_t a, uint32_t b) {
    return a > b ? a - b : b - a;
}

/** Writes the selector text for a timeout and sets preset_index to the selector position */
static inline void backlight_time_selector_text(uint32_t timeout_ms, size_t* preset_index, char* text, size_t text_size) {
    const size_t count = sizeof(backlight_time_presets) / sizeof(backlight_time_presets[0]);
    for(size_t i = 0; i < count; i++) {
        if(backlight_time_presets[i].timeout_ms == timeout_ms) {
            *preset_index = i;
            snprintf(text, text_size, "%s", backlight_time_presets[i].text);
            return;
        }
    }

    // A finite value without a preset steps from the nearest non-zero preset.
    size_t nearest = 0;
    for(size_t i = 1; i < count; i++) {
        if(backlight_time_presets[i].timeout_ms == 0) {
            continue;
        }
        if(backlight_time_diff(backlight_time_presets[i].timeout_ms, timeout_ms) <
           backlight_time_diff(backlight_time_presets[nearest].timeout_ms, timeout_ms)) {
            nearest = i;
        }
    }
    *preset_index = nearest;

    if(timeout_ms < 1000) {
        snprintf(text, text_size, "%u ms", (unsigned)timeout_ms);
    } else if(timeout_ms % 1000 == 0) {
        snprintf(text, text_size, "%u sec", (unsigned)(timeout_ms / 1000));
    } else {
        snprintf(text, text_size, "%u.%u sec", (unsigned)(timeout_ms / 1000), (unsigned)((timeout_ms % 1000) / 100));
    }
}
