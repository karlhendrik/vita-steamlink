#include <string.h>
#include "utils/logger.h"
/* Window/renderer: Valve asks for an OpenGL (ES) window and may name a GL or
 * Vulkan renderer. The Vita SDL3 only has its native GXM renderer, so drop
 * those requests and let SDL pick. */
#include <SDL3/SDL.h>
SDL_Window *sl_SDL_CreateWindowWithProperties(SDL_PropertiesID props) {
    Sint64 flags = SDL_GetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, 0);
    sl_logf("[sl] CreateWindow flags=0x%llx %lldx%lld\n", (unsigned long long)flags,
            (long long)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, 0),
            (long long)SDL_GetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, 0));
    flags &= ~(Sint64)(SDL_WINDOW_OPENGL | SDL_WINDOW_VULKAN | SDL_WINDOW_METAL);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, flags);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, false);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, false);
    SDL_Window *w = SDL_CreateWindowWithProperties(props);
    if (!w) sl_logf("[sl] CreateWindow failed: %s\n", SDL_GetError());
    return w;
}
SDL_Renderer *sl_SDL_CreateRendererWithProperties(SDL_PropertiesID props) {
    const char *name = SDL_GetStringProperty(props, SDL_PROP_RENDERER_CREATE_NAME_STRING, NULL);
    sl_logf("[sl] CreateRenderer name=%s\n", name ? name : "(default)");
    if (name && strcmp(name, "vita_gxm") != 0)
        SDL_SetStringProperty(props, SDL_PROP_RENDERER_CREATE_NAME_STRING, NULL);
    SDL_Renderer *r = SDL_CreateRendererWithProperties(props);
    sl_logf("[sl] renderer %p %s %s\n", (void *)r, r ? SDL_GetRendererName(r) : "", r ? "" : SDL_GetError());
    return r;
}
