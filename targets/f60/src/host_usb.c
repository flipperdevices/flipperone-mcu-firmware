#include <host_usb.h>
#include <usb_descriptors.h>
#include <furi.h>
#include <device/dcd.h>
#include <device/usbd_pvt.h>
#include <hardware/structs/usb.h>
#include <hardware/structs/usb_dpram.h>
#include <drivers/display/display_jd9853_reg.h>
#include <furi_hal_resources.h>
#include <i2c_intercom/i2c_registers.h>
#include <i2c_intercom/i2c_registers_map.h>
#include <lz4_stream/lz4_stream.h>
#include <updater/updater.h>

// Everything here belongs to the USB service thread, where TinyUSB calls the
// driver and the request callbacks. Other threads leave what they have in the
// button queue, in `tick` or in `shown_frame` and get host_usb_process() called there.
// It must not log: a writer holds the log while `log` on the USB CLI waits for
// this thread to send.

#define TAG "HostUsb"

#define HOST_USB_VERSION           (1)
#define HOST_USB_PACKET_SIZE       (64)
#define HOST_USB_STATE_MS          (500)
#define HOST_USB_TIMEOUT_MS        (2000)
#define HOST_USB_BUTTON_QUEUE      (16)
#define HOST_USB_EVENT_QUEUE       (32)
// One less than fits: a packet is always short and ends the program's read
#define HOST_USB_EVENTS_PER_PACKET (HOST_USB_PACKET_SIZE / sizeof(HostUsbEvent) - 1)

#define HOST_USB_FRAME_SIZE  (JD9853_WIDTH * JD9853_HEIGHT)
#define HOST_USB_FRAME_COUNT (2)
#define HOST_USB_FRAME_MAGIC (0x4C544346) // "FCTL"

typedef enum {
    HostUsbRequestInfo = 0x01,
    HostUsbRequestOpen = 0x02,
    HostUsbRequestClose = 0x03,
    HostUsbRequestStatus = 0x04,
    HostUsbRequestRegRead = 0x10,
    HostUsbRequestRegWrite = 0x11,
    HostUsbRequestBootStaged = 0x12,
} HostUsbRequest;

typedef enum {
    HostUsbCloseReasonNone = 0,
    HostUsbCloseReasonRequest = 1,
    HostUsbCloseReasonTimeout = 2,
    HostUsbCloseReasonBadHeader = 3,
    HostUsbCloseReasonBus = 4,
} HostUsbCloseReason;

typedef enum {
    HostUsbEventOpened = 1,
    HostUsbEventState = 2,
    HostUsbEventPress = 3,
    HostUsbEventRelease = 4,
    HostUsbEventFrame = 5,
    HostUsbEventClosed = 6,
} HostUsbEventType;

typedef struct {
    uint8_t type;
    uint8_t code;
    uint16_t buttons;
    uint32_t value;
} HostUsbEvent;
static_assert(sizeof(HostUsbEvent) == 8);

typedef enum {
    HostUsbFrameFormatRaw = 0,
    HostUsbFrameFormatLz4 = 1,

    HostUsbFrameFormatMax,
} HostUsbFrameFormat;

typedef struct {
    uint32_t magic;
    uint8_t format;
    uint8_t reserved[3];
    uint32_t id;
    uint32_t length;
} HostUsbFrameHeader;
static_assert(sizeof(HostUsbFrameHeader) == 16);

typedef struct {
    uint16_t version;
    uint16_t width;
    uint16_t height;
    uint16_t formats;
    uint16_t buttons;
    uint8_t reserved[6];
} HostUsbInfo;
static_assert(sizeof(HostUsbInfo) == 16);

typedef struct {
    InputKey key;
    bool pressed;
} HostUsbButton;

typedef struct {
    uint16_t address;
    uint16_t length;
    bool readable;
    bool writable;
} HostUsbRegisters;

// TinyUSB's own "busy" is of no use here: it is dropped with a halt, while the
// controller still has the buffer
typedef struct {
    uint8_t address; // 0: not open
    bool armed; // a packet is with the controller
    bool halted; // by the program, which takes that packet back
    uint8_t* packet;
    size_t length;
} HostUsbEndpoint;

