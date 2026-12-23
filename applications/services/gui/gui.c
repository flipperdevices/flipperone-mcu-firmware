#include "gui.h"
#include "gui_i.h"
#include "view_i.h"
#include <m-array.h>
#include <m-algo.h>
#include "clay.h"
#include "clay_render.h"
#include "clay_helper.h"
#include <drivers/display/display_jd9853_qspi.h>
#include <drivers/display/display_jd9853_reg.h>
#include <string.h>

#define TAG "GuiSrv"

/* Logs high watermarks of Clay's capacity consumers whenever a new peak is
 * reached: live element-id hashmap entries (for sizing
 * CLAY_MAX_ELEMENT_ID_COUNT), per-frame layout elements (for sizing
 * CLAY_MAX_ELEMENT_COUNT) and per-frame render commands. */
// #define GUI_CLAY_DEBUG_WATERMARK_ENABLE

#define GUI_INPUT_EVENT_QUEUE_SIZE       32
#define GUI_INPUT_TOUCH_EVENT_QUEUE_SIZE 32

#define GUI_EVENT_FLAG_REDRAW (1U << 0)

/* Clay has two separate capacity limits:
 * - CLAY_MAX_ELEMENT_COUNT: per-frame ephemeral arrays (layoutElements,
 *   renderCommands, per-element configs) - reset every frame, so only the
 *   busiest single screen matters.
 * - CLAY_MAX_ELEMENT_ID_COUNT: ID-keyed arrays (the element-id hashmap, text
 *   measurement cache). Hashmap entries are recycled once an id has not been
 *   declared for a couple of frames, so this bounds ids live at the same time
 *   (roughly: the busiest screen plus whatever composites over it). */
#define CLAY_MAX_ELEMENT_COUNT            80
#define CLAY_MAX_ELEMENT_ID_COUNT         128
#define CLAY_MAX_MEASURE_TEXT_CACHE_WORDS 256

typedef struct {
    View* view;
    GuiViewPriority priority;
    FuriThread* owner;
} ViewHandle;

ARRAY_DEF(ViewHandleArray, ViewHandle, M_POD_OPLIST);
#define M_OPL_ViewHandleArray_t() ARRAY_OPLIST(ViewHandleArray, M_POD_OPLIST)
ALGO_DEF(ViewHandleArray, ViewHandleArray_t);

ARRAY_DEF(GuiCallbackArray, GuiCallbackPair, M_POD_OPLIST);
#define M_OPL_GuiCallbackArray_t() ARRAY_OPLIST(GuiCallbackArray, M_POD_OPLIST)
ALGO_DEF(GuiCallbackArray, GuiCallbackArray_t);

/** Gui structure */
struct Gui {
    // Global gui mutex
    FuriMutex* mutex;

    // View ports
    ViewHandleArray_t views;
    Canvas* render_canvas;
    DisplayJd9853QSPI* display;

    // Event handling
    FuriEventLoop* event_loop;
    FuriEventFlag* redraw_flag;
    FuriEventLoopTimer* animation_timer;
    FuriMessageQueue* input_queue;
    FuriMessageQueue* input_touch_queue;

    // The view that consumed the Start of the current touch gesture, so the
    // whole gesture stays with it until End even if the active view changes.
    View* touch_view;
    bool touch_active;
    bool touch_unhandled;

    // Unhandled input callbacks
    struct {
        ViewInputCallback input_callback;
        void* input_context;
        ViewInputTouchCallback input_touch_callback;
        void* input_touch_context;
    } unhandled;

    FuriMutex* callback_mutex;
    GuiCallbackArray_t gui_callbacks_pair;

    // Fast frame path: latest full-screen frame pushed via gui_push_frame(),
    // plus the popup menu overlay used to decide between the fast (direct
    // blit, menu hidden) and the Clay-composited (menu on top) render paths.
    const uint8_t* pending_frame;

    // TODO: keeping a direct pointer to a concrete overlay (PopupMenu) here is
    // bad practice, but it saves us a lot of CPU time by enabling the fast
    // frame path. Think about a generalized approach (e.g. an overlay/layer
    // abstraction) instead of special-casing the menu.
    PopupMenu* menu;

    FuriPubSub* frame_base_pubsub;
    GuiFrameBase last_frame_base;
};

static int gui_view_compare(const ViewHandle* a, const ViewHandle* b) {
    if(a->priority < b->priority) return -1;
    if(a->priority > b->priority) return 1;
    return 0;
}

