#include "furi_hal_flash.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include <core/common_defines.h>
#include <furi.h>
#include <hardware/flash.h>

#include <pico/bootrom.h>
#include <pico/sha256.h>
#include <boot/picobin.h>
#include <boot/picoboot_constants.h>

#define PICOBIN_HASH_SHA256_SIZE  32
#define PICOBIN_BLOCK_LOOP_MAX    8
#define PICOBIN_TBYB_FLAGS_OFFSET 6

static uint8_t* find_picobin_block(const uint8_t* start, size_t size) {
    uint8_t* start_ptr = NULL;
    for(size_t offset = 0; offset < size; offset += 4) {
        const uint8_t* ptr = start + offset;
        if(*(uint32_t*)ptr == PICOBIN_BLOCK_MARKER_START) {
            start_ptr = (uint8_t*)ptr;
            break;
        }
    }
    if(!start_ptr) {
        return NULL;
    }

    for(uint8_t* ptr = start_ptr; ptr < (start + size); ptr += 4) {
        if(*(uint32_t*)ptr == PICOBIN_BLOCK_MARKER_END) {
            return start_ptr;
        }
    }
    return NULL;
}

static uint8_t* find_picobin_item(const uint8_t* picobin_ptr, size_t picobin_size, uint8_t wanted_item_type, size_t* out_item_size) {
    size_t offset = 4;
    while(offset < picobin_size) {
        if(*(uint32_t*)&picobin_ptr[offset] == PICOBIN_BLOCK_MARKER_END) {
            break;
        }

        uint8_t item_type = picobin_ptr[offset];
        size_t item_size = 0;
        if((item_type & 0x80) == 0) {
            item_size = picobin_ptr[offset + 1];
        } else {
            item_size = *(uint16_t*)&picobin_ptr[offset + 1];
        }

        if(item_size == 0) {
            break;
        }

        if(item_type == wanted_item_type) {
            if(out_item_size) {
                *out_item_size = item_size;
            }
            return (uint8_t*)&picobin_ptr[offset];
        }

        if(item_type == PICOBIN_BLOCK_ITEM_2BS_LAST) {
            break;
        }
        offset += item_size * 4;
    }

    return NULL;
}

bool furi_hal_flash_get_partition_info(FlashPartitionId partition_id, size_t* base, size_t* size) {
    // See datasheet 5.4.8.16; 5.9.4.2 for more details
    uint32_t buffer[(3 * 4) + 1] = {0}; // maximum of 3 partitions, each with maximum of 4 words returned, plus 1 for header
    int ret = rom_get_partition_table_info(buffer, COUNT_OF(buffer), PT_INFO_PARTITION_LOCATION_AND_FLAGS | PT_INFO_PARTITION_ID);
    if(ret <= 0 || buffer[0] != (PT_INFO_PARTITION_LOCATION_AND_FLAGS | PT_INFO_PARTITION_ID)) {
        return false;
    }

    uint32_t partition_count = (ret - 1) / 4;
    for(size_t i = 0; i < partition_count; i++) {
        size_t offset = 1 + i * 4;

        uint32_t id = buffer[offset + 2];
        if(id == partition_id) {
            uint32_t start = (buffer[offset] & PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_BITS) >> PICOBIN_PARTITION_LOCATION_FIRST_SECTOR_LSB;
            uint32_t end = (buffer[offset] & PICOBIN_PARTITION_LOCATION_LAST_SECTOR_BITS) >> PICOBIN_PARTITION_LOCATION_LAST_SECTOR_LSB;
            if(size) {
                *size = (end - start + 1) * 4096;
            }
            if(base) {
                *base = start * 4096;
            }
            return true;
        }
    }
    return false;
}

bool furi_hal_flash_get_active_fw_partition(FlashPartitionId* partition_id) {
    furi_check(partition_id);
    boot_info_t boot_info = {};
    if(!rom_get_boot_info(&boot_info)) {
        FURI_LOG_E("furi_hal_flash", "Failed to get boot info");
        return false;
    }
    if(boot_info.partition == 0) {
        *partition_id = FlashPartitionIdFwA;
    } else if(boot_info.partition == 1) {
        *partition_id = FlashPartitionIdFwB;
    } else {
        FURI_LOG_E("furi_hal_flash", "Boot partition %d is not a firmware partition", boot_info.partition);
        return false;
    }
    return true;
}