// The stream of frames from the program, cut into packets anywhere
typedef struct {
    size_t packet_length; // of the last packet
    size_t packet_used; // the rest waits for a buffer
    union {
        HostUsbFrameHeader header;
        uint8_t header_bytes[sizeof(HostUsbFrameHeader)];
    };
    size_t header_used; // all of it: the payload is next
    size_t payload_used;
    Lz4Stream lz4;
} HostUsbReceiver;

typedef struct {
    HostUsbCallback callback; // NULL until host_usb_start()
    void* callback_context;
    Updater* updater;
    FuriMessageQueue* buttons_queue;
    FuriTimer* timer;
    bool tick;
    bool process_pending;

    volatile uint32_t session; // 0: none
    uint32_t last_session;
    HostUsbCloseReason close_reason;
    uint32_t alive_at; // when the program last read an event
    uint16_t buttons; // pressed in this session and still held
    bool override_set; // the backlight override, by this session

    HostUsbEvent events[HOST_USB_EVENT_QUEUE];
    size_t events_head;
    size_t events_count;
    bool events_lost;
    // Sent once the queue is empty, with the values of that moment
    bool state_due;
    bool closed_due;

    // Frame N is in buffer N % 2: one is with the screen, the next one comes into the other
    uint8_t* frames[HOST_USB_FRAME_COUNT];
    uint32_t last_frame;
    volatile uint32_t frame; // the last one if it is of this session, else 0
    uint32_t frame_id; // the program's
    bool frame_waits; // to be shown; until then the other buffer may be on the display
    volatile uint32_t shown_frame;
    HostUsbReceiver receiver;

    HostUsbEndpoint out;
    HostUsbEndpoint in;
} HostUsb;

static HostUsb host_usb;

CFG_TUD_MEM_SECTION CFG_TUSB_MEM_ALIGN static uint8_t host_usb_out_packet[HOST_USB_PACKET_SIZE];
CFG_TUD_MEM_SECTION CFG_TUSB_MEM_ALIGN static uint8_t host_usb_in_packet[HOST_USB_PACKET_SIZE];
static uint8_t host_usb_control[I2C_UPDATER_DATA_LEN] __attribute__((aligned(4))); // the longest request

static const HostUsbRegisters host_usb_registers[] = {
    {.address = I2C_INTERCOM_VERSION_REG_BASE, .length = 2, .readable = true},
    {.address = I2C_BACKLIGHT_REG_BASE, .length = 6, .readable = true, .writable = true},
    {.address = I2C_UPDATER_STATUS_REG_ADDRESS, .length = 14, .readable = true},
    {.address = I2C_UPDATER_CMD_REG_ADDRESS, .length = 2, .writable = true},
    {.address = I2C_UPDATER_NEW_FW_CRC_REG_ADDRESS, .length = 4, .writable = true},
    {.address = I2C_UPDATER_DATA_ADDRESS, .length = I2C_UPDATER_DATA_LEN, .writable = true},
};

static void host_usb_close(HostUsb* instance, HostUsbCloseReason reason);

static void host_usb_endpoint_arm(HostUsbEndpoint* endpoint, uint8_t* packet, size_t length) {
    endpoint->packet = packet;
    endpoint->length = length;
    endpoint->armed = true;
    if(!endpoint->halted) { // else host_usb_endpoint_restart() does it
        usbd_edpt_xfer(BOARD_TUD_RHPORT, endpoint->address, packet, length);
    }
}

// After CLEAR_FEATURE(ENDPOINT_HALT) the program's side is at DATA0, while a
// packet the controller already has keeps the old toggle and would be taken for
// a repeated one and lost. TinyUSB resets the toggle only for the next packet,
// so give the controller this one again.
static void host_usb_endpoint_restart(uint8_t rhport, HostUsbEndpoint* endpoint) {
    const bool halted = endpoint->halted;
    endpoint->halted = false;
    if(!endpoint->armed) {
        return;
    }
    const bool in = tu_edpt_dir(endpoint->address) == TUSB_DIR_IN;
    const uint8_t number = tu_edpt_number(endpoint->address);
    const uint32_t abort = 1u << (number * 2 + (in ? 0 : 1));
    io_rw_32* control = in ? &usb_dpram->ep_buf_ctrl[number].in : &usb_dpram->ep_buf_ctrl[number].out;

    dcd_int_disable(rhport);
    hw_set_alias(usb_hw)->abort = abort;
    while(!(usb_hw->abort_done & abort)) {
    }
    // Neither: the packet has just gone through, or waits for the next frame
    if(halted || (*control & USB_BUF_CTRL_AVAIL)) {
        *control = 0;
        host_usb_endpoint_arm(endpoint, endpoint->packet, endpoint->length);
    }
    hw_clear_alias(usb_hw)->abort_done = abort;
    hw_clear_alias(usb_hw)->abort = abort;
    dcd_int_enable(rhport);
}