static bool gui_view_find_opaque_from_top(ViewHandleArray_t array, ViewHandleArray_it_t* it) {
    ViewHandleArray_it_last(*it, array);

    // Iterating backward
    while(!ViewHandleArray_end_p(*it)) {
        ViewHandle* handle = ViewHandleArray_ref(*it);

        // Root layer: draw everything
        if(handle->priority < 100) {
            ViewHandleArray_it(*it, array);
            return true;
        }
        if(view_is_enabled(handle->view) && (!view_is_transparent(handle->view))) {
            // ViewHandleArray_next(*it);
            return true;
        }

        ViewHandleArray_previous(*it);
    }
    return false;
}

static bool gui_view_find_any_from_top(ViewHandleArray_t array, ViewHandleArray_it_t* it) {
    // Iterating backward
    ViewHandleArray_it_last(*it, array);
    while(!ViewHandleArray_end_p(*it)) {
        View* view = ViewHandleArray_ref(*it)->view;
        if(view_is_enabled(view)) {
            return true;
        }
        ViewHandleArray_previous(*it);
    }
    return false;
}

static bool gui_view_find_any_previous(ViewHandleArray_it_t* it) {
    // Iterating backward
    while(!ViewHandleArray_end_p(*it)) {
        ViewHandleArray_previous(*it);
        View* view = ViewHandleArray_ref(*it)->view;
        if(view_is_enabled(view)) {
            return true;
        }
    }
    return false;
}

static View* gui_view_from_it(ViewHandleArray_it_t* it) {
    return ViewHandleArray_ref(*it)->view;
}

void gui_update(Gui* gui) {
    furi_assert(gui);
    furi_event_flag_set(gui->redraw_flag, GUI_EVENT_FLAG_REDRAW);
}

static void gui_input_events_glue(const void* value, void* ctx) {
    furi_assert(value);
    furi_assert(ctx);
    furi_message_queue_put(ctx, value, FuriWaitForever);
}

// Not gui_view_find_opaque_from_top(): it returns the bottom view once it reaches the root
// layer, enabled or not. All zero with no enabled opaque view.
static GuiFrameBase gui_frame_base(Gui* gui) {
    GuiFrameBase base = {0};
    ViewHandleArray_it_t it;
    for(ViewHandleArray_it_last(it, gui->views); !ViewHandleArray_end_p(it); ViewHandleArray_previous(it)) {
        const ViewHandle* handle = ViewHandleArray_cref(it);
        if(view_is_enabled(handle->view) && !view_is_transparent(handle->view)) {
            base.view = handle->view;
            base.owner = handle->owner;
            break;
        }
    }
    return base;
}

