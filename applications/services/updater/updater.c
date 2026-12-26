#include "updater.h"
#include <furi_hal_flash.h>
#include <hardware/flash.h>
#include <pico/bootrom.h>
#include <boot/bootrom_constants.h>
#include <hardware/structs/watchdog.h>
#include <hardware/structs/powman.h>
#include <furi_hal_power.h>
#include <api_lock.h>
#include <i2c_intercom/i2c_registers.h>
#include <i2c_intercom/i2c_registers_map.h>

#define TAG "Updater"

#define UPDATER_BLOCKS_PER_SECTOR (FLASH_SECTOR_SIZE / UPDATER_BLOCK_SIZE)
#define UPDATER_MIN_BLOCKS        (4 * UPDATER_BLOCKS_PER_SECTOR)

// ISR-reported protocol errors, promoted to UpdaterStateError by the event loop
#define UPDATER_ISR_ERROR_QUEUE_FULL   (1 << 0)
#define UPDATER_ISR_ERROR_OUT_OF_ORDER (1 << 1)

#define UPDATER_CUSTOM_EVENT_ERROR (1 << 0)

// Without a sign of life from the owner of an update, the other side may abort it
#define UPDATER_OWNER_TIMEOUT_MS (30000)

// Switch-in-progress marker: set before a flash-update boot, cleared by the
// image that boots next. POWMAN scratch survives every reset but power-on.
#define UPDATER_SWITCH_MARKER       (powman_hw->scratch[0])
#define UPDATER_SWITCH_MARKER_MAGIC (0x5317C4ED)

// "255.255.255-rc254" and the terminator
#define FW_VERSION_TEXT_SIZE 18

typedef struct {
    uint16_t crc;
    uint16_t blocks;
    bool crc_set;
    bool size_set;
} UpdateParams;

typedef struct {
    union {
        struct {
            uint8_t data[UPDATER_BLOCK_SIZE];
            uint16_t block_idx;
            uint16_t block_crc;
        };
        uint8_t raw[UPDATER_BLOCK_SIZE + 4];
    };
    size_t offset;
} UpdaterI2cRx;

struct Updater {
    FuriEventLoop* event_loop;
    FuriMessageQueue* message_queue;
    UpdaterState state;

    UpdateParams update_params;
    uint16_t current_block;

    FlashPartitionId active_partition;
    FuriHalFwVersion current_version;

    size_t inactive_partition_address;
    size_t inactive_partition_size;
    uint8_t first_sector_buf[FLASH_SECTOR_SIZE];

    // The side whose update this is, None while Idle. Written by the updater thread.
    volatile UpdaterSide owner;
    volatile uint32_t owner_alive_at;

    // Set by the I2C ISR callbacks, read and cleared by the event loop thread
    volatile uint32_t isr_error;
    bool update_supported;

    // Inactive slot holding a complete, verified image, 0 for none. Written
    // by the updater thread, read by updater_activate() from the host's.
    volatile size_t staged_base;

    // Erased by an update in this boot: the previous image is gone
    volatile bool other_slot_rewritten;

    UpdaterBootType boot_type;

    UpdaterI2cRx i2c_rx;
};
static_assert(sizeof(((struct Updater*)0)->i2c_rx.raw) == (sizeof(((struct Updater*)0)->i2c_rx.data) + 4));

typedef struct {
    enum {
        UpdaterMessageSetCrc,
        UpdaterMessageSetSize,
        UpdaterMessageStartUpdate,
        UpdaterMessageAbortUpdate,
        UpdaterMessageWriteBlockStart,
        UpdaterMessageWriteBlockDone,
        UpdaterMessageRollback,
    } type;
    UpdaterSide side; // of Start and Abort
    union {
        struct {
            FuriApiLock lock;
            bool* result;
        } rollback;
        uint16_t fw_crc;
        uint16_t fw_blocks;
        struct {
            uint16_t block_idx;
            uint16_t block_crc;
            uint8_t data[UPDATER_BLOCK_SIZE];
        } block;
    };
} UpdaterMessage;