static void host_usb_event_put(HostUsb* instance, HostUsbEventType type, uint8_t code, uint32_t value) {
    if(instance->events_count == HOST_USB_EVENT_QUEUE) {
        instance->events_lost = true;
        return;
    }
    const size_t index = (instance->events_head + instance->events_count) % HOST_USB_EVENT_QUEUE;
    instance->events[index] = (HostUsbEvent){.type = type, .code = code, .buttons = instance->buttons, .value = value};
    instance->events_count++;
}

static void host_usb_events_clear(HostUsb* instance) {
    instance->events_count = 0;
    instance->events_lost = false;
    instance->state_due = false;
    instance->closed_due = false;
}

static void host_usb_events_send(HostUsb* instance) {
    if(!instance->in.address || instance->in.armed) {
        return;
    }

    HostUsbEvent* packet = (HostUsbEvent*)host_usb_in_packet;
    size_t count = 0;
    while(instance->events_count && count < HOST_USB_EVENTS_PER_PACKET) {
        packet[count++] = instance->events[instance->events_head];
        instance->events_head = (instance->events_head + 1) % HOST_USB_EVENT_QUEUE;
        instance->events_count--;
    }
    if(instance->state_due && count < HOST_USB_EVENTS_PER_PACKET) {
        packet[count++] = (HostUsbEvent){
            .type = HostUsbEventState,
            .code = instance->events_lost,
            .buttons = instance->buttons,
            .value = furi_get_tick(),
        };
        instance->state_due = false;
        instance->events_lost = false;
    }
    if(instance->closed_due && count < HOST_USB_EVENTS_PER_PACKET) {
        packet[count++] = (HostUsbEvent){.type = HostUsbEventClosed, .code = instance->close_reason};
        instance->closed_due = false;
    }

    if(count) {
        host_usb_endpoint_arm(&instance->in, host_usb_in_packet, count * sizeof(HostUsbEvent));
    }
}

static void host_usb_receive(HostUsb* instance) {
    host_usb_endpoint_arm(&instance->out, host_usb_out_packet, sizeof(host_usb_out_packet));
}

static void host_usb_receiver_reset(HostUsb* instance) {
    const bool waits = instance->out.address && !instance->out.armed;
    instance->receiver = (HostUsbReceiver){0};
    if(waits) {
        host_usb_receive(instance);
    }
}

static bool host_usb_frame_is_skipped(const HostUsbFrameHeader* header) {
    return header->format >= HostUsbFrameFormatMax || (header->format == HostUsbFrameFormatRaw && header->length != HOST_USB_FRAME_SIZE);
}

static void host_usb_frame_end(HostUsb* instance) {
    HostUsbReceiver* receiver = &instance->receiver;
    const HostUsbFrameHeader* header = &receiver->header;
    receiver->header_used = 0;
    instance->alive_at = furi_get_tick();

    if(host_usb_frame_is_skipped(header) || (header->format == HostUsbFrameFormatLz4 && !lz4_stream_is_complete(&receiver->lz4))) {
        host_usb_event_put(instance, HostUsbEventFrame, 1, header->id);
        return;
    }
    instance->frame_id = header->id;
    instance->frame_waits = true;
    instance->last_frame++;
    instance->frame = instance->last_frame;
    instance->callback(instance->callback_context);
}

static void host_usb_frame_shown_event(HostUsb* instance) {
    if(instance->frame_waits && instance->shown_frame == instance->frame) {
        instance->frame_waits = false;
        host_usb_event_put(instance, HostUsbEventFrame, 0, instance->frame_id);
    }
}

