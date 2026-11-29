#pragma once
#include <gui/gui.h>
#include <gui/view.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Scene Scene;

typedef struct {
    void (*on_alloc)(Scene* scene, void* context);
    void (*on_enter)(Scene* scene, void* app);
    void (*on_exit)(Scene* scene, void* app);
    bool (*on_event)(Scene* scene, uint32_t event, void* data);
} SceneCallbacks;

Scene* scene_alloc(const SceneCallbacks* callbacks, void* context);

View* scene_get_view(Scene* scene);

/** Another view of the scene, over its view and the layers added before; for
 * on_alloc. It starts disabled, the scene enables it while it shows, and
 * scene_exit() disables it. */
View* scene_add_layer(Scene* scene);

/** Register the scene's view at this priority and its layers right over it:
 * the layers take the next priorities, keep them free */
void scene_add_to_gui(Scene* scene, Gui* gui, GuiViewPriority priority);

void scene_enter(Scene* scene, void* app);

void scene_exit(Scene* scene, void* app);

/** Entered and not exited since: its view is enabled */
bool scene_is_active(Scene* scene);

bool scene_event(Scene* scene, uint32_t event, void* data);

void scene_set_data(Scene* scene, void* data);

void* scene_get_data(Scene* scene);

/** A word the scene keeps between exit and the next enter, 0 at first: where
 * its menu was, for one */
void scene_set_state(Scene* scene, uint32_t state);

uint32_t scene_get_state(Scene* scene);

#ifdef __cplusplus
}
#endif
