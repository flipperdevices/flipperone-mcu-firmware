#include <furi.h>

#include <furi_hal_version.h>
#include <furi_hal_otp.h>
#include <furi_hal_info.h>

#include <version/version.h>
#include <toolbox/hex.h>

#define FURI_HAL_MCU_INFO_NAME "rp2350"

FURI_WEAK void furi_hal_info_get_api_version(uint16_t* major, uint16_t* minor) {
    *major = 0;
    *minor = 0;
}

static inline void format_bytes_hex(FuriString* str, const uint8_t* data, size_t len) {
    hex_bytes_to_string(data, len, str);
}

// No value, of any type, prints as this
#define FURI_HAL_INFO_UNKNOWN "unknown"

static void property_out_str(PropertyValueContext* ctx, const char* k1, const char* k2, const char* val) {
    property_value_out(ctx, NULL, 3, FURI_HAL_MCU_INFO_NAME, k1, k2, val ? val : FURI_HAL_INFO_UNKNOWN);
}

static void property_out_bool(PropertyValueContext* ctx, const char* k1, const char* k2, bool val) {
    property_out_str(ctx, k1, k2, val ? "true" : "false");
}

static void property_out_uint(PropertyValueContext* ctx, const char* k1, const char* k2, uint32_t val) {
    property_value_out(ctx, "%lu", 3, FURI_HAL_MCU_INFO_NAME, k1, k2, val);
}

static void property_out_long(PropertyValueContext* ctx, const char* k1, const char* k2, uint64_t val) {
    property_value_out(ctx, "%llu", 3, FURI_HAL_MCU_INFO_NAME, k1, k2, (unsigned long long)val);
}

// A value of an OTP block: unknown while the block is not written
static void property_out_otp_uint(PropertyValueContext* ctx, FuriHalOtpBlock block, const char* k2, uint32_t val) {
    char k1[] = "otpN";
    k1[3] = '0' + block;
    if(furi_hal_version_is_otp_valid(block)) {
        property_out_uint(ctx, k1, k2, val);
    } else {
        property_out_str(ctx, k1, k2, NULL);
    }
}

static void property_out_otp_timestamp(PropertyValueContext* ctx, FuriHalOtpBlock block) {
    char k1[] = "otpN";
    k1[3] = '0' + block;
    if(furi_hal_version_is_otp_valid(block)) {
        property_out_long(ctx, k1, "timestamp", furi_hal_version_get_otp_timestamp(block));
    } else {
        property_out_str(ctx, k1, "timestamp", NULL);
    }
}

// A code of docs/OTP.md's tables: its name, unknown when not written or 0, and
// the number of a code this firmware does not know
static void property_out_otp_code(PropertyValueContext* ctx, FuriString* temp, FuriHalOtpBlock block, const char* k2, uint32_t code, const char* name) {
    char k1[] = "otpN";
    k1[3] = '0' + block;
    if(!furi_hal_version_is_otp_valid(block) || !code) {
        property_out_str(ctx, k1, k2, NULL);
    } else if(name) {
        property_out_str(ctx, k1, k2, name);
    } else {
        furi_string_printf(temp, "%lu", code);
        property_out_str(ctx, k1, k2, furi_string_get_cstr(temp));
    }
}

static void property_out_hex(PropertyValueContext* ctx, FuriString* temp, const char* k1, const char* k2, const uint8_t* data, size_t size) {
    if(data) {
        format_bytes_hex(temp, data, size);
    }
    property_out_str(ctx, k1, k2, data ? furi_string_get_cstr(temp) : NULL);
}