// Returns how much of `data` belongs to this frame
static size_t host_usb_receive_payload(HostUsb* instance, const uint8_t* data, size_t length) {
    HostUsbReceiver* receiver = &instance->receiver;
    const HostUsbFrameHeader* header = &receiver->header;
    const size_t count = MIN(length, header->length - receiver->payload_used);

    if(!host_usb_frame_is_skipped(header)) {
        uint8_t* buffer = instance->frames[(instance->last_frame + 1) % HOST_USB_FRAME_COUNT];
        if(header->format == HostUsbFrameFormatRaw) {
            memcpy(buffer + receiver->payload_used, data, count);
        } else {
            if(receiver->payload_used == 0) {
                lz4_stream_begin(&receiver->lz4, buffer, HOST_USB_FRAME_SIZE);
            }
            lz4_stream_feed(&receiver->lz4, data, count);
        }
    }
    receiver->payload_used += count;
    if(receiver->payload_used == header->length) {
        host_usb_frame_end(instance);
    }
    return count;
}

// Take the packet as far as the buffers allow, then let the next one come
static void host_usb_receiver_run(HostUsb* instance) {
    HostUsbReceiver* receiver = &instance->receiver;
    if(!instance->out.address || instance->out.armed) {
        return;
    }
    while(instance->session && receiver->packet_used < receiver->packet_length) {
        const uint8_t* data = host_usb_out_packet + receiver->packet_used;
        const size_t length = receiver->packet_length - receiver->packet_used;

        if(receiver->header_used < sizeof(HostUsbFrameHeader)) {
            const size_t count = MIN(length, sizeof(HostUsbFrameHeader) - receiver->header_used);
            memcpy(receiver->header_bytes + receiver->header_used, data, count);
            receiver->header_used += count;
            receiver->packet_used += count;
            receiver->payload_used = 0;
            if(receiver->header_used == sizeof(HostUsbFrameHeader) &&
               (receiver->header.magic != HOST_USB_FRAME_MAGIC || receiver->header.length == 0 || receiver->header.length > HOST_USB_FRAME_SIZE)) {
                host_usb_close(instance, HostUsbCloseReasonBadHeader); // resets the receiver
                return;
            }
        } else if(instance->frame_waits && !host_usb_frame_is_skipped(&receiver->header)) {
            return; // no buffer: the program waits
        } else {
            receiver->packet_used += host_usb_receive_payload(instance, data, length);
        }
    }
    host_usb_receive(instance);
}

static void host_usb_backlight_control(HostUsb* instance, uint16_t value) {
    i2c_registers_write(I2C_BACKLIGHT_CONTROL, (const uint8_t*)&value, sizeof(value));
    instance->override_set = value & (1 << I2C_BACKLIGHT_CONTROL_REG_BIT_OVERRIDE);
}

static void host_usb_end(HostUsb* instance) {
    host_usb_events_clear(instance);
    instance->buttons = 0;
    instance->frame = 0;
    instance->frame_waits = false;
    if(instance->override_set) {
        // With a ping: the timeout counts from now
        host_usb_backlight_control(instance, 1 << I2C_BACKLIGHT_CONTROL_REG_BIT_PING);
    }
}

static void host_usb_close(HostUsb* instance, HostUsbCloseReason reason) {
    if(!instance->session) {
        return;
    }
    host_usb_end(instance);
    instance->session = 0;
    host_usb_receiver_reset(instance);
    instance->close_reason = reason;
    // The program knows of its own request, and nobody reads after a reset
    instance->closed_due = reason == HostUsbCloseReasonTimeout || reason == HostUsbCloseReasonBadHeader;
    furi_timer_stop(instance->timer);
    instance->callback(instance->callback_context);
}

static void host_usb_open(HostUsb* instance, uint32_t nonce) {
    host_usb_end(instance);
    host_usb_receiver_reset(instance);
    instance->last_session++;
    instance->session = instance->last_session;
    instance->alive_at = furi_get_tick();
    host_usb_event_put(instance, HostUsbEventOpened, 0, nonce);
    furi_timer_start(instance->timer, furi_ms_to_ticks(HOST_USB_STATE_MS));
    instance->callback(instance->callback_context);
}

static void host_usb_button_event(HostUsb* instance, const HostUsbButton* button) {
    const uint16_t mask = button->key;
    // Held since before the session: not pressed for the program
    if(!instance->session || !!(instance->buttons & mask) == button->pressed) {
        return;
    }
    instance->buttons ^= mask;
    host_usb_event_put(instance, button->pressed ? HostUsbEventPress : HostUsbEventRelease, __builtin_ctz(mask), furi_get_tick());
}

