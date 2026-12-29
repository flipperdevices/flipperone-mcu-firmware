#include <furi.h>
#include <string.h>
#include "clay_helper.h"

#define TAG "ClayHelper"

// Text copied for one frame. Clay reads it during layout and render, after the
// view has unlocked its model, so the helpers keep their own copy.
#define CLAY_HELPER_TEXT_ARENA_SIZE 4096

static char clay_helper_text_arena[CLAY_HELPER_TEXT_ARENA_SIZE];
static size_t clay_helper_text_used;

void clay_helper_frame_begin(void) {
    clay_helper_text_used = 0;
}

static Clay_String clay_helper_string_copy(const char* chars, size_t length) {
    const size_t remaining = CLAY_HELPER_TEXT_ARENA_SIZE - clay_helper_text_used;
    if(length > remaining) {
        FURI_LOG_E(TAG, "frame text arena full, truncating %zu to %zu bytes", length, remaining);
        length = remaining;
    }

    char* copy = clay_helper_text_arena;
    if(length > 0) {
        copy = &clay_helper_text_arena[clay_helper_text_used];
        memcpy(copy, chars, length);
        clay_helper_text_used += length;
    }

    return (Clay_String){
        .isStaticallyAllocated = false,
        .length = (int32_t)length,
        .chars = copy,
    };
}

Clay_String clay_helper_string_from(FuriString* furi_string) {
    return clay_helper_string_copy(furi_string_get_cstr(furi_string), furi_string_size(furi_string));
}

Clay_String clay_helper_string_from_chars(const char* chars) {
    return clay_helper_string_copy(chars, strlen(chars));
}

Clay_String clay_helper_string_from_slice(const char* chars, size_t length) {
    return clay_helper_string_copy(chars, length);
}

Clay_String clay_helper_dots(uint32_t elapsed_ms, uint32_t period_ms) {
    furi_check(period_ms >= 4);
    // A slice of one static string: Clay tells the slices apart by length
    static const char dots[] = "...";
    return (Clay_String){
        .isStaticallyAllocated = true,
        .length = MIN((elapsed_ms % period_ms) / (period_ms / 4), 3U),
        .chars = dots,
    };
}

void clay_fixed_image(Clay_ElementId id, const Image* image) {
    CLAY(
        id,
        {
            .layout =
                {
                    .sizing = {.height = CLAY_SIZING_FIXED(image->height), .width = CLAY_SIZING_FIXED(image->width)},
                },
            .image = {.imageData = (void*)image},
        }) {
    }
}
