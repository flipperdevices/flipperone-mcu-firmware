#pragma once

#include <furi.h>
#include <gui/view.h>

#ifdef __cplusplus
extern "C" {
#endif

/** A confirmation window over the screen, which takes every key while it is
 * open: a title, a few centered lines, Cancel and Continue. Cancel is chosen
 * when it opens; Left and Right choose, OK answers, Back cancels. */
typedef struct Confirm Confirm;

typedef struct {
    const char* text;
    bool bold; // A warning line
} ConfirmLine;

typedef struct {
    const char* title;
    const ConfirmLine* lines;
    size_t line_count;
} ConfirmContent;

/** Called with the answer: true for Continue */
typedef void (*ConfirmCallback)(bool confirmed, void* context);

Confirm* confirm_alloc(View* view);

void confirm_free(Confirm* confirm);

/** Ask this, Cancel chosen. The content must outlive the window. */
void confirm_set_content(Confirm* confirm, const ConfirmContent* content);

void confirm_set_callback(Confirm* confirm, ConfirmCallback callback, void* context);

#ifdef __cplusplus
}
#endif
