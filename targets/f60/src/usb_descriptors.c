#include <usb_descriptors.h>
#include <furi.h>
#include <furi_hal_usb.h>
#include <pico/unique_id.h>

#define USB_ITF_CDC (0) // and 1, its data interface
#define USB_ITF_MAX (3)

#define USB_EP_CDC_NOTIFY (0x81)
#define USB_EP_CDC_OUT    (0x02)
#define USB_EP_CDC_IN     (0x82)
#define USB_EP_HOST_OUT   (0x03)
#define USB_EP_HOST_IN    (0x83)
#define USB_EP_SIZE       (64)

enum {
    UsbStringLanguage,
    UsbStringManufacturer,
    UsbStringProduct,
    UsbStringSerial,
    UsbStringCdc,
    UsbStringHost,
};

static const tusb_desc_device_t usb_device_descriptor = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0210, // Windows asks for the BOS descriptor from 2.1 on
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = FURI_HAL_USB_VID,
    .idProduct = FURI_HAL_USB_PID,
    .bcdDevice = 0x0100,
    .iManufacturer = UsbStringManufacturer,
    .iProduct = UsbStringProduct,
    .iSerialNumber = UsbStringSerial,
    .bNumConfigurations = 1,
};

static const uint8_t usb_configuration_descriptor[] = {
    TUD_CONFIG_DESCRIPTOR(1, USB_ITF_MAX, 0, TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_VENDOR_DESC_LEN, 0, 100),
    TUD_CDC_DESCRIPTOR(USB_ITF_CDC, UsbStringCdc, USB_EP_CDC_NOTIFY, 8, USB_EP_CDC_OUT, USB_EP_CDC_IN, USB_EP_SIZE),
    TUD_VENDOR_DESCRIPTOR(USB_ITF_HOST, UsbStringHost, USB_EP_HOST_OUT, USB_EP_HOST_IN, USB_EP_SIZE),
};

// Microsoft OS 2.0 descriptors: Windows binds WinUSB to the vendor interface
// and gives it the interface GUID programs find it by

#define USB_MS_OS_20_PROPERTY_NAME  u"DeviceInterfaceGUIDs"
#define USB_MS_OS_20_PROPERTY_VALUE u"{3B84BF2F-36A6-4105-BD8D-2D615886D328}\0" // a list: one more zero ends it
#define USB_MS_OS_20_REG_MULTI_SZ   (7)
#define USB_MS_OS_20_WINDOWS_8_1    (0x06030000)

typedef struct TU_ATTR_PACKED {
    struct TU_ATTR_PACKED {
        uint16_t length;
        uint16_t type;
        uint32_t windows_version;
        uint16_t total_length;
    } set;
    struct TU_ATTR_PACKED {
        uint16_t length;
        uint16_t type;
        uint8_t configuration;
        uint8_t reserved;
        uint16_t total_length;
    } configuration;
    struct TU_ATTR_PACKED {
        uint16_t length;
        uint16_t type;
        uint8_t first_interface;
        uint8_t reserved;
        uint16_t total_length;
    } function;
    struct TU_ATTR_PACKED {
        uint16_t length;
        uint16_t type;
        char compatible_id[8];
        char sub_compatible_id[8];
    } compatible_id;
    struct TU_ATTR_PACKED {
        uint16_t length;
        uint16_t type;
        uint16_t data_type;
        uint16_t name_length;
        uint16_t name[COUNT_OF(USB_MS_OS_20_PROPERTY_NAME)];
        uint16_t value_length;
        uint16_t value[COUNT_OF(USB_MS_OS_20_PROPERTY_VALUE)];
    } property;
} UsbMsOs20Descriptor;

