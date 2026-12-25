#include <furi_hal_i2c_config.h>
#include <drivers/pcal6416/pcal6416.h>

#include <furi_bsp_expander.h>

#define TAG "BspExpander"

// One expander on this board: the keys, on I2C0. Its pins are wired in another order
// than on f2, so reads are translated to InputKey, the layout the rest of the firmware
// and the host see. There is no main expander: its API reports nothing and switches
// nothing, and the host is never powered by this board.

typedef struct {
    Pcal6416* handle;
} ExpanderControl;

static ExpanderControl* expander_control = NULL;

static const struct {
    KeyExp exp;
    InputKey key;
} key_map[] = {
    {KeyExpKey1, InputKey1},
    {KeyExpKey2, InputKey2},
    {KeyExpKey3, InputKey3},
    {KeyExpKey4, InputKey4},
    {KeyExpKey5, InputKey5},
    {KeyExpSw, InputKeySw},
    {KeyExpBack, InputKeyBack},
    {KeyExpDown, InputKeyDown},
    {KeyExpRight, InputKeyRight},
    {KeyExpOk, InputKeyOk},
    {KeyExpLeft, InputKeyLeft},
    {KeyExpUp, InputKeyUp},
};

static void furi_bsp_show_error_message_control_expander(void) {
    FURI_LOG_E(TAG, "Not initialized Control Expander");
}

void furi_bsp_expander_init(void) {
    furi_check(expander_control == NULL);

    expander_control = malloc(sizeof(ExpanderControl));
    expander_control->handle = pcal6416_init(&furi_hal_i2c_handle_control, &gpio_expander_reset, &gpio_expander_int, PCAL6416_ADDRESS_A0);
    if(expander_control->handle) {
        FURI_LOG_I(TAG, "Initializing Control Expander");
        pcal6416_write_output(expander_control->handle, 0x0000); // P14-P17 are pulled down: drive them low
        pcal6416_write_mode(expander_control->handle, KeyExpMask);
    } else {
        FURI_LOG_E(TAG, "Failed to initialize Control Expander");
    }
}

bool furi_bsp_expander_is_initialized(FuriBspDevice* device) {
    bool control_initialized = expander_control != NULL && expander_control->handle != NULL;

    if(device) {
        *device = control_initialized ? FuriBspDeviceExpanderControl : 0;
    }

    return control_initialized;
}

// Pin levels, as on f2: a pressed key reads 0. Keys this board lacks read released.
uint16_t furi_bsp_expander_control_read_buttons(void) {
    furi_assert(expander_control != NULL);
    if(!expander_control->handle) {
        furi_bsp_show_error_message_control_expander();
        return 0;
    }

    const uint16_t pins = pcal6416_read_input(expander_control->handle);
    uint16_t levels = InputKeyMask;
    for(size_t i = 0; i < COUNT_OF(key_map); i++) {
        if(!(pins & key_map[i].exp)) {
            levels &= ~key_map[i].key;
        }
    }
    return levels;
}

void furi_bsp_expander_control_attach_buttons_callback(FuriCallback callback, void* context) {
    furi_check(callback != NULL);
    if(expander_control->handle) {
        pcal6416_set_input_callback(expander_control->handle, callback, context);
    } else {
        furi_bsp_show_error_message_control_expander();
    }
}

void furi_bsp_expander_control_led_power(uint16_t led_mask) {
    UNUSED(led_mask);
}

// Main expander: absent

uint16_t furi_bsp_expander_main_read_input(void) {
    return 0;
}

void furi_bsp_expander_main_write_output(uint16_t output_mask) {
    UNUSED(output_mask);
}

uint16_t furi_bsp_expander_main_read_output(void) {
    return 0;
}

bool furi_bsp_expander_main_modify_output(uint16_t mask, uint16_t value) {
    UNUSED(mask);
    UNUSED(value);
    return false;
}

InputExpMain furi_bsp_expander_main_get_low_inputs(void) {
    return 0;
}

void furi_bsp_expander_main_set_control(FuriBspControlExpanderMain control) {
    UNUSED(control);
}

FuriBspControlExpanderMain furi_bsp_expander_main_get_control_state(void) {
    return FuriBspControlExpanderMainMcu;
}

bool furi_bsp_expander_up_ports_power_acquire(void) {
    return false;
}

void furi_bsp_expander_up_ports_power_release(void) {
}

void furi_bsp_expander_main_attach_gpio_5v0_flt_callback(FuriCallback callback, void* context) {
    UNUSED(callback);
    UNUSED(context);
}

void furi_bsp_expander_main_attach_gpio_3v3_flt_callback(FuriCallback callback, void* context) {
    UNUSED(callback);
    UNUSED(context);
}

void furi_bsp_expander_main_attach_bq2579x_callback(FuriCallback callback, void* context) {
    UNUSED(callback);
    UNUSED(context);
}

void furi_bsp_expander_main_attach_fusb302_callback(FuriCallback callback, void* context) {
    UNUSED(callback);
    UNUSED(context);
}

void furi_bsp_expander_main_attach_mux_vconn_fault_callback(FuriCallback callback, void* context) {
    UNUSED(callback);
    UNUSED(context);
}

void furi_bsp_expander_main_attach_type_c_up_sw_pg_callback(FuriCallback callback, void* context) {
    UNUSED(callback);
    UNUSED(context);
}

void furi_bsp_expander_main_attach_type_a_up_sw_pg_callback(FuriCallback callback, void* context) {
    UNUSED(callback);
    UNUSED(context);
}

void furi_bsp_main_reset(void) {
}