bool updater_accepts(Updater* updater, UpdaterSide side, UpdaterCommand command) {
    furi_check(updater);
    const UpdaterSide owner = updater->owner;
    if(owner == UpdaterSideNone || owner == side) {
        return true;
    }
    return command == UpdaterCommandAbort && updater->state != UpdaterStateBusy &&
           furi_get_tick() - updater->owner_alive_at >= furi_ms_to_ticks(UPDATER_OWNER_TIMEOUT_MS);
}

// For the write callbacks. A write of the owner counts as a sign of life.
static UpdaterSide updater_write_side(Updater* updater) {
    const UpdaterSide side = i2c_registers_write_is_local() ? UpdaterSideLocal : UpdaterSideI2c;
    if(updater->owner == side) {
        updater->owner_alive_at = furi_get_tick();
    }
    return side;
}

// ISR queue put: overflow records an error instead of crashing
static void __isr __not_in_flash_func(updater_message_queue_put_from_isr)(Updater* updater, const UpdaterMessage* msg) {
    if(furi_message_queue_put(updater->message_queue, msg, 0) == FuriStatusOk) {
        return;
    }

    updater->isr_error |= UPDATER_ISR_ERROR_QUEUE_FULL;
    furi_event_loop_set_custom_event(updater->event_loop, UPDATER_CUSTOM_EVENT_ERROR);
}

// I2C write callbacks, called from interrupt context
static void __isr __not_in_flash_func(updater_on_i2c_crc_reg_write)(void* context, uint16_t address, uint16_t value) {
    UNUSED(address);
    Updater* updater = context;
    furi_check(updater);
    if(!updater_accepts(updater, updater_write_side(updater), UpdaterCommandNone)) {
        return;
    }

    const UpdaterMessage msg = {
        .type = UpdaterMessageSetCrc,
        .fw_crc = value,
    };
    updater_message_queue_put_from_isr(updater, &msg);
}

static void __isr __not_in_flash_func(updater_on_i2c_blocks_reg_write)(void* context, uint16_t address, uint16_t value) {
    UNUSED(address);
    Updater* updater = context;
    furi_check(updater);
    if(!updater_accepts(updater, updater_write_side(updater), UpdaterCommandNone)) {
        return;
    }

    const UpdaterMessage msg = {
        .type = UpdaterMessageSetSize,
        .fw_blocks = value,
    };
    updater_message_queue_put_from_isr(updater, &msg);
}

static void __isr __not_in_flash_func(updater_on_i2c_command_reg_write)(void* context, uint16_t address, uint16_t value) {
    UNUSED(address);
    Updater* updater = context;
    furi_check(updater);

    // Only exact command values are meaningful (guards against bus mis-sync)
    if(value != UpdaterCommandStart && value != UpdaterCommandAbort) {
        return;
    }
    const UpdaterSide side = updater_write_side(updater);
    if(!updater_accepts(updater, side, value)) {
        return;
    }

    const UpdaterMessage msg = {
        .type = (value == UpdaterCommandStart) ? UpdaterMessageStartUpdate : UpdaterMessageAbortUpdate,
        .side = side,
    };
    updater_message_queue_put_from_isr(updater, &msg);
}