static void host_usb_tick(HostUsb* instance) {
    if(!instance->session) {
        return;
    }
    if(tud_suspended()) {
        host_usb_close(instance, HostUsbCloseReasonBus); // unplugged looks the same
    } else if(furi_get_tick() - instance->alive_at >= furi_ms_to_ticks(HOST_USB_TIMEOUT_MS)) {
        host_usb_close(instance, HostUsbCloseReasonTimeout);
    } else {
        instance->state_due = true;
    }
}

static void host_usb_process(void* context) {
    HostUsb* instance = context;
    // First: what comes from here on calls this again
    __atomic_store_n(&instance->process_pending, false, __ATOMIC_SEQ_CST);

    HostUsbButton button;
    while(furi_message_queue_get(instance->buttons_queue, &button, 0) == FuriStatusOk) {
        host_usb_button_event(instance, &button);
    }
    if(__atomic_exchange_n(&instance->tick, false, __ATOMIC_SEQ_CST)) {
        host_usb_tick(instance);
    }
    host_usb_frame_shown_event(instance);
    host_usb_receiver_run(instance);
    host_usb_events_send(instance);
}

static void host_usb_call_process(HostUsb* instance) {
    if(!__atomic_exchange_n(&instance->process_pending, true, __ATOMIC_SEQ_CST)) {
        usbd_defer_func(host_usb_process, instance, false);
    }
}

static void host_usb_timer_callback(void* context) {
    HostUsb* instance = context;
    __atomic_store_n(&instance->tick, true, __ATOMIC_SEQ_CST);
    host_usb_call_process(instance);
}

static bool host_usb_registers_allowed(HostUsb* instance, const tusb_control_request_t* request, bool write) {
    const uint32_t address = request->wValue;
    const uint32_t length = request->wLength;
    if(!instance->callback || address % 2 || length % 2 || length == 0) {
        return false;
    }
    for(size_t i = 0; i < COUNT_OF(host_usb_registers); i++) {
        const HostUsbRegisters* block = &host_usb_registers[i];
        if((write ? block->writable : block->readable) && address >= block->address && address + length <= (uint32_t)block->address + block->length) {
            return true;
        }
    }
    return false;
}

static bool host_usb_register_read(HostUsb* instance, uint8_t rhport, const tusb_control_request_t* request) {
    if(!host_usb_registers_allowed(instance, request, false)) {
        return false;
    }
    uint16_t* values = (uint16_t*)host_usb_control;
    with_i2c_register({
        for(size_t i = 0; i < request->wLength / sizeof(uint16_t); i++) {
            values[i] = i2c_register_get_value(request->wValue + i * sizeof(uint16_t));
        }
    });
    return tud_control_xfer(rhport, request, values, request->wLength);
}

static bool host_usb_register_write(HostUsb* instance, const tusb_control_request_t* request) {
    const uint32_t control = I2C_BACKLIGHT_CONTROL - request->wValue;
    if(request->wValue <= I2C_BACKLIGHT_CONTROL && control < request->wLength) {
        // Left set by a program that is gone, it would keep the backlight on
        const bool override = host_usb_control[control] & (1 << I2C_BACKLIGHT_CONTROL_REG_BIT_OVERRIDE);
        if(override && !instance->session) {
            return false;
        }
        instance->override_set = override;
    }
    if(request->wValue >= I2C_UPDATER_REG_BASE) {
        const UpdaterCommand command = request->wValue == I2C_UPDATER_CMD_REG_ADDRESS ? host_usb_control[0] : UpdaterCommandNone;
        if(!updater_accepts(instance->updater, UpdaterSideLocal, command)) {
            return false; // the update of the host on the header
        }
    }
    i2c_registers_write(request->wValue, host_usb_control, request->wLength);
    return true;
}

static bool host_usb_has_staged_image(HostUsb* instance) {
    return instance->callback && updater_has_staged_image(instance->updater, UpdaterSideLocal);
}

static bool host_usb_request_data(HostUsb* instance, const tusb_control_request_t* request) {
    switch(request->bRequest) {
    case HostUsbRequestOpen: {
        uint32_t nonce;
        memcpy(&nonce, host_usb_control, sizeof(nonce));
        host_usb_open(instance, nonce);
        host_usb_events_send(instance);
        return true;
    }
    case HostUsbRequestRegWrite:
        return host_usb_register_write(instance, request);
    default:
        return true;
    }
}

