/**
 * @file furi_hal_images.h
 * 
 * Management of firmware images
 */

#pragma once

#include <furi.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Reboot into a freshly updated partition (flash-update boot).
 *
 * The bootrom boots the partition at @p partition_storage_offset regardless
 * of its version; the TBYB-flagged image commits itself by buying.
 */
void furi_hal_images_reboot_to_partition(uint32_t partition_storage_offset);

void furi_hal_images_enter_bootsel(void);

#ifdef __cplusplus
}
#endif
