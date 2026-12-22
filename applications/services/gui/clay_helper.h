/** @file Helpers for laying out Clay elements: strings, fixed-size images, animated dots. */
#pragma once
#include <furi/core/string.h>
#include "clay.h"
#include "clay_render.h"

#ifdef __cplusplus
extern "C" {
#endif

// Macro for defining application element IDs with a prefix based on the application TAG
#define CLAY_APP_ID(x) CLAY_ID(TAG x)

static const Clay_Color COLOR_WHITE = {.r = 255, .g = 255, .b = 255, .a = 255};

static const Clay_Color COLOR_BLACK = {.r = 0, .g = 0, .b = 0, .a = 255};

/** Starts a new frame: drops the text copied by the string helpers for the
 * previous frame. Called by the GUI before layout. */
void clay_helper_frame_begin(void);

/**
 * @brief Constructs a Clay_String from a FuriString, copied for the frame.
 * The copy stays valid until clay_helper_frame_begin().
 * @param furi_string The FuriString to convert.
 * @return Clay_String
 */
Clay_String clay_helper_string_from(FuriString* furi_string);

/**
 * @brief Constructs a Clay_String from a null-terminated C string, copied for the frame.
 * The copy stays valid until clay_helper_frame_begin().
 * @param chars The null-terminated C string to convert.
 * @return Clay_String
 */
Clay_String clay_helper_string_from_chars(const char* chars);

/**
 * @brief Constructs a Clay_String from a character slice, copied for the frame.
 * The copy stays valid until clay_helper_frame_begin().
 * @param chars The character data to copy.
 * @param length The number of characters to copy.
 * @return Clay_String
 */
Clay_String clay_helper_string_from_slice(const char* chars, size_t length);

/** The dots after a "Starting" text, elapsed_ms into their animation: none to
 * three, one more every quarter of period_ms (at least 4 ms). The string is static. */
Clay_String clay_helper_dots(uint32_t elapsed_ms, uint32_t period_ms);

/**
 * @brief Place an image in the CLAY layout with a fixed size based on the image dimensions.
 * @param id The element id; the caller keeps it unique among siblings
 *           (e.g. CLAY_ID_LOCAL for a single image, CLAY_IDI_LOCAL in loops).
 * @param image The image to display.
 */
void clay_fixed_image(Clay_ElementId id, const Image* image);

#ifdef __cplusplus
}
#endif