// Gets each host write transaction to the data region whole: normally one
// complete frame, but a frame split over several transactions is assembled.
static bool __isr __not_in_flash_func(updater_on_i2c_data_write)(void* context, uint16_t offset, const uint8_t* data, size_t length) {
    Updater* updater = context;
    furi_check(updater);

    if((size_t)offset + length > sizeof(updater->i2c_rx.raw)) {
        return false;
    }
    if(!updater_accepts(updater, updater_write_side(updater), UpdaterCommandNone)) {
        return false;
    }

    if(offset == 0) {
        // New frame: announce it only once complete, so a truncated frame
        // cannot wedge the updater in BUSY.
        memset(updater->i2c_rx.raw, 0, sizeof(updater->i2c_rx.raw));
        updater->i2c_rx.offset = 0;
    }

    if(offset != updater->i2c_rx.offset) {
        // Out-of-order: record the error and drop the rest of the block
        updater->isr_error |= UPDATER_ISR_ERROR_OUT_OF_ORDER;
        furi_event_loop_set_custom_event(updater->event_loop, UPDATER_CUSTOM_EVENT_ERROR);
        updater->i2c_rx.offset = 0;
        return true;
    }

    memcpy(&updater->i2c_rx.raw[offset], data, length);
    updater->i2c_rx.offset += length;

    if(updater->i2c_rx.offset == sizeof(updater->i2c_rx.raw)) {
        const UpdaterMessage msg_start = {
            .type = UpdaterMessageWriteBlockStart,
        };
        updater_message_queue_put_from_isr(updater, &msg_start);

        UpdaterMessage msg = {
            .type = UpdaterMessageWriteBlockDone,
            .block.block_idx = updater->i2c_rx.block_idx,
            .block.block_crc = updater->i2c_rx.block_crc,
        };
        memcpy(msg.block.data, updater->i2c_rx.data, sizeof(msg.block.data));
        updater_message_queue_put_from_isr(updater, &msg);
    }

    return true;
}

// A stale staged image would flash-update-boot a half-written slot.
static void updater_unstage(Updater* updater) {
    updater->staged_base = 0;
}

static void updater_state_change(Updater* updater, UpdaterState new_state, UpdaterError error) {
    furi_check(updater);
    if(updater->state != new_state) {
        updater->state = new_state;
        updater->owner_alive_at = furi_get_tick();
        if(new_state == UpdaterStateError) {
            updater_unstage(updater);
        }
        uint16_t status = ((new_state == UpdaterStateError ? error : UpdaterErrorNone) << 8) | new_state;
        with_i2c_register({ i2c_register_update(I2C_UPDATER_STATUS_REG_ADDRESS, status, 0xFFFF); });
    }
}

static uint16_t fw_version_register(const FuriHalFwVersion* version) {
    return ((uint16_t)version->major << 8) | version->minor;
}

static uint16_t fw_patch_register(const FuriHalFwVersion* version) {
    return ((uint16_t)version->patch << 8) | version->stage;
}

// The bootrom's order: both halves of the version item as one number.
static bool fw_version_less(const FuriHalFwVersion* a, const FuriHalFwVersion* b) {
    uint32_t a_word = ((uint32_t)fw_version_register(a) << 16) | fw_patch_register(a);
    uint32_t b_word = ((uint32_t)fw_version_register(b) << 16) | fw_patch_register(b);
    return a_word < b_word;
}

static void fw_version_format(const FuriHalFwVersion* version, char* out, size_t size) {
    if(version->stage == 0) {
        snprintf(out, size, "untagged");
    } else if(version->stage == FURI_HAL_FW_VERSION_STAGE_RELEASE) {
        snprintf(out, size, "%u.%u.%u", version->major, version->minor, version->patch);
    } else {
        snprintf(out, size, "%u.%u.%u-rc%u", version->major, version->minor, version->patch, version->stage);
    }
}