static void gui_redraw(Gui* gui) {
    furi_assert(gui);
    gui_lock(gui);

    /* A full-screen frame pushed via gui_push_frame() is blitted straight into
     * the canvas, bypassing Clay, when nothing (e.g. the power menu) needs to
     * be drawn on top of it. */
    const uint8_t* frame = gui->pending_frame;
    gui->pending_frame = NULL;
    const bool fast_frame = (frame != NULL && (gui->menu == NULL || !popup_menu_is_visible(gui->menu)));

    if(fast_frame) {
        size_t size = canvas_get_width(gui->render_canvas) * canvas_get_height(gui->render_canvas);
        memcpy(canvas_get_data(gui->render_canvas), frame, size);
        furi_event_loop_timer_stop(gui->animation_timer);
    } else {
        Clay_ResetMeasureTextCache();
        Clay_BeginLayout();

        ViewHandleArray_it_t it;

        CLAY(
            CLAY_ID("GUI"),
            {
                .layout =
                    {
                        .layoutDirection = CLAY_TOP_TO_BOTTOM,
                        .sizing = {.width = CLAY_SIZING_GROW(0), .height = CLAY_SIZING_GROW(0)},
                    },
            }) {
            if(gui_view_find_opaque_from_top(gui->views, &it)) {
                do {
                    ViewHandle* handle = ViewHandleArray_ref(it);
                    View* view = gui_view_from_it(&it);
                    if(view_is_enabled(view)) {
                        view_layout(view);
                    }
                    ViewHandleArray_next(it);
                } while(!ViewHandleArray_end_p(it));
            }
        }

        Clay_RenderCommandArray renderCommands = Clay_EndLayout();

#ifdef GUI_CLAY_DEBUG_WATERMARK_ENABLE
        /* Clay_EndLayout has just evicted stale entries, so this is the live
         * count. Logging only upward moves keeps the log quiet in steady state. */
        static int32_t clay_hashmap_high_watermark = 0;
        int32_t clay_hashmap_live = Clay_GetLayoutElementHashMapLength();
        if(clay_hashmap_live > clay_hashmap_high_watermark) {
            clay_hashmap_high_watermark = clay_hashmap_live;
            FURI_LOG_I(TAG, "clay id hashmap high watermark: %d/%d", (int)clay_hashmap_high_watermark, (int)Clay_GetLayoutElementHashMapCapacity());
        }

        /* Per-frame arrays, valid until the next Clay_BeginLayout. On overflow
         * the element count saturates at capacity - the real demand is higher
         * than the logged peak (a "clay error" line accompanies it). */
        static int32_t clay_elements_high_watermark = 0;
        int32_t clay_elements = Clay_GetLayoutElementCount();
        if(clay_elements > clay_elements_high_watermark) {
            clay_elements_high_watermark = clay_elements;
            FURI_LOG_I(TAG, "clay elements high watermark: %d/%d", (int)clay_elements_high_watermark, (int)Clay_GetMaxElementCount());
        }

        static int32_t clay_commands_high_watermark = 0;
        if(renderCommands.length > clay_commands_high_watermark) {
            clay_commands_high_watermark = renderCommands.length;
            FURI_LOG_I(TAG, "clay render commands high watermark: %d/%d", (int)clay_commands_high_watermark, (int)renderCommands.capacity);
        }
#endif

        clay_render_do_render(gui->render_canvas, &renderCommands);

        // Rearmed on every redraw; stops once nothing on screen animates
        uint32_t animation_delay_ms;
        if(canvas_get_redraw_delay(gui->render_canvas, &animation_delay_ms)) {
            furi_event_loop_timer_start(gui->animation_timer, MAX(animation_delay_ms, 1u));
        } else {
            furi_event_loop_timer_stop(gui->animation_timer);
        }

        if(gui_view_find_opaque_from_top(gui->views, &it)) {
            do {
                ViewHandle* handle = ViewHandleArray_ref(it);
                View* view = gui_view_from_it(&it);
                if(view_is_enabled(view)) view_post_layout(view);
                ViewHandleArray_next(it);
            } while(!ViewHandleArray_end_p(it));
        }
    }

    /* Shared: push the canvas to the display and notify framebuffer consumers. */

    size_t width = canvas_get_width(gui->render_canvas);
    size_t height = canvas_get_height(gui->render_canvas);
    display_jd9853_qspi_write_buffer(gui->display, canvas_get_data(gui->render_canvas), width * height);

    furi_check(furi_mutex_acquire(gui->callback_mutex, FuriWaitForever) == FuriStatusOk);
    for
        M_EACH(p, gui->gui_callbacks_pair, GuiCallbackArray_t) {
            p->callback(canvas_get_data(gui->render_canvas), width, height, p->context);
        }
    furi_mutex_release(gui->callback_mutex);

    const GuiFrameBase base = gui_frame_base(gui);
    const bool base_changed = base.view != gui->last_frame_base.view || base.owner != gui->last_frame_base.owner;
    gui->last_frame_base = base;

    gui_unlock(gui);

    // Unlocked: a subscriber may call into the GUI
    if(base_changed) {
        furi_pubsub_publish(gui->frame_base_pubsub, (void*)&base);
    }
}

static void gui_input_touch(Gui* gui, InputTouchEvent* input_event) {
    furi_assert(gui);
    furi_assert(input_event);

    gui_lock(gui);

    if(input_event->type == InputTouchTypeStart) {
        gui->touch_active = true;
        gui->touch_view = NULL;
        gui->touch_unhandled = false;

        bool consumed = false;
        ViewHandleArray_it_t it;
        if(gui_view_find_any_from_top(gui->views, &it)) {
            do {
                View* view = gui_view_from_it(&it);
                gui->touch_view = view;

                // Break if input was consumed
                if(view_input_touch(view, input_event)) {
                    consumed = true;
                    break;
                }
                gui->touch_view = NULL;

                // Break if view port is opaque
                if(!view_is_transparent(view)) {
                    break;
                }

            } while(gui_view_find_any_previous(&it));
        }

        // If input was not consumed by any view, send to unhandled callback
        if(!consumed && gui->unhandled.input_touch_callback) {
            gui->touch_unhandled = true;
            gui->unhandled.input_touch_callback(input_event, gui->unhandled.input_touch_context);
        }
    } else if(gui->touch_active) {
        if(gui->touch_view) {
            if(view_is_enabled(gui->touch_view)) {
                view_input_touch(gui->touch_view, input_event);
            }
        } else if(gui->touch_unhandled && gui->unhandled.input_touch_callback) {
            gui->unhandled.input_touch_callback(input_event, gui->unhandled.input_touch_context);
        }

        if(input_event->type == InputTouchTypeEnd) {
            gui->touch_active = false;
            gui->touch_view = NULL;
            gui->touch_unhandled = false;
        }
    }

    gui_unlock(gui);
}

