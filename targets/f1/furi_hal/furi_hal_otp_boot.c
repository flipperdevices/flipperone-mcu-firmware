// What the bootrom reads in BOOTSEL mode: the USB white label and the BOOTSEL LED.
// Block 1 writes both before itself (furi_hal_otp.c).
#include <furi_hal_otp_i.h>

#include <furi.h>
#include <furi_hal_resources.h>
#include <hardware/structs/otp.h>
#include <hardware/regs/otp_data.h>
#include <string.h>

#define TAG "FuriHalOtp"

// clang-format off

#define OTP_USB_VID          0x37C1
#define OTP_USB_PID          0xF102
#define OTP_USB_BCD          0x0100
#define OTP_USB_LANG_ID      0x0409
#define OTP_USB_MAX_POWER    0xFA
#define OTP_USB_ATTRIBUTES   0x80
#define OTP_USB_MANUFACTURER "Flipper FZCO"
#define OTP_USB_PRODUCT      "Flipper One MCU Bootloader"
#define OTP_USB_VOLUME_LABEL FURI_HAL_OTP_USB_VOLUME_LABEL
#define OTP_SCSI_VENDOR      "Flipper"
#define OTP_SCSI_PRODUCT     "One"
#define OTP_SCSI_VERSION     "1.00"
#define OTP_REDIRECT_URL     "https://r.flipper.net/flipper_one_mcu_update"
#define OTP_REDIRECT_NAME    "How to Update Firmware"
#define OTP_MODEL            "Flipper One"

// The white label: a 16 row table, then its strings, 2 chars a row, one after another
#define WL_BASE_ROW 0x0400
#define WL_TABLE_ROWS 16

// "" makes sure the argument is a string literal
#define STR_LEN(str)  (sizeof("" str) - 1)
#define STR_ROWS(str) (sizeof("" str) / 2)

#define WL_OFF_MANUFACTURER  WL_TABLE_ROWS
#define WL_OFF_PRODUCT       (WL_OFF_MANUFACTURER  + STR_ROWS(OTP_USB_MANUFACTURER))
#define WL_OFF_VOLUME_LABEL  (WL_OFF_PRODUCT       + STR_ROWS(OTP_USB_PRODUCT))
#define WL_OFF_SCSI_VENDOR   (WL_OFF_VOLUME_LABEL  + STR_ROWS(OTP_USB_VOLUME_LABEL))
#define WL_OFF_SCSI_PRODUCT  (WL_OFF_SCSI_VENDOR   + STR_ROWS(OTP_SCSI_VENDOR))
#define WL_OFF_SCSI_VERSION  (WL_OFF_SCSI_PRODUCT  + STR_ROWS(OTP_SCSI_PRODUCT))
#define WL_OFF_REDIRECT_URL  (WL_OFF_SCSI_VERSION  + STR_ROWS(OTP_SCSI_VERSION))
#define WL_OFF_REDIRECT_NAME (WL_OFF_REDIRECT_URL  + STR_ROWS(OTP_REDIRECT_URL))
#define WL_OFF_MODEL         (WL_OFF_REDIRECT_NAME + STR_ROWS(OTP_REDIRECT_NAME))
#define WL_OFF_BOARD_ID      (WL_OFF_MODEL         + STR_ROWS(OTP_MODEL))
#define WL_ROWS              (WL_OFF_BOARD_ID      + FURI_HAL_OTP_BOARD_ID_SIZE / 2)

// A string entry of the table: its row offset and char count
#define WL_STRDEF(offset, len) (((offset) << 8) | (len))

// The bootrom's limits
static_assert(STR_LEN(OTP_USB_MANUFACTURER) <= 30,  "OTP_USB_MANUFACTURER too long");
static_assert(STR_LEN(OTP_USB_PRODUCT)      <= 30,  "OTP_USB_PRODUCT too long");
static_assert(STR_LEN(OTP_USB_VOLUME_LABEL) <= 11,  "OTP_USB_VOLUME_LABEL too long");
static_assert(STR_LEN(OTP_SCSI_VENDOR)      <= 8,   "OTP_SCSI_VENDOR too long");
static_assert(STR_LEN(OTP_SCSI_PRODUCT)     <= 16,  "OTP_SCSI_PRODUCT too long");
static_assert(STR_LEN(OTP_SCSI_VERSION)     <= 4,   "OTP_SCSI_VERSION too long");
static_assert(STR_LEN(OTP_REDIRECT_URL)     <= 127, "OTP_REDIRECT_URL too long");
static_assert(STR_LEN(OTP_REDIRECT_NAME)    <= 127, "OTP_REDIRECT_NAME too long");
static_assert(STR_LEN(OTP_MODEL)            <= 127, "OTP_MODEL too long");
static_assert(WL_BASE_ROW % NUM_OTP_PAGE_ROWS + WL_ROWS <= 2 * NUM_OTP_PAGE_ROWS, "USB white label outgrows pages 16..17");