static const UsbMsOs20Descriptor usb_ms_os_20_descriptor = {
    .set =
        {
            .length = sizeof(usb_ms_os_20_descriptor.set),
            .type = MS_OS_20_SET_HEADER_DESCRIPTOR,
            .windows_version = USB_MS_OS_20_WINDOWS_8_1,
            .total_length = sizeof(UsbMsOs20Descriptor),
        },
    .configuration =
        {
            .length = sizeof(usb_ms_os_20_descriptor.configuration),
            .type = MS_OS_20_SUBSET_HEADER_CONFIGURATION,
            .total_length = sizeof(UsbMsOs20Descriptor) - offsetof(UsbMsOs20Descriptor, configuration),
        },
    .function =
        {
            .length = sizeof(usb_ms_os_20_descriptor.function),
            .type = MS_OS_20_SUBSET_HEADER_FUNCTION,
            .first_interface = USB_ITF_HOST,
            .total_length = sizeof(UsbMsOs20Descriptor) - offsetof(UsbMsOs20Descriptor, function),
        },
    .compatible_id =
        {
            .length = sizeof(usb_ms_os_20_descriptor.compatible_id),
            .type = MS_OS_20_FEATURE_COMPATBLE_ID,
            .compatible_id = "WINUSB",
        },
    .property =
        {
            .length = sizeof(usb_ms_os_20_descriptor.property),
            .type = MS_OS_20_FEATURE_REG_PROPERTY,
            .data_type = USB_MS_OS_20_REG_MULTI_SZ,
            .name_length = sizeof(USB_MS_OS_20_PROPERTY_NAME),
            .name = USB_MS_OS_20_PROPERTY_NAME,
            .value_length = sizeof(USB_MS_OS_20_PROPERTY_VALUE),
            .value = USB_MS_OS_20_PROPERTY_VALUE,
        },
};

static const uint8_t usb_bos_descriptor[] = {
    TUD_BOS_DESCRIPTOR(TUD_BOS_DESC_LEN + TUD_BOS_MICROSOFT_OS_DESC_LEN, 1),
    TUD_BOS_MS_OS_20_DESCRIPTOR(sizeof(UsbMsOs20Descriptor), USB_VENDOR_REQUEST_MS_OS_20),
};

const uint8_t* tud_descriptor_device_cb(void) {
    return (const uint8_t*)&usb_device_descriptor;
}

const uint8_t* tud_descriptor_configuration_cb(uint8_t index) {
    UNUSED(index);
    return usb_configuration_descriptor;
}

const uint8_t* tud_descriptor_bos_cb(void) {
    return usb_bos_descriptor;
}

bool usb_descriptors_ms_os_20_request(uint8_t rhport, const tusb_control_request_t* request) {
    const uint16_t index = 7; // MS_OS_20_DESCRIPTOR_INDEX
    if(request->bmRequestType_bit.direction != TUSB_DIR_IN || request->wIndex != index) {
        return false;
    }
    return tud_control_xfer(rhport, request, (void*)&usb_ms_os_20_descriptor, sizeof(usb_ms_os_20_descriptor));
}

const uint16_t* tud_descriptor_string_cb(uint8_t index, uint16_t language) {
    UNUSED(language);
    static uint16_t descriptor[1 + 32];
    char serial[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    const char* text;

    switch(index) {
    case UsbStringLanguage:
        descriptor[0] = (TUSB_DESC_STRING << 8) | 4;
        descriptor[1] = 0x0409; // English (United States)
        return descriptor;
    case UsbStringManufacturer:
        text = "Flipper FZCO";
        break;
    case UsbStringProduct:
        text = FURI_HAL_USB_PRODUCT;
        break;
    case UsbStringSerial:
        pico_get_unique_board_id_string(serial, sizeof(serial));
        text = serial;
        break;
    case UsbStringCdc:
        text = FURI_HAL_USB_PRODUCT " CLI";
        break;
    case UsbStringHost:
        text = FURI_HAL_USB_PRODUCT " display and buttons";
        break;
    default:
        return NULL;
    }

    const size_t length = strlen(text);
    furi_check(length < COUNT_OF(descriptor));
    for(size_t i = 0; i < length; i++) {
        descriptor[1 + i] = text[i];
    }
    descriptor[0] = (TUSB_DESC_STRING << 8) | (2 * length + 2);
    return descriptor;
}