static bool host_usb_request_setup(HostUsb* instance, uint8_t rhport, const tusb_control_request_t* request) {
    const bool in = request->bmRequestType_bit.direction == TUSB_DIR_IN;

    switch(request->bRequest) {
    case HostUsbRequestInfo: {
        if(!in || request->wValue) {
            return false;
        }
        HostUsbInfo* info = (HostUsbInfo*)host_usb_control;
        *info = (HostUsbInfo){.version = HOST_USB_VERSION, .width = JD9853_WIDTH, .height = JD9853_HEIGHT, .formats = (1 << HostUsbFrameFormatMax) - 1};
        for(size_t i = 0; i < input_pins_count; i++) {
            info->buttons |= input_pins[i].key;
        }
        return tud_control_xfer(rhport, request, info, sizeof(HostUsbInfo));
    }
    case HostUsbRequestOpen:
        if(in || request->wValue != HOST_USB_VERSION || request->wLength != sizeof(uint32_t) || !instance->callback) {
            return false;
        }
        return tud_control_xfer(rhport, request, host_usb_control, request->wLength);
    case HostUsbRequestClose:
        if(in || request->wValue || request->wLength) {
            return false;
        }
        host_usb_close(instance, HostUsbCloseReasonRequest);
        return tud_control_status(rhport, request);
    case HostUsbRequestStatus:
        if(!in || request->wValue) {
            return false;
        }
        host_usb_control[0] = instance->session != 0;
        host_usb_control[1] = instance->close_reason;
        return tud_control_xfer(rhport, request, host_usb_control, 2);
    case HostUsbRequestRegRead:
        return in && host_usb_register_read(instance, rhport, request);
    case HostUsbRequestRegWrite:
        if(in || !host_usb_registers_allowed(instance, request, true)) {
            return false;
        }
        return tud_control_xfer(rhport, request, host_usb_control, request->wLength);
    case HostUsbRequestBootStaged:
        if(in || request->wValue || request->wLength || !host_usb_has_staged_image(instance)) {
            return false;
        }
        return tud_control_status(rhport, request);
    default:
        return false;
    }
}

// Every vendor request of the device comes here. False is a STALL.
bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, const tusb_control_request_t* request) {
    HostUsb* instance = &host_usb;
    if(request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_DEVICE) {
        if(stage != CONTROL_STAGE_SETUP) {
            return true;
        }
        return request->bRequest == USB_VENDOR_REQUEST_MS_OS_20 && usb_descriptors_ms_os_20_request(rhport, request);
    }
    if(request->bmRequestType_bit.recipient != TUSB_REQ_RCPT_INTERFACE || request->wIndex != USB_ITF_HOST) {
        return false;
    }

    switch(stage) {
    case CONTROL_STAGE_SETUP:
        return host_usb_request_setup(instance, rhport, request);
    case CONTROL_STAGE_DATA:
        return host_usb_request_data(instance, request);
    case CONTROL_STAGE_ACK:
        // The program has its answer
        if(request->bRequest == HostUsbRequestBootStaged && host_usb_has_staged_image(instance)) {
            updater_activate(instance->updater, UpdaterSideLocal);
        }
        return true;
    default:
        return true;
    }
}

static void host_usb_driver_init(void) {
}

static bool host_usb_driver_deinit(void) {
    return true;
}

// A bus reset, or another configuration
static void host_usb_driver_reset(uint8_t rhport) {
    UNUSED(rhport);
    HostUsb* instance = &host_usb;
    // First: the controller has closed them, the end of the session must not arm one
    instance->out = (HostUsbEndpoint){0};
    instance->in = (HostUsbEndpoint){0};
    host_usb_close(instance, HostUsbCloseReasonBus);
    host_usb_events_clear(instance);
}

static uint16_t host_usb_driver_open(uint8_t rhport, const tusb_desc_interface_t* interface, uint16_t max_length) {
    HostUsb* instance = &host_usb;
    const uint16_t length = TUD_VENDOR_DESC_LEN;
    if(interface->bInterfaceNumber != USB_ITF_HOST || max_length < length) {
        return 0;
    }
    if(!usbd_open_edpt_pair(rhport, tu_desc_next(interface), 2, TUSB_XFER_BULK, &instance->out.address, &instance->in.address)) {
        return 0;
    }
    host_usb_receive(instance);
    return length;
}

