#include <furi_hal_otp_i.h>

#include <furi.h>
#include <pico/bootrom.h>
#include <hardware/structs/otp.h>
#include <hardware/regs/otp_data.h>

#define TAG "FuriHalOtp"

static FuriMutex* furi_hal_otp_mutex;

void furi_hal_otp_rows_init(void) {
    furi_hal_otp_mutex = furi_mutex_alloc(FuriMutexTypeRecursive);
}

void furi_hal_otp_acquire(void) {
    // Before the scheduler starts there is only one thread
    if(furi_kernel_is_running()) {
        furi_check(furi_mutex_acquire(furi_hal_otp_mutex, FuriWaitForever) == FuriStatusOk);
    }
}

void furi_hal_otp_release(void) {
    if(furi_kernel_is_running()) {
        furi_mutex_release(furi_hal_otp_mutex);
    }
}

// The bootrom takes its own OTP lock without waiting: every call goes through the mutex
static int furi_hal_otp_access(void* buf, uint32_t len, uint32_t flags) {
    otp_cmd_t cmd = {.flags = flags};
    furi_hal_otp_acquire();
    // The bootrom can fault if another thread writes flash during this call
    furi_kernel_lock();
    int rc = rom_func_otp_access(buf, len, cmd);
    furi_kernel_unlock();
    furi_hal_otp_release();
    return rc;
}

static bool furi_hal_otp_read_raw(uint16_t row, uint32_t* value) {
    int rc = furi_hal_otp_access(value, sizeof(*value), row);
    if(rc != BOOTROM_OK) {
        FURI_LOG_E(TAG, "Raw read of row 0x%04x failed: %d", row, rc);
        return false;
    }
    *value &= 0xFFFFFF;
    return true;
}

// The bootrom refuses a raw write that would clear a bit, so the row's bits are kept
static bool furi_hal_otp_write_raw(uint16_t row, uint32_t bits) {
    uint32_t have = 0;
    if(!furi_hal_otp_read_raw(row, &have)) {
        return false;
    }
    const uint32_t value = have | bits;
    if(value == have) {
        return true;
    }
    int rc = furi_hal_otp_access((void*)&value, sizeof(value), row | OTP_CMD_WRITE_BITS);
    if(rc != BOOTROM_OK) {
        FURI_LOG_E(TAG, "Raw write of row 0x%04x failed: %d", row, rc);
        return false;
    }
    return true;
}

bool furi_hal_otp_read_ecc(uint16_t row, void* data, size_t size) {
    int rc = furi_hal_otp_access(data, size, row | OTP_CMD_ECC_BITS);
    if(rc != BOOTROM_OK) {
        FURI_LOG_E(TAG, "ECC read from row 0x%04x failed: %d", row, rc);
        return false;
    }
    return true;
}

bool furi_hal_otp_read_copies(uint16_t row, uint32_t* value) {
    uint32_t a = 0, b = 0, c = 0;
    if(!furi_hal_otp_read_raw(row, &a) || !furi_hal_otp_read_raw(row + 1, &b) || !furi_hal_otp_read_raw(row + 2, &c)) {
        return false;
    }
    *value = (a & b) | (a & c) | (b & c);
    return true;
}

bool furi_hal_otp_write_copies(uint16_t row, uint32_t bits) {
    return furi_hal_otp_write_raw(row, bits) && furi_hal_otp_write_raw(row + 1, bits) && furi_hal_otp_write_raw(row + 2, bits);
}

// ECC rows

// The raw bits the bootrom writes for a value: 16 data bits and 6 parity bits.
// From pico-bootrom-rp2350 src/main/arm/varm_otp.c, s_otp_calculate_ecc (BSD-3-Clause).
static uint32_t furi_hal_otp_ecc(uint16_t value) {
    static const uint32_t parity[6] = {0x0AD5B, 0x0366D, 0x0C78E, 0x007F0, 0x0F800, 0x1FFFFF};
    uint32_t row = value;
    for(size_t i = 0; i < COUNT_OF(parity); i++) {
        row |= (uint32_t)__builtin_parity(row & parity[i]) << (16 + i);
    }
    return row;
}

// Bit repair by polarity: where a row's stray bits rule out the normal form, the
// bootrom writes the inverse with bits 23:22 set
#define FURI_HAL_OTP_ECC_INVERTED(raw) (0xC00000u | ((raw) ^ 0x3FFFFFu))

