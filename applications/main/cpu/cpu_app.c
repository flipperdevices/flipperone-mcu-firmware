#include "cpu_app.h"
#include <furi.h>
#include <furi_bsp.h>
#include <furi_hal_resources.h>
#include <gui/gui.h>
#include <gui/clay_helper.h>
#include <gui/modules/popup_menu.h>
#include <drivers/display/display_jd9853_reg.h>
#include <drivers/pio_get_frame/pio_get_frame.h>
#include <assets.h>
#include <host/host.h>
#include <i2c_negotiator/i2c_negotiator.h>
#include <main/self_check/self_check_screen.h>
#include "starting_linux.h"

#define TAG "CpuApp"

#define CPU_APP_MESSAGE_QUEUE_SIZE    64
#define CPU_APP_HOST_STATE_FLAG       (1 << 0)
// How long our screen waits in Running for a frame that is not all black: a
// kernel may draw black on purpose
#define CPU_APP_OWN_SCREEN_TIMEOUT_MS (30000)

#define CPU_ARG_START   "start"
#define CPU_ARG_MASKROM "maskrom"

typedef enum {
    CpuMenuItemStop = 0,
    CpuMenuItemReboot,
} CpuMenuItem;

typedef enum {
    CpuAppScreenFrame, // a placeholder or the host's frame
    CpuAppScreenSelfCheck,
    CpuAppScreenStartingLinux,
    CpuAppScreenMaskrom,
    CpuAppScreenCount,
} CpuAppScreen;

/* The model is lock free and Clay keeps the image pointer from layout until
 * render, so an Image the renderer can see is never rewritten: frame is swapped
 * whole, to a placeholder or to host_frame, whose only changing field is data. */
typedef struct {
    CpuAppScreen screen;
    const Image* frame;
    Image host_frame;
    const SelfCheckScreen* self_check;
    // When each screen showed, its animation's start: one per screen, so a
    // switch moves only the start of the screen it switches to
    uint32_t screen_ticks[CpuAppScreenCount];
} CpuAppModel;

// A flag, not the frame queue: the queue can be full, and its reader may be blocked
// on the GUI lock the requester holds.
#define CPU_APP_CONTROL_SHUTDOWN (1 << 0)
#define CPU_APP_CONTROL_RESET    (1 << 1)

typedef struct {
    uint8_t* data;
    size_t size;
} CpuAppFrame;

typedef struct {
    Gui* gui;
    View* display_view;
    View* menu_view;
    PopupMenu* menu;
    FuriEventLoop* event_loop;
    FuriMessageQueue* app_queue;
    PioGetFrame* pio_get_frame;
    Host* host;
    FuriPubSubSubscription* host_subscription;
    FuriEventFlag* host_state_flag;
    FuriEventFlag* control_flag;
    SelfCheckScreen* self_check;
    // One of our own screens is shown: until the host draws something, its
    // frames that are entirely black do not replace it
    bool own_screen;
    FuriEventLoopTimer* animation_timer;
    FuriEventLoopTimer* own_screen_timer;
    // The last all-black frame the running host sent under our screen
    uint8_t* black_frame;
} CpuApp;

// From the mock-up, which starts at the display's x 1
#define CPU_APP_MASKROM_TEXT_X (1 + 165)
#define CPU_APP_MASKROM_ICON_X (1 + 230)
#define CPU_APP_MASKROM_Y      4

static void cpu_app_maskrom_layout(void) {
    CLAY(
        CLAY_APP_ID("Maskrom"),
        {
            .backgroundColor = COLOR_WHITE,
            .layout = {.sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)}},
        }) {
        CLAY(CLAY_APP_ID("MaskromText"), {.floating = {.offset = {CPU_APP_MASKROM_TEXT_X, CPU_APP_MASKROM_Y}, .attachTo = CLAY_ATTACH_TO_PARENT}}) {
            CLAY_TEXT(CLAY_STRING("Maskrom Mode"), CLAY_TEXT_CONFIG({.fontId = FontBody, .textColor = COLOR_BLACK, .wrapMode = CLAY_TEXT_WRAP_NONE}));
        }
        CLAY(
            CLAY_APP_ID("MaskromIcon"),
            {
                .layout = {.sizing = {.width = CLAY_SIZING_FIXED(maskrom_usb_icon.width), .height = CLAY_SIZING_FIXED(maskrom_usb_icon.height)}},
                .floating = {.offset = {CPU_APP_MASKROM_ICON_X, CPU_APP_MASKROM_Y}, .attachTo = CLAY_ATTACH_TO_PARENT},
                .image = {.imageData = (void*)&maskrom_usb_icon},
            }){};
    }
}