bool furi_hal_flash_fw_partition_is_valid(FlashPartitionId partition_id) {
    size_t part_base;
    bool ret = furi_hal_flash_get_partition_info(partition_id, &part_base, NULL);
    if(!ret) {
        return false;
    }

    const uint8_t* start_ptr = furi_hal_flash_get_read_ptr(part_base);
    uint8_t* picobin_ptr = find_picobin_block(start_ptr, 4096 - PICOBIN_MAX_BLOCK_SIZE);

    return (picobin_ptr != NULL);
}

// Validates the block structure from its start marker to the end marker
static bool picobin_block_parse(const uint8_t* image, size_t image_size, size_t offset, size_t* block_size, int32_t* next_block_rel) {
    if(offset > image_size || image_size - offset < 12) {
        return false;
    }
    uint32_t word;
    memcpy(&word, &image[offset], sizeof(word));
    if(word != PICOBIN_BLOCK_MARKER_START) {
        return false;
    }

    size_t pos = offset + 4;
    while(image_size - pos >= 4) {
        uint32_t header;
        memcpy(&header, &image[pos], sizeof(header));
        const uint8_t type = (uint8_t)header;
        const size_t item_words = (type & 0x80) ? ((header >> 8) & 0xFFFF) : ((header >> 8) & 0xFF);

        if(type == PICOBIN_BLOCK_ITEM_2BS_LAST) {
            if(image_size - pos < 12 || item_words != (pos - offset - 4) / 4) {
                return false;
            }
            uint32_t next_rel;
            uint32_t end_marker;
            memcpy(&next_rel, &image[pos + 4], sizeof(next_rel));
            memcpy(&end_marker, &image[pos + 8], sizeof(end_marker));
            if(end_marker != PICOBIN_BLOCK_MARKER_END) {
                return false;
            }
            const size_t size = pos + 12 - offset;
            if(size > PICOBIN_MAX_BLOCK_SIZE) {
                return false;
            }
            *block_size = size;
            *next_block_rel = (int32_t)next_rel;
            return true;
        }

        if(item_words == 0 || item_words > (image_size - pos) / 4) {
            return false;
        }
        pos += item_words * 4;
    }
    return false;
}

static bool picobin_find_first_block(const uint8_t* image, size_t image_size, size_t* offset, size_t* block_size, int32_t* next_block_rel) {
    size_t search_size = 4096 - PICOBIN_MAX_BLOCK_SIZE;
    if(search_size > image_size) {
        search_size = image_size;
    }
    for(size_t pos = 0; pos + 4 <= search_size; pos += 4) {
        uint32_t word;
        memcpy(&word, &image[pos], sizeof(word));
        if(word == PICOBIN_BLOCK_MARKER_START && picobin_block_parse(image, image_size, pos, block_size, next_block_rel)) {
            *offset = pos;
            return true;
        }
    }
    return false;
}

// Finds the image definition the bootrom picks: the last valid IMAGE_DEF in the block loop
static bool picobin_find_image_def_block(const uint8_t* image, size_t image_size, size_t* offset, size_t* block_size) {
    size_t current_offset = 0;
    size_t current_size = 0;
    int32_t next_block_rel = 0;
    if(!picobin_find_first_block(image, image_size, &current_offset, &current_size, &next_block_rel)) {
        return false;
    }

    const size_t first_offset = current_offset;
    bool found = false;
    size_t found_offset = 0;
    size_t found_size = 0;
    for(size_t depth = 0; depth < PICOBIN_BLOCK_LOOP_MAX; depth++) {
        const uint8_t* block = &image[current_offset];
        size_t image_type_words = 0;
        const uint8_t* image_type = find_picobin_item(block, current_size, PICOBIN_BLOCK_ITEM_1BS_IMAGE_TYPE, &image_type_words);
        if(image_type == block + 4 && image_type_words == 1) {
            found = true;
            found_offset = current_offset;
            found_size = current_size;
        }

        const intptr_t next = (intptr_t)current_offset + next_block_rel;
        if(next < 0 || (size_t)next < first_offset) {
            return false;
        }
        if((size_t)next == first_offset) {
            if(found) {
                *offset = found_offset;
                *block_size = found_size;
            }
            return found;
        }
        if((size_t)next == current_offset || !picobin_block_parse(image, image_size, (size_t)next, &current_size, &next_block_rel)) {
            return false;
        }
        current_offset = (size_t)next;
    }
    return false;
}