// Whether raw bits are the complete ECC form of some value, normal or inverted
static bool furi_hal_otp_ecc_complete(uint32_t raw) {
    if((raw & 0xC00000u) == 0xC00000u) {
        raw = (raw ^ 0x3FFFFFu) & 0x3FFFFFu;
    }
    return !(raw & 0xC00000u) && furi_hal_otp_ecc(raw & 0xFFFF) == raw;
}

typedef enum {
    FuriHalOtpRowDone, // Holds its value exactly
    FuriHalOtpRowToWrite, // Blank, or holds part of its value from a write cut short
    FuriHalOtpRowOther,
} FuriHalOtpRowState;

// Only the raw bits tell a write cut short from other data. A complete ECC row
// of another value counts as other data even when its bits are part of this value.
static bool furi_hal_otp_row_state(uint16_t row, uint16_t value, FuriHalOtpRowState* state) {
    uint32_t raw = 0;
    if(!furi_hal_otp_read_raw(row, &raw)) {
        return false;
    }
    const uint32_t ecc = furi_hal_otp_ecc(value);
    const uint32_t inverted = FURI_HAL_OTP_ECC_INVERTED(ecc);
    if(raw == ecc || raw == inverted) {
        *state = FuriHalOtpRowDone;
    } else if(raw && furi_hal_otp_ecc_complete(raw)) {
        *state = FuriHalOtpRowOther;
    } else if(!(raw & ~ecc) || !(raw & ~inverted)) {
        *state = FuriHalOtpRowToWrite;
    } else {
        *state = FuriHalOtpRowOther;
    }
    return true;
}

FuriHalOtpRows furi_hal_otp_rows_slice(FuriHalOtpRows rows, uint16_t first, uint16_t count) {
    furi_check(first + count <= rows.count);
    return (FuriHalOtpRows){.row = rows.row + first, .count = count, .values = rows.values + first};
}

FuriHalOtpScan furi_hal_otp_rows_scan(FuriHalOtpRows rows) {
    bool other = false;
    for(uint16_t i = 0; i < rows.count; i++) {
        FuriHalOtpRowState state;
        if(!furi_hal_otp_row_state(rows.row + i, rows.values[i], &state)) {
            return FuriHalOtpScanReadFailed;
        }
        other |= state == FuriHalOtpRowOther;
    }
    return other ? FuriHalOtpScanOther : FuriHalOtpScanFits;
}

FuriHalOtpMatch furi_hal_otp_rows_compare(FuriHalOtpRows rows) {
    for(uint16_t i = 0; i < rows.count; i++) {
        uint16_t value = 0;
        if(!furi_hal_otp_read_ecc(rows.row + i, &value, sizeof(value))) {
            return FuriHalOtpMatchReadFailed;
        }
        if(value != rows.values[i]) {
            return FuriHalOtpMatchNo;
        }
    }
    return FuriHalOtpMatchYes;
}

bool furi_hal_otp_rows_match(FuriHalOtpRows rows) {
    return furi_hal_otp_rows_compare(rows) == FuriHalOtpMatchYes;
}

bool furi_hal_otp_rows_write(FuriHalOtpRows rows) {
    // One row per call keeps each scheduler pause short
    for(uint16_t i = 0; i < rows.count; i++) {
        int rc = furi_hal_otp_access((void*)&rows.values[i], sizeof(uint16_t), (rows.row + i) | OTP_CMD_ECC_BITS | OTP_CMD_WRITE_BITS);
        if(rc != BOOTROM_OK) {
            FURI_LOG_E(TAG, "ECC write of row 0x%04x failed: %d", rows.row + i, rc);
            return false;
        }
    }
    return true;
}

// A row missing a bit reads right through ECC but has no correction left for another
bool furi_hal_otp_rows_finish(FuriHalOtpRows rows) {
    bool finished = true;
    for(uint16_t i = 0; i < rows.count; i++) {
        const FuriHalOtpRows one = furi_hal_otp_rows_slice(rows, i, 1);
        FuriHalOtpRowState state;
        if(!furi_hal_otp_row_state(one.row, one.values[0], &state)) {
            finished = false;
            continue;
        }
        if(state == FuriHalOtpRowToWrite) {
            furi_hal_otp_rows_write(one);
            if(!furi_hal_otp_row_state(one.row, one.values[0], &state)) {
                finished = false;
                continue;
            }
        }
        if(state != FuriHalOtpRowDone) {
            FURI_LOG_W(TAG, "Row 0x%04x does not hold its value exactly", one.row);
            finished = false;
        }
    }
    return finished;
}

