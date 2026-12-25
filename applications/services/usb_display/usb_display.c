/**
 * @file usb_display.c
 * The display link on the board's second USB CDC port: a computer sends frames and
 * they are shown on the panel. Length-delimited RpcMessage, as the console's `rpc`
 * session uses, parsed as it streams in so a frame needs no buffer of its own.
 *
 * L8 frames, PLAIN or LZ4 (one LZ4 block per Frame, decoded from the port straight into
 * the back buffer: no buffer for the compressed data).
 *
 * The other way, the board's buttons: every input event, while the port is open, as a
 * length-delimited RpcMessage{button_event}. They wait in a queue for room in the port,
 * so a computer that does not read them drops events instead of stalling the input service.
 */

#include <furi.h>
#include <furi_usb_config.h>

#ifdef USB_DISPLAY_CDC_ITF

#include <furi_hal_usb_cdc.h>
#include <gui/gui.h>
#include <drivers/display/display_jd9853_reg.h>
#include <pb.h>
#include <pb_encode.h>
#include <input/input.h>
#include <rpc.pb.h>

#define TAG "UsbDisplay"

#define USB_DISPLAY_PANEL_WIDTH 256u // the glass; JD9853_WIDTH is the controller's padded width
#define USB_DISPLAY_FRAME_MAX   (JD9853_WIDTH * JD9853_HEIGHT)
// An LZ4 block of an incompressible image is a little larger than the image
#define USB_DISPLAY_LZ4_MAX (USB_DISPLAY_FRAME_MAX + USB_DISPLAY_FRAME_MAX / 255 + 16)

typedef enum {
    UsbDisplayFlagRx = (1 << 0),
    UsbDisplayFlagLine = (1 << 1),
    UsbDisplayFlagKey = (1 << 2),
} UsbDisplayFlag;

#define USB_DISPLAY_FLAGS_ALL (UsbDisplayFlagRx | UsbDisplayFlagLine | UsbDisplayFlagKey)

#define USB_DISPLAY_KEY_QUEUE 32

typedef struct {
    InputEvent event;
    uint32_t cycles; // DWT->CYCCNT when the input service published it
} UsbDisplayKey;
#define USB_DISPLAY_KEY_MSG_MAX 16 // a delimited RpcMessage{button_event} takes 7 at most

typedef struct {
    FuriThreadId thread_id;
    Gui* gui;
    uint8_t* buffers[2];
    uint8_t next_buffer;
    bool showing;
    volatile bool connected;

    FuriMessageQueue* keys;
    uint8_t key_msg[USB_DISPLAY_KEY_MSG_MAX]; // encoded, waiting for room in the port
    size_t key_msg_len;

    uint32_t stat_frames;
    uint32_t stat_bytes;
    uint32_t stat_errors;
    uint32_t stat_waits;
    uint32_t stat_keys;
    uint32_t stat_keys_dropped;
    uint32_t stat_key_latency_max; // cycles from the input event to the port
    uint32_t key_cycles;
    uint32_t stat_lz4_frames;
    uint32_t stat_lz4_in;
    uint32_t stat_lz4_cycles;
    uint32_t stat_widen_cycles;
    uint32_t stat_tick;
} UsbDisplay;

static void usb_display_rx_callback(void* context) {
    UsbDisplay* instance = context;
    furi_thread_flags_set(instance->thread_id, UsbDisplayFlagRx);
}

static void usb_display_ctrl_line_callback(void* context, uint8_t state) {
    UsbDisplay* instance = context;
    instance->connected = (state & CDC_CONTROL_LINE_STATE_DTR) != 0;
    furi_thread_flags_set(instance->thread_id, UsbDisplayFlagLine);
}

static CdcCallbacks usb_display_cdc_callbacks = {
    .tx_ep_callback = NULL,
    .rx_ep_callback = usb_display_rx_callback,
    .state_callback = NULL,
    .ctrl_line_callback = usb_display_ctrl_line_callback,
    .config_callback = NULL,
};

static void usb_display_release_screen(UsbDisplay* instance) {
    if(instance->showing) {
        instance->showing = false;
        gui_clear_frame(instance->gui);
        FURI_LOG_I(TAG, "Screen released");
    }
}

