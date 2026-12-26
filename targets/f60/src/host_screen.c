#include <furi.h>
#include <furi_hal_resources.h>
#include <gui/gui.h>
#include <gui/clay_helper.h>
#include <desktop/desktop.h>
#include <host/host.h>
#include <host_usb.h>
#include <i2c_intercom/i2c_registers.h>
#include <i2c_intercom/i2c_registers_map.h>
#include <i2c_negotiator/i2c_negotiator.h>
#include <drivers/display/display_jd9853_reg.h>
#include <drivers/pio_get_frame/pio_get_frame.h>

// Shows the frames of the host on the header, over the desktop's own screen.
// A host that only sends frames and never reports its state is shown too; its
// last frame stays when it goes, which the board cannot see.
// A program with a session over USB takes the screen and the buttons from it.

#define TAG "HostScreen"

#define HOST_SCREEN_QUEUE_SIZE     8
// A frame not drawn in this time is covered by a test app
#define HOST_SCREEN_USB_COVERED_MS 100
// Under the test apps: they keep the display while they run
#define HOST_SCREEN_USB_PRIORITY   (GuiViewPriorityApplication - 1)
#define HOST_SCREEN_PRIORITY       (GuiViewPriorityApplication - 2)

typedef struct {
    Image frame;
} HostScreenModel;

typedef enum {
    HostScreenMessageFrame,
    HostScreenMessageHostState,
    HostScreenMessageUsb,
} HostScreenMessageType;

typedef struct {
    Image image;
    uint32_t frame; // 0: none yet, black
    uint32_t drawn_frame;
} HostScreenUsbModel;

typedef struct {
    HostScreenMessageType type;
    uint8_t* frame;
} HostScreenMessage;

typedef struct {
    Gui* gui;
    View* view;
    View* usb_view;
    Host* host;
    FuriMessageQueue* queue;
    uint32_t usb_session; // the one that has the screen, 0: none
    uint32_t usb_frame;
    uint32_t usb_frame_at;
    volatile uint32_t usb_shown_frame;
} HostScreen;

static bool host_screen_layout(void* context) {
    HostScreenModel* model = context;
    CLAY(
        CLAY_APP_ID("Frame"),
        {
            .layout = {.sizing = {.width = CLAY_SIZING_FIXED(JD9853_WIDTH), .height = CLAY_SIZING_FIXED(JD9853_HEIGHT)}},
            .image = {.imageData = &model->frame},
        }) {
    }
    return false;
}

static void host_screen_usb_shown(HostScreen* instance, uint32_t frame) {
    // Not again, and not an older one after a newer one was covered
    if((int32_t)(frame - instance->usb_shown_frame) > 0) {
        instance->usb_shown_frame = frame;
        host_usb_frame_shown(frame);
    }
}

static bool host_screen_usb_layout(void* context) {
    HostScreenUsbModel* model = context;
    model->drawn_frame = model->frame;
    CLAY(
        CLAY_APP_ID("Usb"),
        {
            .backgroundColor = COLOR_BLACK,
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
            .image = {.imageData = model->frame ? &model->image : NULL},
        }) {
    }
    return false;
}

// In the GUI thread, once a redraw has gone to the display
static void host_screen_framebuffer_callback(const uint8_t* data, size_t width, size_t height, void* context) {
    UNUSED(data);
    UNUSED(width);
    UNUSED(height);
    HostScreen* instance = context;
    uint32_t drawn_frame;
    with_view_model(instance->usb_view, HostScreenUsbModel * model, { drawn_frame = model->drawn_frame; }, false);
    host_screen_usb_shown(instance, drawn_frame);
}

static bool host_screen_usb_input(InputEvent* event, void* context) {
    UNUSED(context);
    if(event->type == InputTypePress || event->type == InputTypeRelease) {
        host_usb_button(event->key, event->type == InputTypePress);
    }
    return true;
}

static void __isr __not_in_flash_func(host_screen_frame_isr)(uint8_t* data, size_t size, void* context) {
    UNUSED(size);
    HostScreen* instance = context;
    const HostScreenMessage message = {.type = HostScreenMessageFrame, .frame = data};
    // Full: this frame is lost, the ones before it are still to be shown
    furi_message_queue_put(instance->queue, &message, 0);
}

static void host_screen_state_callback(const void* message, void* context) {
    UNUSED(message);
    HostScreen* instance = context;
    const HostScreenMessage changed = {.type = HostScreenMessageHostState};
    furi_check(furi_message_queue_put(instance->queue, &changed, FuriWaitForever) == FuriStatusOk);
}

// In the USB service thread
static void host_screen_usb_callback(void* context) {
    HostScreen* instance = context;
    const HostScreenMessage changed = {.type = HostScreenMessageUsb};
    // Full: the session and the frame are looked at after every message
    furi_message_queue_put(instance->queue, &changed, 0);
}

// A host that boots or restarts has no screen: a frame sent on the way down does
// not bring it back
static bool host_screen_is_expected(HostState state) {
    return state == HostStateOff || state == HostStateRunning || state == HostStateNotResponding;
}

static void host_screen_show(HostScreen* instance, uint8_t* data) {
    with_view_model(instance->view, HostScreenModel * model, { model->frame.data = data; }, false);
    view_set_enabled(instance->view, true);
    if(!instance->usb_session && !desktop_get_running_app_id()) {
        gui_push_frame(instance->gui, data);
    }
}

static void host_screen_hide(HostScreen* instance) {
    view_set_enabled(instance->view, false);
    gui_clear_frame(instance->gui);
}

