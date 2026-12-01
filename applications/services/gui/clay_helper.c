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