static const struct {
    InputKey key;
    Flipper_One_Input_Button button;
} usb_display_buttons[] = {
    {InputKeyOk, Flipper_One_Input_Button_OK},
    {InputKeyBack, Flipper_One_Input_Button_BACK},
    {InputKey1, Flipper_One_Input_Button_KEY_1},
    {InputKey2, Flipper_One_Input_Button_KEY_2},
    {InputKey3, Flipper_One_Input_Button_KEY_3},
    {InputKey4, Flipper_One_Input_Button_KEY_4},
    {InputKey5, Flipper_One_Input_Button_KEY_5},
    {InputKeyPower, Flipper_One_Input_Button_POWER},
    {InputKeySw, Flipper_One_Input_Button_SW},
    {InputKeyUp, Flipper_One_Input_Button_UP},
    {InputKeyDown, Flipper_One_Input_Button_DOWN},
    {InputKeyLeft, Flipper_One_Input_Button_LEFT},
    {InputKeyRight, Flipper_One_Input_Button_RIGHT},
    {InputKeyPtt, Flipper_One_Input_Button_PTT},
};

// InputType and ButtonAction share their order: PRESS, RELEASE, SHORT, LONG, REPEAT
static_assert((int)InputTypePress == (int)Flipper_One_Input_ButtonAction_PRESS);
static_assert((int)InputTypeRelease == (int)Flipper_One_Input_ButtonAction_RELEASE);
static_assert((int)InputTypeShort == (int)Flipper_One_Input_ButtonAction_SHORT);
static_assert((int)InputTypeLong == (int)Flipper_One_Input_ButtonAction_LONG);
static_assert((int)InputTypeRepeat == (int)Flipper_One_Input_ButtonAction_REPEAT);

// Input service thread: never blocks
static void usb_display_input_callback(const void* message, void* context) {
    UsbDisplay* instance = context;
    const InputEvent* event = message;
    if(!instance->connected || event->type >= InputTypeMAX) return;
    const UsbDisplayKey key = {.event = *event, .cycles = DWT->CYCCNT};
    if(furi_message_queue_put(instance->keys, &key, 0) != FuriStatusOk) {
        instance->stat_keys_dropped++;
        return;
    }
    furi_thread_flags_set(instance->thread_id, UsbDisplayFlagKey);
}

static size_t usb_display_encode_key(const InputEvent* event, uint8_t* buf, size_t size) {
    for(size_t i = 0; i < COUNT_OF(usb_display_buttons); i++) {
        if(usb_display_buttons[i].key != event->key) continue;

        Flipper_One_Rpc_RpcMessage message = Flipper_One_Rpc_RpcMessage_init_zero;
        message.which_content = Flipper_One_Rpc_RpcMessage_button_event_tag;
        message.content.button_event.button = usb_display_buttons[i].button;
        message.content.button_event.action = (Flipper_One_Input_ButtonAction)event->type;
        pb_ostream_t stream = pb_ostream_from_buffer(buf, size);
        furi_check(pb_encode_ex(&stream, &Flipper_One_Rpc_RpcMessage_msg, &message, PB_ENCODE_DELIMITED));
        return stream.bytes_written;
    }
    return 0;
}

// Sends the queued input events the port has room for
static void usb_display_send_keys(UsbDisplay* instance) {
    while(true) {
        if(!instance->key_msg_len) {
            UsbDisplayKey key;
            if(furi_message_queue_get(instance->keys, &key, 0) != FuriStatusOk) return;
            instance->key_cycles = key.cycles;
            instance->key_msg_len = usb_display_encode_key(&key.event, instance->key_msg, sizeof(instance->key_msg));
            if(!instance->key_msg_len) continue; // a key the protocol has no name for
        }
        if(furi_hal_cdc_get_tx_space(USB_DISPLAY_CDC_ITF) < instance->key_msg_len) return;
        furi_hal_cdc_send(USB_DISPLAY_CDC_ITF, instance->key_msg, instance->key_msg_len);
        instance->key_msg_len = 0;
        instance->stat_keys++;
        instance->stat_key_latency_max = MAX(instance->stat_key_latency_max, DWT->CYCCNT - instance->key_cycles);
    }
}