static void property_out_mac(PropertyValueContext* ctx, FuriString* temp, const char* name, const uint8_t* mac) {
    if(mac) {
        furi_string_printf(temp, "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
    property_value_out(ctx, NULL, 4, FURI_HAL_MCU_INFO_NAME, "otp2", "mac", name, mac ? furi_string_get_cstr(temp) : FURI_HAL_INFO_UNKNOWN);
}

// Every OTP key, always: a value that is not there prints as unknown. Decoded block
// fields come from furi_hal_version, the state of the OTP itself from furi_hal_otp.
// mfg_ marks what the device was made with, which may no longer be so.
static void furi_hal_info_get_otp(PropertyValueContext* ctx, FuriString* temp) {
    static const char* const mac_names[FuriHalOtpMacCount] = {"eth0", "eth1", "usb", "wifi_2g4_sta", "wifi_5g_sta", "wifi_2g4_ap", "wifi_5g_ap", "bt"};

    property_out_bool(ctx, "otp1", "valid", furi_hal_version_is_otp_valid(FuriHalOtpBlock1));
    property_out_bool(ctx, "otp1", "locked", furi_hal_otp_block_locked(FuriHalOtpBlock1));
    property_out_otp_uint(ctx, FuriHalOtpBlock1, "version", furi_hal_version_get_hw_version());
    property_out_otp_uint(ctx, FuriHalOtpBlock1, "target", furi_hal_version_get_hw_target());
    property_out_otp_uint(ctx, FuriHalOtpBlock1, "body", furi_hal_version_get_hw_body());
    property_out_otp_uint(ctx, FuriHalOtpBlock1, "connect", furi_hal_version_get_hw_connect());
    property_out_otp_code(ctx, temp, FuriHalOtpBlock1, "mfg_display", furi_hal_version_get_hw_display(), furi_hal_version_get_hw_display_name());
    property_out_str(ctx, "otp1", "version_code", furi_hal_version_get_hw_version_code());
    property_out_hex(ctx, temp, "otp1", "chip_id", furi_hal_version_get_otp_chip_id(), FURI_HAL_OTP_CHIP_ID_SIZE);
    property_out_otp_timestamp(ctx, FuriHalOtpBlock1);

    property_out_bool(ctx, "otp2", "valid", furi_hal_version_is_otp_valid(FuriHalOtpBlock2));
    property_out_bool(ctx, "otp2", "locked", furi_hal_otp_block_locked(FuriHalOtpBlock2));
    for(size_t i = 0; i < FuriHalOtpMacCount; i++) {
        property_out_mac(ctx, temp, mac_names[i], furi_hal_version_get_mac(i));
    }
    property_out_str(ctx, "otp2", "name", furi_hal_version_get_name_ptr());
    property_out_str(ctx, "otp2", "model", furi_hal_version_get_model_ptr());
    property_out_otp_code(ctx, temp, FuriHalOtpBlock2, "mfg_color", furi_hal_version_get_hw_color(), furi_hal_version_get_hw_color_name());
    property_out_str(ctx, "otp2", "region", furi_hal_version_get_hw_region_name());
    property_out_hex(ctx, temp, "otp2", "mfg_cpu_id", furi_hal_version_get_cpu_id(), sizeof(((FuriHalOtpBlock2Data*)0)->cpu_id));
    property_out_otp_uint(ctx, FuriHalOtpBlock2, "mfg_ram_gb", furi_hal_version_get_ram_gb());
    property_out_otp_uint(ctx, FuriHalOtpBlock2, "mfg_ufs_gb", furi_hal_version_get_ufs_gb());
    property_out_otp_timestamp(ctx, FuriHalOtpBlock2);

    property_out_bool(ctx, "otp3", "valid", furi_hal_version_is_otp_valid(FuriHalOtpBlock3));
    property_out_bool(ctx, "otp3", "locked", furi_hal_otp_block_locked(FuriHalOtpBlock3));
    property_out_otp_uint(ctx, FuriHalOtpBlock3, "curve", furi_hal_version_get_sign_curve());
    property_out_hex(ctx, temp, "otp3", "public_key", furi_hal_version_get_sign_public_key(), FURI_HAL_OTP_PUBLIC_SIZE);
    property_out_hex(ctx, temp, "otp3", "otp1_sig", furi_hal_version_get_otp_signature(FuriHalOtpBlock1), FURI_HAL_OTP_SIGN_SIZE);
    property_out_hex(ctx, temp, "otp3", "otp2_sig", furi_hal_version_get_otp_signature(FuriHalOtpBlock2), FURI_HAL_OTP_SIGN_SIZE);
    property_out_otp_timestamp(ctx, FuriHalOtpBlock3);

    property_out_bool(ctx, "otp", "white_label", furi_hal_otp_usb_white_label_enabled());
    property_out_bool(ctx, "otp", "white_label_content", furi_hal_otp_usb_white_label_matches());
    property_out_bool(ctx, "otp", "white_label_locked", furi_hal_otp_usb_white_label_locked());
    property_out_bool(ctx, "otp", "bootsel_led_supported", furi_hal_otp_bootsel_led_supported());
    // False on a board without a BOOTSEL LED
    property_out_bool(ctx, "otp", "bootsel_led", furi_hal_otp_bootsel_led_enabled());

    // Signatures that verify with the key block 3 carries; a trusted device has
    // that key's name too
    property_out_bool(ctx, "otp", "sign_valid", furi_hal_otp_sign_valid());
    property_out_str(ctx, "otp", "key", furi_hal_otp_key_name());
}

// Holds each property back until the next one comes: only the end tells which is last
typedef struct {
    PropertyValueCallback out;
    void* context;
    FuriString* key;
    FuriString* value;
    bool held;
} FuriHalInfoHold;

static void furi_hal_info_hold(const char* key, const char* value, bool last, void* context) {
    UNUSED(last);
    FuriHalInfoHold* hold = context;
    if(hold->held) {
        hold->out(furi_string_get_cstr(hold->key), furi_string_get_cstr(hold->value), false, hold->context);
    }
    furi_string_set(hold->key, key);
    furi_string_set(hold->value, value);
    hold->held = true;
}

void furi_hal_info_get(PropertyValueCallback out, char sep, void* context) {
    FuriString* key = furi_string_alloc();
    FuriString* value = furi_string_alloc();
    FuriString* temp_str = furi_string_alloc();

    FuriHalInfoHold hold = {.out = out, .context = context, .key = furi_string_alloc(), .value = furi_string_alloc()};
    PropertyValueContext property_context = {.key = key, .value = value, .out = furi_hal_info_hold, .sep = sep, .last = false, .context = &hold};

    // Firmware version
    const Version* firmware_version = version_get();
    if(firmware_version) {
        if(sep == '.') {
            property_value_out(&property_context, NULL, 4, FURI_HAL_MCU_INFO_NAME, "firmware", "commit", "hash", version_get_githash(firmware_version));
            property_value_out(&property_context, NULL, 4, FURI_HAL_MCU_INFO_NAME, "firmware", "branch", "name", version_get_gitbranch(firmware_version));
        } else {
            property_value_out(&property_context, NULL, 3, FURI_HAL_MCU_INFO_NAME, "firmware", "commit", version_get_githash(firmware_version));
            property_value_out(&property_context, NULL, 3, FURI_HAL_MCU_INFO_NAME, "firmware", "branch", version_get_gitbranch(firmware_version));
        }

        property_value_out(
            &property_context, NULL, 4, FURI_HAL_MCU_INFO_NAME, "firmware", "commit", "dirty", version_get_dirty_flag(firmware_version) ? "true" : "false");

        property_value_out(&property_context, NULL, 3, FURI_HAL_MCU_INFO_NAME, "firmware", "version", version_get_version(firmware_version));
        property_value_out(&property_context, NULL, 3, FURI_HAL_MCU_INFO_NAME, "firmware", "builddate", version_get_builddate(firmware_version));
        property_value_out(&property_context, "%d", 3, FURI_HAL_MCU_INFO_NAME, "firmware", "target", version_get_target(firmware_version));

        uint16_t api_version_major, api_version_minor;
        furi_hal_info_get_api_version(&api_version_major, &api_version_minor);
        property_value_out(&property_context, "%d", 4, FURI_HAL_MCU_INFO_NAME, "firmware", "api", "major", api_version_major);
        property_value_out(&property_context, "%d", 4, FURI_HAL_MCU_INFO_NAME, "firmware", "api", "minor", api_version_minor);

        property_value_out(&property_context, NULL, 4, FURI_HAL_MCU_INFO_NAME, "firmware", "origin", "fork", version_get_firmware_origin(firmware_version));
        property_value_out(&property_context, NULL, 4, FURI_HAL_MCU_INFO_NAME, "firmware", "origin", "git", version_get_git_origin(firmware_version));

        // Hardware UID
        format_bytes_hex(temp_str, furi_hal_version_uid(), furi_hal_version_uid_size());
        property_out_str(&property_context, "hardware", "uid", furi_string_get_cstr(temp_str));
    }

    furi_hal_info_get_otp(&property_context, temp_str);
    if(hold.held) {
        out(furi_string_get_cstr(hold.key), furi_string_get_cstr(hold.value), true, context);
    }

    furi_string_free(hold.key);
    furi_string_free(hold.value);
    furi_string_free(temp_str);
    furi_string_free(key);
    furi_string_free(value);
}