// Every entry written is valid. Entry 6, the serial number string, is not written:
// the bootrom then takes the chip id.
#define WL_USB_BOOT_FLAGS ( \
    OTP_DATA_USB_BOOT_FLAGS_WHITE_LABEL_ADDR_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_USB_DEVICE_VID_VALUE_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_USB_DEVICE_PID_VALUE_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_USB_DEVICE_SERIAL_NUMBER_VALUE_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_USB_DEVICE_LANG_ID_VALUE_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_USB_DEVICE_MANUFACTURER_STRDEF_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_USB_DEVICE_PRODUCT_STRDEF_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_USB_CONFIG_ATTRIBUTES_MAX_POWER_VALUES_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_VOLUME_LABEL_STRDEF_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_SCSI_INQUIRY_VENDOR_STRDEF_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_SCSI_INQUIRY_PRODUCT_STRDEF_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_SCSI_INQUIRY_VERSION_STRDEF_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_INDEX_HTM_REDIRECT_URL_STRDEF_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_INDEX_HTM_REDIRECT_NAME_STRDEF_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_INFO_UF2_TXT_MODEL_STRDEF_VALID_BITS | \
    OTP_DATA_USB_BOOT_FLAGS_WL_INFO_UF2_TXT_BOARD_ID_STRDEF_VALID_BITS)

// clang-format on

void furi_hal_otp_board_id(const FuriHalOtpBlock1Data* block1, char board_id[FURI_HAL_OTP_BOARD_ID_SIZE]) {
    snprintf(board_id, FURI_HAL_OTP_BOARD_ID_SIZE, "F%uB%uC%u", (unsigned)block1->target, (unsigned)block1->body, (unsigned)block1->connect);
}

// USB white label

typedef struct {
    uint16_t values[WL_ROWS];
    uint16_t address;
    FuriHalOtpRows table; // The table, its strings and the board id, from WL_BASE_ROW
    FuriHalOtpRows address_row; // USB_WHITE_LABEL_ADDR
} FuriHalOtpWhiteLabel;

static uint16_t furi_hal_otp_white_label_string(uint16_t* values, uint16_t offset, const char* str) {
    const size_t len = strlen(str);
    memcpy(&values[offset], str, len);
    return WL_STRDEF(offset, len);
}

static void furi_hal_otp_white_label_build(FuriHalOtpWhiteLabel* wl, const char* board_id) {
    furi_check(strlen(board_id) < FURI_HAL_OTP_BOARD_ID_SIZE);
    memset(wl, 0, sizeof(*wl));
    uint16_t* v = wl->values;
    // clang-format off
    v[0]  = OTP_USB_VID;
    v[1]  = OTP_USB_PID;
    v[2]  = OTP_USB_BCD;
    v[3]  = OTP_USB_LANG_ID;
    v[4]  = furi_hal_otp_white_label_string(v, WL_OFF_MANUFACTURER,  OTP_USB_MANUFACTURER);
    v[5]  = furi_hal_otp_white_label_string(v, WL_OFF_PRODUCT,       OTP_USB_PRODUCT);
    v[6]  = 0x0000; // Serial number string: not written
    v[7]  = (OTP_USB_MAX_POWER << 8) | OTP_USB_ATTRIBUTES;
    v[8]  = furi_hal_otp_white_label_string(v, WL_OFF_VOLUME_LABEL,  OTP_USB_VOLUME_LABEL);
    v[9]  = furi_hal_otp_white_label_string(v, WL_OFF_SCSI_VENDOR,   OTP_SCSI_VENDOR);
    v[10] = furi_hal_otp_white_label_string(v, WL_OFF_SCSI_PRODUCT,  OTP_SCSI_PRODUCT);
    v[11] = furi_hal_otp_white_label_string(v, WL_OFF_SCSI_VERSION,  OTP_SCSI_VERSION);
    v[12] = furi_hal_otp_white_label_string(v, WL_OFF_REDIRECT_URL,  OTP_REDIRECT_URL);
    v[13] = furi_hal_otp_white_label_string(v, WL_OFF_REDIRECT_NAME, OTP_REDIRECT_NAME);
    v[14] = furi_hal_otp_white_label_string(v, WL_OFF_MODEL,         OTP_MODEL);
    v[15] = furi_hal_otp_white_label_string(v, WL_OFF_BOARD_ID,      board_id);
    // clang-format on
    wl->table = (FuriHalOtpRows){.row = WL_BASE_ROW, .count = WL_OFF_BOARD_ID + (strlen(board_id) + 1) / 2, .values = wl->values};
    wl->address = WL_BASE_ROW;
    wl->address_row = (FuriHalOtpRows){.row = OTP_DATA_USB_WHITE_LABEL_ADDR_ROW, .count = 1, .values = &wl->address};
}

