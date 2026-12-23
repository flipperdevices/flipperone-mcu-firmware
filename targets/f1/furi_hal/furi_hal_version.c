#include <furi_hal_version.h>
#include <furi_hal_otp.h>

#include <furi.h>
#include <pico/unique_id.h>

#define TAG "FuriHalVersion"

static const FuriHalOtpBlock1Data* furi_hal_version_get_board(void) {
    return furi_hal_otp_block_get(FuriHalOtpBlock1);
}

static const FuriHalOtpBlock2Data* furi_hal_version_get_device(void) {
    return furi_hal_otp_block_get(FuriHalOtpBlock2);
}

static const FuriHalOtpBlock3Data* furi_hal_version_get_signatures(void) {
    return furi_hal_otp_block_get(FuriHalOtpBlock3);
}

void furi_hal_version_init(void) {
    const FuriHalOtpBlock1Data* board = furi_hal_version_get_board();
    if(board) {
        FURI_LOG_I(TAG, "Board: version %u, F%uB%uC%u", board->hw_version, board->target, board->body, board->connect);
        const char* key = furi_hal_otp_key_name();
        FURI_LOG_I(TAG, "OTP signatures: %s, key %s", furi_hal_otp_sign_valid() ? "valid" : "not valid", key ? key : "unknown");
    } else {
        FURI_LOG_W(TAG, "No board info in OTP");
    }
}

bool furi_hal_version_is_otp_valid(FuriHalOtpBlock block) {
    return furi_hal_otp_block_get(block) != NULL;
}

uint64_t furi_hal_version_get_otp_timestamp(FuriHalOtpBlock block) {
    const FuriHalOtpHeader* header = furi_hal_otp_block_get(block);
    return header ? header->timestamp : 0;
}

// Block 1, the board

uint16_t furi_hal_version_get_hw_version(void) {
    const FuriHalOtpBlock1Data* board = furi_hal_version_get_board();
    return board ? board->hw_version : 0;
}

uint16_t furi_hal_version_get_hw_target(void) {
    const FuriHalOtpBlock1Data* board = furi_hal_version_get_board();
    return board ? board->target : 0;
}

uint16_t furi_hal_version_get_hw_body(void) {
    const FuriHalOtpBlock1Data* board = furi_hal_version_get_board();
    return board ? board->body : 0;
}

uint16_t furi_hal_version_get_hw_connect(void) {
    const FuriHalOtpBlock1Data* board = furi_hal_version_get_board();
    return board ? board->connect : 0;
}

FuriHalVersionDisplay furi_hal_version_get_hw_display(void) {
    const FuriHalOtpBlock1Data* board = furi_hal_version_get_board();
    return board ? board->display : FuriHalVersionDisplayUnknown;
}

const char* furi_hal_version_get_hw_display_name(void) {
#define FURI_HAL_VERSION_DISPLAY_NAME(name, code, str) \
    case FuriHalVersionDisplay##name:                  \
        return str;
    switch(furi_hal_version_get_hw_display()) {
        FURI_HAL_VERSION_DISPLAYS(FURI_HAL_VERSION_DISPLAY_NAME)
    default:
        return NULL;
    }
#undef FURI_HAL_VERSION_DISPLAY_NAME
}

const char* furi_hal_version_get_hw_version_code(void) {
    static char code[32];
    const FuriHalOtpBlock1Data* board = furi_hal_version_get_board();
    if(!board) {
        return NULL;
    }
    snprintf(code, sizeof(code), "%u.F%u.B%u.C%u", board->hw_version, board->target, board->body, board->connect);
    return code;
}

const uint8_t* furi_hal_version_get_otp_chip_id(void) {
    const FuriHalOtpBlock1Data* board = furi_hal_version_get_board();
    return board ? board->chip_id : NULL;
}

// Block 2, the device