static void host_screen_usb_take(HostScreen* instance) {
    view_set_enabled(instance->usb_view, true);
    // Takes the GUI lock: a button event on its way to the header is through
    gui_clear_frame(instance->gui);
    with_i2c_register({
        if(i2c_register_update(I2C_BUTTONS_STATE_REG_ADDRESS, 0, 0xFFFF)) {
            i2c_register_set_interrupt(I2C_INPUT_INTERRUPT_REG_ADDRESS, 1 << I2C_INPUT_INTERRUPT_REG_BIT_BUTTONS);
        }
    });
}

static void host_screen_request_frame(void) {
    with_i2c_register({ i2c_register_set_interrupt(I2C_SYSTEM_INTERRUPT_REG_ADDRESS, 1 << I2C_SYSTEM_INTERRUPT_REG_BIT_FRAME); });
}

static void host_screen_usb_give_back(HostScreen* instance) {
    view_set_enabled(instance->usb_view, false);
    gui_clear_frame(instance->gui);
    host_screen_request_frame();
}

static void host_screen_usb_update_frame(HostScreen* instance) {
    const uint32_t frame = host_usb_get_frame();
    if(frame == instance->usb_frame) {
        return;
    }
    instance->usb_frame = frame;
    instance->usb_frame_at = furi_get_tick();
    with_view_model(
        instance->usb_view,
        HostScreenUsbModel * model,
        {
            model->frame = frame;
            // Kept for black: a redraw reads it after the layout, without the lock
            if(frame) {
                model->image.data = host_usb_get_frame_data(frame);
            }
        },
        true);
}

static void host_screen_usb_update_session(HostScreen* instance) {
    const uint32_t session = host_usb_get_session();
    if(session == instance->usb_session) {
        return;
    }
    const bool had_screen = instance->usb_session != 0;
    instance->usb_session = session;
    if(session && !had_screen) {
        host_screen_usb_take(instance);
    } else if(!session) {
        host_screen_usb_give_back(instance);
    }
    if(session) {
        FURI_LOG_I(TAG, "USB session %lu opened", (unsigned long)session);
    } else {
        FURI_LOG_I(TAG, "USB session closed");
    }
}

int32_t host_screen_srv(void* p) {
    UNUSED(p);
    HostScreen* instance = malloc(sizeof(HostScreen));
    instance->queue = furi_message_queue_alloc(HOST_SCREEN_QUEUE_SIZE, sizeof(HostScreenMessage));
    instance->gui = furi_record_open(RECORD_GUI);

    instance->view = view_alloc();
    view_allocate_model(instance->view, ViewModelTypeLockFree, sizeof(HostScreenModel));
    with_view_model(
        instance->view,
        HostScreenModel * model,
        {
            model->frame.format = ImageFormatRawGray8;
            model->frame.width = JD9853_WIDTH;
            model->frame.height = JD9853_HEIGHT;
        },
        false);
    view_set_layout_callback(instance->view, host_screen_layout);
    view_set_enabled(instance->view, false);
    gui_add_view(instance->gui, instance->view, HOST_SCREEN_PRIORITY);

    instance->usb_view = view_alloc();
    view_allocate_model(instance->usb_view, ViewModelTypeLocking, sizeof(HostScreenUsbModel));
    with_view_model(
        instance->usb_view,
        HostScreenUsbModel * model,
        {
            model->image.format = ImageFormatRawGray8;
            model->image.width = JD9853_WIDTH;
            model->image.height = JD9853_HEIGHT;
        },
        false);
    view_set_layout_callback(instance->usb_view, host_screen_usb_layout);
    view_set_input_callback(instance->usb_view, host_screen_usb_input, instance);
    view_set_enabled(instance->usb_view, false);
    gui_add_view(instance->gui, instance->usb_view, HOST_SCREEN_USB_PRIORITY);

    instance->host = furi_record_open(RECORD_HOST);
    furi_pubsub_subscribe(host_get_pubsub(instance->host), host_screen_state_callback, instance);

    PioGetFrame* receiver = pio_get_frame_init(&gpio_cpu_spi_cs, &gpio_cpu_spi_sck, &gpio_cpu_spi_mosi);
    pio_get_frame_set_callback_rx(receiver, host_screen_frame_isr, instance);
    // The host may have answered an earlier request before the receiver was on
    if(host_get_state(instance->host) == HostStateRunning) {
        host_screen_request_frame();
    }

    gui_add_framebuffer_callback(instance->gui, host_screen_framebuffer_callback, instance);

    // The registers a program reaches over USB
    furi_record_open(RECORD_I2C_NEGOTIATOR);
    host_usb_start(host_screen_usb_callback, instance);

    while(1) {
        uint32_t timeout = FuriWaitForever;
        if(instance->usb_frame && instance->usb_shown_frame != instance->usb_frame) {
            const uint32_t covered = furi_ms_to_ticks(HOST_SCREEN_USB_COVERED_MS);
            const uint32_t waited = furi_get_tick() - instance->usb_frame_at;
            if(waited >= covered) {
                host_screen_usb_shown(instance, instance->usb_frame);
                continue;
            }
            timeout = covered - waited;
        }
        HostScreenMessage message;
        if(furi_message_queue_get(instance->queue, &message, timeout) != FuriStatusOk) {
            continue;
        }

        const HostState state = host_get_state(instance->host);
        if(message.type == HostScreenMessageFrame) {
            if(host_screen_is_expected(state)) {
                host_screen_show(instance, message.frame);
            }
        } else if(message.type == HostScreenMessageHostState) {
            if(state != HostStateRunning && state != HostStateNotResponding) {
                FURI_LOG_I(TAG, "Host went down");
                host_screen_hide(instance);
            }
        }
        host_screen_usb_update_frame(instance);
        host_screen_usb_update_session(instance);
    }

    return 0;
}