static void updater_finalize_update(Updater* updater) {
    FuriHalFwVersion new_version;
    bool success = furi_hal_flash_get_image_version(updater->first_sector_buf, &new_version);
    if(!success) {
        FURI_LOG_E(TAG, "Update image missing version information");
        updater_state_change(updater, UpdaterStateError, UpdaterErrorFwVersionError);
        return;
    }

    // Log-only: the flash-update boot ignores the version, and the bootrom's explicit buy
    // erases the other slot if it would outrank the new image.
    bool do_downgrade = fw_version_less(&new_version, &updater->current_version);
    char current_text[FW_VERSION_TEXT_SIZE];
    char new_text[FW_VERSION_TEXT_SIZE];
    fw_version_format(&updater->current_version, current_text, sizeof(current_text));
    fw_version_format(&new_version, new_text, sizeof(new_text));
    FURI_LOG_I(TAG, "ver: %s -> %s, downgrade: %s", current_text, new_text, do_downgrade ? "YES" : "no");

    // Program page by page to keep IRQ-masked windows short
    for(size_t offset = 0; offset < FLASH_SECTOR_SIZE; offset += FLASH_PAGE_SIZE) {
        if(!furi_hal_flash_write(updater->inactive_partition_address + offset, updater->first_sector_buf + offset, FLASH_PAGE_SIZE)) {
            updater_state_change(updater, UpdaterStateError, UpdaterErrorFwWriteError);
            return;
        }
        furi_thread_yield();
    }

    // The bootrom handles invalidation on the flash-update boot; erasing here
    // would leave it nothing to boot.

    // Stage before DONE: the host arms the switch once it sees DONE.
    updater->staged_base = updater->inactive_partition_address;
    FURI_LOG_I(TAG, "Image staged at 0x%08lX", (unsigned long)updater->staged_base);

    with_i2c_register({
        i2c_register_update(I2C_UPDATER_LAST_WRITTEN_VERSION_REG_ADDRESS, fw_version_register(&new_version), 0xFFFF);
        i2c_register_update(I2C_UPDATER_LAST_WRITTEN_PATCH_REG_ADDRESS, fw_patch_register(&new_version), 0xFFFF);
    });
    updater_state_change(updater, UpdaterStateDone, UpdaterErrorNone);
    FURI_LOG_I(TAG, "Done");
}

static void updater_process_block(Updater* updater, const UpdaterMessage* msg) {
    furi_check(updater);
    furi_check(msg);

    uint16_t crc_check = updater_crc16(msg->block.data, sizeof(msg->block.data), 0x0000);
    FURI_LOG_D(TAG, "block %u/%u", msg->block.block_idx, updater->update_params.blocks);

    if(crc_check != msg->block.block_crc) {
        FURI_LOG_E(TAG, "Block %u CRC mismatch: expected %04X, got %04X", msg->block.block_idx, msg->block.block_crc, crc_check);
        updater_state_change(updater, UpdaterStateError, UpdaterErrorBlockCrcError);
        return;
    }

    if((msg->block.block_idx >= updater->update_params.blocks) || (msg->block.block_idx != updater->current_block)) {
        FURI_LOG_E(TAG, "Block %u out of order: expected %u", msg->block.block_idx, updater->current_block);
        updater_state_change(updater, UpdaterStateError, UpdaterErrorBlockIndexError);
        return;
    }

    if(msg->block.block_idx < UPDATER_BLOCKS_PER_SECTOR) {
        memcpy(updater->first_sector_buf + (msg->block.block_idx * UPDATER_BLOCK_SIZE), msg->block.data, UPDATER_BLOCK_SIZE);
    } else if(!furi_hal_flash_write(updater->inactive_partition_address + (msg->block.block_idx * UPDATER_BLOCK_SIZE), msg->block.data, UPDATER_BLOCK_SIZE)) {
        updater_state_change(updater, UpdaterStateError, UpdaterErrorFwWriteError);
        return;
    }

    updater->current_block++;

    if(updater->current_block == updater->update_params.blocks) {
        const uint8_t* flash_ptr = furi_hal_flash_get_read_ptr(updater->inactive_partition_address);
        uint16_t crc_final = updater_crc16(updater->first_sector_buf, FLASH_SECTOR_SIZE, 0x0000);
        crc_final = updater_crc16(flash_ptr + FLASH_SECTOR_SIZE, updater->update_params.blocks * UPDATER_BLOCK_SIZE - FLASH_SECTOR_SIZE, crc_final);
        if(crc_final != updater->update_params.crc) {
            FURI_LOG_E(TAG, "Image CRC mismatch: expected %04X, got %04X", updater->update_params.crc, crc_final);
            updater_state_change(updater, UpdaterStateError, UpdaterErrorFwCrcError);
            return;
        }

        updater_finalize_update(updater);

        furi_hal_flash_flush_cache();
    }
}