bool furi_hal_flash_fw_partition_is_bought(FlashPartitionId partition_id) {
    size_t part_base;
    size_t part_size;
    if(!furi_hal_flash_get_partition_info(partition_id, &part_base, &part_size)) {
        return false;
    }

    const uint8_t* image = furi_hal_flash_get_read_ptr(part_base);
    size_t block_offset;
    size_t block_size;
    if(!picobin_find_image_def_block(image, part_size, &block_offset, &block_size)) {
        return false;
    }
    const uint8_t* image_type_ptr = find_picobin_item(&image[block_offset], block_size, PICOBIN_BLOCK_ITEM_1BS_IMAGE_TYPE, NULL);
    if(!image_type_ptr) {
        return false;
    }
    // The buy clears the flag in flash, in the image definition block the bootrom picked
    uint16_t image_type;
    memcpy(&image_type, &image_type_ptr[2], sizeof(image_type));
    return (image_type & PICOBIN_IMAGE_TYPE_EXE_TBYB_BITS) == 0;
}

static bool picobin_verify_block_hash(const uint8_t* image, size_t image_size, size_t block_offset, size_t block_size) {
    const uint8_t* block = &image[block_offset];

    size_t hash_def_words = 0;
    const uint8_t* hash_def = find_picobin_item(block, block_size, PICOBIN_BLOCK_ITEM_1BS_HASH_DEF, &hash_def_words);
    if(!hash_def || hash_def_words != 2) {
        return false;
    }
    const size_t hash_def_offset = (size_t)(hash_def - block);
    if(hash_def_offset + hash_def_words * 4 > block_size) {
        return false;
    }
    uint32_t hash_def_header;
    memcpy(&hash_def_header, hash_def, sizeof(hash_def_header));
    if((hash_def_header >> 24) != PICOBIN_HASH_SHA256) {
        return false;
    }
    uint32_t block_words_to_hash;
    memcpy(&block_words_to_hash, hash_def + 4, sizeof(block_words_to_hash));
    const size_t prefix_size = (size_t)block_words_to_hash * 4;
    if(prefix_size > block_size || prefix_size < hash_def_offset + hash_def_words * 4) {
        return false;
    }

    size_t hash_value_words = 0;
    const uint8_t* hash_value = find_picobin_item(block, block_size, PICOBIN_BLOCK_ITEM_HASH_VALUE, &hash_value_words);
    if(!hash_value || hash_value_words != 1 + PICOBIN_HASH_SHA256_SIZE / 4) {
        return false;
    }
    if((size_t)(hash_value - block) + hash_value_words * 4 > block_size) {
        return false;
    }

    size_t load_map_words = 0;
    const uint8_t* load_map = find_picobin_item(block, block_size, PICOBIN_BLOCK_ITEM_LOAD_MAP, &load_map_words);
    if(!load_map || load_map_words < 1) {
        return false;
    }
    if((size_t)(load_map - block) + load_map_words * 4 > block_size) {
        return false;
    }
    uint32_t load_map_header;
    memcpy(&load_map_header, load_map, sizeof(load_map_header));
    const size_t load_map_entries = (load_map_header >> 24) & 0x7F;
    const bool load_map_absolute = (load_map_header & 0x80000000u) != 0;
    if(load_map_words != 1 + 3 * load_map_entries) {
        return false;
    }

    pico_sha256_state_t state;
    if(pico_sha256_start_blocking(&state, SHA256_BIG_ENDIAN, false) != PICO_OK) {
        return false;
    }

    // The hash covers the load map data, then the block up to and including HASH_DEF
    const size_t load_map_offset = (size_t)(load_map - block);
    for(size_t i = 0; i < load_map_entries; i++) {
        const uint8_t* entry = load_map + 4 + i * 12;
        uint32_t storage_word;
        uint32_t runtime_word;
        uint32_t size_word;
        memcpy(&storage_word, entry, sizeof(storage_word));
        memcpy(&runtime_word, entry + 4, sizeof(runtime_word));
        memcpy(&size_word, entry + 8, sizeof(size_word));

        uint32_t storage = storage_word;
        uint32_t size = size_word;
        if(load_map_absolute) {
            if(storage_word != 0) {
                if(size_word < runtime_word) {
                    pico_sha256_finish(&state, NULL);
                    return false;
                }
                size = size_word - runtime_word;
            }
        } else if(storage_word != 0) {
            // Relative to the load map item's address in the image, wrapping like the bootrom
            storage = (uint32_t)XIP_BASE + (uint32_t)(block_offset + load_map_offset) + storage_word;
        }

        if(storage == 0) {
            // SRAM clear and XIP pin entries hash their size word
            uint8_t size_bytes[4];
            memcpy(size_bytes, &size, sizeof(size_bytes));
            pico_sha256_update_blocking(&state, size_bytes, sizeof(size_bytes));
            continue;
        }
        if(storage < XIP_BASE || (size_t)(storage - XIP_BASE) > image_size || size > image_size - (size_t)(storage - XIP_BASE)) {
            pico_sha256_finish(&state, NULL);
            return false;
        }
        pico_sha256_update_blocking(&state, image + (storage - XIP_BASE), size);
    }

    // The buy clears TBYB in flash, so the hash covers the image type without it
    if(prefix_size >= 8 && block[4] == PICOBIN_BLOCK_ITEM_1BS_IMAGE_TYPE && block[5] == 1) {
        uint8_t first_words[8];
        memcpy(first_words, block, sizeof(first_words));
        uint16_t image_type;
        memcpy(&image_type, &first_words[PICOBIN_TBYB_FLAGS_OFFSET], sizeof(image_type));
        image_type &= ~PICOBIN_IMAGE_TYPE_EXE_TBYB_BITS;
        memcpy(&first_words[PICOBIN_TBYB_FLAGS_OFFSET], &image_type, sizeof(image_type));
        pico_sha256_update_blocking(&state, first_words, sizeof(first_words));
        if(prefix_size > sizeof(first_words)) {
            pico_sha256_update_blocking(&state, &block[sizeof(first_words)], prefix_size - sizeof(first_words));
        }
    } else {
        pico_sha256_update_blocking(&state, block, prefix_size);
    }

    sha256_result_t hash;
    pico_sha256_finish(&state, &hash);
    return memcmp(hash.bytes, hash_value + 4, PICOBIN_HASH_SHA256_SIZE) == 0;
}

