#include <furi.h>
#include <furi_hal_resources.h>
#include <gui/gui.h>
#include <gui/clay_helper.h>
#include <desktop/desktop.h>
#include <host/host.h>
#include <drivers/display/display_jd9853_reg.h>
#include <drivers/pio_get_frame/pio_get_frame.h>
#include <i2c_intercom/i2c_registers.h>
#include <i2c_intercom/i2c_registers_map.h>

// Shows the frames of the host on the header, over the desktop's own screen.
// A host that only sends frames and never reports its state is shown too; its
// last frame stays when it goes, which the board cannot see.

#define TAG "HostScreen"

#define HOST_SCREEN_QUEUE_SIZE 8
// Under the test apps: they keep the display while they run
#define HOST_SCREEN_PRIORITY   (GuiViewPriorityApplication - 1)

typedef struct {
    Image frame;
} HostScreenModel;

typedef struct {
    uint8_t* frame; // NULL: the host's state changed
} HostScreenMessage;

typedef struct {
    Gui* gui;
    View* view;
    Host* host;
    FuriMessageQueue* queue;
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

static void __isr __not_in_flash_func(host_screen_frame_isr)(uint8_t* data, size_t size, void* context) {
    UNUSED(size);
    HostScreen* instance = context;
    const HostScreenMessage message = {.frame = data};
    // Full: this frame is lost, the ones before it are still to be shown
    furi_message_queue_put(instance->queue, &message, 0);
}

static void host_screen_state_callback(const void* message, void* context) {
    UNUSED(message);
    HostScreen* instance = context;
    const HostScreenMessage changed = {.frame = NULL};
    furi_check(furi_message_queue_put(instance->queue, &changed, FuriWaitForever) == FuriStatusOk);
}

// A host that boots or restarts has no screen: a frame sent on the way down does
// not bring it back
static bool host_screen_is_expected(HostState state) {
    return state == HostStateOff || state == HostStateRunning || state == HostStateNotResponding;
}

static void host_screen_show(HostScreen* instance, uint8_t* data) {
    with_view_model(instance->view, HostScreenModel * model, { model->frame.data = data; }, false);
    view_set_enabled(instance->view, true);
    if(!desktop_get_running_app_id()) {
        gui_push_frame(instance->gui, data);
    }
}

static void host_screen_hide(HostScreen* instance) {
    view_set_enabled(instance->view, false);
    gui_clear_frame(instance->gui);
}

static void host_screen_request_frame(void) {
    with_i2c_register({ i2c_register_set_interrupt(I2C_SYSTEM_INTERRUPT_REG_ADDRESS, 1 << I2C_SYSTEM_INTERRUPT_REG_BIT_FRAME); });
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

    instance->host = furi_record_open(RECORD_HOST);
    furi_pubsub_subscribe(host_get_pubsub(instance->host), host_screen_state_callback, instance);

    PioGetFrame* receiver = pio_get_frame_init(&gpio_cpu_spi_cs, &gpio_cpu_spi_sck, &gpio_cpu_spi_mosi);
    pio_get_frame_set_callback_rx(receiver, host_screen_frame_isr, instance);
    // The host may have answered an earlier request before the receiver was on
    if(host_get_state(instance->host) == HostStateRunning) {
        host_screen_request_frame();
    }

    while(1) {
        HostScreenMessage message;
        furi_check(furi_message_queue_get(instance->queue, &message, FuriWaitForever) == FuriStatusOk);
        const HostState state = host_get_state(instance->host);
        if(message.frame) {
            if(host_screen_is_expected(state)) {
                host_screen_show(instance, message.frame);
            }
        } else if(state != HostStateRunning && state != HostStateNotResponding) {
            FURI_LOG_I(TAG, "Host went down");
            host_screen_hide(instance);
        }
    }

    return 0;
}