static bool cpu_app_layout(void* _model) {
    furi_assert(_model);
    CpuAppModel* model = (CpuAppModel*)_model;
    Clay_Sizing layout_expand = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)};
    Clay_Sizing layout_screen = {.width = CLAY_SIZING_FIXED(JD9853_WIDTH), .height = CLAY_SIZING_FIXED(JD9853_HEIGHT)};

    CLAY(
        CLAY_APP_ID("OuterContainer"),
        {.backgroundColor = COLOR_WHITE,
         .layout = {
             .layoutDirection = CLAY_TOP_TO_BOTTOM,
             .sizing = layout_expand,
             .childGap = 4,
         }}) {
        CLAY(
            CLAY_APP_ID("ImageContainer"),
            {
                .backgroundColor = COLOR_BLACK,
                .layout =
                    {
                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                        .childGap = 8,
                        .sizing = layout_screen,
                        .childAlignment = {.y = CLAY_ALIGN_Y_CENTER, .x = CLAY_ALIGN_X_CENTER},
                    },
            }) {
            const CpuAppScreen screen = __atomic_load_n(&model->screen, __ATOMIC_ACQUIRE);
            const uint32_t elapsed_ms = furi_get_tick() - model->screen_ticks[screen];
            switch(screen) {
            case CpuAppScreenSelfCheck:
                self_check_screen_layout(model->self_check, "Starting CPU", elapsed_ms);
                break;
            case CpuAppScreenStartingLinux:
                starting_linux_layout(elapsed_ms);
                break;
            case CpuAppScreenMaskrom:
                cpu_app_maskrom_layout();
                break;
            default:
                CLAY(
                    CLAY_APP_ID("FrameImage"),
                    {
                        .layout = {.sizing = layout_screen},
                        .image = {.imageData = (void*)model->frame},
                    }) {
                }
                break;
            }
        }
    }

    return false;
}

static void cpu_app_request(CpuApp* instance, uint32_t control) {
    furi_event_flag_set(instance->control_flag, control);
}

static bool cpu_app_model_init(CpuAppModel* model, void* context) {
    model->screen = CpuAppScreenFrame;
    model->frame = &display_waiting;
    model->host_frame.format = ImageFormatRawGray8;
    model->host_frame.width = JD9853_WIDTH;
    model->host_frame.height = JD9853_HEIGHT;
    model->self_check = context;
    return true;
}

static bool cpu_app_model_own_screen(CpuAppModel* model, void* context) {
    const CpuAppScreen screen = (CpuAppScreen)(uintptr_t)context;
    if(model->screen == screen) {
        return false;
    }
    model->screen_ticks[screen] = furi_get_tick();
    // After the tick: the layout reads the screen first
    __atomic_store_n(&model->screen, screen, __ATOMIC_RELEASE);
    return true;
}

// 0 for a screen without an animation
static uint32_t cpu_app_screen_frame_ms(CpuAppScreen screen) {
    switch(screen) {
    case CpuAppScreenSelfCheck:
        return SELF_CHECK_SCREEN_FRAME_MS;
    case CpuAppScreenStartingLinux:
        return STARTING_LINUX_FRAME_MS;
    default:
        return 0;
    }
}

static bool cpu_app_model_animate(CpuAppModel* model, void* context) {
    UNUSED(context);
    return cpu_app_screen_frame_ms(model->screen) != 0;
}

// Swap one placeholder for another, never a frame from the host.
static bool cpu_app_model_placeholder(CpuAppModel* model, void* context) {
    const Image* image = context;
    const bool showing_frame = model->screen == CpuAppScreenFrame;
    const bool showing_host_frame = showing_frame && model->frame == &model->host_frame;
    const bool showing_same_placeholder = showing_frame && model->frame == image;
    if(showing_host_frame || showing_same_placeholder) {
        return false;
    }
    model->frame = image;
    // After the frame: the layout reads the screen first
    __atomic_store_n(&model->screen, CpuAppScreenFrame, __ATOMIC_RELEASE);
    return true;
}

/* Update the model to the latest frame WITHOUT triggering a redraw. The GUI
 * service decides how to present the frame (direct blit or Clay composite);
 * keeping the model in sync ensures a Clay redraw always uses the latest
 * frame, e.g. when the menu is opened over it. */