bool furi_hal_flash_image_hash_is_valid(const uint8_t* image, size_t size) {
    furi_check(image);
    size_t block_offset = 0;
    size_t block_size = 0;
    if(!picobin_find_image_def_block(image, size, &block_offset, &block_size)) {
        return false;
    }
    if(!find_picobin_item(&image[block_offset], block_size, PICOBIN_BLOCK_ITEM_1BS_HASH_DEF, NULL)) {
        return false;
    }
    return picobin_verify_block_hash(image, size, block_offset, block_size);
}

bool furi_hal_flash_fw_partition_is_verified(FlashPartitionId partition_id) {
    size_t part_base;
    size_t part_size;
    if(!furi_hal_flash_get_partition_info(partition_id, &part_base, &part_size)) {
        return false;
    }
    return furi_hal_flash_image_hash_is_valid(furi_hal_flash_get_read_ptr(part_base), part_size);
}

bool furi_hal_flash_fw_partition_invalidate(FlashPartitionId partition_id) {
    size_t part_base;
    bool ret = furi_hal_flash_get_partition_info(partition_id, &part_base, NULL);
    if(!ret) {
        return false;
    }

    const uint8_t* start_ptr = furi_hal_flash_get_read_ptr(part_base);
    uint8_t* picobin_ptr = find_picobin_block(start_ptr, 4096);
    if(!picobin_ptr) {
        return false;
    }

    size_t offset = picobin_ptr - start_ptr;
    size_t page_nb = offset / FLASH_PAGE_SIZE;
    size_t page_offset = offset % FLASH_PAGE_SIZE;

    uint8_t* page_buf = malloc(FLASH_PAGE_SIZE);
    furi_hal_flash_read(part_base + page_nb * FLASH_PAGE_SIZE, page_buf, FLASH_PAGE_SIZE);
    memset(&page_buf[page_offset], 0, 4);

    bool written = furi_hal_flash_write(part_base + page_nb * FLASH_PAGE_SIZE, page_buf, FLASH_PAGE_SIZE);
    free(page_buf);

    if(!written) {
        furi_crash("Picobin overwrite failed"); // Should never happen
    }

    return true;
}

