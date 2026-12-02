/** @file
 * Text page: a heading and paragraphs in a window over the screen, scrolled by
 * Up and Down or a swipe on the touchpad. At most 48 rows, wrapped lines counted.
 */
#pragma once

#include <furi.h>
#include <gui/view.h>
#include <gui/image.h>
#include <input/input.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TextPage TextPage;

/** Text, or an image */
typedef struct {
    const char* text;
    const Image* image;
    int8_t image_y; /**< From the line's top, negative raises the image */
} TextPageSpan;

typedef enum {
    TextPageBlockParagraph, /**< Broken at \n, then wrapped; "" is an empty line */
    TextPageBlockLine, /**< Up to 8 spans, not wrapped */
    TextPageBlockImage, /**< An image with lines of text beside it */
} TextPageBlockType;

typedef struct {
    TextPageBlockType type;
    const char* text; /**< Paragraph; Image: the lines beside it, split by \n */
    const TextPageSpan* spans; /**< Line */
    size_t span_count;
    const Image* image; /**< Image */
    uint8_t text_y; /**< Image: the lines beside it, from its top */
} TextPageBlock;

typedef struct {
    const char* title;
    const char* heading;
    const TextPageBlock* blocks;
    size_t block_count;
} TextPageContent;

typedef enum {
    TextPageExitBack,
    TextPageExitKey, /**< The key set with text_page_set_key() */
} TextPageExit;

typedef void (*TextPageCallback)(TextPageExit exit, void* context);

TextPage* text_page_alloc(View* view);

void text_page_free(TextPage* page);

/** 14x14, none by default. It must outlive the page. */
void text_page_set_icon(TextPage* page, const Image* icon);

/** Shown from its top. It must outlive the page. */
void text_page_set_content(TextPage* page, const TextPageContent* content);

/** A key that closes the page besides Back, none by default */
void text_page_set_key(TextPage* page, InputKey key);

void text_page_set_callback(TextPage* page, TextPageCallback callback, void* context);

#ifdef __cplusplus
}
#endif
