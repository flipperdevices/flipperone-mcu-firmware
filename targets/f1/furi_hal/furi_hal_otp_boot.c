// What the bootrom reads in BOOTSEL mode: the USB white label and the BOOTSEL LED.
// Block 1 writes both before itself (furi_hal_otp.c).
#include <furi_hal_otp_i.h>
#include <furi_hal_otp_names.h>

#include <furi.h>
#include <furi_hal_resources.h>
#include <hardware/structs/otp.h>
#include <hardware/regs/otp_data.h>
#include <string.h>

#define TAG "FuriHalOtp"

// The white label: a table of 16 entries, then its strings, 2 chars a row, one after another
#define WL_BASE_ROW   0x0400
#define WL_TABLE_ROWS 16
#define WL_ROWS       (2 * NUM_OTP_PAGE_ROWS) // Pages 16..17

// A table entry. Its index is also the bit of its valid flag in USB_BOOT_FLAGS.
typedef struct {
    uint8_t index;
    uint16_t value; // A value entry
    const char* string; // Or a string entry, stored after the table
} FuriHalOtpWhiteLabelEntry;

// clang-format off
// 0, or a build error when the string is longer than the bootrom takes
#define WL_LEN_CHECK(flag, str, max) (0 * sizeof(struct { static_assert(sizeof(str) - 1 <= (max), #flag " is too long"); char unused; }))

#define WL_VALUE(flag, val)       {.index = OTP_DATA_USB_BOOT_FLAGS_WL_##flag##_VALID_LSB, .value = (val)}
#define WL_STRING(flag, str, max) {.index = OTP_DATA_USB_BOOT_FLAGS_WL_##flag##_VALID_LSB, .string = (str) + WL_LEN_CHECK(flag, str, max)}
// clang-format on

// The board id string goes last: it comes from block 1. The serial number string is
// left out, so the bootrom keeps its own.
static const FuriHalOtpWhiteLabelEntry furi_hal_otp_white_label_entries[] = {
    WL_VALUE(USB_DEVICE_VID_VALUE, 0x37C1),
    WL_VALUE(USB_DEVICE_PID_VALUE, FURI_HAL_OTP_USB_PID),
    WL_VALUE(USB_DEVICE_SERIAL_NUMBER_VALUE, 0x0100), // bcdDevice, whatever the flag's name says
    WL_VALUE(USB_DEVICE_LANG_ID_VALUE, 0x0409),
    WL_STRING(USB_DEVICE_MANUFACTURER_STRDEF, "Flipper FZCO", 30),
    WL_STRING(USB_DEVICE_PRODUCT_STRDEF, FURI_HAL_OTP_USB_PRODUCT, 30),
    WL_VALUE(USB_CONFIG_ATTRIBUTES_MAX_POWER_VALUES, 0xFA80), // 500 mA, bus powered
    WL_STRING(VOLUME_LABEL_STRDEF, FURI_HAL_OTP_USB_VOLUME_LABEL, 11),
    WL_STRING(SCSI_INQUIRY_VENDOR_STRDEF, "Flipper", 8),
    WL_STRING(SCSI_INQUIRY_PRODUCT_STRDEF, FURI_HAL_OTP_USB_SCSI_PRODUCT, 16),
    WL_STRING(SCSI_INQUIRY_VERSION_STRDEF, "1.00", 4),
    WL_STRING(INDEX_HTM_REDIRECT_URL_STRDEF, FURI_HAL_OTP_USB_UPDATE_URL, 127),
    WL_STRING(INDEX_HTM_REDIRECT_NAME_STRDEF, "How to Update Firmware", 127),
    WL_STRING(INFO_UF2_TXT_MODEL_STRDEF, FURI_HAL_OTP_USB_MODEL, 127),
};

void furi_hal_otp_board_id(const FuriHalOtpBlock1Data* block1, char board_id[FURI_HAL_OTP_BOARD_ID_SIZE]) {
    snprintf(board_id, FURI_HAL_OTP_BOARD_ID_SIZE, "F%uB%uC%u", (unsigned)block1->target, (unsigned)block1->body, (unsigned)block1->connect);
}

// USB white label

typedef struct {
    uint16_t values[WL_ROWS];
    uint16_t address;
    FuriHalOtpRows rows; // The table, its strings and the board id, from WL_BASE_ROW
    FuriHalOtpRows address_row; // USB_WHITE_LABEL_ADDR
} FuriHalOtpWhiteLabel;