// Blocks until count bytes arrived, or fails when the port closes
static bool usb_display_read(UsbDisplay* instance, uint8_t* buf, size_t count) {
    size_t done = 0;
    while(done < count) {
        if(furi_message_queue_get_count(instance->keys) || instance->key_msg_len) {
            usb_display_send_keys(instance);
        }
        int32_t got = furi_hal_cdc_receive(USB_DISPLAY_CDC_ITF, buf + done, count - done);
        if(got > 0) {
            done += (size_t)got;
            instance->stat_bytes += (uint32_t)got;
            continue;
        }
        instance->stat_waits++;
        uint32_t flags = furi_thread_flags_wait(USB_DISPLAY_FLAGS_ALL, FuriFlagWaitAny, 100);
        if((flags & UsbDisplayFlagLine) && !instance->connected) {
            return false;
        }
    }
    return true;
}

static bool usb_display_read_varint(UsbDisplay* instance, uint32_t* value, size_t* consumed) {
    uint32_t result = 0;
    for(uint8_t i = 0; i < 5; i++) {
        uint8_t byte;
        if(!usb_display_read(instance, &byte, 1)) return false;
        if(consumed) (*consumed)++;
        result |= (uint32_t)(byte & 0x7F) << (7 * i);
        if(!(byte & 0x80)) {
            *value = result;
            return true;
        }
    }
    FURI_LOG_E(TAG, "Varint too long");
    return false;
}

static bool usb_display_skip(UsbDisplay* instance, size_t count) {
    uint8_t scratch[64];
    while(count) {
        size_t chunk = MIN(count, sizeof(scratch));
        if(!usb_display_read(instance, scratch, chunk)) return false;
        count -= chunk;
    }
    return true;
}

// Skips a field of an unknown tag; LEN and varint wire types only
static bool usb_display_skip_field(UsbDisplay* instance, uint32_t wire_type, size_t* consumed) {
    uint32_t value;
    if(wire_type == PB_WT_VARINT) {
        return usb_display_read_varint(instance, &value, consumed);
    }
    if(wire_type == PB_WT_STRING) {
        if(!usb_display_read_varint(instance, &value, consumed)) return false;
        if(consumed) *consumed += value;
        return usb_display_skip(instance, value);
    }
    FURI_LOG_E(TAG, "Unsupported wire type %lu", wire_type);
    return false;
}

// Reads the pixels of a frame straight into the back buffer, padding 256 to 258 columns
static bool usb_display_read_pixels(UsbDisplay* instance, uint8_t* dst, size_t width, size_t height) {
    if(width == JD9853_WIDTH) {
        return usb_display_read(instance, dst, width * height);
    }
    // The controller is fed 258 columns, 3 per colour pixel; the last 2 are off the glass
    for(size_t y = 0; y < height; y++) {
        if(!usb_display_read(instance, dst + y * JD9853_WIDTH, width)) return false;
        memset(dst + y * JD9853_WIDTH + width, 0xFF, JD9853_WIDTH - width);
    }
    return true;
}

// Spreads rows of `width` packed at the start of dst to the controller's stride, in place.
// Each row moves up by 2 bytes per row before it, so rows go last first and each row from
// its end: no word is overwritten before it is read. Unaligned words, no flash on the way.
static void __not_in_flash_func(usb_display_widen)(uint8_t* dst, size_t width, size_t height) {
    if(width == JD9853_WIDTH) return;
    furi_check(width % 4 == 0 && width < JD9853_WIDTH);
    for(size_t y = height; y-- > 1;) {
        const uint8_t* from = dst + y * width;
        uint8_t* to = dst + y * JD9853_WIDTH;
        for(size_t i = width; i > 0;) {
            i -= 4;
            uint32_t word;
            __builtin_memcpy(&word, from + i, sizeof(word));
            __builtin_memcpy(to + i, &word, sizeof(word));
        }
    }
    for(size_t y = 0; y < height; y++) {
        for(size_t x = width; x < JD9853_WIDTH; x++) {
            dst[y * JD9853_WIDTH + x] = 0xFF;
        }
    }
}

// The compressed bytes of one LZ4 block, pulled from the port in chunks
typedef struct {
    UsbDisplay* instance;
    size_t left; // bytes of the block still in the port
    size_t pos;
    size_t len;
    bool lost; // the port closed
    uint32_t wait_cycles; // spent in the port, not decoding
    uint8_t buf[256];
} UsbDisplayLz4In;

static bool usb_display_lz4_refill(UsbDisplayLz4In* in) {
    if(!in->left) return false;
    const size_t chunk = MIN(in->left, sizeof(in->buf));
    const uint32_t start = DWT->CYCCNT;
    in->lost = !usb_display_read(in->instance, in->buf, chunk);
    in->wait_cycles += DWT->CYCCNT - start;
    if(in->lost) return false;
    in->left -= chunk;
    in->pos = 0;
    in->len = chunk;
    return true;
}

