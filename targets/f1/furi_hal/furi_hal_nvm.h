/**
 * @file furi_hal_nvm.h
 * NVM HAL API: settings in a key-value store on the flash Data partition
 */
#pragma once

#include <furi.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    FuriHalNvmStorageOK,
    FuriHalNvmStorageItemNotFound,
    FuriHalNvmStorageError,
} FuriHalNvmStorage;

typedef enum {
    FuriHalRtcBootModeDummy, //Just to get it to compile
} FuriHalNvmBootMode;

/** Get RTC boot mode
 *
 * @return     The RTC boot mode.
 */
FuriHalNvmBootMode furi_hal_nvm_get_boot_mode(void);

/** Store fault data
 *
 * @return     The fault data.
 */
void furi_hal_nvm_set_fault_data(uint32_t value);

/** Initialize NVM storage
 *
 */
void furi_hal_nvm_init(void);

/** Deinitialize NVM storage
 *
 */
void furi_hal_nvm_deinit(void);

/** Wipe NVM storage
 *
 */
void furi_hal_nvm_wipe(void);

/** List all keys in NVM storage
 *
 * @param callback  The callback function to call for each key
 * @param context   The context to pass to the callback function
 */
FuriHalNvmStorage furi_hal_nvm_list_keys(bool (*callback)(const char* key, void* context), void* context);

/** Delete a key from NVM storage
 *
 * @param      key   The key
 * @return     Storage status
 */
FuriHalNvmStorage furi_hal_nvm_delete(const char* key);

/** Set a string value in NVM storage
 *
 * @param      key    The key
 * @param      value  The value
 * @return     Storage status
 */
FuriHalNvmStorage furi_hal_nvm_set_str(const char* key, FuriString* value);

/** Get a string value from NVM storage
 *
 * @param      key    The key
 * @param      value  The value
 * @return     Storage status
 */
FuriHalNvmStorage furi_hal_nvm_get_str(const char* key, FuriString* value);

/** Set a uint32_t value in NVM storage
 *
 * @param      key    The key
 * @param      value  The value
 * @return     Storage status
 */
FuriHalNvmStorage furi_hal_nvm_set_uint32(const char* key, uint32_t value);

/** Get a uint32_t value from NVM storage
 *
 * @param      key    The key
 * @param      value  The value
 * @return     Storage status: an error, with the value untouched, if the stored size differs
 */
FuriHalNvmStorage furi_hal_nvm_get_uint32(const char* key, uint32_t* value);

/** Set an int32_t value in NVM storage
 *
 * @param      key    The key
 * @param      value  The value
 * @return     Storage status
 */
FuriHalNvmStorage furi_hal_nvm_set_int32(const char* key, int32_t value);

/** Get an int32_t value from NVM storage
 *
 * @param      key    The key
 * @param      value  The value
 * @return     Storage status: an error, with the value untouched, if the stored size differs
 */
FuriHalNvmStorage furi_hal_nvm_get_int32(const char* key, int32_t* value);

/** Set a bool value in NVM storage
 *
 * @param      key    The key
 * @param      value  The value
 * @return     Storage status
 */
FuriHalNvmStorage furi_hal_nvm_set_bool(const char* key, bool value);

/** Get a bool value from NVM storage
 *
 * @param      key    The key
 * @param      value  The value
 * @return     Storage status: an error, with the value untouched, if the stored size differs
 */
FuriHalNvmStorage furi_hal_nvm_get_bool(const char* key, bool* value);

/** Set a struct in NVM storage
 *
 * @param      key    The key
 * @param      ptr    Pointer to the struct
 * @param      size   Size of the struct
 * @return     Storage status
 */
FuriHalNvmStorage furi_hal_nvm_set_struct(const char* key, const void* ptr, size_t size);

/** Get a struct from NVM storage
 *
 * @param      key    The key
 * @param      ptr    Pointer to the struct
 * @param      size   Size of the struct
 * @return     Storage status: an error, with the value untouched, if the stored size differs
 */
FuriHalNvmStorage furi_hal_nvm_get_struct(const char* key, void* ptr, size_t size);

/** Get the end of the store's log, where the next record goes. For tests.
 *
 * @return     Offset of the log end in its bank
 */
uint32_t furi_hal_nvm_get_log_end(void);

#ifdef __cplusplus
}
#endif