// USB_BOOT_FLAGS: the entries written and the table's address are valid
static uint32_t furi_hal_otp_white_label_flags(void) {
    uint32_t flags = OTP_DATA_USB_BOOT_FLAGS_WHITE_LABEL_ADDR_VALID_BITS | OTP_DATA_USB_BOOT_FLAGS_WL_INFO_UF2_TXT_BOARD_ID_STRDEF_VALID_BITS;
    for(size_t i = 0; i < COUNT_OF(furi_hal_otp_white_label_entries); i++) {
        flags |= 1u << furi_hal_otp_white_label_entries[i].index;
    }
    return flags;
}

// Stores the string after those already there; its entry holds the row offset and the length
static void furi_hal_otp_white_label_add_string(FuriHalOtpWhiteLabel* wl, uint8_t index, const char* string) {
    const size_t len = strlen(string);
    const uint16_t offset = wl->rows.count;
    furi_check(offset + (len + 1) / 2 <= WL_ROWS);
    memcpy(&wl->values[offset], string, len);
    wl->values[index] = (offset << 8) | len;
    wl->rows.count += (len + 1) / 2;
}

static void furi_hal_otp_white_label_build(FuriHalOtpWhiteLabel* wl, const char* board_id) {
    memset(wl, 0, sizeof(*wl));
    wl->rows = (FuriHalOtpRows){.row = WL_BASE_ROW, .count = WL_TABLE_ROWS, .values = wl->values};
    for(size_t i = 0; i < COUNT_OF(furi_hal_otp_white_label_entries); i++) {
        const FuriHalOtpWhiteLabelEntry* entry = &furi_hal_otp_white_label_entries[i];
        if(entry->string) {
            furi_hal_otp_white_label_add_string(wl, entry->index, entry->string);
        } else {
            wl->values[entry->index] = entry->value;
        }
    }
    furi_hal_otp_white_label_add_string(wl, OTP_DATA_USB_BOOT_FLAGS_WL_INFO_UF2_TXT_BOARD_ID_STRDEF_VALID_LSB, board_id);
    wl->address = WL_BASE_ROW;
    wl->address_row = (FuriHalOtpRows){.row = OTP_DATA_USB_WHITE_LABEL_ADDR_ROW, .count = 1, .values = &wl->address};
}

bool furi_hal_otp_usb_white_label_enabled(void) {
    uint32_t flags = 0;
    return furi_hal_otp_read_copies(OTP_DATA_USB_BOOT_FLAGS_ROW, &flags) && (flags & furi_hal_otp_white_label_flags()) == furi_hal_otp_white_label_flags();
}

bool furi_hal_otp_usb_white_label_locked(void) {
    return furi_hal_otp_pages_locked(WL_BASE_ROW, WL_ROWS);
}

static bool furi_hal_otp_white_label_rows_hold(const FuriHalOtpWhiteLabel* wl) {
    return furi_hal_otp_rows_match(wl->rows) && furi_hal_otp_rows_match(wl->address_row);
}

bool furi_hal_otp_white_label_written(const char* board_id) {
    FuriHalOtpWhiteLabel wl;
    furi_hal_otp_white_label_build(&wl, board_id);
    return furi_hal_otp_white_label_rows_hold(&wl) && furi_hal_otp_usb_white_label_enabled();
}

// Other: rows of other data, or a white label in use that is not this board id's
FuriHalOtpScan furi_hal_otp_white_label_scan(const char* board_id) {
    FuriHalOtpWhiteLabel wl;
    furi_hal_otp_white_label_build(&wl, board_id);
    const FuriHalOtpScan rows = furi_hal_otp_rows_scan(wl.rows);
    if(rows == FuriHalOtpScanReadFailed) {
        return rows;
    }
    const FuriHalOtpScan address = furi_hal_otp_rows_scan(wl.address_row);
    if(address == FuriHalOtpScanReadFailed) {
        return address;
    }
    if(rows == FuriHalOtpScanOther || address == FuriHalOtpScanOther) {
        return FuriHalOtpScanOther;
    }

    // A white label the bootrom already uses must be this board id's
    uint32_t flags = 0;
    if(!furi_hal_otp_read_copies(OTP_DATA_USB_BOOT_FLAGS_ROW, &flags)) {
        return FuriHalOtpScanReadFailed;
    }
    if((flags & furi_hal_otp_white_label_flags()) != furi_hal_otp_white_label_flags()) {
        return FuriHalOtpScanFits;
    }
    const FuriHalOtpMatch rows_match = furi_hal_otp_rows_compare(wl.rows);
    const FuriHalOtpMatch address_match = furi_hal_otp_rows_compare(wl.address_row);
    if(rows_match == FuriHalOtpMatchReadFailed || address_match == FuriHalOtpMatchReadFailed) {
        return FuriHalOtpScanReadFailed;
    }
    return rows_match == FuriHalOtpMatchYes && address_match == FuriHalOtpMatchYes ? FuriHalOtpScanFits : FuriHalOtpScanOther;
}