static uint32_t updater_isr_error_get_and_clear(Updater* updater) {
    FURI_CRITICAL_ENTER();
    uint32_t error = updater->isr_error;
    updater->isr_error = 0;
    FURI_CRITICAL_EXIT();
    return error;
}

static bool updater_promote_isr_error(Updater* updater) {
    if(!updater_isr_error_get_and_clear(updater)) {
        return false;
    }

    FURI_LOG_E(TAG, "I2C protocol error");
    updater->update_params.crc_set = false;
    updater->update_params.size_set = false;
    updater->update_params.blocks = 0;
    updater_state_change(updater, UpdaterStateError, UpdaterErrorProtocolError);
    return true;
}

static void updater_custom_event_callback(uint32_t events, void* context) {
    UNUSED(events);
    Updater* updater = context;
    furi_check(updater);

    updater_promote_isr_error(updater);
}

static void updater_handle_message(Updater* updater, const UpdaterMessage* msg);

// XIP stalls and IRQs are masked for each sector erase
static bool updater_erase_inactive_partition(Updater* updater) {
    FURI_LOG_I(TAG, "Erase start");
    for(size_t i = 0; i < updater->update_params.blocks; i += UPDATER_BLOCKS_PER_SECTOR) {
        // Serve pending messages so Abort interrupts the erase
        UpdaterMessage msg;
        while(furi_message_queue_get(updater->message_queue, &msg, 0) == FuriStatusOk) {
            if(msg.type == UpdaterMessageWriteBlockStart || msg.type == UpdaterMessageWriteBlockDone) {
                continue; // Reject block data until the erase finishes
            }
            updater_handle_message(updater, &msg);
            if(updater->state != UpdaterStateBusy) {
                FURI_LOG_I(TAG, "Erase interrupted");
                return false;
            }
        }
        furi_hal_flash_erase_sector(updater->inactive_partition_address + i * UPDATER_BLOCK_SIZE);
        furi_thread_yield();
    }
    FURI_LOG_I(TAG, "Erase done");
    return true;
}

static void updater_start_update(Updater* updater) {
    if(!updater->update_supported) {
        FURI_LOG_E(TAG, "Update not supported: inactive partition unavailable");
        updater_state_change(updater, UpdaterStateError, UpdaterErrorNotStarted);
        return;
    }
    if(!updater->update_params.crc_set || !updater->update_params.size_set) {
        FURI_LOG_E(TAG, "Start without CRC/blocks parameters");
        updater_state_change(updater, UpdaterStateError, UpdaterErrorFwParamsError);
        return;
    }
    if((updater->update_params.blocks < UPDATER_MIN_BLOCKS) || (updater->update_params.blocks * UPDATER_BLOCK_SIZE > updater->inactive_partition_size)) {
        updater_state_change(updater, UpdaterStateError, UpdaterErrorSizeError);
        return;
    }

    // A new update voids whatever the previous session armed.
    updater_unstage(updater);

    updater->other_slot_rewritten = true;
    updater_state_change(updater, UpdaterStateBusy, UpdaterErrorNone);
    updater->current_block = 0;
    if(updater_erase_inactive_partition(updater) && updater->state == UpdaterStateBusy) {
        updater_state_change(updater, UpdaterStateRunning, UpdaterErrorNone);
    }
}

static void updater_abort_update(Updater* updater) {
    updater_unstage(updater);
    updater->update_params.crc_set = false;
    updater->update_params.size_set = false;
    updater->update_params.blocks = 0;
    updater->owner = UpdaterSideNone;
    updater_state_change(updater, UpdaterStateIdle, UpdaterErrorNone);
}

static void updater_write_block_done(Updater* updater, const UpdaterMessage* msg) {
    // Running only after the write: the host's RUNNING poll throttles it
    updater_process_block(updater, msg);
    if(updater->state == UpdaterStateBusy) {
        updater_state_change(updater, UpdaterStateRunning, UpdaterErrorNone);
    }
}

