/** @file
 * Pages of the Help menu: texts from the mock-up, with \n where the mock-up
 * breaks a line that the page would wrap elsewhere.
 */
#pragma once

#include <gui/modules/text_page.h>

extern const TextPageContent help_quick_start;

/** Label i opens page i */
typedef struct {
    const char* title;
    const char* const* labels;
    const TextPageContent* pages;
    size_t count;
} HelpSection;

extern const HelpSection help_ports;
extern const HelpSection help_troubleshooting;