__attribute__((always_inline)) static inline bool usb_display_lz4_byte(UsbDisplayLz4In* in, uint8_t* byte) {
    if(in->pos == in->len && !usb_display_lz4_refill(in)) return false;
    *byte = in->buf[in->pos++];
    return true;
}

__attribute__((always_inline)) static inline size_t usb_display_lz4_remaining(const UsbDisplayLz4In* in) {
    return in->len - in->pos + in->left;
}

static bool __not_in_flash_func(usb_display_lz4_copy)(UsbDisplayLz4In* in, uint8_t* dst, size_t count) {
    while(count) {
        if(in->pos == in->len) {
            // A long literal run goes from the port straight to dst
            if(count >= sizeof(in->buf) && in->left >= count) {
                const uint32_t start = DWT->CYCCNT;
                in->lost = !usb_display_read(in->instance, dst, count);
                in->wait_cycles += DWT->CYCCNT - start;
                if(in->lost) return false;
                in->left -= count;
                return true;
            }
            if(!usb_display_lz4_refill(in)) return false;
        }
        const size_t chunk = MIN(count, in->len - in->pos);
        memcpy(dst, in->buf + in->pos, chunk);
        in->pos += chunk;
        dst += chunk;
        count -= chunk;
    }
    return true;
}

// Adds the 255-continued extension of a 4-bit length that read 15
__attribute__((always_inline)) static inline bool usb_display_lz4_length(UsbDisplayLz4In* in, size_t* length) {
    uint8_t byte;
    do {
        if(!usb_display_lz4_byte(in, &byte)) return false;
        *length += byte;
    } while(byte == 255);
    return true;
}

// Copies in 4-byte words, as unaligned loads and stores; writes up to 3 bytes past n.
// Right for overlapping copies too while from is at least 4 bytes behind to.
__attribute__((always_inline)) static inline void usb_display_lz4_copy_words(uint8_t* to, const uint8_t* from, size_t n) {
    for(size_t i = 0; i < n; i += 4) {
        uint32_t word;
        __builtin_memcpy(&word, from + i, sizeof(word));
        __builtin_memcpy(to + i, &word, sizeof(word));
    }
}

/**
 * Decodes one LZ4 block into dst, which must come out exactly `expected` bytes long.
 * Every copy is bounded by `capacity`, the size of dst, so a malformed block cannot write
 * past it; between `expected` and `capacity` is room for word copies to overshoot.
 * Returns false if the block is malformed or the port closed (in->lost).
 */
static bool __not_in_flash_func(usb_display_lz4_decode)(UsbDisplayLz4In* in, uint8_t* dst, size_t expected, size_t capacity) {
    size_t out = 0;
    while(true) {
        uint8_t token;
        if(!usb_display_lz4_byte(in, &token)) return false;

        size_t literals = token >> 4;
        if(literals == 15 && !usb_display_lz4_length(in, &literals)) return false;
        if(literals > expected - out) return false;
        if(!usb_display_lz4_copy(in, dst + out, literals)) return false;
        out += literals;

        // The last sequence has literals only
        if(usb_display_lz4_remaining(in) == 0) break;

        uint8_t low, high;
        if(!usb_display_lz4_byte(in, &low) || !usb_display_lz4_byte(in, &high)) return false;
        const size_t offset = low | (high << 8);
        if(offset == 0 || offset > out) return false;

        size_t match = token & 15;
        if(match == 15 && !usb_display_lz4_length(in, &match)) return false;
        match += 4;
        if(match > expected - out) return false;

        uint8_t* to = dst + out;
        const uint8_t* from = to - offset;
        if(offset >= 4 && match <= 64 && out + match + 3 <= capacity) {
            // Most matches in a UI are short: no call, no flash
            usb_display_lz4_copy_words(to, from, match);
        } else if(offset >= match) {
            memcpy(to, from, match);
        } else if(offset == 1) {
            memset(to, *from, match);
        } else {
            // Overlapping: the match repeats the last `offset` bytes, so it can go in
            // whole periods, each copied from the one before it
            size_t done = 0;
            while(done < match) {
                const size_t chunk = MIN(offset, match - done);
                memcpy(to + done, from + done, chunk);
                done += chunk;
            }
        }
        out += match;
    }
    return out == expected;
}

