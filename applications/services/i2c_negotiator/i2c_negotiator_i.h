#pragma once
#include <furi.h>
#include <gui/gui.h>
#include <led/led.h>

typedef struct I2CNegotiator I2CNegotiator;
typedef struct Haptic Haptic;

struct I2CNegotiator {
    Gui* gui;
    FuriEventLoop* event_loop;
    FuriMessageQueue* negotiator_queue;
    Led* led;
    Haptic* haptic; // only where the board has one
    uint32_t dropped_messages_logged;
};

typedef void (*I2CNegotiatorMessageFunction)(I2CNegotiator* instance, uint16_t value);

typedef struct {
    I2CNegotiatorMessageFunction fn;
    uint16_t value;
} I2CNegotiatorI2CMessage;

extern volatile uint32_t i2c_negotiator_dropped_messages;

#define I2C_NEGOTIATOR_REGISTER_MESSAGE_FROM_IRQ(func)                                                  \
    void func##_message(void* context, uint16_t address, uint16_t value) {                              \
        UNUSED(address);                                                                                \
        furi_check(context);                                                                            \
        FuriMessageQueue* queue = context;                                                              \
        I2CNegotiatorI2CMessage message = {.fn = func, .value = value};                                 \
        FuriStatus stat = furi_message_queue_put(queue, &message, 0);                                   \
        furi_check(stat != FuriStatusErrorParameter);                                                   \
        if(stat != FuriStatusOk) i2c_negotiator_dropped_messages = i2c_negotiator_dropped_messages + 1; \
    }

// Adds the parts below that the board has. Implemented by the target in
// src/i2c_negotiator_board.c.
void i2c_negotiator_board_setup(I2CNegotiator* instance);

void i2c_negotiator_setup_touchpad(I2CNegotiator* instance);
void i2c_negotiator_setup_headphones(I2CNegotiator* instance);
void i2c_negotiator_setup_leds(I2CNegotiator* instance);
void i2c_negotiator_setup_haptic(I2CNegotiator* instance);
