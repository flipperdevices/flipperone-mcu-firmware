#include "pocket_lists_i.h"

#include <furi.h>
#include <cli/cli_command_min.h>
#include <furi_hal_nvm.h>
#include <settings/settings.h>
#include <stdio.h>
#include <string.h>

#define TAG "PocketLists"

static bool pocket_lists_busy;
static const char* const pocket_lists_keys[] = {SETTINGS_POCKET_LIST_1, SETTINGS_POCKET_LIST_2, SETTINGS_POCKET_LIST_3};

bool pocket_lists_acquire(void) {
    bool claimed;
    FURI_CRITICAL_ENTER();
    claimed = !pocket_lists_busy;
    pocket_lists_busy = true;
    FURI_CRITICAL_EXIT();
    return claimed;
}

void pocket_lists_release(void) {
    FURI_CRITICAL_ENTER();
    pocket_lists_busy = false;
    FURI_CRITICAL_EXIT();
}

bool pocket_lists_load(PocketList* instance, size_t slot) {
    furi_check(instance);
    furi_check(slot < POCKET_LISTS_SLOTS);
    const FuriHalNvmStorage result = furi_hal_nvm_get_struct(pocket_lists_keys[slot], instance, sizeof(*instance));
    if(result == FuriHalNvmStorageItemNotFound) {
        static const PocketList defaults[] = {
            {.version = POCKET_LISTS_VERSION,
             .count = 6,
             .title = "Out the door",
             .items = {"Keys", "Wallet", "Phone", "Headphones", "Water bottle", "Flipper One"}},
            {.version = POCKET_LISTS_VERSION, .count = 7, .title = "Groceries", .items = {"Apples", "Bread", "Coffee", "Eggs", "Milk", "Rice", "Tomatoes"}},
            {.version = POCKET_LISTS_VERSION,
             .count = 6,
             .title = "Overnight bag",
             .items = {"Tickets", "ID", "Charger", "Toothbrush", "Change of clothes", "Earplugs"}},
        };
        *instance = defaults[slot];
        return true;
    }
    if(result != FuriHalNvmStorageOK || !pocket_lists_valid(instance)) {
        FURI_LOG_E(TAG, "Cannot read list %u", (unsigned)slot + 1);
        return false;
    }
    return true;
}

bool pocket_lists_save(const PocketList* instance, size_t slot) {
    furi_check(instance);
    furi_check(slot < POCKET_LISTS_SLOTS);
    if(!pocket_lists_valid(instance)) {
        return false;
    }
    if(furi_hal_nvm_set_struct(pocket_lists_keys[slot], instance, sizeof(*instance)) != FuriHalNvmStorageOK) {
        FURI_LOG_E(TAG, "Cannot save list %u", (unsigned)slot + 1);
        return false;
    }
    return true;
}

void pocket_lists_cli(PipeSide* pipe, FuriString* args, void* context) {
    furi_check(args);
    UNUSED(pipe);
    UNUSED(context);
    const char* line = furi_string_get_cstr(args);
    const size_t length = furi_string_size(args);
    const bool read = length == 5 && !memcmp(line, "get ", 4);
    const bool write = length == 6 + 2 * sizeof(PocketList) && !memcmp(line, "put ", 4) && line[5] == ' ';
    if((!read && !write) || line[4] < '1' || line[4] >= '1' + POCKET_LISTS_SLOTS) {
        printf("Usage: lists get 1..3 | lists put 1..3 HEX\r\n");
        return;
    }
    if(!pocket_lists_acquire()) {
        printf("BUSY Close Pocket Lists first\r\n");
        return;
    }
    const size_t slot = line[4] - '1';
    PocketList* list = malloc(sizeof(PocketList));
    if(write) {
        if(!pocket_lists_decode(list, line + 6, length - 6)) {
            printf("ERROR Invalid list\r\n");
        } else {
            PocketList* old = malloc(sizeof(PocketList));
            const bool same = pocket_lists_load(old, slot) && !memcmp(old, list, sizeof(*old));
            free(old);
            printf("%s\r\n", same || pocket_lists_save(list, slot) ? "OK" : "ERROR Cannot save list");
        }
    } else if(pocket_lists_load(list, slot)) {
        char* hex = malloc(2 * sizeof(PocketList) + 1);
        pocket_lists_encode(list, hex);
        printf("LIST %s\r\n", hex);
        free(hex);
    } else {
        printf("ERROR Cannot load list\r\n");
    }
    free(list);
    pocket_lists_release();
}