const uint8_t* furi_hal_version_get_mac(FuriHalOtpMac mac) {
    furi_check(mac < FuriHalOtpMacCount);
    const FuriHalOtpBlock2Data* device = furi_hal_version_get_device();
    return device ? device->mac[mac] : NULL;
}

const char* furi_hal_version_get_name_ptr(void) {
    const FuriHalOtpBlock2Data* device = furi_hal_version_get_device();
    return device && memchr(device->name, '\0', sizeof(device->name)) ? device->name : NULL;
}

const char* furi_hal_version_get_model_ptr(void) {
    const FuriHalOtpBlock2Data* device = furi_hal_version_get_device();
    return device && memchr(device->model, '\0', sizeof(device->model)) ? device->model : NULL;
}

FuriHalVersionColor furi_hal_version_get_hw_color(void) {
    const FuriHalOtpBlock2Data* device = furi_hal_version_get_device();
    return device ? device->color : FuriHalVersionColorUnknown;
}

const char* furi_hal_version_get_hw_color_name(void) {
#define FURI_HAL_VERSION_COLOR_NAME(name, code, str) \
    case FuriHalVersionColor##name:                  \
        return str;
    switch(furi_hal_version_get_hw_color()) {
        FURI_HAL_VERSION_COLORS(FURI_HAL_VERSION_COLOR_NAME)
    default:
        return NULL;
    }
#undef FURI_HAL_VERSION_COLOR_NAME
}

const char* furi_hal_version_get_hw_region_name(void) {
    static char region[3];
    const FuriHalOtpBlock2Data* device = furi_hal_version_get_device();
    if(!device) {
        return NULL;
    }
    memcpy(region, device->region, 2);
    const bool letters = region[0] >= 'A' && region[0] <= 'Z' && region[1] >= 'A' && region[1] <= 'Z';
    return letters || (region[0] == '0' && region[1] == '0') ? region : NULL;
}

const uint8_t* furi_hal_version_get_cpu_id(void) {
    const FuriHalOtpBlock2Data* device = furi_hal_version_get_device();
    return device ? device->cpu_id : NULL;
}

uint32_t furi_hal_version_get_ram_gb(void) {
    const FuriHalOtpBlock2Data* device = furi_hal_version_get_device();
    return device ? device->ram_gb : 0;
}

uint32_t furi_hal_version_get_ufs_gb(void) {
    const FuriHalOtpBlock2Data* device = furi_hal_version_get_device();
    return device ? device->ufs_gb : 0;
}

// Block 3, the signatures

uint16_t furi_hal_version_get_sign_curve(void) {
    const FuriHalOtpBlock3Data* signatures = furi_hal_version_get_signatures();
    return signatures ? signatures->curve : 0;
}

const uint8_t* furi_hal_version_get_sign_public_key(void) {
    const FuriHalOtpBlock3Data* signatures = furi_hal_version_get_signatures();
    return signatures ? signatures->public_key : NULL;
}

const uint8_t* furi_hal_version_get_otp_signature(FuriHalOtpBlock block) {
    const FuriHalOtpBlock3Data* signatures = furi_hal_version_get_signatures();
    if(!signatures) {
        return NULL;
    }
    if(block == FuriHalOtpBlock1) {
        return signatures->block1_signature;
    }
    if(block == FuriHalOtpBlock2) {
        return signatures->block2_signature;
    }
    return NULL;
}

// The chip

size_t furi_hal_version_uid_size(void) {
    return PICO_UNIQUE_BOARD_ID_SIZE_BYTES;
}

const uint8_t* furi_hal_version_uid(void) {
    static pico_unique_board_id_t board_id;
    pico_get_unique_board_id(&board_id);
    return board_id.id;
}

void furi_hal_version_get_uid_str(FuriString* serial) {
    char usbd_serial_str[PICO_UNIQUE_BOARD_ID_SIZE_BYTES * 2 + 1];
    pico_get_unique_board_id_string(usbd_serial_str, sizeof(usbd_serial_str));
    furi_string_printf(serial, "%s", usbd_serial_str);
}