bool furi_hal_otp_usb_white_label_enabled(void) {
    uint32_t flags = 0;
    return furi_hal_otp_read_copies(OTP_DATA_USB_BOOT_FLAGS_ROW, &flags) && (flags & WL_USB_BOOT_FLAGS) == WL_USB_BOOT_FLAGS;
}

bool furi_hal_otp_usb_white_label_locked(void) {
    return furi_hal_otp_pages_locked(WL_BASE_ROW, WL_ROWS);
}

static bool furi_hal_otp_white_label_rows_match(const FuriHalOtpWhiteLabel* wl) {
    return furi_hal_otp_rows_match(wl->table) && furi_hal_otp_rows_match(wl->address_row);
}

bool furi_hal_otp_white_label_match(const char* board_id) {
    FuriHalOtpWhiteLabel wl;
    furi_hal_otp_white_label_build(&wl, board_id);
    return furi_hal_otp_white_label_rows_match(&wl) && furi_hal_otp_usb_white_label_enabled();
}

// Other: rows of other data, or a white label in use that is not this board id's
FuriHalOtpScan furi_hal_otp_white_label_scan(const char* board_id) {
    FuriHalOtpWhiteLabel wl;
    furi_hal_otp_white_label_build(&wl, board_id);
    const FuriHalOtpScan table = furi_hal_otp_rows_scan(wl.table);
    if(table == FuriHalOtpScanReadFailed) {
        return table;
    }
    const FuriHalOtpScan address = furi_hal_otp_rows_scan(wl.address_row);
    if(address == FuriHalOtpScanReadFailed) {
        return address;
    }
    if(table == FuriHalOtpScanOther || address == FuriHalOtpScanOther ||
       (furi_hal_otp_usb_white_label_enabled() && !furi_hal_otp_white_label_match(board_id))) {
        return FuriHalOtpScanOther;
    }
    return FuriHalOtpScanFits;
}

bool furi_hal_otp_white_label_write(const char* board_id) {
    FuriHalOtpWhiteLabel wl;
    furi_hal_otp_white_label_build(&wl, board_id);
    if(!furi_hal_otp_white_label_match(board_id) && !(furi_hal_otp_rows_write(wl.table) && furi_hal_otp_rows_write(wl.address_row) &&
                                                      furi_hal_otp_write_copies(OTP_DATA_USB_BOOT_FLAGS_ROW, WL_USB_BOOT_FLAGS))) {
        return false;
    }
    // Locked even with a row missing a bit: that bit will not program, and an open page is worse
    const bool table_finished = furi_hal_otp_rows_finish(wl.table);
    const bool address_finished = furi_hal_otp_rows_finish(wl.address_row);
    if(!table_finished || !address_finished) {
        FURI_LOG_W(TAG, "USB white label: locked with a row missing a bit");
    }
    // The bootrom does not check what it wrote
    if(!furi_hal_otp_white_label_match(board_id)) {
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
    return furi_hal_otp_rows_match(config) ? FuriHalOtpScanFits : furi_hal_otp_rows_scan(config);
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
