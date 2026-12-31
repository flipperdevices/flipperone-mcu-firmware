/** @file
 * The Pocket Lists record shared by flash, the editor and the console.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define POCKET_LISTS_SLOTS    (3)
#define POCKET_LISTS_CAPACITY (12)
#define POCKET_LISTS_VERSION  (1)
#define POCKET_LISTS_QR_BYTES (106)

typedef struct {
    uint8_t version;
    uint8_t count;
    uint16_t done;
    char title[20];
    char items[POCKET_LISTS_CAPACITY][32];
} PocketList;

_Static_assert(sizeof(PocketList) == 408, "Pocket Lists v1 wire size");

bool pocket_lists_valid(const PocketList* instance);
bool pocket_lists_decode(PocketList* instance, const char* hex, size_t size);
void pocket_lists_encode(const PocketList* instance, char* hex);

/** One owner at a time, from load to final save. The CLI never waits for the app. */
bool pocket_lists_acquire(void);
void pocket_lists_release(void);
bool pocket_lists_load(PocketList* instance, size_t slot);
bool pocket_lists_save(const PocketList* instance, size_t slot);

size_t pocket_lists_visible(const PocketList* instance, bool open_only, uint8_t* indices);

/** Return the number of pages and write the requested zero-based page. */
size_t pocket_lists_page(const PocketList* instance, size_t page, char* text);
