#include <furi_hal_nvm.h>
#include <kvstore.h>
#include <kvstore_logkvs.h>
#include <furi_hal_nvm_storage.h>

#define TAG "FuriHalNvm"

#define FURI_HAL_NVM_MAX_KEY_SIZE    256
#define FURI_HAL_NVM_MAX_STR_SIZE    256
// Values this long or longer are written without comparing to the stored one
#define FURI_HAL_NVM_SAME_CHECK_SIZE 64

static blockdevice_t* storage_bd = NULL;
// Bumped by a wipe: iterators of the old store must not touch the new one
static uint32_t store_generation = 0;

static kvs_t* furi_hal_nvm_create_store(void) {
    kvs_t* kvs = kvs_logkvs_create(storage_bd);
    if(!kvs) {
        // Data the store cannot read would stop every boot here: start empty
        FURI_LOG_E(TAG, "Failed to initialize Key-Value Store, wiping NVM");
        furi_hal_nvm_storage_wipe(storage_bd);
        kvs = kvs_logkvs_create(storage_bd);
    }
    furi_check(kvs);
    return kvs;
}

void furi_hal_nvm_wipe(void) {
    FURI_CRITICAL_ENTER();
    // The store indexes the records being erased. Free it first: it flushes its write cache.
    kvs_logkvs_free(kvs_global_instance());
    furi_hal_nvm_storage_wipe(storage_bd);
    kvs_assign(furi_hal_nvm_create_store());
    store_generation++;
    FURI_CRITICAL_EXIT();
}

FuriHalNvmBootMode furi_hal_nvm_get_boot_mode(void) {
    return FuriHalRtcBootModeDummy;
}

void furi_hal_nvm_set_fault_data(uint32_t value) {
    UNUSED(value);
    /* This function does nothing */
}

void furi_hal_nvm_init(void) {
    // Initialize Key-Value Store
    storage_bd = furi_hal_nvm_storage_init();

    FURI_LOG_I(TAG, "Create a Log structured Key-Value Store that uses a block device");
    kvs_assign(furi_hal_nvm_create_store());
}

void furi_hal_nvm_deinit(void) {
    // Deinitialize Key-Value Store
    FURI_CRITICAL_ENTER();
    kvs_t* kvs = kvs_global_instance();
    if(kvs) {
        kvs_logkvs_free(kvs);
        kvs_assign(NULL);
    }
    FURI_CRITICAL_EXIT();

    furi_hal_nvm_storage_deinit(storage_bd);
    storage_bd = NULL;
}

static FuriHalNvmStorage furi_hal_nvm_check_error(const char* key, int rc) {
    furi_check(rc != -1); //non-initialized KVS
    if(rc == KVSTORE_SUCCESS) {
        return FuriHalNvmStorageOK;
    } else if(rc == KVSTORE_ERROR_ITEM_NOT_FOUND) {
        FURI_LOG_E(TAG, "Key = \"%s\", %s", key ? key : "(null)", kvs_strerror(rc));
        return FuriHalNvmStorageItemNotFound;
    } else {
        FURI_LOG_E(TAG, "Key = \"%s\", %s", key ? key : "(null)", kvs_strerror(rc));
        return FuriHalNvmStorageError;
    }
}

int kvs_get_safe(const char* key, void* value, size_t buffer_size, size_t* value_size) {
    FURI_CRITICAL_ENTER();
    int rc = kvs_get(key, value, buffer_size, value_size);
    FURI_CRITICAL_EXIT();
    return rc;
}

// Fails with KVSTORE_ERROR_INVALID_SIZE, leaving value untouched, unless the stored value is exactly size bytes
static int furi_hal_nvm_get_exact(const char* key, void* value, size_t size) {
    // One byte more than the value, so a longer stored value is caught
    uint8_t* buffer = malloc(size + 1);
    size_t stored_size = 0;
    int rc = kvs_get_safe(key, buffer, size + 1, &stored_size);
    if(rc == KVSTORE_SUCCESS) {
        if(stored_size == size) {
            memcpy(value, buffer, size);
        } else {
            rc = KVSTORE_ERROR_INVALID_SIZE;
        }
    }
    free(buffer);
    return rc;
}

int kvs_get_str_safe(const char* key, char* value, size_t buffer_size) {
    FURI_CRITICAL_ENTER();
    int rc = kvs_get_str(key, value, buffer_size);
    FURI_CRITICAL_EXIT();
    return rc;
}