// A normal boot starts only a bought image
static bool updater_rollback_allowed(Updater* updater) {
    if(!updater->update_supported || updater->other_slot_rewritten) {
        return false;
    }
    return furi_hal_flash_fw_partition_is_bought(updater->active_partition == FlashPartitionIdFwA ? FlashPartitionIdFwB : FlashPartitionIdFwA);
}

// In the updater thread, so no update starts between the check and the reset
static bool updater_rollback_impl(Updater* updater) {
    if(!updater_rollback_allowed(updater)) {
        FURI_LOG_W(TAG, "Rollback refused: no previous image");
        return false;
    }
    // The boot ROM then starts the other image
    if(!furi_hal_flash_fw_partition_invalidate(updater->active_partition)) {
        FURI_LOG_E(TAG, "Rollback: failed to invalidate the active image");
        return false;
    }
    FURI_LOG_I(TAG, "Rollback: resetting into the previous image");
    furi_hal_power_reset();
    return true;
}

static void updater_handle_message(Updater* updater, const UpdaterMessage* msg) {
    furi_check(updater);
    furi_check(msg);

    // Promote ISR errors first, but never drop Abort, the recovery path, nor
    // Rollback, whose caller waits
    if(updater_promote_isr_error(updater) && msg->type != UpdaterMessageAbortUpdate && msg->type != UpdaterMessageRollback) {
        return;
    }

    switch(msg->type) {
    case UpdaterMessageStartUpdate:
        if(updater->state == UpdaterStateIdle) {
            updater->owner_alive_at = furi_get_tick();
            updater->owner = msg->side;
            updater_start_update(updater);
        }
        break;
    case UpdaterMessageAbortUpdate:
        // Checked again: a start may have come before it
        if(updater->state != UpdaterStateIdle && updater_accepts(updater, msg->side, UpdaterCommandAbort)) {
            updater_abort_update(updater);
        }
        break;
    case UpdaterMessageWriteBlockStart:
        if(updater->state == UpdaterStateRunning) {
            updater_state_change(updater, UpdaterStateBusy, UpdaterErrorNone);
        }
        break;
    case UpdaterMessageWriteBlockDone:
        if(updater->state == UpdaterStateBusy) {
            updater_write_block_done(updater, msg);
        }
        break;
    case UpdaterMessageSetCrc:
        if(updater->state == UpdaterStateIdle) {
            updater->update_params.crc = msg->fw_crc;
            updater->update_params.crc_set = true;
        }
        break;
    case UpdaterMessageSetSize:
        if(updater->state == UpdaterStateIdle) {
            updater->update_params.blocks = msg->fw_blocks;
            updater->update_params.size_set = true;
        }
        break;
    case UpdaterMessageRollback:
        *msg->rollback.result = updater_rollback_impl(updater);
        api_lock_unlock(msg->rollback.lock);
        break;
    default:
        break;
    }
}

static void updater_message_callback(FuriEventLoopObject* object, void* context) {
    furi_check(context);
    Updater* instance = context;
    furi_check(object == instance->message_queue);

    UpdaterMessage msg;
    furi_check(furi_message_queue_get(instance->message_queue, &msg, FuriWaitForever) == FuriStatusOk);

    updater_handle_message(instance, &msg);
}

// A TBYB flash-update boot must buy before the bootrom's ~16.7s watchdog.
static void updater_commit_flash_update_boot(void) {
    static uint32_t explicit_buy_scratch[1024];
    if(rom_get_last_boot_type() != BOOT_TYPE_FLASH_UPDATE) {
        return;
    }

    FURI_LOG_I(TAG, "Flash-update boot: committing new image");
    // The buy rewrites flash: keep the core off the XIP window.
    FURI_CRITICAL_ENTER();
    int rc = rom_explicit_buy((uint8_t*)explicit_buy_scratch, sizeof(explicit_buy_scratch));
    if(rc != 0) {
        // A failed buy means the bootrom reverts this boot anyway.
        rc = rom_explicit_buy((uint8_t*)explicit_buy_scratch, sizeof(explicit_buy_scratch));
    }
    FURI_CRITICAL_EXIT();
    if(rc != 0) {
        // Keep the marker: the old image reports the revert.
        FURI_LOG_E(TAG, "rom_explicit_buy failed: %d, update will be reverted", rc);
    } else {
        UPDATER_SWITCH_MARKER = 0;
    }
}