static void gui_input(Gui* gui, InputEvent* input_event) {
    furi_assert(gui);
    furi_assert(input_event);

    gui_lock(gui);

    bool consumed = false;
    ViewHandleArray_it_t it;
    if(gui_view_find_any_from_top(gui->views, &it)) {
        do {
            View* view = gui_view_from_it(&it);

            // Break if input was consumed
            if(view_input(view, input_event)) {
                consumed = true;
                break;
            }

            // Break if view port is opaque
            if(!view_is_transparent(view)) break;
        } while(gui_view_find_any_previous(&it));
    }

    // If input was not consumed by any view, send to unhandled callback
    if(!consumed && gui->unhandled.input_callback) {
        gui->unhandled.input_callback(input_event, gui->unhandled.input_context);
    }

    gui_unlock(gui);
}

void gui_lock(Gui* gui) {
    furi_assert(gui);
    furi_check(furi_mutex_acquire(gui->mutex, FuriWaitForever) == FuriStatusOk);
}

void gui_unlock(Gui* gui) {
    furi_assert(gui);
    furi_check(furi_mutex_release(gui->mutex) == FuriStatusOk);
}

void gui_add_unhandled_input_callback(Gui* gui, ViewInputCallback callback, void* context) {
    gui_lock(gui);
    gui->unhandled.input_callback = callback;
    gui->unhandled.input_context = context;
    gui_unlock(gui);
}

void gui_add_unhandled_touch_input_callback(Gui* gui, ViewInputTouchCallback callback, void* context) {
    gui_lock(gui);
    gui->unhandled.input_touch_callback = callback;
    gui->unhandled.input_touch_context = context;
    gui_unlock(gui);
}

void gui_add_view(Gui* gui, View* view, GuiViewPriority priority) {
    furi_check(gui);
    furi_check(view);

    gui_lock(gui);

    // Verify that view port is not yet added
    ViewHandleArray_it_t it;
    ViewHandleArray_it(it, gui->views);
    while(!ViewHandleArray_end_p(it)) {
        furi_assert(ViewHandleArray_ref(it)->view != view);
        ViewHandleArray_next(it);
    }

    // Add view port and link with gui
    ViewHandle handle = {.view = view, .priority = priority, .owner = furi_thread_get_current()};
    ViewHandleArray_push_back(gui->views, handle);
    view_gui_set(view, gui);

    // Sort view ports by priority
    ViewHandleArray_special_sort(gui->views, gui_view_compare);

    gui_unlock(gui);

    // Request redraw
    gui_update(gui);
}

void gui_remove_view(Gui* gui, View* view) {
    furi_check(gui);
    furi_check(view);

    gui_lock(gui);
    if(gui->touch_view == view) {
        gui->touch_view = NULL;
    }
    view_gui_set(view, NULL);

    ViewHandleArray_it_t it;
    ViewHandleArray_it(it, gui->views);
    while(!ViewHandleArray_end_p(it)) {
        if(ViewHandleArray_ref(it)->view == view) {
            ViewHandleArray_remove(gui->views, it);
        } else {
            ViewHandleArray_next(it);
        }
    }

    gui_unlock(gui);

    // Request redraw
    gui_update(gui);
}

static void gui_handle_clay_errors(Clay_ErrorData errorData) {
    FURI_LOG_E(TAG, "clay error: %s", errorData.errorText.chars);

    if(errorData.errorType == CLAY_ERROR_TYPE_DUPLICATE_ID) {
        FURI_LOG_E(
            TAG,
            "clay duplicate element id: %lu (base=%lu, offset=%lu)",
            (unsigned long)errorData.elementId,
            (unsigned long)errorData.elementBaseId,
            (unsigned long)errorData.elementOffset);
        if(errorData.elementStringId.chars) {
            FURI_LOG_E(TAG, "clay duplicate string id: %.*s", (int)errorData.elementStringId.length, errorData.elementStringId.chars);
        }
    }

    /* Dump the element-id hashmap fill level so capacity overflows are
     * diagnosable from the device log alone: the reported live count shows how
     * far CLAY_MAX_ELEMENT_ID_COUNT needs to grow. */
    FURI_LOG_E(TAG, "clay state: hashmap=%d/%d", (int)Clay_GetLayoutElementHashMapLength(), (int)Clay_GetLayoutElementHashMapCapacity());
}

