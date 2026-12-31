#include "pocket_lists_i.h"

#include <furi.h>
#include <toolbox/hex.h>
#include <string.h>

static bool pocket_lists_field(const char* text, size_t size, bool required) {
    furi_assert(text);
    bool ended = false;
    bool content = false;
    for(size_t i = 0; i < size; i++) {
        if(!text[i]) {
            ended = true;
        } else if(!required || ended || text[i] < ' ' || text[i] > '~') {
            return false;
        } else if(text[i] != ' ') {
            content = true;
        }
    }
    return ended && content == required;
}

bool pocket_lists_valid(const PocketList* instance) {
    furi_check(instance);
    if(instance->version != POCKET_LISTS_VERSION || !instance->count || instance->count > POCKET_LISTS_CAPACITY || instance->done >> instance->count ||
       !pocket_lists_field(instance->title, sizeof(instance->title), true)) {
        return false;
    }
    for(size_t i = 0; i < POCKET_LISTS_CAPACITY; i++) {
        if(!pocket_lists_field(instance->items[i], sizeof(instance->items[i]), i < instance->count)) {
            return false;
        }
    }
    return true;
}

bool pocket_lists_decode(PocketList* instance, const char* hex, size_t size) {
    furi_check(instance);
    furi_check(hex);
    if(size != 2 * sizeof(*instance)) {
        return false;
    }
    uint8_t* bytes = (uint8_t*)instance;
    for(size_t i = 0; i < sizeof(*instance); i++) {
        if(!hex_char_to_uint8(hex[2 * i], hex[2 * i + 1], &bytes[i])) {
            return false;
        }
    }
    return pocket_lists_valid(instance);
}

void pocket_lists_encode(const PocketList* instance, char* hex) {
    furi_check(instance);
    furi_check(hex);
    const uint8_t* bytes = (const uint8_t*)instance;
    const char* digits = "0123456789abcdef";
    for(size_t i = 0; i < sizeof(*instance); i++) {
        hex[2 * i] = digits[bytes[i] >> 4];
        hex[2 * i + 1] = digits[bytes[i] & 15];
    }
    hex[2 * sizeof(*instance)] = 0;
}

size_t pocket_lists_visible(const PocketList* instance, bool open_only, uint8_t* indices) {
    furi_check(instance);
    furi_check(indices);
    size_t count = 0;
    for(size_t i = 0; i < instance->count; i++) {
        if(!open_only || !(instance->done & (1U << i))) {
            indices[count++] = i;
        }
    }
    return count;
}

size_t pocket_lists_page(const PocketList* instance, size_t page, char* text) {
    furi_check(instance);
    furi_check(text);
    // Version 5-L fits 106 bytes. Keep each line intact and leave space for a page number.
    size_t pages = 0;
    size_t used = 0;
    text[0] = 0;
    for(size_t i = 0; i < instance->count; i++) {
        if(instance->done & (1U << i)) {
            continue;
        }
        const size_t length = strlen(instance->items[i]);
        if(!pages || used + 3 + length > POCKET_LISTS_QR_BYTES) {
            pages++;
            used = 3;
        }
        if(page == pages - 1) {
            memcpy(text + used, "\n- ", 3);
            memcpy(text + used + 3, instance->items[i], length + 1);
        }
        used += 3 + length;
    }
    if(page < pages) {
        text[0] = '1' + page;
        text[1] = '/';
        text[2] = '0' + pages;
    }
    return pages;
}
