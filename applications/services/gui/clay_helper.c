#include <furi.h>
#include "clay_helper.h"

Clay_String clay_helper_string_from(FuriString* furi_string) {
    Clay_String clay_string;
    clay_string.isStaticallyAllocated = false;
    clay_string.length = furi_string_size(furi_string);
    clay_string.chars = furi_string_get_cstr(furi_string);
    return clay_string;
}

Clay_String clay_helper_string_from_chars(const char* chars) {
    Clay_String clay_string;
    clay_string.isStaticallyAllocated = false;
    clay_string.length = strlen(chars);
    clay_string.chars = chars;
    return clay_string;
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
