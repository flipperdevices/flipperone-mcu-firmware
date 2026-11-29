#pragma once

#include <furi.h>
#include <gui/view.h>
#include <gui/image.h>
#include <input/input.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A page of text in a window over the screen: a title in the header, a
 * heading, then paragraphs. A page taller than the screen scrolls with Up and
 * Down or a swipe on the touchpad. At most 48 rows, the wrapped lines counted. */
typedef struct TextPage TextPage;

/** A piece of a line: text, or an image offset by image_y from the line's top, a negative one raises it */
typedef struct {
    const char* text;
    const Image* image;
    int8_t image_y;
} TextPageSpan;

typedef enum {
    TextPageBlockParagraph, // text broken at \n and wrapped to the page, "" for an empty line
    TextPageBlockLine, // at most 8 spans in one line, not wrapped
    TextPageBlockImage, // an image with lines of text beside it
} TextPageBlockType;

typedef struct {
    TextPageBlockType type;
    const char* text; // Paragraph; Image: the lines beside the image, split by \n
    const TextPageSpan* spans; // Line
    size_t span_count;
    const Image* image; // Image
    uint8_t text_y; // Image: the lines beside it, from its top
} TextPageBlock;

typedef struct {
    const char* title;
    const char* heading;
    const TextPageBlock* blocks;
    size_t block_count;
} TextPageContent;

typedef enum {
    TextPageExitBack,
    TextPageExitKey, // The key set with text_page_set_key()
} TextPageExit;

typedef void (*TextPageCallback)(TextPageExit exit, void* context);

TextPage* text_page_alloc(View* view);

void text_page_free(TextPage* page);

/** The 14x14 icon before the title, none by default. It must outlive the page. */
void text_page_set_icon(TextPage* page, const Image* icon);

/** Show this content from its top. It must outlive the page. */
void text_page_set_content(TextPage* page, const TextPageContent* content);

/** A key that closes the page besides Back, none by default */
void text_page_set_key(TextPage* page, InputKey key);

void text_page_set_callback(TextPage* page, TextPageCallback callback, void* context);

#ifdef __cplusplus
}
#endif
