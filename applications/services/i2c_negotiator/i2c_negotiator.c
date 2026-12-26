#include "i2c_negotiator.h"
#include "i2c_negotiator_i.h"
#include <furi.h>
#include <i2c_intercom/i2c_registers.h>
#include <i2c_intercom/i2c_registers_map.h>

#define TAG "I2CNegotiator"

#define I2C_NEGOTIATOR_QUEUE_SIZE 32

// Register writes the queue had no room for. Counted here and logged by the
// queue worker: the callbacks run in the register software interrupt, and a
// log line there would hold up every write queued after it.
volatile uint32_t i2c_negotiator_dropped_messages;

// Input event
static bool i2c_negotiator_input_event_glue(InputEvent* event, void* context) {
    UNUSED(context);
    furi_check(event);
    if(event->type == InputTypePress) {
        with_i2c_register({
            if(i2c_register_update(I2C_BUTTONS_STATE_REG_ADDRESS, event->key, event->key)) {
                // issue interrupt if button state is changed
                i2c_register_set_interrupt(I2C_INPUT_INTERRUPT_REG_ADDRESS, 1 << I2C_INPUT_INTERRUPT_REG_BIT_BUTTONS);
            }
        });
    } else if(event->type == InputTypeRelease) {
        with_i2c_register({
            if(i2c_register_update(I2C_BUTTONS_STATE_REG_ADDRESS, 0, event->key)) {
                // issue interrupt if button state is changed
                i2c_register_set_interrupt(I2C_INPUT_INTERRUPT_REG_ADDRESS, 1 << I2C_INPUT_INTERRUPT_REG_BIT_BUTTONS);
            }
        });
    }

    // we dont consume the event in any case
    return false;
}

// Sw button event
bool i2c_negotiator_input_sw_button_event(SwInputKey key, bool pressed, void* context) {
    UNUSED(context);
    furi_check(key & SwKeyMask);
    FURI_LOG_I(TAG, "SW button event: key=0x%04X pressed=%d", key, pressed);

    with_i2c_register({
        if(pressed) {
            if(i2c_register_update(I2C_SW_BUTTONS_STATE_REG_ADDRESS, key, key)) {
                // issue interrupt if button state is changed
                i2c_register_set_interrupt(I2C_INPUT_INTERRUPT_REG_ADDRESS, 1 << I2C_INPUT_INTERRUPT_REG_BIT_SW_BUTTONS);
            }
        } else {
            if(i2c_register_update(I2C_SW_BUTTONS_STATE_REG_ADDRESS, 0, key)) {
                // issue interrupt if button state is changed
                i2c_register_set_interrupt(I2C_INPUT_INTERRUPT_REG_ADDRESS, 1 << I2C_INPUT_INTERRUPT_REG_BIT_SW_BUTTONS);
            }
        }
    });

    // we dont consume the event in any case
    return false;
}

void i2c_negotiator_backlight_led_brightness_set(I2CNegotiator* instance, uint16_t value) {
    led_set_brightness(instance->led, LedGroupDisplayBacklight, value & 0xFF);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_backlight_led_brightness_set);

void i2c_negotiator_backlight_time_set(I2CNegotiator* instance, uint16_t value) {
    led_backlight_set_time(instance->led, value * 100);
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_backlight_time_set);

void i2c_negotiator_backlight_control_set(I2CNegotiator* instance, uint16_t value) {
    led_backlight_timeout_control(instance->led, value & (1 << I2C_BACKLIGHT_CONTROL_REG_BIT_PING), value & (1 << I2C_BACKLIGHT_CONTROL_REG_BIT_OVERRIDE));
}
I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(i2c_negotiator_backlight_control_set);

// Internal functions
static void i2c_negotiator_queue_worker(FuriEventLoopObject* object, void* context) {
    furi_check(context);
    I2CNegotiator* instance = context;
    I2CNegotiatorI2CMessage message;
    while(furi_message_queue_get(object, &message, 0) == FuriStatusOk) {
        furi_check(message.fn);
        message.fn(instance, message.value);
    }

    uint32_t dropped = i2c_negotiator_dropped_messages;
    if(dropped != instance->dropped_messages_logged) {
        FURI_LOG_E(TAG, "%lu register writes dropped: queue full", dropped - instance->dropped_messages_logged);
        instance->dropped_messages_logged = dropped;
    }
}

static void i2c_negotiator_backlight_led_brightness_callback(const void* item, void* context) {
    UNUSED(context);
    uint8_t* brightness = (uint8_t*)item;
    with_i2c_register({ i2c_register_update(I2C_BACKLIGHT_LEVEL, *brightness, 0xFF); });
}

static void i2c_negotiator_backlight_timeout_callback(const void* item, void* context) {
    UNUSED(context);
    uint32_t* timeout = (uint32_t*)item;
    with_i2c_register({ i2c_register_update(I2C_BACKLIGHT_TIMEOUT, *timeout / 100, 0xFFFF); });
}

static void i2c_negotiator_setup_backlight(I2CNegotiator* instance) {
    i2c_register_add_writable(I2C_BACKLIGHT_LEVEL, 0, i2c_negotiator_backlight_led_brightness_set_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_BACKLIGHT_TIMEOUT, 0, i2c_negotiator_backlight_time_set_message, instance->negotiator_queue);
    i2c_register_add_writable(I2C_BACKLIGHT_CONTROL, 0, i2c_negotiator_backlight_control_set_message, instance->negotiator_queue);
    furi_state_subscribe(led_get_brightness_state(instance->led, LedGroupDisplayBacklight), i2c_negotiator_backlight_led_brightness_callback, NULL);
    furi_state_subscribe(led_get_backlight_time_state(instance->led), i2c_negotiator_backlight_timeout_callback, NULL);
}

I2CNegotiator* i2c_negotiator_alloc() {
    I2CNegotiator* instance = malloc(sizeof(I2CNegotiator));
    instance->gui = furi_record_open(RECORD_GUI);
    i2c_registers_owner_begin(RECORD_I2C_NEGOTIATOR);
    instance->led = furi_record_open(RECORD_LEDS);
    instance->event_loop = furi_event_loop_alloc();

    instance->negotiator_queue = furi_message_queue_alloc(I2C_NEGOTIATOR_QUEUE_SIZE, sizeof(I2CNegotiatorI2CMessage));

    {
        // Input
        // Interrupt register
        i2c_register_add_interrupt(I2C_INPUT_INTERRUPT_REG_ADDRESS, I2C_INPUT_INTERRUPT_MASK_REG_ADDRESS, I2C_STATUS_REG_BIT_INPUT);

        // Buttons state
        i2c_register_add_readable(I2C_BUTTONS_STATE_REG_ADDRESS, 0);

        // SW buttons state
        i2c_register_add_readable(I2C_SW_BUTTONS_STATE_REG_ADDRESS, 0);

        i2c_negotiator_setup_backlight(instance);

        i2c_negotiator_board_setup(instance);
    }

    furi_event_loop_subscribe_message_queue(instance->event_loop, instance->negotiator_queue, FuriEventLoopEventIn, i2c_negotiator_queue_worker, instance);

    gui_add_unhandled_input_callback(instance->gui, i2c_negotiator_input_event_glue, instance);

    furi_record_create(RECORD_I2C_NEGOTIATOR, instance);

    return instance;
}

int32_t i2c_negotiator_srv(void* p) {
    UNUSED(p);
    furi_thread_set_current_priority(FuriThreadPriorityHigh);
    I2CNegotiator* instance = i2c_negotiator_alloc();

    furi_event_loop_run(instance->event_loop);

    return 0;
}