int kvs_set_safe(const char* key, const void* value, size_t size) {
    // Every write wears the flash and brings garbage collection closer: skip one that changes nothing
    uint8_t stored[FURI_HAL_NVM_SAME_CHECK_SIZE];
    size_t stored_size = 0;
    int rc = KVSTORE_ERROR_ITEM_NOT_FOUND;

    FURI_CRITICAL_ENTER();
    if(size < sizeof(stored)) {
        // One byte more than the value, so a longer stored value does not compare equal
        rc = kvs_get(key, stored, size + 1, &stored_size);
    }
    if(rc != KVSTORE_SUCCESS || stored_size != size || memcmp(stored, value, size) != 0) {
        rc = kvs_set(key, value, size);
    }
    FURI_CRITICAL_EXIT();
    return rc;
}

int kvs_delete_safe(const char* key) {
    FURI_CRITICAL_ENTER();
    int rc = kvs_delete(key);
    FURI_CRITICAL_EXIT();
    return rc;
}

static void furi_hal_nvm_find_close(kvs_find_t* ctx, uint32_t generation) {
    FURI_CRITICAL_ENTER();
    // After a wipe the iterator's slot number belongs to the new store
    if(generation == store_generation) {
        kvs_find_close(ctx);
    }
    FURI_CRITICAL_EXIT();
}

FuriHalNvmStorage furi_hal_nvm_list_keys(bool (*callback)(const char* key, void* context), void* context) {
    furi_check(callback);

    FURI_CRITICAL_ENTER();
    const uint32_t generation = store_generation;
    kvs_find_t ctx;
    int rc = kvs_find(NULL, &ctx);
    FURI_CRITICAL_EXIT();

    if(rc != KVSTORE_SUCCESS) {
        return furi_hal_nvm_check_error(NULL, rc);
    }

    char* key = malloc(FURI_HAL_NVM_MAX_KEY_SIZE);
    while(1) {
        FURI_CRITICAL_ENTER();
        // A wipe freed the store this iterator belongs to
        int rc = generation == store_generation ? kvs_find_next(&ctx, key, FURI_HAL_NVM_MAX_KEY_SIZE) : KVSTORE_ERROR_ITEM_NOT_FOUND;
        FURI_CRITICAL_EXIT();

        if(rc != KVSTORE_SUCCESS) {
            break;
        }
        if(!callback(key, context)) {
            break;
        }
    }
    furi_hal_nvm_find_close(&ctx, generation);
    free(key);
    return FuriHalNvmStorageOK;
}

FuriHalNvmStorage furi_hal_nvm_delete(const char* key) {
    furi_check(key);
    int rc = kvs_delete_safe(key);
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_set_str(const char* key, FuriString* value) {
    furi_check(key);
    furi_check(value);
    int rc = kvs_set_safe(key, furi_string_get_cstr(value), furi_string_size(value) + 1);
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_get_str(const char* key, FuriString* value) {
    furi_check(key);
    furi_check(value);
    // kvs_get_str terminates at buffer[buffer_size]
    char* buffer = malloc(FURI_HAL_NVM_MAX_STR_SIZE + 1);
    int rc = kvs_get_str_safe(key, buffer, FURI_HAL_NVM_MAX_STR_SIZE);
    if(rc == KVSTORE_SUCCESS) {
        furi_string_set_str(value, buffer);
    }
    free(buffer);
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_set_uint32(const char* key, uint32_t value) {
    furi_check(key);
    int rc = kvs_set_safe(key, &value, sizeof(value));
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_get_uint32(const char* key, uint32_t* value) {
    furi_check(key);
    furi_check(value);
    int rc = furi_hal_nvm_get_exact(key, value, sizeof(*value));
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_set_int32(const char* key, int32_t value) {
    furi_check(key);
    int rc = kvs_set_safe(key, &value, sizeof(value));
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_get_int32(const char* key, int32_t* value) {
    furi_check(key);
    furi_check(value);
    int rc = furi_hal_nvm_get_exact(key, value, sizeof(*value));
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_set_bool(const char* key, bool value) {
    furi_check(key);
    int rc = kvs_set_safe(key, &value, sizeof(value));
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_get_bool(const char* key, bool* value) {
    furi_check(key);
    furi_check(value);
    int rc = furi_hal_nvm_get_exact(key, value, sizeof(*value));
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_set_struct(const char* key, const void* ptr, size_t size) {
    furi_check(key);
    furi_check(ptr);
    int rc = kvs_set_safe(key, ptr, size);
    return furi_hal_nvm_check_error(key, rc);
}

FuriHalNvmStorage furi_hal_nvm_get_struct(const char* key, void* ptr, size_t size) {
    furi_check(key);
    furi_check(ptr);
    int rc = furi_hal_nvm_get_exact(key, ptr, size);
    return furi_hal_nvm_check_error(key, rc);
}

uint32_t furi_hal_nvm_get_log_end(void) {
    FURI_CRITICAL_ENTER();
    kvs_logkvs_context_t* context = kvs_global_instance()->context;
    uint32_t end = context->free_space_offset;
    FURI_CRITICAL_EXIT();
    return end;
}
