#pragma once

#include <furi.h>
#include <gui/view.h>
#include <gui/image.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A page of text in a window over the screen: a title in the header, a
 * heading, then paragraphs. A page taller than the screen scrolls with Up and
 * Down or a swipe on the touchpad. */
typedef struct TextPage TextPage;

/** A piece of a line: text, or an image raised by image_y over the line's top */
typedef struct {
    const char* text;
    const Image* image;
    int8_t image_y;
} TextPageSpan;

typedef enum {
    TextPageBlockParagraph, // text broken at \n and wrapped to the page, "" for an empty line
    TextPageBlockLine, // spans in one line, not wrapped
    TextPageBlockImage, // an image with lines of text beside it
} TextPageBlockType;

typedef struct {
    TextPageBlockType type;
    const char* text; // Paragraph; Image: the lines beside the image, split by \n
    const TextPageSpan* spans; // Line
    size_t span_count;
    const Image* image; // Image
} TextPageBlock;

typedef struct {
    const char* title;
    const char* heading;
    const TextPageBlock* blocks;
    size_t block_count;
} TextPageContent;

/** Called on Back */
typedef void (*TextPageCallback)(void* context);

TextPage* text_page_alloc(View* view);

void text_page_free(TextPage* page);

/** The 14x14 icon before the title, none by default. It must outlive the page. */
void text_page_set_icon(TextPage* page, const Image* icon);

/** Show this content from its top. It must outlive the page. */
void text_page_set_content(TextPage* page, const TextPageContent* content);

void text_page_set_callback(TextPage* page, TextPageCallback callback, void* context);

#ifdef __cplusplus
}
#endif