static bool host_usb_driver_control(uint8_t rhport, uint8_t stage, const tusb_control_request_t* request) {
    HostUsb* instance = &host_usb;
    if(stage != CONTROL_STAGE_SETUP) {
        return true;
    }
    if(request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD && request->bmRequestType_bit.recipient == TUSB_REQ_RCPT_ENDPOINT &&
       request->wValue == TUSB_REQ_FEATURE_EDPT_HALT) {
        // TinyUSB has done its part and answers after this
        HostUsbEndpoint* endpoint = tu_u16_low(request->wIndex) == instance->out.address ? &instance->out : &instance->in;
        if(request->bRequest == TUSB_REQ_CLEAR_FEATURE) {
            host_usb_endpoint_restart(rhport, endpoint);
        } else if(request->bRequest == TUSB_REQ_SET_FEATURE) {
            endpoint->halted = true;
        }
    }
    return false;
}

static bool host_usb_driver_xfer(uint8_t rhport, uint8_t address, xfer_result_t result, uint32_t length) {
    UNUSED(rhport);
    UNUSED(result);
    HostUsb* instance = &host_usb;
    if(address == instance->out.address) {
        instance->out.armed = false;
        instance->receiver.packet_length = length;
        instance->receiver.packet_used = 0;
        host_usb_receiver_run(instance);
        host_usb_events_send(instance);
    } else if(address == instance->in.address) {
        instance->in.armed = false;
        instance->alive_at = furi_get_tick();
        host_usb_events_send(instance);
    }
    return true;
}

const usbd_class_driver_t* usbd_app_driver_get_cb(uint8_t* driver_count) {
    static const usbd_class_driver_t driver = {
        .name = TAG,
        .init = host_usb_driver_init,
        .deinit = host_usb_driver_deinit,
        .reset = host_usb_driver_reset,
        .open = host_usb_driver_open,
        .control_xfer_cb = host_usb_driver_control,
        .xfer_cb = host_usb_driver_xfer,
    };
    *driver_count = 1;
    return &driver;
}

void host_usb_start(HostUsbCallback callback, void* context) {
    furi_check(callback);
    HostUsb* instance = &host_usb;
    furi_check(!instance->callback);
    for(size_t i = 0; i < HOST_USB_FRAME_COUNT; i++) {
        instance->frames[i] = malloc(HOST_USB_FRAME_SIZE);
    }
    instance->buttons_queue = furi_message_queue_alloc(HOST_USB_BUTTON_QUEUE, sizeof(HostUsbButton));
    instance->timer = furi_timer_alloc(host_usb_timer_callback, FuriTimerTypePeriodic, instance);
    instance->updater = furi_record_open(RECORD_UPDATER);
    instance->callback_context = context;
    // The USB service runs already: with this it takes requests
    __atomic_store_n(&instance->callback, callback, __ATOMIC_RELEASE);
}

uint32_t host_usb_get_session(void) {
    return host_usb.session;
}

uint32_t host_usb_get_frame(void) {
    return host_usb.frame;
}

uint8_t* host_usb_get_frame_data(uint32_t frame) {
    furi_check(frame);
    return host_usb.frames[frame % HOST_USB_FRAME_COUNT];
}

void host_usb_frame_shown(uint32_t frame) {
    HostUsb* instance = &host_usb;
    // Two threads report: the older frame's report may come last
    uint32_t shown = __atomic_load_n(&instance->shown_frame, __ATOMIC_SEQ_CST);
    while((int32_t)(frame - shown) > 0 &&
          !__atomic_compare_exchange_n(&instance->shown_frame, &shown, frame, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
    }
    host_usb_call_process(instance);
}

void host_usb_button(InputKey key, bool pressed) {
    HostUsb* instance = &host_usb;
    if(!instance->session) {
        return;
    }
    const HostUsbButton button = {.key = key, .pressed = pressed};
    furi_check(furi_message_queue_put(instance->buttons_queue, &button, FuriWaitForever) == FuriStatusOk);
    host_usb_call_process(instance);
}