// A try-before-you-buy image not bought in time is reverted by the bootrom's
// watchdog: the old image then boots normally, with the watchdog as the reset
// reason and the switch marker still set. The watchdog alone is not enough:
// the bootrom also leaves BOOTSEL through it.
static UpdaterBootType updater_detect_boot_type(void) {
    if(rom_get_last_boot_type() == BOOT_TYPE_FLASH_UPDATE) {
        return UpdaterBootTypeFlashUpdate;
    }
    bool switching = UPDATER_SWITCH_MARKER == UPDATER_SWITCH_MARKER_MAGIC;
    UPDATER_SWITCH_MARKER = 0;
    if(switching && (watchdog_hw->reason & WATCHDOG_REASON_TIMER_BITS)) {
        return UpdaterBootTypeReverted;
    }
    return UpdaterBootTypeNormal;
}

static uint16_t updater_boot_status(Updater* updater) {
    // Low byte: active partition letter; high byte: boot type
    uint8_t partition = 0;
    if(updater->active_partition == FlashPartitionIdFwA) {
        partition = 'A';
    } else if(updater->active_partition == FlashPartitionIdFwB) {
        partition = 'B';
    }
    return (uint16_t)((updater->boot_type << 8) | partition);
}

// The 0xF000 block; the updater keeps the values current.
static void updater_i2c_setup(Updater* updater) {
    i2c_registers_owner_begin(RECORD_UPDATER);
    i2c_register_add_readable(I2C_UPDATER_STATUS_REG_ADDRESS, UpdaterStateIdle);
    i2c_register_add_readable(I2C_UPDATER_FW_VERSION_REG_ADDRESS, fw_version_register(&updater->current_version));
    i2c_register_add_readable(I2C_UPDATER_FW_PATCH_REG_ADDRESS, fw_patch_register(&updater->current_version));
    i2c_register_add_readable(I2C_UPDATER_BOOT_STATUS_REG_ADDRESS, updater_boot_status(updater));
    i2c_register_add_readable(I2C_UPDATER_LAST_WRITTEN_VERSION_REG_ADDRESS, 0);
    i2c_register_add_readable(I2C_UPDATER_LAST_WRITTEN_PATCH_REG_ADDRESS, 0);
    i2c_register_add_writable(I2C_UPDATER_CMD_REG_ADDRESS, 0, updater_on_i2c_command_reg_write, updater);
    i2c_register_add_writable(I2C_UPDATER_NEW_FW_CRC_REG_ADDRESS, 0, updater_on_i2c_crc_reg_write, updater);
    i2c_register_add_writable(I2C_UPDATER_NEW_FW_BLOCKS_REG_ADDRESS, 0, updater_on_i2c_blocks_reg_write, updater);
    static_assert(
        I2C_UPDATER_BLOCK_SIZE == UPDATER_BLOCK_SIZE && I2C_UPDATER_DATA_LEN == UPDATER_BLOCK_SIZE + 4,
        "I2C updater data window must match the updater block layout");
    i2c_register_add_region(I2C_UPDATER_DATA_ADDRESS, I2C_UPDATER_DATA_LEN, NULL, updater_on_i2c_data_write, updater);
}