static void cpu_app_model_set_frame(CpuApp* instance, uint8_t* data) {
    with_view_model(
        instance->display_view,
        CpuAppModel * model,
        {
            model->host_frame.data = data;
            // Not before data: the first host frame has none yet
            __atomic_store_n(&model->frame, &model->host_frame, __ATOMIC_RELEASE);
            __atomic_store_n(&model->screen, CpuAppScreenFrame, __ATOMIC_RELEASE);
        },
        false);
}

static void cpu_app_model_apply(CpuApp* instance, bool (*callback)(CpuAppModel* model, void* context), void* context) {
    bool update;
    with_view_model(instance->display_view, CpuAppModel * model, { update = callback(model, context); }, update);
}

static void cpu_app_own_screen_done(CpuApp* instance) {
    instance->own_screen = false;
    instance->black_frame = NULL;
    furi_event_loop_timer_stop(instance->animation_timer);
    furi_event_loop_timer_stop(instance->own_screen_timer);
}

/* Keep the model in sync (no redraw) and hand the frame to the GUI: it blits it
 * directly when the menu is hidden, or composites it via Clay under the menu. */
static void cpu_app_show_frame(CpuApp* instance, uint8_t* data) {
    cpu_app_model_set_frame(instance, data);
    gui_push_frame(instance->gui, data);
}

/* One of our screens, over whatever is on screen, until the host draws
 * something. The host's own frame is dropped first, or the GUI would blit it. */
static void cpu_app_show_own_screen(CpuApp* instance, CpuAppScreen screen) {
    instance->own_screen = true;
    instance->black_frame = NULL;
    furi_event_loop_timer_stop(instance->own_screen_timer);
    const uint32_t frame_ms = cpu_app_screen_frame_ms(screen);
    if(frame_ms) {
        furi_event_loop_timer_start(instance->animation_timer, frame_ms);
    } else {
        furi_event_loop_timer_stop(instance->animation_timer);
    }
    gui_clear_frame(instance->gui);
    cpu_app_model_apply(instance, cpu_app_model_own_screen, (void*)(uintptr_t)screen);
}

static void cpu_app_animation_timer_callback(void* context) {
    CpuApp* instance = context;
    cpu_app_model_apply(instance, cpu_app_model_animate, NULL);
}

/* What the host's state shows: our screens while it boots, until it draws,
 * and a placeholder until its first frame otherwise. */
static void cpu_app_show_host_state(CpuApp* instance) {
    const Image* image = NULL;
    switch(host_get_state(instance->host)) {
    case HostStateStarting:
        cpu_app_show_own_screen(instance, CpuAppScreenSelfCheck);
        return;
    case HostStateHandover:
        cpu_app_show_own_screen(instance, CpuAppScreenStartingLinux);
        return;
    case HostStateMaskrom:
        cpu_app_show_own_screen(instance, CpuAppScreenMaskrom);
        // Not a boot phase: the next state replaces it at once
        cpu_app_own_screen_done(instance);
        return;
    case HostStateRunning:
        // Our screen stays until the host draws, it was asked for its screen,
        // or until the timeout
        if(instance->own_screen) {
            if(!furi_event_loop_timer_is_running(instance->own_screen_timer)) {
                furi_event_loop_timer_start(instance->own_screen_timer, CPU_APP_OWN_SCREEN_TIMEOUT_MS);
            }
            return;
        }
        image = &display_waiting;
        break;
    case HostStateNotResponding:
        image = &display_not_responding;
        break;
    default:
        return;
    }
    cpu_app_own_screen_done(instance);
    cpu_app_model_apply(instance, cpu_app_model_placeholder, (void*)image);
}

// The running host kept drawing black: that is its screen
static void cpu_app_own_screen_timer_callback(void* context) {
    CpuApp* instance = context;
    uint8_t* frame = instance->black_frame;
    cpu_app_own_screen_done(instance);
    if(frame) {
        cpu_app_show_frame(instance, frame);
    } else {
        cpu_app_show_host_state(instance);
    }
}

// Host thread: hand the change over to the app's event loop. Changes that
// come together merge: the screen follows the state the host is in.
static void cpu_app_host_state_callback(const void* message, void* context) {
    UNUSED(message);
    CpuApp* instance = context;
    furi_event_flag_set(instance->host_state_flag, CPU_APP_HOST_STATE_FLAG);
}

