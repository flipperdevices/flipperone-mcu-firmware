/** @file
 * MCU firmware updater: Linux writes a new image over I2C into the other slot,
 * which is then booted to try it; the user can roll back to the previous one.
 */
#pragma once

#include <furi.h>
#include <furi_hal_flash.h>

#define RECORD_UPDATER "updater"

/** Updater block size in bytes; must match I2C_UPDATER_BLOCK_SIZE in i2c_registers_map.h. */
#define UPDATER_BLOCK_SIZE (256)

/**
 * @brief Updater state.
 *
 * Keep in sync with the Linux updater code.
 */
typedef enum {
    UpdaterStateIdle = 0,
    UpdaterStateRunning,
    UpdaterStateBusy,
    UpdaterStateDone,
    UpdaterStateError,
} UpdaterState;

/**
 * @brief Updater error codes.
 *
 * Keep in sync with the Linux updater code.
 */
typedef enum {
    UpdaterErrorNone = 0,
    UpdaterErrorNotStarted,
    UpdaterErrorSizeError,
    UpdaterErrorBlockCrcError,
    UpdaterErrorBlockIndexError,
    UpdaterErrorFwCrcError,
    UpdaterErrorFwVersionError,
    UpdaterErrorProtocolError, /**< I2C queue overflow or out-of-order data write */
    UpdaterErrorFwWriteError,
    UpdaterErrorFwInvalidateError,
    UpdaterErrorFwParamsError,
} UpdaterError;

/**
 * @brief Updater commands.
 *
 * Keep in sync with the Linux updater code.
 */
typedef enum {
    UpdaterCommandNone = 0,
    UpdaterCommandStart,
    UpdaterCommandAbort,
} UpdaterCommand;

/**
 * @brief How this boot relates to an update. Wire values of the boot type
 *        byte in the boot status register.
 */
typedef enum {
    UpdaterBootTypeNormal = 0, /**< Not after an update */
    UpdaterBootTypeFlashUpdate = 1, /**< Switched to a new image, bought at startup */
    UpdaterBootTypeReverted = 2, /**< A new image failed before its buy: the old one runs */
} UpdaterBootType;

/** Where writes to the updater registers come from. */
typedef enum {
    UpdaterSideNone = 0,
    UpdaterSideI2c, /**< The I2C bus */
    UpdaterSideLocal, /**< i2c_registers_write(): a host on another interface */
} UpdaterSide;

/** Updater instance. */
typedef struct Updater Updater;

/**
 * @brief Compute the updater CRC-16 over a buffer.
 *
 * @param buf Buffer to hash.
 * @param len Buffer length in bytes.
 * @param crc_init Initial CRC value; 0x0000 for a fresh calculation, or a
 *                 previous result to chain multiple buffers.
 * @return CRC-16 value.
 */
uint16_t updater_crc16(const uint8_t* buf, size_t len, uint16_t crc_init);

/**
 * Whether the updater takes a write of this side now, rather than ignores it.
 *
 * An update belongs to the side that started it, until the state is Idle
 * again. The other side's writes are ignored, but for an abort once the owner
 * is gone: no write of its own and no change of the state for 30 seconds.
 *
 * @param[in] command The command written, UpdaterCommandNone for other registers.
 */
bool updater_accepts(Updater* updater, UpdaterSide side, UpdaterCommand command);

/**
 * @brief Whether the last update staged an image that can be booted.
 *
 * @param updater Updater instance.
 * @param[in] side Who asks: the image belongs to the side that wrote it.
 * @return true if updater_activate() would switch to it.
 */
bool updater_has_staged_image(Updater* updater, UpdaterSide side);

/**
 * @brief Boot the image the last update staged, as a flash-update boot.
 *
 * Returns only when this side has nothing staged, or the slot holds no valid image.
 * Does not log: the USB thread, which must not, calls it too.
 *
 * @param updater Updater instance.
 */
void updater_activate(Updater* updater, UpdaterSide side);

/** Whether the other slot holds a bought image no update rewrote in this boot */
bool updater_can_rollback(Updater* updater);

/** Invalidates the running image and resets the MCU into the other one,
 * checked again in the updater thread. Returns only when refused or failed. */
bool updater_rollback(Updater* updater);

/**
 * @brief How this boot relates to an update.
 *
 * @param updater Updater instance.
 * @return Boot type.
 */
UpdaterBootType updater_get_boot_type(Updater* updater);
