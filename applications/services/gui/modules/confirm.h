/** @file
 * Confirm window from the mock-up: a title, a few centered lines, Cancel and
 * Continue. It takes every key while open; Cancel is chosen when it opens.
 */
#pragma once

#include <furi.h>
#include <gui/view.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Confirm Confirm;

typedef struct {
    const char* text;
    bool bold; /**< A warning line */
} ConfirmLine;

typedef struct {
    const char* title;
    const ConfirmLine* lines;
    size_t line_count;
} ConfirmContent;

/** Called with true for Continue, false for Cancel or Back */
typedef void (*ConfirmCallback)(bool confirmed, void* context);

Confirm* confirm_alloc(View* view);

void confirm_free(Confirm* confirm);

/** Cancel is chosen again. The content must outlive the window. */
void confirm_set_content(Confirm* confirm, const ConfirmContent* content);

void confirm_set_callback(Confirm* confirm, ConfirmCallback callback, void* context);

#ifdef __cplusplus
}
#endif