// Page locks

// PAGEn_LOCK1, in each of its three copies: read only for Secure, Non-secure and bootloader access
#define FURI_HAL_OTP_LOCK_NS_BL                                                           \
    ((OTP_DATA_PAGE0_LOCK1_LOCK_NS_VALUE_READ_ONLY << OTP_DATA_PAGE0_LOCK1_LOCK_NS_LSB) | \
     (OTP_DATA_PAGE0_LOCK1_LOCK_BL_VALUE_READ_ONLY << OTP_DATA_PAGE0_LOCK1_LOCK_BL_LSB))
#define FURI_HAL_OTP_LOCK_READ_ONLY     ((OTP_DATA_PAGE0_LOCK1_LOCK_S_VALUE_READ_ONLY << OTP_DATA_PAGE0_LOCK1_LOCK_S_LSB) | FURI_HAL_OTP_LOCK_NS_BL)
#define FURI_HAL_OTP_LOCK_COPIES(value) ((value) * 0x010101u)

static uint16_t furi_hal_otp_page_lock_row(uint32_t page) {
    furi_check(page < NUM_OTP_PAGES);
    return OTP_DATA_PAGE0_LOCK1_ROW + page * (OTP_DATA_PAGE1_LOCK1_ROW - OTP_DATA_PAGE0_LOCK1_ROW);
}

// Read only or stricter for every access, each bit the majority of its copies
static bool furi_hal_otp_page_locked(uint32_t page) {
    uint32_t lock = 0;
    if(!furi_hal_otp_read_raw(furi_hal_otp_page_lock_row(page), &lock)) {
        return false;
    }
    const uint32_t a = lock & 0xFF, b = (lock >> 8) & 0xFF, c = (lock >> 16) & 0xFF;
    const uint32_t vote = (a & b) | (a & c) | (b & c);
    return (vote & OTP_DATA_PAGE0_LOCK1_LOCK_S_BITS) && (vote & OTP_DATA_PAGE0_LOCK1_LOCK_NS_BITS) && (vote & OTP_DATA_PAGE0_LOCK1_LOCK_BL_BITS);
}

// The lock row takes effect from the next reset; SW_LOCK holds the page until then.
// A lock row is read only to the access its own lock denies, so the Secure bits go last:
// a lock cut short can still be finished by this Secure code.
static bool furi_hal_otp_page_lock(uint32_t page) {
    const uint16_t row = furi_hal_otp_page_lock_row(page);
    const bool written = furi_hal_otp_write_raw(row, FURI_HAL_OTP_LOCK_COPIES(FURI_HAL_OTP_LOCK_NS_BL)) &&
                         furi_hal_otp_write_raw(row, FURI_HAL_OTP_LOCK_COPIES(FURI_HAL_OTP_LOCK_READ_ONLY));
    // The bootrom does not check what it wrote
    if(!furi_hal_otp_page_locked(page)) {
        FURI_LOG_E(TAG, "Page %lu: lock row %s", page, written ? "reads back wrong" : "write failed");
        return false;
    }
    otp_hw->sw_lock[page] = (OTP_SW_LOCK0_SEC_VALUE_READ_ONLY << OTP_SW_LOCK0_SEC_LSB) | (OTP_SW_LOCK0_NSEC_VALUE_READ_ONLY << OTP_SW_LOCK0_NSEC_LSB);
    return true;
}

// Calls page_fn for each page the rows span, while it returns true
static bool furi_hal_otp_pages_each(uint16_t row, uint16_t count, bool (*page_fn)(uint32_t page)) {
    for(uint32_t page = row / NUM_OTP_PAGE_ROWS; page <= (uint32_t)(row + count - 1) / NUM_OTP_PAGE_ROWS; page++) {
        if(!page_fn(page)) {
            return false;
        }
    }
    return true;
}

bool furi_hal_otp_pages_lock(uint16_t row, uint16_t count) {
    return furi_hal_otp_pages_each(row, count, furi_hal_otp_page_lock);
}

bool furi_hal_otp_pages_locked(uint16_t row, uint16_t count) {
    return furi_hal_otp_pages_each(row, count, furi_hal_otp_page_locked);
}