// Reads an LZ4 block of `size` bytes and decodes it into dst; false only when the stream is lost
static bool usb_display_read_lz4(UsbDisplay* instance, uint8_t* dst, size_t width, size_t height, size_t size, bool* shown) {
    UsbDisplayLz4In in = {.instance = instance, .left = size};
    const uint32_t start = DWT->CYCCNT;
    const bool ok = usb_display_lz4_decode(&in, dst, width * height, USB_DISPLAY_FRAME_MAX);
    const uint32_t cycles = DWT->CYCCNT - start - in.wait_cycles;
    if(in.lost) return false;
    if(!ok) {
        // Keep the stream in step: the rest of the block is still in the port
        FURI_LOG_W(TAG, "LZ4 frame dropped: malformed block");
        instance->stat_errors++;
        return usb_display_skip(instance, in.left);
    }
    const uint32_t widen_start = DWT->CYCCNT;
    usb_display_widen(dst, width, height);
    instance->stat_widen_cycles += DWT->CYCCNT - widen_start;
    instance->stat_lz4_cycles += cycles;
    instance->stat_lz4_frames++;
    instance->stat_lz4_in += size;
    *shown = true;
    return true;
}

/**
 * Parses a Frame of `length` bytes as it streams in. The pixels go to the back buffer;
 * width and height must come before them, as every encoder writes fields in order.
 * Returns false when the stream is lost; a well-formed frame that cannot be shown is
 * consumed and dropped.
 */
static bool usb_display_read_frame(UsbDisplay* instance, size_t length) {
    uint32_t width = 0, height = 0, encoding = 0, format = 0;
    bool shown = false;
    size_t consumed = 0;
    uint8_t* dst = instance->buffers[instance->next_buffer];

    while(consumed < length) {
        uint32_t key, value;
        if(!usb_display_read_varint(instance, &key, &consumed)) return false;
        const uint32_t field = key >> 3, wire_type = key & 7;

        if(field == Flipper_One_Frame_Frame_data_tag && wire_type == PB_WT_STRING) {
            if(!usb_display_read_varint(instance, &value, &consumed)) return false;
            consumed += value;
            const bool geometry = format == Flipper_One_Frame_PixelFormat_L8 && height == JD9853_HEIGHT &&
                                  (width == USB_DISPLAY_PANEL_WIDTH || width == JD9853_WIDTH);
            if(geometry && encoding == Flipper_One_Frame_Encoding_PLAIN && value == width * height) {
                if(!usb_display_read_pixels(instance, dst, width, height)) return false;
                shown = true;
            } else if(geometry && encoding == Flipper_One_Frame_Encoding_LZ4 && value <= USB_DISPLAY_LZ4_MAX) {
                if(!usb_display_read_lz4(instance, dst, width, height, value, &shown)) return false;
            } else {
                FURI_LOG_W(TAG, "Frame dropped: %lux%lu, encoding %lu, format %lu, %lu bytes", width, height, encoding, format, value);
                instance->stat_errors++;
                if(!usb_display_skip(instance, value)) return false;
            }
        } else if(wire_type == PB_WT_VARINT && field >= Flipper_One_Frame_Frame_width_tag &&
                  field <= Flipper_One_Frame_Frame_pixel_format_tag) {
            if(!usb_display_read_varint(instance, &value, &consumed)) return false;
            if(field == Flipper_One_Frame_Frame_width_tag) width = value;
            if(field == Flipper_One_Frame_Frame_height_tag) height = value;
            if(field == Flipper_One_Frame_Frame_encoding_tag) encoding = value;
            if(field == Flipper_One_Frame_Frame_pixel_format_tag) format = value;
        } else if(!usb_display_skip_field(instance, wire_type, &consumed)) {
            return false;
        }
    }

    if(consumed != length) {
        FURI_LOG_E(TAG, "Frame overran its length");
        return false;
    }

    if(shown) {
        instance->next_buffer ^= 1;
        if(!instance->showing) {
            instance->showing = true;
            FURI_LOG_I(TAG, "Screen taken");
        }
        gui_push_frame(instance->gui, dst);
        instance->stat_frames++;
    }
    return true;
}