int32_t updater_srv(void* p) {
    UNUSED(p);

    updater_commit_flash_update_boot();

    Updater* instance = malloc(sizeof(Updater));
    instance->boot_type = updater_detect_boot_type();
    instance->event_loop = furi_event_loop_alloc();
    instance->message_queue = furi_message_queue_alloc(8, sizeof(UpdaterMessage));
    furi_event_loop_subscribe_message_queue(instance->event_loop, instance->message_queue, FuriEventLoopEventIn, updater_message_callback, instance);
    furi_event_loop_set_custom_event_callback(instance->event_loop, updater_custom_event_callback, instance);

    // Whatever the partitions, the record has to come: the I2C slave waits for it
    if(furi_hal_flash_get_active_fw_partition(&instance->active_partition)) {
        FlashPartitionId inactive_partition = instance->active_partition == FlashPartitionIdFwA ? FlashPartitionIdFwB : FlashPartitionIdFwA;
        instance->update_supported =
            furi_hal_flash_get_partition_info(inactive_partition, &instance->inactive_partition_address, &instance->inactive_partition_size);
        if(instance->update_supported) {
            instance->update_supported = instance->inactive_partition_address % FLASH_SECTOR_SIZE == 0;
        }
    }
    if(!instance->update_supported) {
        FURI_LOG_E(TAG, "Inactive partition unavailable, updates disabled");
    }

    // Old images have no VERSION item; default to version 0
    size_t active_part_base = 0;
    bool active_partition_ok = furi_hal_flash_get_partition_info(instance->active_partition, &active_part_base, NULL);
    if(active_partition_ok && furi_hal_flash_get_image_version(furi_hal_flash_get_read_ptr(active_part_base), &instance->current_version)) {
        char version_text[FW_VERSION_TEXT_SIZE];
        fw_version_format(&instance->current_version, version_text, sizeof(version_text));
        FURI_LOG_I(TAG, "Current FW slot: %c, version: %s", instance->active_partition == FlashPartitionIdFwA ? 'A' : 'B', version_text);
    } else {
        FURI_LOG_W(TAG, "Active image has no version information, assuming version 0");
        instance->current_version = (FuriHalFwVersion){0};
    }

    // Before the record: the slave starts once it exists
    updater_i2c_setup(instance);
    furi_record_create(RECORD_UPDATER, instance);

    furi_event_loop_run(instance->event_loop);

    return 0;
}

// A flash-update boot needs a valid image header in the target slot.
static bool updater_staged_image_valid(size_t base) {
    FuriHalFwVersion version;
    return base != 0 && furi_hal_flash_get_image_version(furi_hal_flash_get_read_ptr(base), &version);
}

bool updater_has_staged_image(Updater* updater, UpdaterSide side) {
    furi_check(updater);
    return updater->owner == side && updater_staged_image_valid(updater->staged_base);
}

void updater_activate(Updater* updater, UpdaterSide side) {
    furi_check(updater);
    size_t base = updater->staged_base;
    if(updater->owner != side || !updater_staged_image_valid(base)) {
        FURI_LOG_E(TAG, "No bootable staged image");
        return;
    }

    FURI_LOG_I(TAG, "Booting the staged image at 0x%08lX", (unsigned long)base);
    UPDATER_SWITCH_MARKER = UPDATER_SWITCH_MARKER_MAGIC;
    furi_hal_power_reboot_to_partition((uint32_t)base);
}

UpdaterBootType updater_get_boot_type(Updater* updater) {
    furi_check(updater);
    return updater->boot_type;
}

bool updater_can_rollback(Updater* updater) {
    furi_check(updater);
    return updater_rollback_allowed(updater);
}

bool updater_rollback(Updater* updater) {
    furi_check(updater);
    // An erasing update keeps the queue busy for long
    if(!updater_rollback_allowed(updater)) {
        return false;
    }
    bool result = false;
    const UpdaterMessage msg = {
        .type = UpdaterMessageRollback,
        .rollback = {.lock = api_lock_alloc_locked(), .result = &result},
    };
    furi_check(furi_message_queue_put(updater->message_queue, &msg, FuriWaitForever) == FuriStatusOk);
    api_lock_wait_unlock_and_free(msg.rollback.lock);
    return result;
}
