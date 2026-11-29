#pragma once

#include <gui/modules/text_page.h>

/** The pages of the Help menu: texts from the mock, with \n where the mock
 * breaks a line that the page would wrap elsewhere */

extern const TextPageContent help_quick_start;

/** A submenu of the Help menu and the pages it opens: label i opens page i */
typedef struct {
    const char* title;
    const char* const* labels;
    const TextPageContent* pages;
    size_t count;
} HelpSection;

extern const HelpSection help_ports;
extern const HelpSection help_troubleshooting;
