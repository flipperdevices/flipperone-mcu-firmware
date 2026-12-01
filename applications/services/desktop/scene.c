#include "scene.h"

#define SCENE_MAX_LAYERS 4

struct Scene {
    const SceneCallbacks* callbacks;
    View* view;
    View* layers[SCENE_MAX_LAYERS];
    size_t layer_count;
    void* data;
    uint32_t state;
};

Scene* scene_alloc(const SceneCallbacks* callbacks, void* context) {
    Scene* scene = malloc(sizeof(Scene));
    scene->callbacks = callbacks;
    scene->data = NULL;
    scene->state = 0;
    scene->layer_count = 0;

    scene->view = view_alloc();
    view_set_enabled(scene->view, false);

    if(scene->callbacks->on_alloc) {
        scene->callbacks->on_alloc(scene, context);
    }
    return scene;
}

View* scene_get_view(Scene* scene) {
    furi_check(scene);

    return scene->view;
}

bool scene_event(Scene* scene, uint32_t event, void* data) {
    furi_check(scene);

    if(scene->callbacks->on_event) {
        return scene->callbacks->on_event(scene, event, data);
    }
    return false;
}

View* scene_add_layer(Scene* scene) {
    furi_check(scene);
    furi_check(scene->layer_count < SCENE_MAX_LAYERS);

    View* layer = view_alloc();
    view_set_enabled(layer, false);
    scene->layers[scene->layer_count++] = layer;
    return layer;
}

void scene_add_to_gui(Scene* scene, Gui* gui, GuiViewPriority priority) {
    furi_check(scene);

    gui_add_view(gui, scene->view, priority);
    for(size_t i = 0; i < scene->layer_count; i++) {
        gui_add_view(gui, scene->layers[i], (GuiViewPriority)(priority + 1 + i));
    }
}

void scene_enter(Scene* scene, void* app) {
    furi_check(scene);

    if(scene->callbacks->on_enter) {
        scene->callbacks->on_enter(scene, app);
    }

    view_set_enabled(scene->view, true);
}

void scene_exit(Scene* scene, void* app) {
    furi_check(scene);

    view_set_enabled(scene->view, false);
    for(size_t i = 0; i < scene->layer_count; i++) {
        view_set_enabled(scene->layers[i], false);
    }

    if(scene->callbacks->on_exit) {
        scene->callbacks->on_exit(scene, app);
    }
}

bool scene_is_active(Scene* scene) {
    furi_check(scene);
    return view_is_enabled(scene->view);
}

void scene_set_data(Scene* scene, void* data) {
    furi_check(scene);
    scene->data = data;
}

void* scene_get_data(Scene* scene) {
    furi_check(scene);
    return scene->data;
}

void scene_set_state(Scene* scene, uint32_t state) {
    furi_check(scene);
    scene->state = state;
}

uint32_t scene_get_state(Scene* scene) {
    furi_check(scene);
    return scene->state;
}