static void gui_input_logic(FuriEventLoopObject* object, void* context) {
    furi_check(context);
    Gui* gui = context;
    furi_check(object == gui->input_queue);

    InputEvent input_event;
    while(furi_message_queue_get(gui->input_queue, &input_event, 0) == FuriStatusOk) {
        gui_input(gui, &input_event);
    }
}

static void gui_input_touch_logic(FuriEventLoopObject* object, void* context) {
    furi_check(context);
    Gui* gui = context;
    furi_check(object == gui->input_touch_queue);

    InputTouchEvent input_touch_event;
    while(furi_message_queue_get(gui->input_touch_queue, &input_touch_event, 0) == FuriStatusOk) {
        gui_input_touch(gui, &input_touch_event);
    }
}

static void gui_animation_timer_callback(void* context) {
    furi_check(context);
    gui_update(context);
}

static void gui_redraw_logic(FuriEventLoopObject* object, void* context) {
    furi_check(context);
    Gui* gui = context;
    furi_check(object == gui->redraw_flag);
    furi_event_flag_clear(gui->redraw_flag, GUI_EVENT_FLAG_REDRAW);
    gui_redraw(gui);
}

static Gui* gui_alloc(void) {
    canvas_init();

    Gui* gui = malloc(sizeof(Gui));
    FURI_LOG_I(TAG, "Gui struct: %zu bytes", sizeof(Gui));

    // Allocate mutex
    gui->mutex = furi_mutex_alloc(FuriMutexTypeNormal);

    // Event handling
    gui->event_loop = furi_event_loop_alloc();
    gui->redraw_flag = furi_event_flag_alloc();
    gui->animation_timer = furi_event_loop_timer_alloc(gui->event_loop, gui_animation_timer_callback, FuriEventLoopTimerTypeOnce, gui);
    gui->input_queue = furi_message_queue_alloc(GUI_INPUT_EVENT_QUEUE_SIZE, sizeof(InputEvent));
    FURI_LOG_I(
        TAG, "InputEvent: %zu bytes x %u -> queue ~%zu bytes", sizeof(InputEvent), GUI_INPUT_EVENT_QUEUE_SIZE, sizeof(InputEvent) * GUI_INPUT_EVENT_QUEUE_SIZE);
    gui->input_touch_queue = furi_message_queue_alloc(GUI_INPUT_TOUCH_EVENT_QUEUE_SIZE, sizeof(InputTouchEvent));
    FURI_LOG_I(
        TAG,
        "InputTouchEvent: %zu bytes x %u -> queue ~%zu bytes",
        sizeof(InputTouchEvent),
        GUI_INPUT_TOUCH_EVENT_QUEUE_SIZE,
        sizeof(InputTouchEvent) * GUI_INPUT_TOUCH_EVENT_QUEUE_SIZE);

    // View ports
    ViewHandleArray_init(gui->views);

    // Display and buffer
    gui->display = display_jd9853_qspi_init();
    size_t canvas_buf_size = canvas_get_required_buffer_size(JD9853_WIDTH, JD9853_HEIGHT);
    gui->render_canvas = canvas_alloc(JD9853_WIDTH, JD9853_HEIGHT);
    FURI_LOG_I(TAG, "Canvas %ux%u: %zu bytes (framebuffer %zu bytes)", JD9853_WIDTH, JD9853_HEIGHT, canvas_buf_size, (size_t)JD9853_WIDTH * JD9853_HEIGHT);

    // Clay initialization
    Clay_SetMaxElementCount(CLAY_MAX_ELEMENT_COUNT);
    Clay_SetMaxElementIdCount(CLAY_MAX_ELEMENT_ID_COUNT);
    Clay_SetMaxMeasureTextCacheWordCount(CLAY_MAX_MEASURE_TEXT_CACHE_WORDS);
    uint64_t clay_memory = Clay_MinMemorySize();
    FURI_LOG_I(
        TAG,
        "Clay arena: %llu bytes (~%llu KiB), elements=%u, ids=%u, text_cache=%u words",
        clay_memory,
        clay_memory / 1024,
        CLAY_MAX_ELEMENT_COUNT,
        CLAY_MAX_ELEMENT_ID_COUNT,
        CLAY_MAX_MEASURE_TEXT_CACHE_WORDS);
    Clay_Arena arena = Clay_CreateArenaWithCapacityAndMemory(clay_memory, malloc(clay_memory));
    Clay_Initialize(arena, (Clay_Dimensions){JD9853_WIDTH, JD9853_HEIGHT}, (Clay_ErrorHandler){gui_handle_clay_errors, gui});
    Clay_SetMeasureTextFunction(clay_render_measure_text, NULL);

    gui->frame_base_pubsub = furi_pubsub_alloc();

    //Gui callback initialization
    gui->callback_mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    GuiCallbackArray_init(gui->gui_callbacks_pair);

    // Subscribe to input events
    furi_pubsub_subscribe(furi_record_open(RECORD_INPUT_EVENTS), gui_input_events_glue, gui->input_queue);
    furi_pubsub_subscribe(furi_record_open(RECORD_INPUT_TOUCH_EVENTS), gui_input_events_glue, gui->input_touch_queue);

    // Event loop subscriptions
    furi_event_loop_subscribe_message_queue(gui->event_loop, gui->input_queue, FuriEventLoopEventIn, gui_input_logic, gui);
    furi_event_loop_subscribe_message_queue(gui->event_loop, gui->input_touch_queue, FuriEventLoopEventIn, gui_input_touch_logic, gui);
    furi_event_loop_subscribe_event_flag(gui->event_loop, gui->redraw_flag, FuriEventLoopEventIn, gui_redraw_logic, gui);

    return gui;
}