// One length-delimited RpcMessage; only `frame` is handled, the rest is skipped
static bool usb_display_read_message(UsbDisplay* instance) {
    uint32_t length;
    size_t consumed = 0;
    if(!usb_display_read_varint(instance, &length, NULL)) return false;

    while(consumed < length) {
        uint32_t key, value;
        if(!usb_display_read_varint(instance, &key, &consumed)) return false;
        const uint32_t field = key >> 3, wire_type = key & 7;
        if(field == Flipper_One_Rpc_RpcMessage_frame_tag && wire_type == PB_WT_STRING) {
            if(!usb_display_read_varint(instance, &value, &consumed)) return false;
            if(!usb_display_read_frame(instance, value)) return false;
            consumed += value;
        } else {
            FURI_LOG_W(TAG, "Unexpected field %lu", field);
            if(!usb_display_skip_field(instance, wire_type, &consumed)) return false;
        }
    }
    return consumed == length;
}

static void usb_display_stats(UsbDisplay* instance) {
    const uint32_t now = furi_get_tick();
    const uint32_t elapsed = now - instance->stat_tick;
    if(elapsed < 1000) return;
    if(instance->stat_frames || instance->stat_errors || instance->stat_keys || instance->stat_keys_dropped) {
        FURI_LOG_I(
            TAG,
            "%lu fps, %lu KB/s, %lu dropped, %lu waits, lz4 %lu B/frame, decode %lu us/frame, widen %lu us/frame, keys %lu sent %lu dropped, key latency max %lu us",
            instance->stat_frames * 1000 / elapsed,
            instance->stat_bytes / elapsed,
            instance->stat_errors,
            instance->stat_waits,
            instance->stat_lz4_frames ? instance->stat_lz4_in / instance->stat_lz4_frames : 0,
            instance->stat_lz4_frames ? instance->stat_lz4_cycles / instance->stat_lz4_frames / (SystemCoreClock / 1000000) : 0,
            instance->stat_lz4_frames ? instance->stat_widen_cycles / instance->stat_lz4_frames / (SystemCoreClock / 1000000) : 0,
            instance->stat_keys,
            instance->stat_keys_dropped,
            instance->stat_key_latency_max / (SystemCoreClock / 1000000));
    }
    instance->stat_frames = 0;
    instance->stat_bytes = 0;
    instance->stat_errors = 0;
    instance->stat_waits = 0;
    instance->stat_lz4_frames = 0;
    instance->stat_lz4_in = 0;
    instance->stat_lz4_cycles = 0;
    instance->stat_widen_cycles = 0;
    instance->stat_keys = 0;
    instance->stat_keys_dropped = 0;
    instance->stat_key_latency_max = 0;
    instance->stat_tick = now;
}

int32_t usb_display_srv(void* p) {
    UNUSED(p);
    UsbDisplay* instance = malloc(sizeof(UsbDisplay));
    instance->thread_id = furi_thread_get_current_id();
    instance->gui = furi_record_open(RECORD_GUI);
    instance->buffers[0] = malloc(JD9853_WIDTH * JD9853_HEIGHT);
    instance->buffers[1] = malloc(JD9853_WIDTH * JD9853_HEIGHT);
    // The cycle counter times the decoder
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    instance->stat_tick = furi_get_tick();
    instance->keys = furi_message_queue_alloc(USB_DISPLAY_KEY_QUEUE, sizeof(UsbDisplayKey));

    furi_hal_cdc_set_callbacks(USB_DISPLAY_CDC_ITF, &usb_display_cdc_callbacks, instance);
    FuriPubSub* input_events = furi_record_open(RECORD_INPUT_EVENTS);
    furi_pubsub_subscribe(input_events, usb_display_input_callback, instance);

    while(true) {
        if(!instance->connected) {
            usb_display_release_screen(instance);
            // Events of a session that ended are not for the next one
            furi_message_queue_reset(instance->keys);
            instance->key_msg_len = 0;
            furi_thread_flags_wait(UsbDisplayFlagLine, FuriFlagWaitAny, FuriWaitForever);
            continue;
        }

        if(!usb_display_read_message(instance) && instance->connected) {
            // Out of sync: drop what is queued and wait for the next message
            FURI_LOG_E(TAG, "Stream lost, resyncing");
            uint8_t drain[64];
            while(furi_hal_cdc_receive(USB_DISPLAY_CDC_ITF, drain, sizeof(drain)) > 0) {
            }
        }
        usb_display_stats(instance);
    }

    return 0;
}

#endif // USB_DISPLAY_CDC_ITF
