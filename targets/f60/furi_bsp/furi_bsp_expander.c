#include <furi_bsp_expander.h>
#include <furi_hal_i2c_config.h>
#include <drivers/pcal6416/pcal6416.h>

#define TAG "BspExpander"

// Of the expander's inputs
#define EXPANDER_PIN_KEY1 (1 << 0)
#define EXPANDER_PIN_KEY2 (1 << 1)

static Pcal6416* expander = NULL;

void furi_bsp_expander_init(void) {
    furi_check(expander == NULL);

    expander = pcal6416_init(&furi_hal_i2c_handle_control, &gpio_expander_reset, &gpio_expander_int, PCAL6416_ADDRESS_A0);
    if(expander) {
        FURI_LOG_I(TAG, "Initializing Expander");
        pcal6416_write_output(expander, 0x0000);
        // The unused pins too: they have pull-downs
        pcal6416_write_mode(expander, 0xFFFF);
    } else {
        FURI_LOG_E(TAG, "Failed to initialize Expander");
    }
}

bool furi_bsp_expander_is_initialized(FuriBspDevice* device) {
    if(device) {
        *device = expander ? FuriBspDeviceExpanderControl : 0;
    }
    return expander != NULL;
}

uint16_t furi_bsp_expander_control_read_buttons(void) {
    if(!expander) {
        FURI_LOG_E(TAG, "Not initialized Expander");
        return 0;
    }
    const uint16_t input = pcal6416_read_input(expander);
    uint16_t buttons = input & InputKeyMask & ~(InputKey1 | InputKey2);
    if(input & EXPANDER_PIN_KEY1) {
        buttons |= InputKey1;
    }
    if(input & EXPANDER_PIN_KEY2) {
        buttons |= InputKey2;
    }
    return buttons;
}

void furi_bsp_expander_control_attach_buttons_callback(FuriCallback callback, void* context) {
    furi_check(callback != NULL);
    if(expander) {
        pcal6416_set_input_callback(expander, callback, context);
    } else {
        FURI_LOG_E(TAG, "Not initialized Expander");
    }
}