bool furi_hal_flash_get_image_version(const uint8_t* start, FuriHalFwVersion* version) {
    furi_check(start);
    furi_check(version);
    uint8_t* picobin_ptr = find_picobin_block(start, 4096 - PICOBIN_MAX_BLOCK_SIZE);
    if(!picobin_ptr) {
        return false;
    }

    size_t version_size = 2;
    uint8_t* version_item_ptr = find_picobin_item(picobin_ptr, PICOBIN_MAX_BLOCK_SIZE, PICOBIN_BLOCK_ITEM_1BS_VERSION, &version_size);

    if(version_item_ptr && version_size == 2) {
        // Major slot: MAJOR<<8|MINOR, minor slot: PATCH<<8|STAGE
        uint16_t version_word = *(uint16_t*)&version_item_ptr[6];
        uint16_t patch_word = *(uint16_t*)&version_item_ptr[4];
        version->major = version_word >> 8;
        version->minor = version_word & 0xFF;
        version->patch = patch_word >> 8;
        version->stage = patch_word & 0xFF;
        return true;
    }

    return false;
}

void furi_hal_flash_erase_sector(size_t address) {
    FURI_CRITICAL_ENTER();
    flash_range_erase(address, FLASH_SECTOR_SIZE);
    FURI_CRITICAL_EXIT();
}

bool furi_hal_flash_write(size_t address, const void* data, size_t size) {
    furi_check(data);
    furi_check(size % FLASH_PAGE_SIZE == 0);
    FURI_CRITICAL_ENTER();
    flash_range_program(address, data, size);
    FURI_CRITICAL_EXIT();

    return memcmp(furi_hal_flash_get_read_ptr(address), data, size) == 0;
}

void furi_hal_flash_read(size_t address, void* data, size_t size) {
    furi_check(data);
    const uint8_t* flash_ptr = (const uint8_t*)(XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE + address);
    memcpy(data, flash_ptr, size);
}

const uint8_t* furi_hal_flash_get_read_ptr(size_t address) {
    const uint8_t* flash_ptr = (const uint8_t*)(XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE + address);
    return flash_ptr;
}

void furi_hal_flash_flush_cache(void) {
    FURI_CRITICAL_ENTER();
    rom_flash_flush_cache();
    FURI_CRITICAL_EXIT();
}

size_t furi_hal_flash_get_page_size(void) {
    return FLASH_PAGE_SIZE;
}

size_t furi_hal_flash_get_base(void) {
    // Always return the base of the first bank (abstract both banks as a single region)
    return XIP_BASE;
}

const void* furi_hal_flash_get_free_end_address(void) {
    // The end of the free region is the end of the flash (abstract both banks as a single region)
    return (const void*)(XIP_BASE + PICO_FLASH_SIZE_BYTES);
}