int32_t gui_srv(void* p) {
    UNUSED(p);
    Gui* gui = gui_alloc();

    furi_record_create(RECORD_GUI, gui);
    furi_event_loop_run(gui->event_loop);

    return 0;
}

FuriPubSub* gui_get_frame_base_pubsub(Gui* gui) {
    furi_check(gui);
    return gui->frame_base_pubsub;
}

size_t gui_get_width(Gui* gui) {
    furi_check(gui);
    return canvas_get_width(gui->render_canvas);
}

size_t gui_get_height(Gui* gui) {
    furi_check(gui);
    return canvas_get_height(gui->render_canvas);
}

void gui_push_frame(Gui* gui, const uint8_t* data) {
    furi_check(gui);
    furi_check(data);

    gui_lock(gui);
    gui->pending_frame = data;
    gui_unlock(gui);

    gui_update(gui);
}

void gui_clear_frame(Gui* gui) {
    furi_check(gui);

    gui_lock(gui);
    gui->pending_frame = NULL;
    gui_unlock(gui);

    gui_update(gui);
}

void gui_set_menu(Gui* gui, PopupMenu* menu) {
    furi_check(gui);

    gui_lock(gui);
    gui->menu = menu;
    gui_unlock(gui);
}

void gui_add_framebuffer_callback(Gui* gui, GuiFramebufferCallback callback, void* context) {
    furi_check(gui);

    const GuiCallbackPair pair = {.callback = callback, .context = context};

    furi_check(furi_mutex_acquire(gui->callback_mutex, FuriWaitForever) == FuriStatusOk);

    furi_check(!GuiCallbackArray_count(gui->gui_callbacks_pair, pair));
    GuiCallbackArray_push_back(gui->gui_callbacks_pair, pair);

    furi_mutex_release(gui->callback_mutex);
}

void gui_remove_framebuffer_callback(Gui* gui, GuiFramebufferCallback callback, void* context) {
    furi_check(gui);

    const GuiCallbackPair pair = {.callback = callback, .context = context};

    furi_check(furi_mutex_acquire(gui->callback_mutex, FuriWaitForever) == FuriStatusOk);

    furi_check(GuiCallbackArray_count(gui->gui_callbacks_pair, pair) == 1);
    GuiCallbackArray_remove_val(gui->gui_callbacks_pair, pair);

    furi_mutex_release(gui->callback_mutex);
}

void gui_read_framebuffer(Gui* gui, GuiFramebufferCallback callback, void* context) {
    furi_check(gui);
    furi_check(callback);

    // gui_redraw() fills the canvas and notifies consumers under the same lock
    gui_lock(gui);
    callback(canvas_get_data(gui->render_canvas), canvas_get_width(gui->render_canvas), canvas_get_height(gui->render_canvas), context);
    gui_unlock(gui);
}