bool furi_hal_otp_white_label_write(const char* board_id) {
    FuriHalOtpWhiteLabel wl;
    furi_hal_otp_white_label_build(&wl, board_id);
    if(!furi_hal_otp_white_label_written(board_id)) {
        if(!furi_hal_otp_rows_write(wl.rows) || !furi_hal_otp_rows_write(wl.address_row) ||
           !furi_hal_otp_write_copies(OTP_DATA_USB_BOOT_FLAGS_ROW, furi_hal_otp_white_label_flags())) {
            return false;
        }
    }
    // Locked even with a row missing a bit: that bit will not program, and an open page is worse
    const bool rows_finished = furi_hal_otp_rows_finish(wl.rows);
    const bool address_finished = furi_hal_otp_rows_finish(wl.address_row);
    if(!rows_finished || !address_finished) {
        FURI_LOG_W(TAG, "USB white label: locked with a row missing a bit");
    }
    // The bootrom does not check what it wrote
    if(!furi_hal_otp_white_label_written(board_id)) {
        FURI_LOG_E(TAG, "USB white label reads back wrong");
        return false;
    }
    return furi_hal_otp_pages_lock(WL_BASE_ROW, WL_ROWS);
}

// BOOTSEL LED: only on a board whose resources name it; on the others its pin is something else

bool furi_hal_otp_bootsel_led_supported(void) {
#ifdef FURI_HAL_RESOURCES_BOOTSEL_LED
    return true;
#else
    return false;
#endif
}

#ifdef FURI_HAL_RESOURCES_BOOTSEL_LED
static FuriHalOtpRows furi_hal_otp_bootsel_led_config(uint16_t* value) {
    // Active high: active low is broken in the bootrom (https://forums.raspberrypi.com/viewtopic.php?t=397828)
    *value = (FURI_HAL_RESOURCES_BOOTSEL_LED.pin << OTP_DATA_BOOTSEL_LED_CFG_PIN_LSB) & OTP_DATA_BOOTSEL_LED_CFG_PIN_BITS;
    return (FuriHalOtpRows){.row = OTP_DATA_BOOTSEL_LED_CFG_ROW, .count = 1, .values = value};
}
#endif

bool furi_hal_otp_bootsel_led_enabled(void) {
#ifdef FURI_HAL_RESOURCES_BOOTSEL_LED
    uint16_t value;
    uint32_t flags = 0;
    return furi_hal_otp_rows_match(furi_hal_otp_bootsel_led_config(&value)) && furi_hal_otp_read_copies(OTP_DATA_BOOT_FLAGS0_ROW, &flags) &&
           (flags & OTP_DATA_BOOT_FLAGS0_ENABLE_BOOTSEL_LED_BITS);
#else
    return false;
#endif
}

FuriHalOtpScan furi_hal_otp_bootsel_led_scan(void) {
#ifdef FURI_HAL_RESOURCES_BOOTSEL_LED
    uint16_t value;
    const FuriHalOtpRows config = furi_hal_otp_bootsel_led_config(&value);
    switch(furi_hal_otp_rows_compare(config)) {
    case FuriHalOtpMatchYes:
        return FuriHalOtpScanFits;
    case FuriHalOtpMatchReadFailed:
        return FuriHalOtpScanReadFailed;
    default:
        return furi_hal_otp_rows_scan(config);
    }
#else
    return FuriHalOtpScanFits;
#endif
}

// Page 1 is not locked: it holds the rest of the boot configuration
bool furi_hal_otp_bootsel_led_write(void) {
#ifdef FURI_HAL_RESOURCES_BOOTSEL_LED
    uint16_t value;
    const FuriHalOtpRows config = furi_hal_otp_bootsel_led_config(&value);
    if(!furi_hal_otp_rows_match(config)) {
        if(furi_hal_otp_rows_scan(config) != FuriHalOtpScanFits) {
            FURI_LOG_E(TAG, "BOOTSEL LED: config row holds other data");
            return false;
        }
        furi_hal_otp_rows_write(config);
    }
    furi_hal_otp_rows_finish(config);
    // The enable flag cannot be taken back: set it only once the pin reads back right
    if(!furi_hal_otp_rows_match(config)) {
        FURI_LOG_E(TAG, "BOOTSEL LED: config row reads back wrong");
        return false;
    }
    return furi_hal_otp_write_copies(OTP_DATA_BOOT_FLAGS0_ROW, OTP_DATA_BOOT_FLAGS0_ENABLE_BOOTSEL_LED_BITS) && furi_hal_otp_bootsel_led_enabled();
#else
    return true;
#endif
}