static void cpu_app_host_state_logic(FuriEventLoopObject* object, void* context) {
    furi_check(context);
    CpuApp* instance = context;
    furi_check(object == instance->host_state_flag);
    furi_event_flag_clear(instance->host_state_flag, CPU_APP_HOST_STATE_FLAG);
    cpu_app_show_host_state(instance);
}

// Only while one of our screens is up, so it is cheap enough
static bool cpu_app_frame_is_black(const uint8_t* data, size_t size) {
    for(size_t i = 0; i < size; i++) {
        if(data[i]) {
            return false;
        }
    }
    return true;
}

static void cpu_app_do_shutdown(CpuApp* instance) {
    host_power_off(instance->host);
    // Do not leave the old frame on screen after the app exits.
    gui_clear_frame(instance->gui);
}

static void __isr __not_in_flash_func(cpu_app_pio_get_frame_isr)(uint8_t* data, size_t size, void* context) {
    CpuApp* instance = context;

    const CpuAppFrame frame = {
        .data = data,
        .size = size,
    };

    if(furi_message_queue_put(instance->app_queue, &frame, 0) != FuriStatusOk) {
        FURI_LOG_E(TAG, "cpu_app_spi_get_frame_isr message = %ld", furi_message_queue_get_count(instance->app_queue));
    }
}

static void cpu_app_control_logic(FuriEventLoopObject* object, void* context) {
    furi_check(context);
    CpuApp* instance = context;
    furi_check(object == instance->control_flag);

    // Atomic, so a request arriving now is kept for the next round
    const uint32_t control = furi_event_flag_clear(instance->control_flag, CPU_APP_CONTROL_SHUTDOWN | CPU_APP_CONTROL_RESET);

    if(control & CPU_APP_CONTROL_RESET) {
        host_power_restart(instance->host);
    }
    if(control & CPU_APP_CONTROL_SHUTDOWN) {
        FURI_LOG_I(TAG, "CPU app shutdown requested");
        // The actual hardware cleanup happens in cpu_app_do_shutdown()
        // after the event loop exits, so it covers every exit path.
        furi_thread_signal(furi_thread_get_current(), FuriSignalExit, NULL);
    }
}

static void cpu_app_message_logic(FuriEventLoopObject* object, void* context) {
    furi_check(context);
    CpuApp* instance = context;
    furi_check(object == instance->app_queue);

    // One frame per call: the level-triggered subscription comes back while the queue
    // is not empty, so the control flag gets a turn between any two frames
    CpuAppFrame frame;
    if(furi_message_queue_get(instance->app_queue, &frame, 0) != FuriStatusOk) {
        return;
    }

    const HostState state = host_get_state(instance->host);
    if(state != HostStateRunning && state != HostStateNotResponding) {
        // A kernel going down, or one that has not reported yet
    } else if(instance->own_screen && cpu_app_frame_is_black(frame.data, frame.size)) {
        // Not drawn yet: keep our screen, and the frame for the timeout
        instance->black_frame = frame.data;
    } else {
        if(instance->own_screen) {
            cpu_app_own_screen_done(instance);
        }
        cpu_app_show_frame(instance, frame.data);
    }
}

// We will bring this back when we figure out how to catch shutdown event from the CPU
// void cpu_app_menu_shutdown_click_callback(bool pressed, void* context) {
//     furi_check(context);
//     CpuApp* instance = context;
//     i2c_negotiator_input_sw_button_event(SwPowerKey, pressed, NULL);
// }

static void cpu_app_menu_item_selected(size_t item_id, void* context) {
    furi_check(context);
    CpuApp* instance = context;

    if(item_id == CpuMenuItemStop) {
        cpu_app_request(instance, CPU_APP_CONTROL_SHUTDOWN);
    } else if(item_id == CpuMenuItemReboot) {
        popup_menu_hide(instance->menu);
        cpu_app_request(instance, CPU_APP_CONTROL_RESET);
    }
}

