/** @file
 * Softkeys along the bottom edge of the screen.
 */
#pragma once

#if defined(__cplusplus)
extern "C" {
#endif

/** Classic softkey, index 0..4 from left to right. Active: the key of an open
 * popup menu, drawn over it. */
void elements_softkey_button_element(size_t index, const char* text, bool active, bool pressed);

/** Home screen tab: Help 1, Power 2 and Settings 3, with 0 and 4 continuing the
 * row outwards. Active: the key of an open popup menu, drawn over it. */
void elements_home_tab_element(size_t index, const char* text, bool active, bool pressed);

#if defined(__cplusplus)
}
#endif
