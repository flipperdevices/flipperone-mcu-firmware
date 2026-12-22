#include "furi_hal_flash.h"

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include <core/common_defines.h>
#include <furi.h>
#include <hardware/flash.h>
#include <hardware/structs/qmi.h>
#include <hardware/sync.h>

#include "pico/bootrom.h"
#include "boot/picobin.h"
#include "boot/picoboot_constants.h"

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

bool furi_hal_flash_fw_partition_is_bought(FlashPartitionId partition_id) {
    size_t part_base;
    if(!furi_hal_flash_get_partition_info(partition_id, &part_base, NULL)) {
        return false;
    }

    uint8_t* picobin_ptr = find_picobin_block(furi_hal_flash_get_read_ptr(part_base), 4096 - PICOBIN_MAX_BLOCK_SIZE);
    if(!picobin_ptr) {
        return false;
    }
    uint8_t* image_type_ptr = find_picobin_item(picobin_ptr, PICOBIN_MAX_BLOCK_SIZE, PICOBIN_BLOCK_ITEM_1BS_IMAGE_TYPE, NULL);
    if(!image_type_ptr) {
        return false;
    }
    // The buy clears the flag in flash
    const uint16_t image_type = *(uint16_t*)&image_type_ptr[2];
    return (image_type & PICOBIN_IMAGE_TYPE_EXE_TBYB_BITS) == 0;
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

#define FURI_HAL_FLASH_CLOCK_BITS (QMI_M0_TIMING_CLKDIV_BITS | QMI_M0_TIMING_RXDELAY_BITS)

// The clock fields of the timing register as furi_hal_flash_set_clock() has set them; 0 while the ROM's are in use
static uint32_t furi_hal_flash_clock = 0;

// In RAM and with interrupts off: the flash cannot be read while its clock changes. Not to be inlined: its
// callers are in the flash.
static void __no_inline_not_in_flash_func(furi_hal_flash_clock_write)(bool update, uint32_t clock) {
    const uint32_t interrupts = save_and_disable_interrupts();
    if(update) {
        furi_hal_flash_clock = clock;
    }
    if(furi_hal_flash_clock) {
        // Direct mode lets no new read start, and is busy until the last one has released the chip
        hw_set_bits(&qmi_hw->direct_csr, QMI_DIRECT_CSR_EN_BITS);
        while(qmi_hw->direct_csr & QMI_DIRECT_CSR_BUSY_BITS) {
        }
        hw_write_masked(&qmi_hw->m[0].timing, furi_hal_flash_clock, FURI_HAL_FLASH_CLOCK_BITS);
        hw_clear_bits(&qmi_hw->direct_csr, QMI_DIRECT_CSR_EN_BITS);
    }
    restore_interrupts(interrupts);
}

void furi_hal_flash_set_clock(uint8_t divider, uint8_t rx_delay) {
    furi_check(divider > 0);
    furi_check(rx_delay <= (QMI_M0_TIMING_RXDELAY_BITS >> QMI_M0_TIMING_RXDELAY_LSB));
    furi_hal_flash_clock_write(true, ((uint32_t)divider << QMI_M0_TIMING_CLKDIV_LSB) | ((uint32_t)rx_delay << QMI_M0_TIMING_RXDELAY_LSB));
}

void furi_hal_flash_get_clock(uint8_t* divider, uint8_t* rx_delay) {
    furi_check(divider);
    furi_check(rx_delay);
    const uint32_t timing = qmi_hw->m[0].timing;
    *divider = (timing & QMI_M0_TIMING_CLKDIV_BITS) >> QMI_M0_TIMING_CLKDIV_LSB;
    *rx_delay = (timing & QMI_M0_TIMING_RXDELAY_BITS) >> QMI_M0_TIMING_RXDELAY_LSB;
}

void furi_hal_flash_restore_clock(void) {
    furi_hal_flash_clock_write(false, 0);
}

void furi_hal_flash_erase_sector(size_t address) {
    FURI_CRITICAL_ENTER();
    flash_range_erase(address, FLASH_SECTOR_SIZE);
    furi_hal_flash_restore_clock();
    FURI_CRITICAL_EXIT();
}

bool furi_hal_flash_write(size_t address, const void* data, size_t size) {
    furi_check(data);
    furi_check(size % FLASH_PAGE_SIZE == 0);
    FURI_CRITICAL_ENTER();
    flash_range_program(address, data, size);
    furi_hal_flash_restore_clock();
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