static CpuApp* cpu_app_alloc(void) {
    CpuApp* instance = malloc(sizeof(CpuApp));
    instance->gui = furi_record_open(RECORD_GUI);
    instance->host = furi_record_open(RECORD_HOST);
    instance->event_loop = furi_event_loop_alloc();
    instance->self_check = self_check_screen_alloc();
    instance->app_queue = furi_message_queue_alloc(CPU_APP_MESSAGE_QUEUE_SIZE, sizeof(CpuAppFrame));

    instance->pio_get_frame = pio_get_frame_init(&gpio_cpu_spi_cs, &gpio_cpu_spi_sck, &gpio_cpu_spi_mosi);
    pio_get_frame_set_callback_rx(instance->pio_get_frame, cpu_app_pio_get_frame_isr, instance);

    furi_event_loop_subscribe_message_queue(instance->event_loop, instance->app_queue, FuriEventLoopEventIn, cpu_app_message_logic, instance);
    instance->animation_timer = furi_event_loop_timer_alloc(instance->event_loop, cpu_app_animation_timer_callback, FuriEventLoopTimerTypePeriodic, instance);
    instance->own_screen_timer = furi_event_loop_timer_alloc(instance->event_loop, cpu_app_own_screen_timer_callback, FuriEventLoopTimerTypeOnce, instance);
    instance->host_state_flag = furi_event_flag_alloc();
    furi_event_loop_subscribe_event_flag(instance->event_loop, instance->host_state_flag, FuriEventLoopEventIn, cpu_app_host_state_logic, instance);
    instance->control_flag = furi_event_flag_alloc();
    furi_event_loop_subscribe_event_flag(instance->event_loop, instance->control_flag, FuriEventLoopEventIn, cpu_app_control_logic, instance);
    instance->host_subscription = furi_pubsub_subscribe(host_get_pubsub(instance->host), cpu_app_host_state_callback, instance);

    instance->display_view = view_alloc();
    view_allocate_model(instance->display_view, ViewModelTypeLockFree, sizeof(CpuAppModel));
    cpu_app_model_apply(instance, cpu_app_model_init, instance->self_check);

    view_set_layout_callback(instance->display_view, cpu_app_layout);

    instance->menu_view = view_alloc();
    instance->menu = popup_menu_alloc(instance->menu_view);
    popup_menu_set_callback(instance->menu, cpu_app_menu_item_selected, instance);
    popup_menu_set_title(instance->menu, "Flipper OS");
    popup_menu_set_icon(instance->menu, &popup_menu_power_icon);
    popup_menu_add_item(instance->menu, "Stop", CpuMenuItemStop);
    popup_menu_add_item(instance->menu, "Reboot", CpuMenuItemReboot);

    gui_add_view(instance->gui, instance->menu_view, GuiViewPriorityPowerMenu);
    gui_set_menu(instance->gui, instance->menu);

    return instance;
}

static void cpu_app_free(CpuApp* instance) {
    gui_set_menu(instance->gui, NULL);
    gui_remove_view(instance->gui, instance->display_view);
    gui_remove_view(instance->gui, instance->menu_view);
    popup_menu_free(instance->menu);

    furi_record_close(RECORD_GUI);

    view_free(instance->display_view);
    view_free(instance->menu_view);

    furi_pubsub_unsubscribe(host_get_pubsub(instance->host), instance->host_subscription);
    furi_event_loop_unsubscribe(instance->event_loop, instance->host_state_flag);
    furi_event_flag_free(instance->host_state_flag);
    furi_event_loop_unsubscribe(instance->event_loop, instance->control_flag);
    furi_event_flag_free(instance->control_flag);
    furi_record_close(RECORD_HOST);
    furi_event_loop_timer_free(instance->animation_timer);
    furi_event_loop_timer_free(instance->own_screen_timer);
    furi_event_loop_unsubscribe(instance->event_loop, instance->app_queue);
    furi_event_loop_free(instance->event_loop);
    furi_message_queue_free(instance->app_queue);

    pio_get_frame_deinit(instance->pio_get_frame);
    self_check_screen_free(instance->self_check);

    gui_clear_frame(instance->gui);
    free(instance);
}

int32_t cpu_app(void* p) {
    CpuApp* instance = cpu_app_alloc();
    const char* arg = p;

    // Before the view: the host's power calls return in the state they put it
    // in, so the first frame is already that state's screen
    if(arg) {
        FURI_LOG_I(TAG, "CPU app started with arg: %s", arg);
        if(strcmp(arg, CPU_ARG_START) == 0) {
            host_power_on(instance->host);
        } else if(strcmp(arg, CPU_ARG_MASKROM) == 0) {
            host_power_maskrom(instance->host);
        } else {
            FURI_LOG_E(TAG, "Unknown argument: %s", arg);
        }
    }
    cpu_app_show_host_state(instance);
    gui_add_view(instance->gui, instance->display_view, GuiViewPriorityApplication);

    furi_event_loop_run(instance->event_loop);

    cpu_app_do_shutdown(instance);
    cpu_app_free(instance);
    return 0;
}
